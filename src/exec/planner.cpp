#include "exec/planner.h"

#include "exec/loop_planner.h"
#include "exec/order_planner.h"
#include "exec/row_estimate.h"
#include "exec/where_terms.h"

#include "format/index_key.h"
#include "sql/value.h"

#include <algorithm>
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

// `rowid op value` narrows the range.
void narrow(Tk op, Value v, Access* a) {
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


// The value a term's operand seeks with: under the comparison's affinity
// (as SQLite applies the index's affinity to the key it seeks), or nullopt
// when the comparison can be true for no row (= or a range with NULL; not
// IS).
Result<std::optional<Value>> probe_value(Evaluator& evaluator, ExprId value, const sql::Comparison& comparison,
                                         bool is) {
  Result<Value> v = evaluator.evaluate(value, nullptr);
  if (!v.ok()) return v.status();
  if (v.value().type == Value::Type::kNull && !is) return std::optional<Value>();
  const sql::Affinity aff = comparison.affinity;
  Value probe = std::move(v).value();
  if (aff == sql::Affinity::kText || sql::is_numeric(aff)) probe = sql::apply_column_affinity(std::move(probe), aff);
  return std::optional<Value>(std::move(probe));
}

// The key of `prefix` followed by `v`.
std::string bounded_key(const std::vector<Value>& prefix, const Value& v, const std::vector<sqlite_format::KeyColumn>& key) {
  std::vector<Value> values = prefix;
  values.push_back(v);
  return sqlite_format::encode_index_key(values, key);
}

// Builds the access path: the chosen loop's values evaluated as SQLite's
// loop set-up evaluates them (docs/sql/spec.md §5).
class Planner {
 public:
  Planner(const sql::Statement& st, const sql::BoundStatement& b, const std::vector<sql::ResultItem>* results,
          Evaluator& evaluator, const PlanTable* table)
      : st_(st), where_(st, b, results, table), evaluator_(evaluator), table_(table) {}

  Result<Access> run(ExprId where, const OrderRequest* order) {
    Access access;
    const std::vector<ExprId> terms = where == sql::kNoExpr ? std::vector<ExprId>() : conjuncts(where);
    // Constant terms, once, before the loop (whereCodeConstantTerms). SQLite
    // makes `x ISNULL` and `x NOTNULL` of a NOT NULL column the constants 0
    // and 1 when it resolves them, so they are among them.
    for (const ExprId id : terms) {
      const std::optional<bool> folded = where_.not_null_test(id);
      if (folded) {
        if (*folded) continue;
        access.empty = true;
        return access;
      }
      if (!where_.is_constant(id)) continue;
      Result<bool> holds = evaluator_.test(id, nullptr);
      if (!holds.ok()) return holds.status();
      if (!holds.value()) {
        access.empty = true;
        return access;
      }
    }
    if (table_ == nullptr || table_->table == nullptr) return every_rowid_bound(terms, std::move(access));
    // The loop, chosen from the terms' shapes before any value is
    // evaluated, as SQLite plans before it codes the loop.
    where_.analyze(terms);
    // With an ORDER BY: its rules, and SQLite's rows estimate it brings.
    std::optional<OrderPlanner> orderer;
    std::optional<RowEstimate> rows;
    if (order != nullptr) {
      orderer.emplace(where_, *order);
      rows.emplace(where_, st_, evaluator_);
    }
    const ChosenLoop chosen =
        LoopPlanner(where_, *table_).choose(orderer ? &*orderer : nullptr, rows ? &*rows : nullptr);
    const WhereLoop& loop = chosen.loop;
    // What the reading order gives of the ORDER BY. NULLs read apart
    // (WHERE_BIGNULL_SORT) are sorted instead: a stable sort of the rows
    // in the loop's order puts them where SQLite reads them.
    access.reverse = chosen.order.reverse;
    if (order != nullptr && !chosen.order.nulls_apart && chosen.order.satisfied > 0) {
      access.order_satisfied = static_cast<std::size_t>(chosen.order.satisfied);
    }
    if (!loop.rowid()) {
      if (!loop.full_scan) return index_access(loop, std::move(access));
      access.index.position = loop.position;
      access.index.covering = loop.covering;
      KeyRange all = KeyRange::all();
      all.reverse = access.reverse;
      access.index.ranges.push_back(std::move(all));
      return access;
    }
    // A rowid = keeps every rowid bound evaluated first: SQLite puts its
    // value in the others (constant propagation, roadmap M6-5e).
    if (loop.n_eq == 1 && loop.eq[0]->op == Tk::kEq) return every_rowid_bound(terms, std::move(access));
    return rowid_access(loop, std::move(access));
  }

 private:
  // The terms joined by AND, left to right.
  std::vector<ExprId> conjuncts(ExprId where) const {
    std::vector<ExprId> terms;
    std::vector<ExprId> todo{where};
    while (!todo.empty()) {
      const ExprId id = todo.back();
      todo.pop_back();
      const Expr& e = where_.node(id);
      if (e.kind == ExprKind::kBinary && e.op == Tk::kAnd) {
        todo.push_back(e.right);
        todo.push_back(e.left);
        continue;
      }
      terms.push_back(id);
    }
    return terms;
  }

  // A rowid loop other than an equality (M6-5c-2): only its terms bound
  // the reading, the others are the WHERE's. An IN list's values are
  // evaluated before the first row; a range's bounds are left to the
  // scanner, which knows the direction: the start before the seek, the end
  // after it, when it found a row.
  Result<Access> rowid_access(const WhereLoop& loop, Access access) {
    if (loop.n_eq == 1) {  // an IN list
      for (const ExprId id : loop.eq[0]->values) {
        Result<Value> v = evaluator_.evaluate(id, nullptr);
        if (!v.ok()) return v.status();
      }
      return access;
    }
    if (loop.lower != nullptr) access.rowid_lower = deferred(*loop.lower);
    if (loop.upper != nullptr) access.rowid_upper = deferred(*loop.upper);
    return access;
  }

  static DeferredBound deferred(const ColumnTerm& term) {
    return DeferredBound{term.values[0], term.op, term.comparison};
  }

  // Every rowid bound evaluated before the first row, BETWEEN's two
  // virtual terms after all the others (exprAnalyze appends them): a rowid
  // = (or no table to plan for).
  Result<Access> every_rowid_bound(const std::vector<ExprId>& terms, Access access) {
    std::vector<Bound> chosen;
    std::vector<Bound> between;
    for (const ExprId id : terms) {
      std::vector<Bound> plain;
      collect(id, &plain, &between);
      chosen.insert(chosen.end(), plain.begin(), plain.end());
    }
    chosen.insert(chosen.end(), between.begin(), between.end());
    for (const Bound& bound : chosen) {
      // A bound that calls a function registered without
      // SQLITE_DETERMINISTIC is not used: its value could differ between
      // the seek and the row's test (the WHERE test decides alone).
      if (where_.calls_nondeterministic(bound.value)) continue;
      if (bound.op == Tk::kEq) access.one_row = true;
      Result<Value> v = evaluator_.evaluate(bound.value, nullptr);
      if (!v.ok()) return v.status();
      if (!access.empty) narrow(bound.op, std::move(v).value(), &access);
    }
    return access;
  }

  struct Bound {
    Tk op;  // rowid op value
    ExprId value;
  };

  // The rowid bounds term `id` gives.
  void collect(ExprId id, std::vector<Bound>* plain, std::vector<Bound>* between) const {
    const Expr& e = where_.node(id);
    // rowid IS v: as =, the rowid being never NULL; but IS TRUE and IS
    // FALSE are truth tests (TK_TRUTH), no comparison.
    const bool is = e.kind == ExprKind::kIs && !where_.bound(id).truth;
    if (is || (e.kind == ExprKind::kBinary &&
               (e.op == Tk::kEq || e.op == Tk::kLt || e.op == Tk::kLe || e.op == Tk::kGt || e.op == Tk::kGe))) {
      Bound b{is ? Tk::kEq : e.op, sql::kNoExpr};
      if (where_.is_rowid(e.left) && where_.is_constant(e.right)) {
        b.value = e.right;
      } else if (where_.is_rowid(e.right) && where_.is_constant(e.left)) {
        b.value = e.left;
        b.op = WhereTerms::mirrored(b.op);
      } else {
        return;
      }
      plain->push_back(b);
      return;
    }
    if (e.kind == ExprKind::kBetween && where_.is_rowid(e.left)) {
      if (where_.is_constant(e.list[0])) between->push_back(Bound{Tk::kGe, e.list[0]});
      if (where_.is_constant(e.list[1])) between->push_back(Bound{Tk::kLe, e.list[1]});
    }
  }

  Result<std::optional<Value>> probe_value(const ColumnTerm& t, ExprId value) {
    return exec::probe_value(evaluator_, value, t.comparison, t.is);
  }

  // The chosen index's ranges, its values evaluated in SQLite's order: the
  // equality values column by column (an IN list's in order), then the
  // bound the seek starts from; the other, the end, left to the scanner.
  Result<Access> index_access(const WhereLoop& plan, Access access) {
    access.index.position = plan.position;
    access.index.one_row = plan.one_row;
    const IndexDefinition& index = *table_->indexes[static_cast<std::size_t>(plan.position)];
    access.index.covering = plan.covering;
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
    // In key order the smaller key is the lower bound's (the upper's on a
    // DESC column). The seek starts from the smaller key, or from the larger
    // reading backwards (SQLite's bRev): that bound is evaluated now (a
    // NULL one ends it, as SQLite's OP_IsNull on the start key); the other,
    // the end, only once the seek found an entry (IndexAccess::end).
    const bool desc = plan.n_eq < index.key.size() && index.key[plan.n_eq].descending;
    const bool reverse = access.reverse;
    const ColumnTerm* smaller = desc ? plan.upper : plan.lower;
    const ColumnTerm* larger = desc ? plan.lower : plan.upper;
    const ColumnTerm* first = reverse ? larger : smaller;
    const ColumnTerm* second = reverse ? smaller : larger;
    std::optional<Value> start;
    if (first != nullptr) {
      Result<std::optional<Value>> v = probe_value(*first, first->values[0]);
      if (!v.ok()) return v.status();
      if (!v.value()) {
        access.empty = true;
        return access;
      }
      start = std::move(v).value();
    }
    std::vector<std::string> keys;
    for (const std::vector<Value>& prefix : prefixes) keys.push_back(sqlite_format::encode_index_key(prefix, index.key));
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    if (reverse) std::reverse(keys.begin(), keys.end());  // the IN values from the last
    std::vector<std::vector<Value>> range_prefixes;
    for (const std::string& key : keys) {
      // A superset, the WHERE deciding each row: a bound's own value is
      // included (> as >=), and NULLs below a lower-bound-less range.
      std::vector<Value> prefix = sqlite_format::decode_index_key(key, index.key).value();
      KeyRange range;
      range.start = key;
      range.start_inclusive = true;
      range.end = sqlite_format::prefix_end(key);
      range.reverse = reverse;
      if (start && !reverse) range.start = bounded_key(prefix, *start, index.key);
      if (start && reverse) range.end = sqlite_format::prefix_end(bounded_key(prefix, *start, index.key));
      access.index.ranges.push_back(std::move(range));
      range_prefixes.push_back(std::move(prefix));
    }
    if (second != nullptr && !keys.empty()) {
      KeyRange seek = first_seek(plan, index, keys[0], range_prefixes[0], first, start, desc, reverse);
      access.index.end = DeferredEnd{DeferredBound{second->values[0], second->op, second->comparison}, std::move(seek),
                                     std::move(range_prefixes)};
    }
    if (access.index.ranges.empty()) access.empty = true;
    return access;
  }

  // The entries the first range's seek may land on (IndexAccess::seek):
  // from its start bound, exclusive for > (or < backwards) as SQLite's
  // OP_SeekGT/LT; with no start bound, past the NULL entries when the scan
  // begins among them on a column that may hold them (bSeekPastNull); the
  // other side open.
  KeyRange first_seek(const WhereLoop& plan, const IndexDefinition& index, const std::string& key,
                      const std::vector<Value>& prefix, const ColumnTerm* first, const std::optional<Value>& start,
                      bool desc, bool reverse) const {
    KeyRange seek;
    seek.reverse = reverse;
    if (reverse) {
      seek.end = sqlite_format::prefix_end(key);
    } else {
      seek.start = key;
    }
    if (first != nullptr && start) {
      const std::string bound = bounded_key(prefix, *start, index.key);
      const bool strict = first->op == Tk::kGt || first->op == Tk::kLt;
      if (reverse) {
        seek.end = strict ? bound : sqlite_format::prefix_end(bound).value_or(bound);
      } else {
        seek.start = strict ? sqlite_format::prefix_end(bound).value_or(bound) : bound;
      }
      return seek;
    }
    const int column = WhereTerms::key_column(index, plan.n_eq);
    const bool nullable = plan.n_eq < index.columns.size() && column >= 0 &&
                          !table_->table->columns[static_cast<std::size_t>(column)].not_null;
    // NULL is the smallest value: at the start of an ascending column read
    // forwards, at the end of a descending one read backwards.
    if (nullable && reverse == desc) {
      const std::string nulls = bounded_key(prefix, Value::null(), index.key);
      if (reverse) {
        seek.end = nulls;
      } else {
        seek.start = sqlite_format::prefix_end(nulls).value_or(nulls);
      }
    }
    return seek;
  }

  const sql::Statement& st_;
  WhereTerms where_;
  Evaluator& evaluator_;
  const PlanTable* table_;
};

}  // namespace

