#include "exec/planner.h"

#include "format/index_key.h"
#include "sql/value.h"

#include <algorithm>
#include <functional>
#include <cmath>
#include <vector>

namespace sqlio {
namespace exec {
namespace {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;

constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr double kTwo63 = 9223372036854775808.0;

// No column of the row: a constant or a parameter (sqlite3ExprIsConstant).
// A function registered without SQLITE_DETERMINISTIC is not constant: a
// term calling one is evaluated for each row, as SQLite only codes
// deterministic terms once (exprIsDeterministic, whereCodeConstantTerms).
bool constant_for_scan(const sql::Statement& st, const sql::BoundStatement& binding,
                       const std::vector<sql::ResultItem>* results, ExprId root) {
  std::vector<ExprId> todo{root};
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const sql::BoundExpr& b = binding.exprs[static_cast<std::size_t>(id)];
    if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return false;
    if (b.function == sql::Function::kUser && !b.user->deterministic) return false;
    if (b.ref == sql::Ref::kAlias) {
      if (results == nullptr) return false;
      todo.push_back((*results)[static_cast<std::size_t>(b.result)].expr);
      continue;
    }
    const Expr& e = st.exprs[static_cast<std::size_t>(id)];
    if (e.kind == ExprKind::kDot) return false;
    for (const ExprId item : e.list) todo.push_back(item);
    if (e.left != sql::kNoExpr) todo.push_back(e.left);
    if (e.right != sql::kNoExpr) todo.push_back(e.right);
  }
  return true;
}

class Planner {
 public:
  Planner(const sql::Statement& st, const sql::BoundStatement& b, const std::vector<sql::ResultItem>* results,
          Evaluator& evaluator, const PlanTable* table)
      : st_(st), b_(b), results_(results), evaluator_(evaluator), table_(table) {}

  Result<Access> run(ExprId where) {
    Access access;
    if (where == sql::kNoExpr) {  // every row: a covering index, or the table
      const std::optional<IndexPlan> plan = best_index({}, 0);
      if (plan) {
        access.index.position = plan->position;
        access.index.covering = true;
        access.index.ranges.push_back(KeyRange::all());
      }
      return access;
    }
    // The terms joined by AND, left to right.
    std::vector<ExprId> terms;
    std::vector<ExprId> todo{where};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      const Expr& e = node(id);
      if (e.kind == ExprKind::kBinary && e.op == Tk::kAnd) {
        todo.push_back(e.right);
        todo.push_back(e.left);
        continue;
      }
      terms.push_back(id);
    }
    // Constant terms, once, before the loop (whereCodeConstantTerms). SQLite
    // makes `x ISNULL` and `x NOTNULL` of a NOT NULL column the constants 0
    // and 1 when it resolves them, so they are among them.
    for (const ExprId id : terms) {
      const std::optional<bool> folded = not_null_test(id);
      if (folded) {
        if (*folded) continue;
        access.empty = true;
        return access;
      }
      if (!is_constant(id)) continue;
      Result<bool> holds = evaluator_.test(id, nullptr);
      if (!holds.ok()) return holds.status();
      if (!holds.value()) {
        access.empty = true;
        return access;
      }
    }
    // Every rowid bound is evaluated before the first row (SQLite raises a
    // bound's error even when its seek finds no row), BETWEEN's two
    // virtual terms after all the others (exprAnalyze appends them).
    std::vector<Bound> chosen;
    std::vector<Bound> between;
    for (const ExprId id : terms) {
      std::vector<Bound> plain;
      collect(id, &plain, &plain, &plain, &between, &between);
      chosen.insert(chosen.end(), plain.begin(), plain.end());
    }
    chosen.insert(chosen.end(), between.begin(), between.end());
    // An index instead (M6-5c-1), chosen from the terms' shapes before any
    // value is evaluated, as SQLite plans before it codes the loop. (The
    // rowid's loops are among the candidates; a rowid IN list's, when it
    // wins, reads the table in rowid order, the order of SQLite's sorted IN
    // values, the WHERE deciding each row.)
    build_terms(terms);
    const std::optional<IndexPlan> plan = best_index(terms, rowid_in_values(terms));
    if (plan) {
      if (plan->full_scan) {
        access.index.position = plan->position;
        access.index.covering = true;
        access.index.ranges.push_back(KeyRange::all());
        return access;
      }
      return index_access(*plan);
    }
    // The rowid's loop (M6-5c-2): only its terms bound the reading, the
    // others are the WHERE's; an IN list's values evaluated before the
    // first row, a range's start bound before the seek and its end bound
    // after it, when it found a row (the scanner, which knows the
    // direction). A rowid = keeps every rowid bound evaluated first: SQLite
    // puts its value in the others (constant propagation, roadmap M6-5e).
    if (table_ != nullptr && table_->table != nullptr) {
      const RowidLoop loop = rowid_loop();
      if (loop.eq == nullptr) return rowid_access(loop, std::move(access));
    }
    for (const Bound& bound : chosen) {
      // A bound that calls a function registered without
      // SQLITE_DETERMINISTIC is not used: its value could differ between
      // the seek and the row's test (the WHERE test decides alone).
      if (calls_nondeterministic(bound.value)) continue;
      if (bound.op == Tk::kEq) access.one_row = true;
      Result<Value> v = evaluator_.evaluate(bound.value, nullptr);
      if (!v.ok()) return v.status();
      if (!access.empty) narrow(bound.op, std::move(v).value(), &access);
    }
    return access;
  }

 private:
  const Expr& node(ExprId id) const { return st_.exprs[static_cast<std::size_t>(id)]; }
  const sql::BoundExpr& bound(ExprId id) const { return b_.exprs[static_cast<std::size_t>(id)]; }

  // The rowid, under any COLLATE (exprAnalyze: sqlite3ExprSkipCollate).
  bool is_rowid(ExprId id) const {
    while (node(id).kind == ExprKind::kCollate) id = node(id).left;
    return bound(id).ref == sql::Ref::kRowid;
  }

  // Whether `root` calls a function the connection registered without
  // SQLITE_DETERMINISTIC.
  bool calls_nondeterministic(ExprId root) const {
    std::vector<ExprId> todo{root};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      const sql::BoundExpr& b = bound(id);
      if (b.function == sql::Function::kUser && !b.user->deterministic) return true;
      if (b.ref == sql::Ref::kAlias && results_ != nullptr) {
        todo.push_back((*results_)[static_cast<std::size_t>(b.result)].expr);
        continue;
      }
      const Expr& e = node(id);
      for (const ExprId item : e.list) todo.push_back(item);
      if (e.left != sql::kNoExpr) todo.push_back(e.left);
      if (e.right != sql::kNoExpr) todo.push_back(e.right);
    }
    return false;
  }

