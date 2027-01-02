#include "exec/order_planner.h"

#include "exec/loop_planner.h"
#include "sql/value.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <string>

namespace sqlio {
namespace exec {
namespace {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;

constexpr int kRowEstimate = 200;  // SQLite's rSize without ANALYZE (loop_planner.cpp)

// estLog: the LogEst of a LogEst, less 33 (0 up to 10).
int est_log(int n) { return n <= 10 ? 0 : sql::log_estimate(static_cast<std::uint64_t>(n)) - 33; }

// An integer literal's value when it fits in 32 bits (SQLite's EP_IntValue).
std::optional<std::int64_t> small_literal(const std::string& text) {
  std::int64_t v = 0;
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    for (std::size_t i = 2; i < text.size(); ++i) {
      const char c = text[i];
      const int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
      if (d < 0) return std::nullopt;
      v = v * 16 + d;
      if (v > 0x7fffffff) return std::nullopt;
    }
    return v;
  }
  if (text.empty()) return std::nullopt;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + (c - '0');
    if (v > 0x7fffffff) return std::nullopt;
  }
  return v;
}

}  // namespace

std::optional<std::int64_t> sqlite_small_integer(const sql::Statement& st, const sql::BoundStatement& b, ExprId id,
                                                 Evaluator* bound_parameters) {
  std::int64_t sign = 1;
  for (;;) {
    const Expr& e = st.exprs[static_cast<std::size_t>(id)];
    if (e.kind == ExprKind::kInteger) {
      const std::optional<std::int64_t> v = small_literal(e.text);
      if (!v) return std::nullopt;
      return *v * sign;
    }
    if (e.kind == ExprKind::kUnary && (e.op == Tk::kPlus || e.op == Tk::kMinus)) {
      if (e.op == Tk::kMinus) sign = -sign;
      id = e.left;
      bound_parameters = nullptr;  // under a sign, a literal only
      continue;
    }
    if (e.kind == ExprKind::kVariable && bound_parameters != nullptr) {
      Result<Value> v = bound_parameters->evaluate(id, nullptr);
      if (!v.ok() || v.value().type != Value::Type::kInteger) return std::nullopt;
      if (v.value().integer < 0 || v.value().integer > 0x7fffffff) return std::nullopt;
      return v.value().integer;
    }
    (void)b;
    return std::nullopt;
  }
}

OrderPlanner::OrderPlanner(const WhereTerms& where, const OrderRequest& request, const sql::Statement& statement,
                           const sql::BoundStatement& bound, Evaluator& evaluator)
    : where_(where), request_(request), st_(statement), b_(bound), evaluator_(evaluator) {
  for (const sql::OrderItem& item : *request.items) terms_.push_back(term_of(item));
}

OrderPlanner::Term OrderPlanner::term_of(const sql::OrderItem& item) const {
  Term t;
  t.collation = item.collation;
  t.descending = item.order == sql::SortOrder::kDesc;
  // KEYINFO_ORDER_BIGNULL: NULLS LAST on an ascending term, NULLS FIRST on
  // a descending one.
  t.nulls_apart = (!t.descending && item.nulls == sql::NullsOrder::kLast) ||
                  (t.descending && item.nulls == sql::NullsOrder::kFirst);
  const sql::BindTable& table = *where_.table()->table;
  ExprId id = item.expr;
  if (item.result >= 0) {
    const sql::ResultItem& r = (*where_.results())[static_cast<std::size_t>(item.result)];
    if (r.expr == sql::kNoExpr) {  // a column `*` gave
      t.is_column = t.uses_table = true;
      t.rowid = r.column == table.rowid_alias;
      t.column = r.column;
      return t;
    }
    id = r.expr;
  }
  t.uses_table = refers_to_table(id);
  t.constant = !t.uses_table && where_.is_constant(id);
  // The column under aliases and COLLATE (sqlite3ExprSkipCollateAndLikely).
  for (;;) {
    const sql::BoundExpr& b = where_.bound(id);
    if (b.ref == sql::Ref::kAlias) {
      id = (*where_.results())[static_cast<std::size_t>(b.result)].expr;
      continue;
    }
    if (b.ref == sql::Ref::kRowid || (b.ref == sql::Ref::kColumn && b.column == table.rowid_alias)) {
      t.is_column = t.rowid = true;
      return t;
    }
    if (b.ref == sql::Ref::kColumn) {
      t.is_column = true;
      t.column = b.column;
      return t;
    }
    if (where_.node(id).kind != ExprKind::kCollate) return t;
    id = where_.node(id).left;
  }
}

