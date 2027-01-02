#include "exec/loop_planner.h"

#include "sql/value.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace sqlio {
namespace exec {
namespace {

using sql::Tk;

// SQLite's estimates without ANALYZE: a table of 2^20 rows
// (nRowLogEst 200), so a seek costs estLog(200) = 43.
constexpr int kRowEstimate = 200;
constexpr int kSeek = 43;
constexpr std::size_t kMaxInKeys = 65536;  // index keys the IN lists of one path make
// Loops one table's search may try: SQLITE_QUERY_PLANNER_LIMIT and its
// increment for the FROM's one table. Past them SQLite ends the search
// ("abbreviated query algorithm search") and chooses among those kept.
constexpr int kPlanLimit = 20000 + 1000;

// whereRangeScanEst without STAT4: each bound a quarter of the rows, a
// closed range a quarter again, at least 10, from `rows` (LogEst).
int range_rows(int rows, bool lower, bool upper) {
  int estimate = rows - 20 * (lower ? 1 : 0) - 20 * (upper ? 1 : 0) - (lower && upper ? 20 : 0);
  const int reduced = rows - (lower ? 1 : 0) - (upper ? 1 : 0);
  if (estimate < 10) estimate = 10;
  return estimate < reduced ? estimate : reduced;
}

// The rows an equality on key column n (1-based) leaves, as
// sqlite3DefaultRowEst estimates them: 10, 9, 8, 7, 6, then 5 (as LogEst),
// and 1 for the last column of a UNIQUE index; 1 on the rowid after the key
// columns (aiRowLogEst's entry there is 0).
int row_estimate(const IndexDefinition& index, std::size_t n) {
  static const int kValues[] = {33, 32, 30, 28, 26};
  if (n == 0) return kRowEstimate;
  if (n > index.columns.size()) return 0;
  if (index.unique && n == index.columns.size()) return 0;
  return n <= 5 ? kValues[n - 1] : 23;
}

// whereLoopCheaperProperSubset: x is not costlier in both cost and rows,
// and either uses the same index with fewer equalities (whatever its
// terms), or uses a proper subset of y's terms and is not covering where y
// is not.
bool cheaper_proper_subset(const WhereLoop& x, const WhereLoop& y) {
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

// The loops kept, in SQLite's list order, as whereLoopInsert keeps them.
// (SQLite may put an automatic index's loop first, costed with a setup; the
// path solver never takes it for one table, and whatever overwrites it is
// as this list would keep it, but for an exact tie in cost and rows with an
// earlier loop, which these costs do not make. Its insertion also counts
// against the plan limit.)
class LoopList {
 public:
  // Whether the plan limit is reached: no more loops are tried.
  bool done() const noexcept { return done_; }
  const std::vector<WhereLoop>& loops() const noexcept { return loops_; }

  void insert(WhereLoop t) {
    if (done_ || limit_ == 0) {
      done_ = true;
      return;
    }
    --limit_;
    if (!t.rowid()) {  // whereLoopAdjustCost: indexed loops only
      for (const WhereLoop& p : loops_) {
        if (p.rowid()) continue;
        if (cheaper_proper_subset(p, t)) {
          t.cost = std::min(p.cost, t.cost);
          t.rows = std::min(p.rows - 1, t.rows);
        } else if (cheaper_proper_subset(t, p)) {
          t.cost = std::max(p.cost, t.cost);
          t.rows = std::max(p.rows + 1, t.rows);
        }
      }
    }
    // whereLoopFindLesser: no two loops kept are one no costlier than the
    // other in both, so dropping the template when any kept loop beats it,
    // else putting it in place of the first it beats and removing the rest
    // it beats, keeps what SQLite keeps.
    for (const WhereLoop& p : loops_) {
      if (p.cost <= t.cost && p.rows <= t.rows) return;
    }
    bool placed = false;
    for (std::size_t i = 0; i < loops_.size();) {
      if (t.cost <= loops_[i].cost && t.rows <= loops_[i].rows) {
        if (!placed) {
          loops_[i] = t;
          placed = true;
          ++i;
        } else {
          loops_.erase(loops_.begin() + static_cast<std::ptrdiff_t>(i));
        }
      } else {
        ++i;
      }
    }
    if (!placed) loops_.push_back(std::move(t));
  }

 private:
  std::vector<WhereLoop> loops_;
  int limit_ = kPlanLimit;
  bool done_ = false;
};

// One index's loops, depth first as whereLoopAddBtreeIndex recurses.
class IndexLoops {
 public:
  IndexLoops(const WhereTerms& where, const IndexDefinition& index, int position, bool covering, int ratio,
             bool not_null_key, LoopList* list)
      : where_(where), index_(index), position_(position), covering_(covering), ratio_(ratio),
        not_null_key_(not_null_key), list_(list) {}

  // Each equality prefix and the ranges after it, from key position
  // eq.size(); `in_keys`: the keys the prefix's IN lists make; `lower`: a
  // lower bound already on this position (only an upper one may follow).
  void level(const std::vector<const ColumnTerm*>& eq, std::size_t in_keys, const ColumnTerm* lower) {
    const std::size_t k = eq.size();
    // SQLite recurses onto the XN_ROWID every rowid table's index ends
    // with, even one holding the rowid already; not for a PRIMARY KEY's.
    if (k > index_.columns.size() || (k == index_.columns.size() && index_.primary)) return;
    const int column = WhereTerms::key_column(index_, k);
    for (const ColumnTerm& t : where_.terms()) {
      if (list_->done()) return;
      if (t.column != column || !where_.fits(t, index_, k)) continue;
      if (lower != nullptr) {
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
  }

 private:
  // A loop of the prefix `eq` and a range, with its cost and rows.
  void add(const std::vector<const ColumnTerm*>& eq, const ColumnTerm* lower, const ColumnTerm* upper) {
    WhereLoop loop;
    loop.position = position_;
    loop.eq = eq;
    loop.n_eq = eq.size();
    loop.lower = lower;
    loop.upper = upper;
    loop.covering = covering_;
    bool in_used = false;
    int rows = row_estimate(index_, loop.n_eq);
    int in_values = 0;
    for (const ColumnTerm* t : eq) {
      if (t->op == Tk::kIn) {
        in_values += sql::log_estimate(t->values.size());
        in_used = true;
      }
      if (t->is_null) rows += 10;  // x IS NULL: twice the rows of x = ?
    }
    if (lower != nullptr || upper != nullptr) rows = range_rows(rows, lower != nullptr, upper != nullptr);
    // SQLite's WHERE_ONEROW: a UNIQUE index holds any number of NULLs, so
    // its full equality is one row only when every key column is NOT NULL
    // (uniqNotNull), or for a one-column index by = (not IS, not IS NULL).
    loop.one_row = index_.unique && !in_used && loop.n_eq == index_.columns.size() && lower == nullptr &&
                   upper == nullptr &&
                   (not_null_key_ || (index_.columns.size() == 1 && eq[0]->op == Tk::kEq && !eq[0]->is));
    int cost = sql::log_estimate_add(kSeek, rows + 1 + ratio_);
    if (!covering_) cost = sql::log_estimate_add(cost, rows + 16);
    loop.cost = cost + in_values;
    loop.rows = rows + in_values;
    list_->insert(std::move(loop));
  }

  const WhereTerms& where_;
  const IndexDefinition& index_;
  int position_;
  bool covering_;
  int ratio_;
  bool not_null_key_;
  LoopList* list_;
};

// The rowid's loops, in SQLite's order (its IPK loops).
void add_rowid_loops(const WhereTerms& where, LoopList* list) {
  WhereLoop full;
  full.cost = kRowEstimate + 16;
  full.rows = kRowEstimate;
  list->insert(full);
  const auto range = [&](const ColumnTerm* lower, const ColumnTerm* upper) {
    WhereLoop loop;
    loop.lower = lower;
    loop.upper = upper;
    loop.rows = range_rows(kRowEstimate, lower != nullptr, upper != nullptr);
    loop.cost = sql::log_estimate_add(kSeek, loop.rows + 16);
    list->insert(std::move(loop));
  };
  for (const ColumnTerm& t : where.terms()) {
    if (t.column != kRowidColumn || t.is_null) continue;
    if (t.op == Tk::kIn) {
      WhereLoop loop;
      loop.eq = {&t};
      loop.n_eq = 1;
      const int in = sql::log_estimate(t.values.size());
      loop.rows = in;
      loop.cost = sql::log_estimate_add(kSeek, 16) + in;
      list->insert(std::move(loop));
    } else if (t.op == Tk::kGt || t.op == Tk::kGe) {
      range(&t, nullptr);
      for (const ColumnTerm& u : where.terms()) {  // and with each upper bound
        if (u.column == kRowidColumn && (u.op == Tk::kLt || u.op == Tk::kLe)) range(&t, &u);
      }
    } else if (t.op == Tk::kLt || t.op == Tk::kLe) {
      range(nullptr, &t);
    }
  }
}

}  // namespace

std::vector<const ColumnTerm*> WhereLoop::terms() const {
  std::vector<const ColumnTerm*> out(eq.begin(), eq.end());
  if (lower != nullptr) out.push_back(lower);
  if (upper != nullptr) out.push_back(upper);
  return out;
}

bool covers(const PlanTable& table, const IndexDefinition& index) {
  const sql::BindTable& t = *table.table;
  for (std::size_t c = 0; c < table.used.size(); ++c) {
    if (!table.used[c] || static_cast<int>(c) == t.rowid_alias) continue;
    if (std::find(index.columns.begin(), index.columns.end(), static_cast<int>(c)) == index.columns.end()) {
      return false;
    }
  }
  return true;
}

// 15 * szIdxRow / szTabRow: an index row's cost against the table's, from
// their estimated widths (estimateIndexWidth, estimateTableWidth).
int LoopPlanner::width_ratio(const IndexDefinition& index) const {
  const sql::BindTable& t = *table_.table;
  std::uint64_t table_width = t.rowid_alias < 0 ? 1 : 0;
  for (const sql::BindColumn& c : t.columns) table_width += static_cast<std::uint64_t>(c.size_estimate);
  std::uint64_t width = 1;  // the rowid
  for (const int c : index.columns) {
    width += c < 0 || c == t.rowid_alias ? 1 : static_cast<std::uint64_t>(t.columns[static_cast<std::size_t>(c)].size_estimate);
  }
  return (15 * sql::log_estimate(width * 4)) / sql::log_estimate(table_width * 4);
}

// Every key column NOT NULL (the rowid's alias is): SQLite's uniqNotNull.
bool LoopPlanner::not_null_key(const IndexDefinition& index) const {
  for (const int c : index.columns) {
    if (c >= 0 && c != table_.table->rowid_alias && !table_.table->columns[static_cast<std::size_t>(c)].not_null) {
      return false;
    }
  }
  return true;
}

bool LoopPlanner::shortcut(WhereLoop* loop) const {
  for (const ColumnTerm& t : where_.terms()) {
    if (t.column == kRowidColumn && t.op == Tk::kEq && !t.is_null) {
      loop->eq = {&t};
      loop->n_eq = 1;
      loop->one_row = true;
      loop->cost = 33;
      loop->rows = 1;
      return true;
    }
  }
  if (table_.not_indexed) return false;
  for (std::size_t q = table_.indexes.size(); q-- > 0;) {
    const IndexDefinition& index = *table_.indexes[q];
    if (!index.unique || index.columns.size() > 3) continue;
    const bool not_null = not_null_key(index);
    std::vector<const ColumnTerm*> eq;
    for (std::size_t j = 0; j < index.columns.size(); ++j) {
      const ColumnTerm* found = nullptr;
      for (const ColumnTerm& t : where_.terms()) {
        if (t.column == WhereTerms::key_column(index, j) && t.op == Tk::kEq && !t.is_null && (!t.is || not_null) &&
            where_.fits(t, index, j)) {
          found = &t;
          break;
        }
      }
      if (found == nullptr) break;
      eq.push_back(found);
    }
    if (eq.size() != index.columns.size()) continue;
    loop->position = static_cast<int>(q);
    loop->eq = std::move(eq);
    loop->n_eq = loop->eq.size();
    loop->one_row = true;
    loop->covering = covers(table_, index);
    loop->cost = 39;
    loop->rows = 1;
    return true;
  }
  return false;
}

WhereLoop LoopPlanner::choose() const {
  WhereLoop chosen;
  if (shortcut(&chosen)) return chosen;
  LoopList list;
  add_rowid_loops(where_, &list);
  if (!table_.not_indexed) {
    for (std::size_t q = table_.indexes.size(); q-- > 0 && !list.done();) {
      const IndexDefinition& index = *table_.indexes[q];
      const bool covering = covers(table_, index);
      const int ratio = width_ratio(index);
      if (covering && !table_.writes && ratio < 15) {  // szIdxRow < szTabRow: a covering full scan
        WhereLoop full;
        full.position = static_cast<int>(q);
        full.full_scan = true;
        full.covering = true;
        full.cost = kRowEstimate + 1 + ratio;
        full.rows = kRowEstimate;
        list.insert(std::move(full));
      }
      IndexLoops(where_, index, static_cast<int>(q), covering, ratio, not_null_key(index), &list).level({}, 1, nullptr);
    }
  }
  const WhereLoop* best = nullptr;
  for (const WhereLoop& loop : list.loops()) {
    if (!loop.rowid() && table_.rowid_order_sorts && loop.n_eq == 0) continue;
    if (best == nullptr || loop.cost < best->cost || (loop.cost == best->cost && loop.rows < best->rows)) best = &loop;
  }
  return best != nullptr ? *best : chosen;  // the rowid's full scan is always kept or beaten
}

}  // namespace exec
}  // namespace sqlio