  bool is_constant(ExprId root) const { return constant_for_scan(st_, b_, results_, root); }

  // --- Index paths (M6-5c-1) ------------------------------------------------

  // A term usable for one column of an index: `column op value(s)`.
  struct ColumnTerm {
    int column = -1;            // the table column
    Tk op = Tk::kEq;            // kEq (=, IS, IS NULL), kIn, kLt, kLe, kGt, kGe
    bool is = false;            // IS: a NULL value matches NULLs
    std::vector<ExprId> values;  // one, or an IN list's; none for IS NULL
    sql::Comparison comparison;
    bool is_null = false;        // x IS NULL (ISNULL): the NULL key, whatever the affinity
  };

  // The values of the first `rowid IN (v, ...)` term of constants, or 0.
  std::size_t rowid_in_values(const std::vector<ExprId>& where_terms) const {
    for (const ExprId id : where_terms) {
      const Expr& e = node(id);
      if (e.kind != ExprKind::kIn || !is_rowid(e.left) || e.list.empty()) continue;
      bool constant = true;
      for (const ExprId item : e.list) constant = constant && usable_value(item);
      if (constant) return e.list.size();
    }
    return 0;
  }

  // `x ISNULL` or `x NOTNULL` of a NOT NULL column x (the INTEGER PRIMARY
  // KEY aside): the constant SQLite's resolver makes of it (resolveExprStep,
  // TK_ISNULL and TK_NOTNULL): false and true. Nothing for another term.
  std::optional<bool> not_null_test(ExprId id) const {
    const Expr& e = node(id);
    if ((e.kind != ExprKind::kIsNull && e.kind != ExprKind::kNotNull) || table_ == nullptr || table_->table == nullptr) {
      return std::nullopt;
    }
    const sql::BoundExpr& b = bound(e.left);
    if (b.ref != sql::Ref::kColumn || b.column < 0 || b.column == table_->table->rowid_alias) return std::nullopt;
    if (!table_->table->columns[static_cast<std::size_t>(b.column)].not_null) return std::nullopt;
    return e.kind == ExprKind::kNotNull;
  }

  // The table column `id` names (under COLLATE), or kNoColumn.
  int column_of(ExprId id) const {
    while (node(id).kind == ExprKind::kCollate) id = node(id).left;
    const sql::BoundExpr& b = bound(id);
    return b.ref == sql::Ref::kColumn && b.column >= 0 ? b.column : kNoColumn;
  }

  bool usable_value(ExprId id) const { return is_constant(id) && !calls_nondeterministic(id); }

  // The column terms `id` gives: BETWEEN gives two, appended after every
  // other term's (exprAnalyze adds its virtual terms at the end).
  void column_terms(ExprId id, std::vector<ColumnTerm>* plain, std::vector<ColumnTerm>* virtual_terms) const {
    const Expr& e = node(id);
    const sql::BoundExpr& b = bound(id);
    const bool is = e.kind == ExprKind::kIs && !b.truth;
    if (is || (e.kind == ExprKind::kBinary && (e.op == Tk::kEq || e.op == Tk::kLt || e.op == Tk::kLe ||
                                               e.op == Tk::kGt || e.op == Tk::kGe))) {
      ColumnTerm t;
      t.op = is ? Tk::kEq : e.op;
      t.is = is;
      t.comparison = b.comparison;
      // The rowid is column kRowid: an index's trailing key column.
      const int left = is_rowid(e.left) ? kRowid : column_of(e.left);
      const int right = is_rowid(e.right) ? kRowid : column_of(e.right);
      if (left != kNoColumn && usable_value(e.right)) {
        t.column = left;
        t.values = {e.right};
      } else if (right != kNoColumn && usable_value(e.left)) {
        t.column = right;
        t.values = {e.left};
        t.op = mirrored(t.op);
      } else {
        return;
      }
      plain->push_back(std::move(t));
      return;
    }
    // x IS NULL, x ISNULL (SQLite's WO_ISNULL): an equality with the NULL
    // key, usable whatever the index column's affinity and collation.
    if (e.kind == ExprKind::kIsNull && column_of(e.left) >= 0 &&
        // SQLite skips it on a NOT NULL column (indexColumnNotNull).
        !table_->table->columns[static_cast<std::size_t>(column_of(e.left))].not_null) {
      ColumnTerm t;
      t.column = column_of(e.left);
      t.is = true;
      t.is_null = true;
      plain->push_back(std::move(t));
      return;
    }
    const int in_column = e.kind == ExprKind::kIn ? (is_rowid(e.left) ? kRowid : column_of(e.left)) : kNoColumn;
    if (in_column != kNoColumn && !e.list.empty()) {  // NOT IN is a NOT around it
      for (const ExprId item : e.list) {
        if (!usable_value(item)) return;
      }
      ColumnTerm t;
      t.column = in_column;
      t.op = Tk::kIn;
      t.values = e.list;
      t.comparison = b.comparison;
      plain->push_back(std::move(t));
      return;
    }
    // x BETWEEN low AND high: the virtual terms x >= low and x <= high,
    // each usable for whichever side is a column (low <= x, high >= x).
    if (e.kind == ExprKind::kBetween && b.elements.size() == 2) {
      const int left = is_rowid(e.left) ? kRowid : column_of(e.left);
      if (left != kNoColumn && usable_value(e.list[0])) {
        virtual_terms->push_back(ColumnTerm{left, Tk::kGe, false, {e.list[0]}, b.elements[0]});
      } else if (column_of(e.list[0]) >= 0 && usable_value(e.left)) {
        virtual_terms->push_back(ColumnTerm{column_of(e.list[0]), Tk::kLe, false, {e.left}, b.elements[0]});
      }
      if (left != kNoColumn && usable_value(e.list[1])) {
        virtual_terms->push_back(ColumnTerm{left, Tk::kLe, false, {e.list[1]}, b.elements[1]});
      } else if (column_of(e.list[1]) >= 0 && usable_value(e.left)) {
        virtual_terms->push_back(ColumnTerm{column_of(e.list[1]), Tk::kGe, false, {e.left}, b.elements[1]});
      }
    }
  }