bool OrderPlanner::refers_to_table(ExprId root) const {
  std::vector<ExprId> todo{root};
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const sql::BoundExpr& b = where_.bound(id);
    if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return true;
    if (b.ref == sql::Ref::kAlias && where_.results() != nullptr) {
      todo.push_back((*where_.results())[static_cast<std::size_t>(b.result)].expr);
      continue;
    }
    const Expr& e = where_.node(id);
    for (const ExprId item : e.list) todo.push_back(item);
    if (e.left != sql::kNoExpr) todo.push_back(e.left);
    if (e.right != sql::kNoExpr) todo.push_back(e.right);
  }
  return false;
}

bool OrderPlanner::might_help(const IndexDefinition* index) const {
  for (const Term& t : terms_) {
    if (!t.is_column) continue;
    if (t.rowid) return true;
    if (index != nullptr && std::find(index->columns.begin(), index->columns.end(), t.column) != index->columns.end()) {
      return true;
    }
  }
  return false;
}

bool OrderPlanner::held_by_where(const Term& t, const WhereLoop& loop, bool in_as_equality) const {
  const sql::BindTable& table = *where_.table()->table;
  // The column an expression is, through aliases and COLLATE: its node,
  // or kNoExpr.
  const auto column_node = [&](ExprId id) -> ExprId {
    for (;;) {
      const sql::BoundExpr& b = where_.bound(id);
      if (b.ref == sql::Ref::kAlias) {
        id = (*where_.results())[static_cast<std::size_t>(b.result)].expr;
        continue;
      }
      if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return id;
      if (where_.node(id).kind != ExprKind::kCollate) return sql::kNoExpr;
      id = where_.node(id).left;
    }
  };
  const auto is_term_column = [&](ExprId node) {
    if (node == sql::kNoExpr) return false;
    const sql::BoundExpr& b = where_.bound(node);
    const bool rowid = b.ref == sql::Ref::kRowid || (b.ref == sql::Ref::kColumn && b.column == table.rowid_alias);
    return t.rowid ? rowid : (!rowid && b.ref == sql::Ref::kColumn && b.column == t.column);
  };
  // sqlite3WhereFindTerm: the first term of the column with a constant
  // value and an operator of the mask; only it counts.
  for (const ExprId id : where_.conjuncts()) {
    const Expr& e = where_.node(id);
    if (e.kind == ExprKind::kIsNull) {
      if (is_term_column(column_node(e.left))) return true;
      continue;
    }
    if (e.kind == ExprKind::kIn) {
      if (!in_as_equality || e.list.empty() || !is_term_column(column_node(e.left))) continue;
      bool constant = true;
      for (const ExprId item : e.list) constant = constant && where_.is_constant(item);
      if (!constant) continue;
      // An IN list holds the column only for the loop that uses it.
      for (const ColumnTerm* used : loop.terms()) {
        if (used->source == id) return true;
      }
      return false;
    }
    const bool eq = e.kind == ExprKind::kBinary && e.op == Tk::kEq;
    if (!eq && (e.kind != ExprKind::kIs || where_.bound(id).truth)) continue;  // IS TRUE: a truth test
    ExprId c = column_node(e.left);
    ExprId value = e.right;
    if (!is_term_column(c) || !where_.is_constant(value)) {
      c = column_node(e.right);
      value = e.left;
      if (!is_term_column(c) || !where_.is_constant(value)) continue;
    }
    if (t.rowid) return true;  // no checks for the rowid
    if (where_.bound(id).comparison.collation != t.collation) return false;
    const sql::Affinity right = where_.bound(value).affinity;
    return right == sql::Affinity::kNone || right == where_.bound(c).affinity;
  }
  return false;
}

