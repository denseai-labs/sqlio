#ifndef SQLIO_SQL_BINDER_H
#define SQLIO_SQL_BINDER_H

// The binder of the M4 SQL subset (docs/sql/spec.md §2, §5, §6; ADR-0003;
// roadmap M4-6): resolves the names of a parsed statement as SQLite
// 3.55.0's resolve.c does and gives each expression the affinity and
// collation SQLite's expr.c gives it, so that the executor (M4-7)
// evaluates a statement without looking anything up again.
//
// - Names (lookupName): a column of the statement's table (t.col and
//   main.t.col too, through the table's alias if it has one), then the
//   rowid (rowid, oid, _rowid_, unless a column has the name), then, in
//   WHERE and ORDER BY, an alias of the result, then an unquoted TRUE or
//   FALSE. The INTEGER PRIMARY KEY binds as the rowid. Double-quoted names
//   are only names (SQLITE_DQS=0).
// - Types: sqlite3ExprAffinity, sqlite3ExprCollSeq and, for comparisons,
//   sqlite3CompareAffinity and sqlite3BinaryCompareCollSeq.
// - SELECT: `*` and `t.*` expanded, result names as generateColumnNames
//   gives them, ORDER BY terms that name a result alias or number
//   (resolveOrderGroupBy), LIMIT and OFFSET without names.
// - INSERT: which value goes to which column and to the rowid (the last
//   of several places for the rowid); UPDATE: the columns its SET changes.
//
// Errors are SQLite's classes with fixed texts (NFR-SEC-03): kError for
// what SQLite refuses (no such table or column, wrong number of
// arguments, an ORDER BY term out of range, mismatched value counts, a
// write to sqlite_schema), kUnsupported outside the subset (a temp table,
// a collation other than BINARY, NOCASE and RTRIM, a table the caller
// says cannot be used or written).
//
// The binder names no table itself: TableLookup gives the definition of a
// name, read by the caller in its transaction (D22), so the binder depends
// on neither the catalog nor the transaction layer.