  // sqlite3IndexAffinityOk, and the collation of the index column.
  bool fits(const ColumnTerm& t, const IndexDefinition& index, std::size_t i) const {
    // IS NULL fits any column; the rowid any term (whereScanInit sets no
    // affinity or collation for XN_ROWID).
    if (t.is_null || t.column == kRowid) return true;
    const sql::Affinity column = table_->table->columns[static_cast<std::size_t>(t.column)].affinity;
    const sql::Affinity aff = t.comparison.affinity;
    bool affinity_ok = true;
    if (aff == sql::Affinity::kText) {
      affinity_ok = column == sql::Affinity::kText;
    } else if (sql::is_numeric(aff)) {
      affinity_ok = sql::is_numeric(column);
    }
    // Past the key columns: the rowid, BINARY.
    const sql::Collation collation = i < index.key.size() ? index.key[i].collation : sql::Collation::kBinary;
    return affinity_ok && t.comparison.collation == collation;
  }

  struct IndexPlan {
    int position = -1;
    std::vector<const ColumnTerm*> eq;  // one per leading column
    const ColumnTerm* lower = nullptr;   // on column eq.size()
    const ColumnTerm* upper = nullptr;
    std::size_t n_eq = 0;
    bool one_row = false;
    bool full_scan = false;  // a covering index read in full (no term)
    bool covering = false;   // WHERE_IDX_ONLY
    int cost = 0;            // SQLite's rRun (LogEst)
    int rows = 0;            // SQLite's nOut (LogEst)
    // The terms it uses (SQLite's aLTerm), for whereLoopAdjustCost.
    std::vector<const ColumnTerm*> terms() const {
      std::vector<const ColumnTerm*> out(eq.begin(), eq.end());
      if (lower != nullptr) out.push_back(lower);
      if (upper != nullptr) out.push_back(upper);
      return out;
    }
  };

  // The column terms of the WHERE's terms, BETWEEN's virtual ones last.
  void build_terms(const std::vector<ExprId>& where_terms) {
    terms_.clear();
    if (table_ == nullptr || table_->table == nullptr) return;
    std::vector<ColumnTerm> virtual_terms;
    for (const ExprId id : where_terms) column_terms(id, &terms_, &virtual_terms);
    terms_.insert(terms_.end(), virtual_terms.begin(), virtual_terms.end());
  }

  // The rowid loop SQLite keeps (its IPK loops, inserted in this order, the
  // cheapest kept, of equal cost the fewer rows, then the first): a rowid =
  // or IS (whereShortCut), else the full scan, then for each term an IN
  // list, a lower bound and with it the first upper one, or an upper bound.
  struct RowidLoop {
    const ColumnTerm* eq = nullptr;
    const ColumnTerm* in = nullptr;
    const ColumnTerm* lower = nullptr;
    const ColumnTerm* upper = nullptr;
  };
  RowidLoop rowid_loop() const {
    RowidLoop best;
    for (const ColumnTerm& t : terms_) {
      if (t.column == kRowid && t.op == Tk::kEq && !t.is_null) {
        best.eq = &t;
        return best;
      }
    }
    int best_cost = kRowEstimate + 16;
    int best_rows = kRowEstimate;
    const auto consider = [&](const RowidLoop& loop, int cost, int rows) {
      if (cost < best_cost || (cost == best_cost && rows < best_rows)) {
        best = loop;
        best_cost = cost;
        best_rows = rows;
      }
    };
    for (const ColumnTerm& t : terms_) {
      if (t.column != kRowid || t.is_null) continue;
      RowidLoop loop;
      if (t.op == Tk::kIn) {
        loop.in = &t;
        const int in = sql::log_estimate(t.values.size());
        consider(loop, sql::log_estimate_add(kSeek, 16) + in, in);
      } else if (t.op == Tk::kGt || t.op == Tk::kGe) {
        loop.lower = &t;
        const int rows = range_rows(kRowEstimate, true, false);
        consider(loop, sql::log_estimate_add(kSeek, rows + 16), rows);
        for (const ColumnTerm& u : terms_) {
          if (u.column != kRowid || (u.op != Tk::kLt && u.op != Tk::kLe)) continue;
          loop.upper = &u;
          const int closed = range_rows(kRowEstimate, true, true);
          consider(loop, sql::log_estimate_add(kSeek, closed + 16), closed);
          break;
        }
      } else if (t.op == Tk::kLt || t.op == Tk::kLe) {
        loop.upper = &t;
        const int rows = range_rows(kRowEstimate, false, true);
        consider(loop, sql::log_estimate_add(kSeek, rows + 16), rows);
      }
    }
    return best;
  }

  // The access of a rowid loop other than an equality: see run().
  Result<Access> rowid_access(const RowidLoop& loop, Access access) {
    if (loop.in != nullptr) {
      for (const ExprId id : loop.in->values) {
        Result<Value> v = evaluator_.evaluate(id, nullptr);
        if (!v.ok()) return v.status();
      }
      return access;
    }
    const auto bound = [&evaluator = evaluator_](const ColumnTerm& term) {
      return [&evaluator, term](Access* a) -> Status {
        Result<Value> v = evaluator.evaluate(term.values[0], nullptr);
        if (!v.ok()) return v.status();
        if (!a->empty) narrow(term.op, std::move(v).value(), a);
        return Status::Ok();
      };
    };
    if (loop.lower != nullptr) access.rowid_lower = bound(*loop.lower);
    if (loop.upper != nullptr) access.rowid_upper = bound(*loop.upper);
    return access;
  }

  // The column of key position k as terms name it: past the key columns
  // the rowid (kRowid, as IndexDefinition::columns holds the alias).
  static int key_column(const IndexDefinition& index, std::size_t k) {
    return k < index.columns.size() ? index.columns[k] : kRowid;
  }

  // whereLoopCheaperProperSubset: x is not costlier in both cost and rows,
  // and either uses the same index with fewer equalities (whatever its
  // terms), or uses a proper subset of y's terms and is not covering where
  // y is not.
  static bool cheaper_proper_subset(const IndexPlan& x, const IndexPlan& y) {
    if (x.cost > y.cost && x.rows > y.rows) return false;
    if (x.position == y.position && x.n_eq < y.n_eq) return true;
    const std::vector<const ColumnTerm*> xs = x.terms();
    const std::vector<const ColumnTerm*> ys = y.terms();
    if (xs.size() >= ys.size()) return false;
    for (const ColumnTerm* t : xs) {
      if (std::find(ys.begin(), ys.end(), t) == ys.end()) return false;
    }
    return !(x.covering && !y.covering);
  }

