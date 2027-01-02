#ifndef SQLIO_EXEC_PLANNER_H
#define SQLIO_EXEC_PLANNER_H

// The access path of a statement's table (roadmap M4-7; docs/sql/spec.md
// §5): the rows a WHERE can match, from its terms (joined by AND) that
// compare the rowid (under any COLLATE) with a constant or a parameter: =,
// IS, <, <=, >, >= and BETWEEN, under SQLite's comparison rules (NUMERIC affinity; a NULL
// matches nothing, a text or BLOB is above every integer, a REAL bounds
// the integers on its side). Any other WHERE reads every row. The range
// holds at least the matching rows: the executor still evaluates the
// whole WHERE on each, and reads (and so validates, ADR-0001) only the
// range.

#include "exec/evaluator.h"
#include "sql/ast.h"
#include "sql/binder.h"
#include "storage/key_range.h"
#include "storage/schema.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace sqlio {
namespace exec {

// A range bound evaluated when the scan reaches it, not at planning
// (M6-5c-2): `column op value`, under the comparison's affinity.
struct DeferredBound {
  sql::ExprId value = sql::kNoExpr;
  sql::Tk op = sql::Tk::kEq;
  sql::Comparison comparison;
};

// An index path (M6-5c-1; ADR-0011 "Reads"): the key ranges of one index
// that hold every row the WHERE can match (maybe more), in key order and
// disjoint. The rows are read in index order: each range a scan of the
// index table, each entry's row a point read of the table.
struct IndexAccess {
  int position = -1;  // in the table's indexes (PlanTable::indexes); -1: none
  std::vector<KeyRange> ranges;
  // At most one row (SQLite's WHERE_ONEROW for an index).
  bool one_row = false;
  // The index holds every column the statement reads: its entries are the
  // rows, the table not read.
  bool covering = false;
  // When set, the ranges have no end yet (M6-5c-2): SQLite evaluates a
  // range's end bound only after its seek found an entry. The scanner
  // applies it (apply_end_bound) once the index has an entry at or after
  // the first range's start. `prefixes` are the ranges' equality values,
  // `key` the index's key columns, to build each end.
  std::optional<DeferredBound> end;
  std::vector<std::vector<Value>> prefixes;
  std::vector<sqlite_format::KeyColumn> key;
};

struct Access {
  bool empty = false;  // no row can match
  // A rowid = or IS term chose it: at most one row (SQLite's WHERE_ONEROW),
  // whatever else narrowed it.
  bool one_row = false;
  std::int64_t low = std::numeric_limits<std::int64_t>::min();
  std::int64_t high = std::numeric_limits<std::int64_t>::max();
  IndexAccess index;
  // The rowid loop's range bounds, applied by the scanner (M6-5c-2,
  // apply_rowid_bound): the one the seek starts from first (the lower, or
  // the upper in reverse), the other only when the seek found a row, as
  // SQLite codes its IPK range; each narrows low and high, or makes the
  // access empty.
  std::optional<DeferredBound> rowid_lower;
  std::optional<DeferredBound> rowid_upper;
  bool uses_index() const noexcept { return index.position >= 0; }
  bool all() const noexcept {
    return !empty && !uses_index() && !rowid_lower && !rowid_upper &&
           low == std::numeric_limits<std::int64_t>::min() && high == std::numeric_limits<std::int64_t>::max();
  }
};

// What the planner may use of the statement's table for an index path
// (M6-5c-1): its columns (affinities), its indexes in the order of the
// file's schema (SQLite tries them newest first, as its index list holds
// them, and keeps the first of equal cost), and NOT INDEXED.
struct PlanTable {
  const sql::BindTable* table = nullptr;
  std::vector<const IndexDefinition*> indexes;
  bool not_indexed = false;
  // The columns the statement reads (the rowid and its alias aside), for a
  // covering index; and whether it writes the rows it reads (UPDATE,
  // DELETE: SQLite then wants one pass, WHERE_ONEPASS_DESIRED).
  std::vector<bool> used;
  bool writes = false;
  // Reading the table in rowid order already gives the ORDER BY's order
  // (scan_order): SQLite then keeps the table over a covering index, whose
  // order would need a sort.
  bool rowid_order_sorts = false;
};

// The rowids `where` can match (all of them without a WHERE), as SQLite
// sets its loop up before the first row: the terms with no column (joined
// by AND) are tested first, and one not true matches nothing; then the
// chosen loop's values are evaluated (a rowid loop's range bounds and an
// index range's end are left to the scanner, DeferredBound). Their errors
// are the statement's, whether or not the table has rows. The pieces:
// where_terms (the WHERE's terms), loop_planner (the loop SQLite keeps),
// planner (the access of that loop).
//
// With `table` (M6-5c-1), an index may answer the WHERE instead, as SQLite's
// planner chooses one without ANALYZE in the common cases (the differences
// are in docs/sql/spec.md §5):
// - a term is used for an index column only as SQLite allows it
//   (sqlite3IndexAffinityOk: the comparison's affinity is none, TEXT on a
//   TEXT column, or numeric on a numeric one; and its collation is the
//   index column's): `col = v`, `col IS v`, `col IN (v, ...)` for leading
//   columns, then `<`, `<=`, `>`, `>=`, BETWEEN for the next one;
// - the path is the cheapest by SQLite's cost model without ANALYZE
//   (whereLoopAddBtree, whereLoopAddBtreeIndex): a table of 2^20 rows, a
//   seek of estLog; each equality leaving sqlite3DefaultRowEst's rows (10,
//   9, 8, ..., one for a UNIQUE index's last column, twice as many for IS
//   NULL), an IN list its values more, a range a quarter (a closed one a
//   sixteenth); an index's cost from its rows and its row width against
//   the table's (szIdxRow, szTabRow from the declared types), plus the
//   table's rows unless it covers the statement; the rowid's equality, IN,
//   range or full scan costed alike; a covering index read in full for a
//   SELECT; of equal cost the rowid, then the newest index (SQLite's index
//   list). When the rowid order gives the ORDER BY, an index is taken only
//   for an equality (the sort SQLite would weigh is M6-5c-2);
// - only the chosen path's bounds are evaluated before the first row (an
//   index's equality values column by column, then its range's), as
//   SQLite codes its loop; the others are tested on each row with the rest
//   of the WHERE. The ranges hold at least the matching rows.
Result<Access> plan_access(const sql::Statement& statement, const sql::BoundStatement& bound,
                           const std::vector<sql::ResultItem>* results, sql::ExprId where, Evaluator& evaluator,
                           const PlanTable* table = nullptr);

// Evaluates `access->end` and gives each range its end, dropping those
// left empty (all of them for a NULL end); the end is then cleared.
Status apply_end_bound(Evaluator& evaluator, IndexAccess* access);

// Evaluates a rowid bound and narrows `access` by it.
Status apply_rowid_bound(Evaluator& evaluator, const DeferredBound& bound, Access* access);

// Whether reading the table in rowid order (`access`) already gives the
// rows in ORDER BY order, as SQLite's wherePathSatisfiesOrderBy decides it
// for one table read through its rowid, so that no sort is needed (and a
// LIMIT stops the reading): kAscending or kDescending (the table read
// backwards), else kNone.
// - A read through a rowid = or IS term (Access::one_row) is ordered
//   whatever the ORDER BY; a range that holds one rowid is not.
// - An ORDER BY term that is a column held by a WHERE term (joined by AND)
//   `column = constant`, `column IS constant` (either side) or `column IS
//   NULL` is satisfied: for = and IS, the first such term of the column
//   must compare with the term's collation, and its constant have no
//   affinity or the column's.
// - The first other term must be the rowid (a rowid name or the INTEGER
//   PRIMARY KEY, through an alias or a result number too, a column `*`
//   gave included, under any COLLATE and NULLS): its direction is the
//   order; every term after it is satisfied. No other term left:
//   kAscending.
// A WHERE side under COLLATE still names its column (exprAnalyze skips
// COLLATE); the comparison's collation is what is checked.
enum class ScanOrder { kNone, kAscending, kDescending };
ScanOrder scan_order(const sql::Statement& statement, const sql::BoundStatement& bound,
                     const sql::BindTable& table, const std::vector<sql::ResultItem>& results, sql::ExprId where,
                     const std::vector<sql::OrderItem>& order_by, const Access& access);

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_PLANNER_H