LoopOrder OrderPlanner::order_of(const WhereLoop& loop, const IndexDefinition* index, bool in_as_equality) const {
  LoopOrder result;
  const std::size_t n = terms_.size();
  if (n > 63) return result;  // BMS - 1: too large to optimize
  const sql::BindTable& table = *where_.table()->table;
  const std::uint64_t all = (std::uint64_t{1} << n) - 1;
  std::uint64_t satisfied = 0;
  bool order_distinct = true;
  for (std::size_t i = 0; i < n; ++i) {
    if (terms_[i].is_column && held_by_where(terms_[i], loop, in_as_equality)) satisfied |= std::uint64_t{1} << i;
  }
  if (!loop.one_row) {
    const std::size_t key_columns = loop.rowid() ? 1 : index->columns.size();
    const std::size_t columns = loop.rowid() ? 1 : key_columns + 1;  // the rowid after the key
    if (!loop.rowid()) order_distinct = index->unique;
    bool rev = false;
    bool rev_set = false;
    bool distinct_columns = false;
    for (std::size_t j = 0; j < columns; ++j) {
      if (j < loop.n_eq) {
        const ColumnTerm* eq = loop.eq[j];
        if (eq->op != Tk::kIn || in_as_equality) {
          if (eq->is_null || eq->is) order_distinct = false;
          continue;
        }
      }
      const int column = loop.rowid() ? kRowidColumn : WhereTerms::key_column(*index, j);
      const bool descending = !loop.rowid() && j < index->key.size() && index->key[j].descending;
      if (order_distinct && column >= 0 && j >= loop.n_eq &&
          !table.columns[static_cast<std::size_t>(column)].not_null) {
        order_distinct = false;
      }
      // The first ORDER BY term not satisfied yet, only.
      std::size_t i = 0;
      while (i < n && (satisfied & (std::uint64_t{1} << i)) != 0) ++i;
      bool match = false;
      if (i < n && terms_[i].is_column) {
        const Term& t = terms_[i];
        match = column < 0 ? t.rowid : (!t.rowid && t.column == column && t.collation == index->key[j].collation);
      }
      if (match) {
        const bool desc = terms_[i].descending;
        if (rev_set) {
          if ((rev != descending) != desc) match = false;
        } else {
          rev = descending != desc;
          rev_set = true;
        }
      }
      if (match && terms_[i].nulls_apart) {
        if (j == loop.n_eq) {
          // The NULLs read apart; none on the rowid or a NOT NULL column.
          if (column >= 0 && !table.columns[static_cast<std::size_t>(column)].not_null) result.nulls_apart = true;
        } else {
          match = false;
        }
      }
      if (match) {
        if (column < 0) distinct_columns = true;
        satisfied |= std::uint64_t{1} << i;
      } else {
        if (j < key_columns) order_distinct = false;
        break;
      }
    }
    if (distinct_columns) order_distinct = true;
    result.reverse = rev;
  }
  if (order_distinct) {
    for (std::size_t i = 0; i < n; ++i) {
      if ((satisfied & (std::uint64_t{1} << i)) != 0) continue;
      if (!terms_[i].uses_table && !terms_[i].constant) continue;
      satisfied |= std::uint64_t{1} << i;
    }
  }
  if (satisfied == all) {
    result.satisfied = static_cast<int>(n);
  } else if (!order_distinct) {
    result.satisfied = 0;
    for (std::size_t i = n - 1; i > 0; --i) {
      const std::uint64_t leading = (std::uint64_t{1} << i) - 1;
      if ((satisfied & leading) == leading) {
        result.satisfied = static_cast<int>(i);
        break;
      }
    }
  } else {
    result.satisfied = -1;
  }
  return result;
}

int OrderPlanner::sorting_cost(int rows, int sorted) const {
  const int n = static_cast<int>(terms_.size());
  const int columns = sql::log_estimate(static_cast<std::uint64_t>((request_.result_columns + 59) / 30));
  int cost = rows + columns;
  if (sorted > 0) cost += sql::log_estimate(static_cast<std::uint64_t>((n - sorted) * 100 / n)) - 66;
  if (request_.limit) {
    cost += 10;  // TUNING: an extra 2.0x with a LIMIT
    if (sorted != 0) cost += 6;  // and 1.5x for a partial sort
    if (*request_.limit < rows) rows = *request_.limit;
  }
  return cost + est_log(rows);
}

int OrderPlanner::like_pattern_length(ExprId root) const {
  int longest = 0;
  std::vector<ExprId> todo{root};
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const Expr& e = where_.node(id);
    if (e.kind == ExprKind::kString) {
      int size = 0;
      for (const char c : e.text) size += c != '%' && c != '_' ? 1 : 0;
      longest = std::max(longest, size);
    }
    for (const ExprId item : e.list) todo.push_back(item);
    if (e.left != sql::kNoExpr) todo.push_back(e.left);
    if (e.right != sql::kNoExpr) todo.push_back(e.right);
  }
  return longest;
}

int OrderPlanner::adjusted_rows(const WhereLoop& loop) const {
  std::set<ExprId> used;
  for (const ColumnTerm* t : loop.terms()) used.insert(t->source);
  int rows = loop.rows;
  int reduce = 0;
  for (const ExprId id : where_.conjuncts()) {
    if (used.count(id) != 0 || !refers_to_table(id)) continue;
    --rows;  // truthProb 1: one less
    const Expr& e = where_.node(id);
    if (where_.is_equality(id)) {
      // exprCommute puts the column on the left: the value is the other side.
      const ExprId value = where_.is_column_ref(e.left) ? e.right : e.left;
      const std::optional<std::int64_t> k = sqlite_small_integer(st_, b_, value, &evaluator_);
      reduce = std::max(reduce, k && *k >= -1 && *k <= 1 ? 10 : 20);
    } else if (e.kind == ExprKind::kLike && where_.bound(id).function == sql::Function::kLike && e.list.size() >= 2) {
      rows -= 2 * like_pattern_length(e.list[0]);
    }
  }
  return std::min(rows, kRowEstimate - reduce);
}

}  // namespace exec
}  // namespace sqlio