  // SQLite's estimates without ANALYZE: a table of 2^20 rows
  // (nRowLogEst 200), so a seek costs estLog(200) = 43.
  static constexpr int kRowEstimate = 200;
  static constexpr int kSeek = 43;
  static constexpr std::size_t kMaxInKeys = 65536;  // index keys the IN lists of one path make
  // Loops one table's search may try: SQLITE_QUERY_PLANNER_LIMIT and its
  // increment for the FROM's one table. Past them SQLite ends the search
  // ("abbreviated query algorithm search") and chooses among those kept.
  static constexpr int kPlanLimit = 20000 + 1000;
  static constexpr int kRowid = -1;     // a term's column when it is the rowid (as IndexDefinition::columns)
  static constexpr int kNoColumn = -2;  // column_of() of no table column

  // whereRangeScanEst without STAT4: each bound a quarter of the rows, a
  // closed range a quarter again, at least 10, from `rows` (LogEst).
  static int range_rows(int rows, bool lower, bool upper) {
    int estimate = rows - 20 * (lower ? 1 : 0) - 20 * (upper ? 1 : 0) - (lower && upper ? 20 : 0);
    const int reduced = rows - (lower ? 1 : 0) - (upper ? 1 : 0);
    if (estimate < 10) estimate = 10;
    return estimate < reduced ? estimate : reduced;
  }

  // The rows an equality on key column n (1-based) leaves, as
  // sqlite3DefaultRowEst estimates them: 10, 9, 8, 7, 6, then 5 (as
  // LogEst), and 1 for the last column of a UNIQUE index; 1 on the rowid
  // after the key columns (aiRowLogEst's entry there is 0).
  static int row_estimate(const IndexDefinition& index, std::size_t n) {
    static const int kValues[] = {33, 32, 30, 28, 26};
    if (n == 0) return kRowEstimate;
    if (n > index.columns.size()) return 0;
    if (index.unique && n == index.columns.size()) return 0;
    return n <= 5 ? kValues[n - 1] : 23;
  }

  // Whether `index` holds every column the statement reads (the rowid and
  // its alias aside): no read of the table needed (WHERE_IDX_ONLY).
  bool covers(const IndexDefinition& index) const {
    const sql::BindTable& t = *table_->table;
    for (std::size_t c = 0; c < table_->used.size(); ++c) {
      if (!table_->used[c] || static_cast<int>(c) == t.rowid_alias) continue;
      if (std::find(index.columns.begin(), index.columns.end(), static_cast<int>(c)) == index.columns.end()) {
        return false;
      }
    }
    return true;
  }

  // 15 * szIdxRow / szTabRow: an index row's cost against the table's,
  // from their estimated widths (estimateIndexWidth, estimateTableWidth).
  int width_ratio(const IndexDefinition& index) const {
    const sql::BindTable& t = *table_->table;
    std::uint64_t table_width = t.rowid_alias < 0 ? 1 : 0;
    for (const sql::BindColumn& c : t.columns) table_width += static_cast<std::uint64_t>(c.size_estimate);
    std::uint64_t width = 1;  // the rowid
    for (const int c : index.columns) {
      width += c < 0 || c == t.rowid_alias ? 1 : static_cast<std::uint64_t>(t.columns[static_cast<std::size_t>(c)].size_estimate);
    }
    return (15 * sql::log_estimate(width * 4)) / sql::log_estimate(table_width * 4);
  }

