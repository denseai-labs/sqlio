#include "exec/where_terms.h"

#include <utility>

namespace sqlio {
namespace exec {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;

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

void WhereTerms::analyze(const std::vector<ExprId>& where_terms) {
  terms_.clear();
  conjuncts_ = where_terms;
  if (table_ == nullptr || table_->table == nullptr) return;
  std::vector<ColumnTerm> virtual_terms;
  for (const ExprId id : where_terms) {
    const std::size_t plain = terms_.size();
    const std::size_t virtuals = virtual_terms.size();
    column_terms(id, &terms_, &virtual_terms);
    for (std::size_t i = plain; i < terms_.size(); ++i) terms_[i].source = id;
    for (std::size_t i = virtuals; i < virtual_terms.size(); ++i) virtual_terms[i].source = id;
  }
  terms_.insert(terms_.end(), virtual_terms.begin(), virtual_terms.end());
}

bool WhereTerms::fits(const ColumnTerm& t, const IndexDefinition& index, std::size_t i) const {
  if (t.is_null || t.column == kRowidColumn) return true;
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

bool WhereTerms::is_rowid(ExprId id) const {
  while (node(id).kind == ExprKind::kCollate) id = node(id).left;
  return bound(id).ref == sql::Ref::kRowid;
}

bool WhereTerms::is_constant(ExprId id) const { return constant_for_scan(st_, b_, results_, id); }

bool WhereTerms::calls_nondeterministic(ExprId root) const {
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

ExprId WhereTerms::column_node(ExprId id, bool through_aliases) const {
  for (;;) {
    if (id == sql::kNoExpr) return sql::kNoExpr;
    const sql::BoundExpr& b = bound(id);
    if (b.ref == sql::Ref::kAlias && through_aliases && results_ != nullptr) {
      id = (*results_)[static_cast<std::size_t>(b.result)].expr;
      continue;
    }
    if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return id;
    if (node(id).kind != ExprKind::kCollate) return sql::kNoExpr;
    id = node(id).left;
  }
}

int WhereTerms::column_of(ExprId id) const {
  const ExprId c = column_node(id, false);
  if (c == sql::kNoExpr) return kNoColumn;
  const sql::BoundExpr& b = bound(c);
  return b.ref == sql::Ref::kColumn && b.column >= 0 ? b.column : kNoColumn;
}

std::optional<bool> WhereTerms::not_null_test(ExprId id) const {
  const Expr& e = node(id);
  if ((e.kind != ExprKind::kIsNull && e.kind != ExprKind::kNotNull) || table_ == nullptr || table_->table == nullptr) {
    return std::nullopt;
  }
  const sql::BoundExpr& b = bound(e.left);
  if (b.ref != sql::Ref::kColumn || b.column < 0 || b.column == table_->table->rowid_alias) return std::nullopt;
  if (!table_->table->columns[static_cast<std::size_t>(b.column)].not_null) return std::nullopt;
  return e.kind == ExprKind::kNotNull;
}

bool WhereTerms::is_column_ref(ExprId id) const {
  while (node(id).kind == ExprKind::kCollate) id = node(id).left;
  const sql::BoundExpr& b = bound(id);
  return b.ref == sql::Ref::kRowid || (b.ref == sql::Ref::kColumn && b.column >= 0);
}

bool WhereTerms::is_equality(ExprId id) const {
  const Expr& e = node(id);
  const bool eq = (e.kind == ExprKind::kBinary && e.op == Tk::kEq) || (e.kind == ExprKind::kIs && !bound(id).truth);
  return eq && (is_column_ref(e.left) || is_column_ref(e.right));
}

bool WhereTerms::refers_to_table(ExprId root) const {
  std::vector<ExprId> todo{root};
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const sql::BoundExpr& b = bound(id);
    if (b.ref == sql::Ref::kColumn || b.ref == sql::Ref::kRowid) return true;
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

Tk WhereTerms::mirrored(Tk op) {
  switch (op) {
    case Tk::kLt: return Tk::kGt;
    case Tk::kLe: return Tk::kGe;
    case Tk::kGt: return Tk::kLt;
    case Tk::kGe: return Tk::kLe;
    default: return op;
  }
}

void WhereTerms::column_terms(ExprId id, std::vector<ColumnTerm>* plain, std::vector<ColumnTerm>* virtual_terms) const {
  const Expr& e = node(id);
  const sql::BoundExpr& b = bound(id);
  const bool is = e.kind == ExprKind::kIs && !b.truth;
  if (is || (e.kind == ExprKind::kBinary &&
             (e.op == Tk::kEq || e.op == Tk::kLt || e.op == Tk::kLe || e.op == Tk::kGt || e.op == Tk::kGe))) {
    ColumnTerm t;
    t.op = is ? Tk::kEq : e.op;
    t.is = is;
    t.comparison = b.comparison;
    // The rowid is kRowidColumn: an index's trailing key column.
    const int left = is_rowid(e.left) ? kRowidColumn : column_of(e.left);
    const int right = is_rowid(e.right) ? kRowidColumn : column_of(e.right);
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
  const int in_column = e.kind == ExprKind::kIn ? (is_rowid(e.left) ? kRowidColumn : column_of(e.left)) : kNoColumn;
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
    const int left = is_rowid(e.left) ? kRowidColumn : column_of(e.left);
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

}  // namespace exec
}  // namespace sqlio
