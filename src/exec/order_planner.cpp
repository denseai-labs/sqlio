#include "exec/order_planner.h"

#include "exec/cost_model.h"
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


}  // namespace

OrderPlanner::OrderPlanner(const WhereTerms& where, const OrderRequest& request) : where_(where), request_(request) {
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
  t.uses_table = where_.refers_to_table(id);
  t.constant = !t.uses_table && where_.is_constant(id);
  // The column under aliases and COLLATE (sqlite3ExprSkipCollateAndLikely).
  const ExprId column = where_.column_node(id, true);
  if (column == sql::kNoExpr) return t;
  const sql::BoundExpr& b = where_.bound(column);
  t.is_column = true;
  t.rowid = b.ref == sql::Ref::kRowid || b.column == table.rowid_alias;
  t.column = b.column;
  return t;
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
  const auto column_node = [&](ExprId id) { return where_.column_node(id, true); };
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

}  // namespace exec
}  // namespace sqlio