  // The loop SQLite would choose, without ANALYZE. First whereShortCut's
  // (a rowid = or IS, else the first UNIQUE index fully matched by =),
  // then as whereLoopAddBtree and whereLoopAddBtreeIndex add them and
  // whereLoopInsert keeps them, up to SQLite's plan limit. In SQLite's order: the rowid's (the full scan at rSize + 16,
  // each equality, IN list and range), then each index newest first (as its
  // index list holds them): its full scan when it covers the statement (a
  // SELECT only, at rSize + 1 + 15 * szIdx / szTab), then depth first a loop
  // for each equality prefix (=, IS, IS NULL, IN: an IN adding LogEst of its
  // values to the rows and the cost) and at each depth the ranges (a lower
  // bound, then with an upper one, or an upper one alone), past the key
  // columns on the rowid the index ends with (not for a PRIMARY KEY's
  // index). Each loop costs rRun = LogEstAdd(43, nOut +
  // 1 + 15 * szIdx / szTab), plus nOut + 16 unless the index covers; on
  // insertion it is adjusted against the loops kept (whereLoopAdjustCost),
  // then dropped if one kept is no costlier in both cost and rows, or it
  // replaces every one it is no costlier than (whereLoopFindLesser). The
  // cheapest kept wins, of equal cost the fewer rows, then the first. When
  // the rowid order gives the ORDER BY, an index only with an equality (the
  // sort SQLite would weigh is M6-5c-2). Nothing for the rowid.
  std::optional<IndexPlan> best_index(const std::vector<ExprId>& where_terms, std::size_t rowid_in) {
    if (table_ == nullptr || table_->table == nullptr || table_->not_indexed || table_->indexes.empty()) {
      return std::nullopt;
    }
    build_terms(where_terms);
    // whereShortCut, before any cost: a rowid = or IS takes the rowid; else
    // the first UNIQUE index (newest first) of at most three key columns
    // each with an = (or IS, when every key column is NOT NULL), the first
    // such term of each column in the WHERE's order, is the path.
    for (const ColumnTerm& t : terms_) {
      if (t.column == kRowid && t.op == Tk::kEq && !t.is_null) return std::nullopt;
    }
    for (std::size_t q = table_->indexes.size(); q-- > 0;) {
      const IndexDefinition& index = *table_->indexes[q];
      if (!index.unique || index.columns.size() > 3) continue;
      bool not_null = true;
      for (const int c : index.columns) {
        not_null = not_null && (c < 0 || c == table_->table->rowid_alias ||
                                table_->table->columns[static_cast<std::size_t>(c)].not_null);
      }
      IndexPlan plan;
      for (std::size_t j = 0; j < index.columns.size(); ++j) {
        const ColumnTerm* found = nullptr;
        for (const ColumnTerm& t : terms_) {
          if (t.column == key_column(index, j) && t.op == Tk::kEq && !t.is_null && (!t.is || not_null) &&
              fits(t, index, j)) {
            found = &t;
            break;
          }
        }
        if (found == nullptr) break;
        plan.eq.push_back(found);
      }
      if (plan.eq.size() != index.columns.size()) continue;
      plan.position = static_cast<int>(q);
      plan.n_eq = plan.eq.size();
      plan.one_row = true;
      plan.covering = covers(index);
      plan.cost = 39;
      plan.rows = 1;
      return plan;
    }
    // Kept, in SQLite's list order. (SQLite may put an automatic index's
    // loop first, costed with a setup; the path solver never takes it for
    // one table, and whatever overwrites it is as this list would keep it,
    // but for an exact tie in cost and rows with an earlier loop, which
    // these costs do not make. Its insertion also counts against the plan
    // limit.)
    std::vector<IndexPlan> loops;
    int plan_limit = kPlanLimit;
    bool done = false;  // the limit reached: no more loops tried
    const auto insert = [&](IndexPlan t) {
      if (done || plan_limit == 0) {
        done = true;
        return;
      }
      --plan_limit;
      if (t.position >= 0) {  // whereLoopAdjustCost: indexed loops only
        for (const IndexPlan& p : loops) {
          if (p.position < 0) continue;
          if (cheaper_proper_subset(p, t)) {
            t.cost = std::min(p.cost, t.cost);
            t.rows = std::min(p.rows - 1, t.rows);
          } else if (cheaper_proper_subset(t, p)) {
            t.cost = std::max(p.cost, t.cost);
            t.rows = std::max(p.rows + 1, t.rows);
          }
        }
      }
      for (const IndexPlan& p : loops) {
        if (p.cost <= t.cost && p.rows <= t.rows) return;  // dominated: dropped
      }
      bool placed = false;
      for (std::size_t i = 0; i < loops.size();) {
        if (t.cost <= loops[i].cost && t.rows <= loops[i].rows) {
          if (!placed) {
            loops[i] = t;  // overwritten in place
            placed = true;
            ++i;
          } else {
            loops.erase(loops.begin() + static_cast<std::ptrdiff_t>(i));
          }
        } else {
          ++i;
        }
      }
      if (!placed) loops.push_back(std::move(t));
    };
    // The rowid's loops (SQLite's IPK loops; position -1).
    {
      IndexPlan full;
      full.cost = kRowEstimate + 16;
      full.rows = kRowEstimate;
      insert(full);
      const ColumnTerm* lower = nullptr;
      for (const ColumnTerm& t : terms_) {
        if (t.column != kRowid || t.is_null) continue;
        IndexPlan loop;
        if (t.op == Tk::kEq) {
          loop.eq = {&t};
          loop.rows = 0;
          loop.cost = sql::log_estimate_add(kSeek, 0 + 16);
        } else if (t.op == Tk::kGt || t.op == Tk::kGe) {
          loop.lower = &t;
          loop.rows = range_rows(kRowEstimate, true, false);
          loop.cost = sql::log_estimate_add(kSeek, loop.rows + 16);
          if (lower == nullptr) lower = &t;
        } else if (t.op == Tk::kLt || t.op == Tk::kLe) {
          loop.upper = &t;
          loop.rows = range_rows(kRowEstimate, false, true);
          loop.cost = sql::log_estimate_add(kSeek, loop.rows + 16);
        } else {
          continue;
        }
        insert(loop);
      }
      if (rowid_in > 0) {
        IndexPlan loop;
        const int in = sql::log_estimate(rowid_in);
        loop.rows = in;
        loop.cost = sql::log_estimate_add(kSeek, 0 + 16) + in;
        insert(loop);
      }
      if (lower != nullptr) {  // and a closed range
        for (const ColumnTerm& t : terms_) {
          if (t.column != kRowid || (t.op != Tk::kLt && t.op != Tk::kLe)) continue;
          IndexPlan loop;
          loop.lower = lower;
          loop.upper = &t;
          loop.rows = range_rows(kRowEstimate, true, true);
          loop.cost = sql::log_estimate_add(kSeek, loop.rows + 16);
          insert(loop);
          break;
        }
      }
    }
    // Each index, newest first.
    for (std::size_t q = table_->indexes.size(); q-- > 0 && !done;) {
      const std::size_t p = q;
      const IndexDefinition& index = *table_->indexes[p];
      const bool covering = covers(index);
      const int ratio = width_ratio(index);
      if (covering && !table_->writes && ratio < 15) {  // szIdxRow < szTabRow: a covering full scan
        IndexPlan full;
        full.position = static_cast<int>(p);
        full.full_scan = true;
        full.covering = true;
        full.cost = kRowEstimate + 1 + ratio;
        full.rows = kRowEstimate;
        insert(full);
      }
      // SQLite recurses onto the XN_ROWID every rowid table's index ends
      // with, even one holding the rowid already; not for a PRIMARY KEY's.
      const bool trailing_rowid = !index.primary;
      bool not_null = true;
      for (const int c : index.columns) {
        not_null = not_null && (c < 0 || c == table_->table->rowid_alias ||
                                table_->table->columns[static_cast<std::size_t>(c)].not_null);
      }
      // A loop of `eq` (a prefix) and a range; its cost and rows.
      const auto add = [&](const std::vector<const ColumnTerm*>& eq, const ColumnTerm* lower, const ColumnTerm* upper) {
        IndexPlan plan;
        plan.position = static_cast<int>(p);
        plan.eq = eq;
        plan.n_eq = eq.size();
        plan.lower = lower;
        plan.upper = upper;
        plan.covering = covering;
        bool in_used = false;
        int rows = row_estimate(index, plan.n_eq);
        int in_values = 0;
        for (const ColumnTerm* t : eq) {
          if (t->op == Tk::kIn) {
            in_values += sql::log_estimate(t->values.size());
            in_used = true;
          }
          if (t->is_null) rows += 10;  // x IS NULL: twice the rows of x = ?
        }
        if (lower != nullptr || upper != nullptr) rows = range_rows(rows, lower != nullptr, upper != nullptr);
        // SQLite's WHERE_ONEROW: a UNIQUE index holds any number of NULLs,
        // so its full equality is one row only when every key column is
        // NOT NULL (uniqNotNull), or for a one-column index by = (not IS,
        // not IS NULL).
        plan.one_row = index.unique && !in_used && plan.n_eq == index.columns.size() && lower == nullptr &&
                       upper == nullptr &&
                       (not_null || (index.columns.size() == 1 && eq[0]->op == Tk::kEq && !eq[0]->is));
        int cost = sql::log_estimate_add(kSeek, rows + 1 + ratio);
        if (!covering) cost = sql::log_estimate_add(cost, rows + 16);
        plan.cost = cost + in_values;
        plan.rows = rows + in_values;
        insert(std::move(plan));
      };
      // Depth first, as whereLoopAddBtreeIndex recurses.
      const std::function<void(std::vector<const ColumnTerm*>, std::size_t, const ColumnTerm*)> level =
          [&](std::vector<const ColumnTerm*> eq, std::size_t in_keys, const ColumnTerm* lower) {
            const std::size_t k = eq.size();
            if (k > index.columns.size() || (k == index.columns.size() && !trailing_rowid)) return;
            const int column = key_column(index, k);
            for (const ColumnTerm& t : terms_) {
              if (done) return;
              if (t.column != column || !fits(t, index, k)) continue;
              if (lower != nullptr) {  // after a lower bound, only an upper one
                if (t.op == Tk::kLt || t.op == Tk::kLe) add(eq, lower, &t);
                continue;
              }
              if (t.op == Tk::kEq || t.op == Tk::kIn) {
                std::size_t keys = in_keys;
                if (t.op == Tk::kIn) {
                  if (keys * t.values.size() > kMaxInKeys) continue;  // the keys stay bounded
                  keys *= t.values.size();
                }
                std::vector<const ColumnTerm*> longer = eq;
                longer.push_back(&t);
                add(longer, nullptr, nullptr);
                level(longer, keys, nullptr);
              } else if (t.op == Tk::kGt || t.op == Tk::kGe) {
                add(eq, &t, nullptr);
                level(eq, in_keys, &t);
              } else {
                add(eq, nullptr, &t);
              }
            }
          };
      level({}, 1, nullptr);
    }
    // The cheapest kept, of equal cost the fewer rows, then the first.
    const IndexPlan* best = nullptr;
    for (const IndexPlan& plan : loops) {
      if (plan.position >= 0 && table_->rowid_order_sorts && plan.n_eq == 0) continue;
      if (best == nullptr || plan.cost < best->cost || (plan.cost == best->cost && plan.rows < best->rows)) {
        best = &plan;
      }
    }
    if (best == nullptr || best->position < 0) return std::nullopt;
    return *best;
  }

