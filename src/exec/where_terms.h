#ifndef SQLIO_EXEC_WHERE_TERMS_H
#define SQLIO_EXEC_WHERE_TERMS_H

// The WHERE of a statement on one table as SQLite's exprAnalyze sees it
// (M6-5c-1; docs/sql/spec.md §5): the terms joined by AND that compare a
// column or the rowid with a value usable before the row is read, as the
// planner may use them for an index or the rowid. Analysis only: nothing is
// evaluated here.

#include "exec/planner.h"
#include "sql/ast.h"
#include "sql/binder.h"
#include "storage/schema.h"

#include <cstddef>
#include <optional>
#include <vector>

namespace sqlio {
namespace exec {

// The column of a term on the rowid (as IndexDefinition::columns names the
// rowid and its alias), and of no column.
constexpr int kRowidColumn = -1;
constexpr int kNoColumn = -2;

// A term usable for one column of an index, or the rowid: `column op
// value(s)`, the column on the left.
struct ColumnTerm {
  int column = kNoColumn;         // a table column, or kRowidColumn
  sql::Tk op = sql::Tk::kEq;      // kEq (=, IS, IS NULL), kIn, kLt, kLe, kGt, kGe
  bool is = false;                // IS: a NULL value matches NULLs
  std::vector<sql::ExprId> values;  // one, or an IN list's; none for IS NULL
  sql::Comparison comparison;
  bool is_null = false;           // x IS NULL (ISNULL): the NULL key, whatever the affinity
  sql::ExprId source = sql::kNoExpr;  // the WHERE term it comes from (BETWEEN's for its virtual ones)
};

class WhereTerms {
 public:
  // `results`: the SELECT's result columns, for aliases (may be null);
  // `table`: the statement's table (may be null: no column term then).
  WhereTerms(const sql::Statement& statement, const sql::BoundStatement& bound,
             const std::vector<sql::ResultItem>* results, const PlanTable* table)
      : st_(statement), b_(bound), results_(results), table_(table) {}

  // The column terms of `where_terms` (the WHERE's terms joined by AND, in
  // order), BETWEEN's virtual ones after all the others (exprAnalyze
  // appends them). References into terms() stay valid until the next call.
  void analyze(const std::vector<sql::ExprId>& where_terms);
  const std::vector<ColumnTerm>& terms() const noexcept { return terms_; }
  // The WHERE's terms given to analyze(), in order.
  const std::vector<sql::ExprId>& conjuncts() const noexcept { return conjuncts_; }
  const PlanTable* table() const noexcept { return table_; }
  const std::vector<sql::ResultItem>* results() const noexcept { return results_; }

  // sqlite3IndexAffinityOk and the index column's collation, for `term` on
  // key position `i` of `index`: IS NULL fits any column, the rowid any
  // term (whereScanInit sets no affinity or collation for XN_ROWID).
  bool fits(const ColumnTerm& term, const IndexDefinition& index, std::size_t i) const;

  // The column of key position `k` as terms name it: past the key columns
  // the rowid.
  static int key_column(const IndexDefinition& index, std::size_t k) {
    return k < index.columns.size() ? index.columns[k] : kRowidColumn;
  }

  // Expression helpers.
  const sql::Expr& node(sql::ExprId id) const { return st_.exprs[static_cast<std::size_t>(id)]; }
  const sql::BoundExpr& bound(sql::ExprId id) const { return b_.exprs[static_cast<std::size_t>(id)]; }
  // The rowid, under any COLLATE (exprAnalyze: sqlite3ExprSkipCollate).
  bool is_rowid(sql::ExprId id) const;
  // No column of the row (sqlite3ExprIsConstant); a function registered
  // without SQLITE_DETERMINISTIC is not constant.
  bool is_constant(sql::ExprId id) const;
  // Whether `id` calls a function registered without SQLITE_DETERMINISTIC.
  bool calls_nondeterministic(sql::ExprId id) const;
  // A value a term may seek with: constant and deterministic.
  bool usable_value(sql::ExprId id) const { return is_constant(id) && !calls_nondeterministic(id); }
  // The node of the column or rowid `id` is, under COLLATE
  // (sqlite3ExprSkipCollate) and, with `through_aliases`, a result alias
  // (as an ORDER BY term names a result column), or kNoExpr. The one place
  // that answers which column an expression names.
  sql::ExprId column_node(sql::ExprId id, bool through_aliases) const;
  // The table column `id` names (under COLLATE), or kNoColumn.
  int column_of(sql::ExprId id) const;
  // `x ISNULL` or `x NOTNULL` of a NOT NULL column x (the INTEGER PRIMARY
  // KEY aside): the constant SQLite's resolver makes of it (resolveExprStep):
  // false and true. Nothing for another term.
  std::optional<bool> not_null_test(sql::ExprId id) const;
  // A column or the rowid (under COLLATE): exprMightBeIndexed's test.
  bool is_column_ref(sql::ExprId id) const;
  // An = or IS (not IS TRUE/FALSE) with a column or the rowid on a side:
  // SQLite's WO_EQ or WO_IS term.
  bool is_equality(sql::ExprId id) const;
  // Whether `id` refers to a column of the table or the rowid (through
  // result aliases): SQLite's prereqAll including the table.
  bool refers_to_table(sql::ExprId id) const;
  // The comparison with its sides swapped (a < b as b > a).
  static sql::Tk mirrored(sql::Tk op);

 private:
  void column_terms(sql::ExprId id, std::vector<ColumnTerm>* plain, std::vector<ColumnTerm>* virtual_terms) const;

  const sql::Statement& st_;
  const sql::BoundStatement& b_;
  const std::vector<sql::ResultItem>* results_;
  const PlanTable* table_;
  std::vector<sql::ExprId> conjuncts_;
  std::vector<ColumnTerm> terms_;
};

// No column of the row: a constant or a parameter (sqlite3ExprIsConstant).
// A function registered without SQLITE_DETERMINISTIC is not constant: a
// term calling one is evaluated for each row, as SQLite only codes
// deterministic terms once (exprIsDeterministic, whereCodeConstantTerms).
bool constant_for_scan(const sql::Statement& statement, const sql::BoundStatement& bound,
                       const std::vector<sql::ResultItem>* results, sql::ExprId root);

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_WHERE_TERMS_H