Status apply_end_bound(Evaluator& evaluator, const std::vector<sqlite_format::KeyColumn>& key, IndexAccess* access) {
  if (!access->end) return Status::Ok();
  const DeferredEnd end = std::move(*access->end);
  access->end.reset();
  Result<std::optional<Value>> v = probe_value(evaluator, end.bound.value, end.bound.comparison, false);
  if (!v.ok()) return v.status();
  std::vector<KeyRange> ranges;
  if (v.value()) {  // a NULL end: no row (OP_IsNull)
    for (std::size_t r = 0; r < access->ranges.size(); ++r) {
      KeyRange range = access->ranges[r];
      const std::string bound = bounded_key(end.prefixes[r], *v.value(), key);
      if (range.reverse) {  // read backwards, the end is the smaller key
        range.start = bound;
      } else {
        range.end = sqlite_format::prefix_end(bound);
      }
      if (!range.end || *range.start < *range.end) ranges.push_back(std::move(range));  // (no end: open above)
    }
  }
  access->ranges = std::move(ranges);
  return Status::Ok();
}

Status apply_rowid_bound(Evaluator& evaluator, const DeferredBound& bound, Access* access) {
  Result<Value> v = evaluator.evaluate(bound.value, nullptr);
  if (!v.ok()) return v.status();
  if (!access->empty) narrow(bound.op, std::move(v).value(), access);
  return Status::Ok();
}

Result<Access> plan_access(const sql::Statement& statement, const sql::BoundStatement& bound,
                           const std::vector<sql::ResultItem>* results, sql::ExprId where, Evaluator& evaluator,
                           const PlanTable* table, const OrderRequest* order) {
  return Planner(statement, bound, results, evaluator, table).run(where, order);
}

}  // namespace exec
}  // namespace sqlio