  // The value a term's operand probes the index with: under the
  // comparison's affinity (as SQLite applies the index's affinity to the
  // key it seeks), or nullopt when the comparison can be true for no row
  // (= or a range with NULL).
  Result<std::optional<Value>> probe_value(const ColumnTerm& t, ExprId value) { return probe(evaluator_, t, value); }
  static Result<std::optional<Value>> probe(Evaluator& evaluator, const ColumnTerm& t, ExprId value) {
    Result<Value> v = evaluator.evaluate(value, nullptr);
    if (!v.ok()) return v.status();
    if (v.value().type == Value::Type::kNull && !t.is) return std::optional<Value>();
    const sql::Affinity aff = t.comparison.affinity;
    Value probe = std::move(v).value();
    if (aff == sql::Affinity::kText || sql::is_numeric(aff)) probe = sql::apply_column_affinity(std::move(probe), aff);
    return std::optional<Value>(std::move(probe));
  }

  // The chosen index's ranges, its bounds evaluated in SQLite's order: the
  // equality values column by column (an IN list's in order), then the
  // range's lower and upper bounds.
  Result<Access> index_access(const IndexPlan& plan) {
    Access access;
    access.index.position = plan.position;
    access.index.one_row = plan.one_row;
    access.index.covering = covers(*table_->indexes[static_cast<std::size_t>(plan.position)]);
    const IndexDefinition& index = *table_->indexes[static_cast<std::size_t>(plan.position)];
    // Every combination of the equality values (the IN lists' product).
    std::vector<std::vector<Value>> prefixes{{}};
    for (const ColumnTerm* t : plan.eq) {
      std::vector<Value> values;
      if (t->is_null) values.push_back(Value::null());
      for (const ExprId id : t->values) {
        Result<std::optional<Value>> v = probe_value(*t, id);
        if (!v.ok()) return v.status();
        if (v.value()) values.push_back(std::move(*v.value()));
      }
      // No value (= NULL, or an IN list of NULLs): no row, and SQLite
      // evaluates no later value (OP_IsNull jumps past the loop).
      if (values.empty()) {
        access.empty = true;
        return access;
      }
      std::vector<std::vector<Value>> next;
      for (const std::vector<Value>& prefix : prefixes) {
        for (const Value& v : values) {
          next.push_back(prefix);
          next.back().push_back(v);
        }
      }
      prefixes = std::move(next);
    }
    const bool desc = plan.n_eq < index.key.size() && index.key[plan.n_eq].descending;
    // The bound the seek starts from first (the lower one, the upper on a
    // DESC column), then the other; a NULL one ends it before the other is
    // evaluated, as SQLite's OP_IsNull on the start key does.
    // The seek starts from the smaller key: the lower bound, the upper on a
    // DESC column. That bound is evaluated now (a NULL one ends it, as
    // SQLite's OP_IsNull on the start key); the other, the end, only once
    // the seek found an entry (end_bound).
    const ColumnTerm* first = desc ? plan.upper : plan.lower;
    const ColumnTerm* second = desc ? plan.lower : plan.upper;
    std::optional<Value> low;
    if (first != nullptr) {
      Result<std::optional<Value>> v = probe_value(*first, first->values[0]);
      if (!v.ok()) return v.status();
      if (!v.value()) {
        access.empty = true;
        return access;
      }
      low = std::move(v).value();
    }
    std::vector<std::string> keys;
    for (const std::vector<Value>& prefix : prefixes) keys.push_back(sqlite_format::encode_index_key(prefix, index.key));
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    std::vector<std::vector<Value>> range_prefixes;
    for (const std::string& key : keys) {
      // A superset, the WHERE deciding each row: a bound's own value is
      // included (> as >=), and NULLs below a lower-bound-less range.
      std::vector<Value> prefix = sqlite_format::decode_index_key(key, index.key).value();
      KeyRange range;
      range.start = low ? bounded(prefix, *low, index.key) : key;
      range.start_inclusive = true;
      range.end = sqlite_format::prefix_end(key);
      access.index.ranges.push_back(std::move(range));
      range_prefixes.push_back(std::move(prefix));
    }
    if (second != nullptr) {
      access.index.end_bound = [&evaluator = evaluator_, term = *second, key = index.key,
                                range_prefixes = std::move(range_prefixes)](std::vector<KeyRange>* ranges) -> Status {
        Result<std::optional<Value>> v = probe(evaluator, term, term.values[0]);
        if (!v.ok()) return v.status();
        std::vector<KeyRange> bounded_ranges;
        if (v.value()) {  // a NULL end: no row (OP_IsNull)
          for (std::size_t r = 0; r < ranges->size(); ++r) {
            KeyRange range = (*ranges)[r];
            range.end = sqlite_format::prefix_end(bounded(range_prefixes[r], *v.value(), key));
            if (*range.start < *range.end) bounded_ranges.push_back(std::move(range));
          }
        }
        *ranges = std::move(bounded_ranges);
        return Status::Ok();
      };
    }
    if (access.index.ranges.empty()) access.empty = true;
    return access;
  }