#include "core/result.h"
#include "core/status.h"
#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "sql/ast.h"
#include "sql/user_functions.h"
#include "sql/value.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sqlio {
namespace sql {

// A column of a table as the binder needs it.
struct BindColumn {
  std::string name;
  Affinity affinity = Affinity::kBlob;
  std::string collation = "BINARY";  // as declared; BINARY, NOCASE or RTRIM in any case
  bool has_default = false;          // DEFAULT (its expression: TableConstraints::defaults)
  bool not_null = false;             // NOT NULL (ignored on the INTEGER PRIMARY KEY, as in SQLite)
  int size_estimate = 1;             // SQLite's szEst (size_estimate_of_type), for the planner (M6-5c-1)
};

struct TableConstraints;

// A table as the binder needs it.
struct BindTable {
  std::string name;  // as stored (sqlite_master for the schema table)
  std::vector<BindColumn> columns;
  std::int32_t rowid_alias = -1;  // the INTEGER PRIMARY KEY's column, or -1
  bool autoincrement = false;     // AUTOINCREMENT: FULL at once when the largest rowid is taken
  bool schema_table = false;      // sqlite_schema: read only, and named as both
  Status unusable;                // not OK: every statement on it fails so
  Status unwritable;              // not OK: INSERT and UPDATE fail so
  Status read_only;               // not OK: INSERT, UPDATE and DELETE fail so
  // Its CHECK and DEFAULT expressions (M6-4); null if it has neither.
  std::shared_ptr<const TableConstraints> constraints;
};

// The definition of a table name (schema already checked), or nothing if
// there is no such table.
using TableLookup = std::function<Result<std::optional<BindTable>>(const std::string& name)>;

struct BindLimits {
  std::int32_t max_columns = 2000;  // SQLITE_LIMIT_COLUMN: result columns and ORDER BY terms
};

// What a name means.
enum class Ref : std::uint8_t {
  kNone,    // not a name
  kColumn,  // `column` of the table
  kRowid,   // the rowid (`column`: the INTEGER PRIMARY KEY's column, or -1)
  kAlias,   // the result column `result` (its expression stands here)
  kTrue,    // TRUE
  kFalse,   // FALSE
};

enum class Function : std::uint8_t {
  kNone,
  kAbs,
  kCoalesce,
  kIfnull,
  kLength,
  kLike,
  kLower,
  kNullif,
  kRound,
  kSubstr,
  kTypeof,
  kUpper,
  kQuote,              // M6-2
  kCompileoptionUsed,  // sqlite_compileoption_used, M6-2
  kCurrentDate,        // CURRENT_DATE, M6-4
  kCurrentTime,        // CURRENT_TIME
  kCurrentTimestamp,   // CURRENT_TIMESTAMP
  kUser,               // a function the connection registered (BoundExpr::user)
};

// How two values compare: the affinity applied and the collation.
struct Comparison {
  Affinity affinity = Affinity::kNone;
  Collation collation = Collation::kBinary;
};

// What the binder knows of an expression node (parallel to Statement::exprs).
struct BoundExpr {
  Ref ref = Ref::kNone;
  std::int32_t column = -1;
  std::int32_t result = -1;
  Function function = Function::kNone;
  Affinity affinity = Affinity::kNone;  // sqlite3ExprAffinity
  std::optional<Collation> collation;   // sqlite3ExprCollSeq: none if it has none
  // =, <>, <, <=, >, >=, IS, IS NOT: how its operands compare. IN: how the
  // left operand compares with each element (its affinity, or BLOB, and
  // its collation, whatever the elements'). nullif: its collation
  // (sqlite3ExprCollSeq of its first argument that has one). An IN of more
  // than two constants is a lookup in SQLite, whose values take the
  // affinity with REAL as NUMERIC (sqlite3CodeRhsOfIN): the executor's.
  Comparison comparison;
  // x IS [NOT] TRUE/FALSE (SQLite's TK_TRUTH): the right operand, under
  // COLLATE, is a TRUE or FALSE (or an alias of one), so x is tested for
  // truth (`truth_value`) instead of compared: 2 IS TRUE is 1, 2 IS 1 is 0.
  bool truth = false;
  bool truth_value = false;
  // BETWEEN: low then high; CASE x: each WHEN. Each is the comparison of
  // the left operand (or x) with it, as SQLite codes it.
  std::vector<Comparison> elements;
  // kUser: the definition the call binds to (kept alive by the statement).
  std::shared_ptr<const FunctionDef> user;
};

// A column of a SELECT's result.
struct ResultItem {
  ExprId expr = kNoExpr;  // the expression; kNoExpr for a column `*` gave
  std::int32_t column = -1;  // the column `*` gave
  std::string name;          // sqlite3_column_name
};

struct OrderItem {
  ExprId expr = kNoExpr;      // the term's expression, when it names no result column
  std::int32_t result = -1;   // the result column it sorts by (an alias or a number)
  Collation collation = Collation::kBinary;
  SortOrder order = SortOrder::kUndefined;
  NullsOrder nulls = NullsOrder::kUndefined;
};

struct BoundSelect {
  std::optional<BindTable> table;
  bool not_indexed = false;  // FROM t NOT INDEXED: no index path (M6-5c-1)
  std::vector<ResultItem> results;
  ExprId where = kNoExpr;
  std::vector<OrderItem> order_by;
  ExprId limit = kNoExpr;
  ExprId offset = kNoExpr;
};

struct BoundInsert {
  BindTable table;
  // For each column of the table: the index of its value in a row of
  // values (or in the SELECT's result), or -1 for NULL.
  std::vector<std::int32_t> column_values;
  std::int32_t rowid_value = -1;  // the index of the rowid's value, or -1 for a new rowid
  BoundSelect select;             // INSERT ... SELECT
};

struct BoundUpdate {
  BindTable table;
  bool not_indexed = false;
  std::vector<ExprId> column_values;  // for each column: its new value, or kNoExpr
  ExprId rowid_value = kNoExpr;       // SET of the rowid (or the INTEGER PRIMARY KEY)
  ExprId where = kNoExpr;
};

struct BoundDelete {
  BindTable table;
  bool not_indexed = false;
  ExprId where = kNoExpr;
};

struct BoundStatement {
  StatementKind kind = StatementKind::kSelect;
  std::vector<BoundExpr> exprs;  // parallel to the statement's
  std::int32_t parameter_count = 0;
  BoundSelect select;
  BoundInsert insert;
  BoundUpdate update;
  BoundDelete del;
};

// The CHECK and DEFAULT expressions of a table (M6-4), each parsed from the
// table's CREATE TABLE text on its own (as `SELECT expr`) and bound as
// SQLite resolves it (sqlite3ResolveSelfReference with NC_IsCheck; a
// DEFAULT as sqlite3AddDefaultValue checks it), so that one expression
// outside the subset refuses only what needs it.
struct TableConstraints {
  struct Program {
    Statement statement;
    BoundStatement bound;   // parallel to statement.exprs
    ExprId root = kNoExpr;  // the expression
  };
  std::vector<Program> programs;
  struct Check {
    std::size_t program = 0;
    std::vector<bool> columns;  // the columns it reads (the INTEGER PRIMARY KEY counts as the rowid)
    bool rowid = false;         // it reads the rowid
  };
  // In the order SQLite tests them (Table.pCheck): each column's in the
  // order written, then the table's. Not OK: the first CHECK that cannot
  // be evaluated, and the table is not written.
  std::vector<Check> checks;
  Status checks_status;
  // For each column: its DEFAULT's program, or -1; and, not OK, why its
  // DEFAULT cannot be evaluated: an INSERT that leaves the column out is
  // refused so (never for the INTEGER PRIMARY KEY, whose DEFAULT SQLite
  // never evaluates).
  std::vector<std::int32_t> defaults;
  std::vector<Status> default_status;
  // For each column: the value rows written before it was added (ALTER
  // TABLE ADD COLUMN) read, as sqlite3ColumnDefault computes it
  // (sqlite3ValueFromExpr with the column's affinity); NULL without a
  // DEFAULT or for a DEFAULT of a shape that gives no value.
  std::vector<sqlite_format::Value> stored_defaults;
  // The functions the expressions call, lower case: a statement of a
  // connection that defines or removed one of them is refused, since the
  // programs are bound to the built-in functions.
  std::vector<std::string> functions;
};

// A DEFAULT that is not constant: the only DEFAULT error SQLite gives while
// it creates a table (sqlite3AddDefaultValue); others come from an INSERT
// that leaves the column out.
inline constexpr Status kDefaultNotConstant(StatusCode::kError, "default value of column is not constant");

// The constraints of `table` from its CREATE TABLE text `sql`, which SQLite
// may have written (anything ParseMode::kSchema reads). Each expression's
// error is kept with it (SQLite's at CREATE TABLE: a DEFAULT that is not
// constant, a CHECK with a parameter or an unknown column, ERROR;
// UNSUPPORTED outside the subset); the result fails only if `sql` is not a
// CREATE TABLE.
Result<std::shared_ptr<const TableConstraints>> bind_table_constraints(std::string_view sql, const BindTable& table);

// Binds `statement`, parsed from `sql`. BEGIN, COMMIT, ROLLBACK, CREATE
// TABLE and DROP TABLE have nothing to bind (OK, only the kind is set).
// Whether SQLite has a built-in function of that name (ASCII
// case-insensitive) registered with exactly that many arguments, among
// those sqlio implements (coalesce, registered for any count from 2, is
// not): what sqlite3FindFunction finds when the connection has none.
bool is_builtin_function(std::string_view name, int arguments);

// Whether `name` is a collation SQLite has built in (BINARY, NOCASE, RTRIM;
// ASCII letters in any case).
bool is_builtin_collation(std::string_view name);

// `functions`: the connection's own functions, looked up before the
// built-in ones (sqlite3FindFunction); none if null.
Result<BoundStatement> bind_statement(const Statement& statement, std::string_view sql, const TableLookup& lookup,
                                      const BindLimits& limits = BindLimits{},
                                      const FunctionRegistry* functions = nullptr);

}  // namespace sql
}  // namespace sqlio

#endif  // SQLIO_SQL_BINDER_H