  // The key of `prefix` followed by `v`.
  static std::string bounded(const std::vector<Value>& prefix, const Value& v,
                             const std::vector<sqlite_format::KeyColumn>& key) {
    std::vector<Value> values = prefix;
    values.push_back(v);
    return sqlite_format::encode_index_key(values, key);
  }

  // `rowid op value` narrows the range.
  static void narrow(Tk op, Value v, Access* a) {
    v = sql::apply_column_affinity(std::move(v), sql::Affinity::kNumeric);
    std::int64_t low = kMin;
    std::int64_t high = kMax;
    switch (v.type) {
      case Value::Type::kNull:
        a->empty = true;  // the comparison is never true
        return;
      case Value::Type::kInteger: {
        const std::int64_t n = v.integer;
        switch (op) {
          case Tk::kEq: low = high = n; break;
          case Tk::kLt: if (n == kMin) { a->empty = true; return; } high = n - 1; break;
          case Tk::kLe: high = n; break;
          case Tk::kGt: if (n == kMax) { a->empty = true; return; } low = n + 1; break;
          case Tk::kGe: low = n; break;
          default: return;
        }
        break;
      }
      case Value::Type::kReal: {
        const double r = v.real;
        if (std::isnan(r)) return;  // no narrowing
        // The integers on r's side: floor and ceiling, clamped to 64 bits.
        const auto clamp = [](double x, bool* below, bool* above) {
          *below = x < -kTwo63;
          *above = x >= kTwo63;
          return *below ? kMin : (*above ? kMax : static_cast<std::int64_t>(x));
        };
        bool below = false;
        bool above = false;
        switch (op) {
          case Tk::kEq: {
            if (std::floor(r) != r) { a->empty = true; return; }
            const std::int64_t n = clamp(r, &below, &above);
            if (below || above) { a->empty = true; return; }
            low = high = n;
            break;
          }
          case Tk::kLt: {  // rowid < r: rowid <= ceil(r) - 1
            const std::int64_t n = clamp(std::ceil(r), &below, &above);
            if (below) { a->empty = true; return; }
            if (above) return;
            if (n == kMin) { a->empty = true; return; }
            high = n - 1;
            break;
          }
          case Tk::kLe: {
            const std::int64_t n = clamp(std::floor(r), &below, &above);
            if (below) { a->empty = true; return; }
            if (above) return;
            high = n;
            break;
          }
          case Tk::kGt: {  // rowid > r: rowid >= floor(r) + 1
            const std::int64_t n = clamp(std::floor(r), &below, &above);
            if (above) { a->empty = true; return; }
            if (below) return;
            if (n == kMax) { a->empty = true; return; }
            low = n + 1;
            break;
          }
          case Tk::kGe: {
            const std::int64_t n = clamp(std::ceil(r), &below, &above);
            if (above) { a->empty = true; return; }
            if (below) return;
            low = n;
            break;
          }
          default: return;
        }
        break;
      }
      default:  // TEXT or BLOB: above every integer
        if (op == Tk::kEq || op == Tk::kGt || op == Tk::kGe) a->empty = true;
        return;
    }
    if (low > a->low) a->low = low;
    if (high < a->high) a->high = high;
    if (a->low > a->high) a->empty = true;
  }

  static Tk mirrored(Tk op) {
    switch (op) {
      case Tk::kLt: return Tk::kGt;
      case Tk::kLe: return Tk::kGe;
      case Tk::kGt: return Tk::kLt;
      case Tk::kGe: return Tk::kLe;
      default: return op;
    }
  }

  struct Bound {
    Tk op;          // rowid op value
    ExprId value;
  };

  // The rowid bounds term `id` gives.
  void collect(ExprId id, std::vector<Bound>* eq, std::vector<Bound>* lower, std::vector<Bound>* upper,
               std::vector<Bound>* between_lower, std::vector<Bound>* between_upper) const {
    const Expr& e = node(id);
    // rowid IS v: as =, the rowid being never NULL; but IS TRUE and IS
    // FALSE are truth tests (TK_TRUTH), no comparison.
    const bool is = e.kind == ExprKind::kIs && !bound(id).truth;
    if (is || (e.kind == ExprKind::kBinary && (e.op == Tk::kEq || e.op == Tk::kLt || e.op == Tk::kLe ||
                                               e.op == Tk::kGt || e.op == Tk::kGe))) {
      Bound b{is ? Tk::kEq : e.op, sql::kNoExpr};
      if (is_rowid(e.left) && is_constant(e.right)) {
        b.value = e.right;
      } else if (is_rowid(e.right) && is_constant(e.left)) {
        b.value = e.left;
        b.op = mirrored(b.op);
      } else {
        return;
      }
      if (b.op == Tk::kEq) {
        eq->push_back(b);
      } else if (b.op == Tk::kGt || b.op == Tk::kGe) {
        lower->push_back(b);
      } else {
        upper->push_back(b);
      }
      return;
    }
    if (e.kind == ExprKind::kBetween && is_rowid(e.left)) {
      if (is_constant(e.list[0])) between_lower->push_back(Bound{Tk::kGe, e.list[0]});
      if (is_constant(e.list[1])) between_upper->push_back(Bound{Tk::kLe, e.list[1]});
    }
  }

  const sql::Statement& st_;
  const sql::BoundStatement& b_;
  const std::vector<sql::ResultItem>* results_;
  Evaluator& evaluator_;
  const PlanTable* table_;
  std::vector<ColumnTerm> terms_;  // best_index's, pointed to by its plan
};

// wherePathSatisfiesOrderBy, for one table read in rowid order.
class OrderPlanner {
 public:
  OrderPlanner(const sql::Statement& st, const sql::BoundStatement& b, const sql::BindTable& table,
               const std::vector<sql::ResultItem>& results)
      : st_(st), b_(b), table_(table), results_(results) {}

  ScanOrder run(ExprId where, const std::vector<sql::OrderItem>& order_by, const Access& access) const {
    if (access.empty || access.one_row || access.index.one_row) return ScanOrder::kAscending;  // at most one row
    // Through an index the rows come in its order, not the rowid's: sorted
    // (an ORDER BY answered by an index is M6-5c-2).
    if (access.uses_index()) return ScanOrder::kNone;
    std::vector<ExprId> terms;
    if (where != sql::kNoExpr) {
      std::vector<ExprId> todo{where};
      while (!todo.empty()) {
        const ExprId id = todo.back();
        todo.pop_back();
        const Expr& e = node(id);
        if (e.kind == ExprKind::kBinary && e.op == Tk::kAnd) {
          todo.push_back(e.right);
          todo.push_back(e.left);
          continue;
        }
        terms.push_back(id);
      }
    }
    std::vector<bool> satisfied(order_by.size(), false);
    for (std::size_t i = 0; i < order_by.size(); ++i) satisfied[i] = held_by_where(order_by[i], terms);
    for (std::size_t i = 0; i < order_by.size(); ++i) {
      if (satisfied[i]) continue;
      // The first term the WHERE does not hold: the rowid, or no order.
      if (!column_of(order_by[i]).rowid) return ScanOrder::kNone;
      return order_by[i].order == sql::SortOrder::kDesc ? ScanOrder::kDescending : ScanOrder::kAscending;
    }
    return ScanOrder::kAscending;
  }

 private:
  const Expr& node(ExprId id) const { return st_.exprs[static_cast<std::size_t>(id)]; }
  const sql::BoundExpr& bound(ExprId id) const { return b_.exprs[static_cast<std::size_t>(id)]; }

  // A column of the table or the rowid; neither when `valid` is false.
  struct Column {
    bool valid = false;
    bool rowid = false;
    std::int32_t column = -1;
    bool operator==(const Column& o) const {
      return valid && o.valid && rowid == o.rowid && (rowid || column == o.column);
    }
  };

  Column column_at(ExprId id) const {
    Column c;
    const sql::BoundExpr& b = bound(id);
    if (b.ref == sql::Ref::kRowid) {
      c.valid = c.rowid = true;
    } else if (b.ref == sql::Ref::kColumn) {
      c.valid = true;
      c.column = b.column;
    }
    return c;
  }

  // The term's column (sqlite3ExprSkipCollateAndLikely, TK_COLUMN): COLLATE
  // taken off; an alias or a result number stands for its result's
  // expression, or for the column `*` gave.
  Column column_of(const sql::OrderItem& item) const {
    ExprId id = item.expr;
    if (item.result >= 0) {
      const sql::ResultItem& r = results_[static_cast<std::size_t>(item.result)];
      if (r.expr == sql::kNoExpr) {
        Column c;
        c.valid = true;
        c.rowid = r.column == table_.rowid_alias;
        c.column = r.column;
        return c;
      }
      id = r.expr;
    }
    return column_under(id);
  }

  // The column an expression is, through aliases and COLLATE.
  Column column_under(ExprId id) const {
    for (;;) {
      if (id == sql::kNoExpr) return Column();
      const sql::BoundExpr& b = bound(id);
      if (b.ref == sql::Ref::kAlias) {
        id = results_[static_cast<std::size_t>(b.result)].expr;
        continue;
      }
      if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return column_at(id);
      const Expr& e = node(id);
      if (e.kind != ExprKind::kCollate) return Column();
      id = e.left;
    }
  }

  // The column node itself (for its affinity), through aliases and COLLATE.
  ExprId column_node(ExprId id) const {
    for (;;) {
      const sql::BoundExpr& b = bound(id);
      if (b.ref == sql::Ref::kAlias) {
        id = results_[static_cast<std::size_t>(b.result)].expr;
        continue;
      }
      if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return id;
      if (node(id).kind != ExprKind::kCollate) return sql::kNoExpr;
      id = node(id).left;
    }
  }

  bool is_constant(ExprId root) const { return constant_for_scan(st_, b_, &results_, root); }

  // sqlite3WhereFindTerm(column, WO_EQ|WO_IS|WO_ISNULL), then the checks of
  // wherePathSatisfiesOrderBy's first loop: only the first term found
  // counts.
  bool held_by_where(const sql::OrderItem& item, const std::vector<ExprId>& terms) const {
    const Column column = column_of(item);
    if (!column.valid) return false;
    for (const ExprId id : terms) {
      const Expr& e = node(id);
      if (e.kind == ExprKind::kIsNull) {
        if (column_under(e.left) == column) return true;
        continue;
      }
      const bool eq = e.kind == ExprKind::kBinary && e.op == Tk::kEq;
      if (!eq && (e.kind != ExprKind::kIs || bound(id).truth)) continue;  // IS TRUE: a truth test
      ExprId c = column_node(e.left);
      ExprId value = e.right;
      if (c == sql::kNoExpr || !(column_at(c) == column) || !is_constant(value)) {
        c = column_node(e.right);
        value = e.left;
        if (c == sql::kNoExpr || !(column_at(c) == column) || !is_constant(value)) continue;
      }
      if (column.rowid) return true;  // no checks for the rowid
      if (bound(id).comparison.collation != item.collation) return false;
      const sql::Affinity right = bound(value).affinity;
      return right == sql::Affinity::kNone || right == bound(c).affinity;
    }
    return false;
  }

  const sql::Statement& st_;
  const sql::BoundStatement& b_;
  const sql::BindTable& table_;
  const std::vector<sql::ResultItem>& results_;
};

}  // namespace

Result<Access> plan_access(const sql::Statement& statement, const sql::BoundStatement& bound,
                           const std::vector<sql::ResultItem>* results, sql::ExprId where, Evaluator& evaluator,
                           const PlanTable* table) {
  return Planner(statement, bound, results, evaluator, table).run(where);
}

ScanOrder scan_order(const sql::Statement& statement, const sql::BoundStatement& bound,
                     const sql::BindTable& table, const std::vector<sql::ResultItem>& results, sql::ExprId where,
                     const std::vector<sql::OrderItem>& order_by, const Access& access) {
  return OrderPlanner(statement, bound, table, results).run(where, order_by, access);
}

}  // namespace exec
}  // namespace sqlio
