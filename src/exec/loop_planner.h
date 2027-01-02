#ifndef SQLIO_EXEC_LOOP_PLANNER_H
#define SQLIO_EXEC_LOOP_PLANNER_H

// The loop SQLite 3.55.0 chooses for one table without ANALYZE (M6-5c-1;
// docs/sql/spec.md §5): whereShortCut, then the loops whereLoopAddBtree and
// whereLoopAddBtreeIndex add, as whereLoopInsert keeps them, with SQLite's
// cost model. Shapes and costs only: no value is evaluated here.

#include "exec/planner.h"
#include "exec/where_terms.h"
#include "storage/schema.h"

#include <cstddef>
#include <vector>

namespace sqlio {
namespace exec {

// One way to read the table (SQLite's WhereLoop): through an index, or
// through the rowid (its IPK loops).
struct WhereLoop {
  int position = -1;  // in PlanTable::indexes; -1: the rowid
  // The equalities on the leading key columns (=, IS, IS NULL, IN), one
  // per column; for the rowid its = or IN term.
  std::vector<const ColumnTerm*> eq;
  const ColumnTerm* lower = nullptr;  // on the next column (the rowid's)
  const ColumnTerm* upper = nullptr;
  std::size_t n_eq = 0;
  bool one_row = false;    // WHERE_ONEROW
  bool full_scan = false;  // a covering index read in full (no term)
  bool covering = false;   // WHERE_IDX_ONLY
  int cost = 0;            // rRun (LogEst)
  int rows = 0;            // nOut (LogEst)

  bool rowid() const noexcept { return position < 0; }
  // The terms it uses (SQLite's aLTerm), for whereLoopAdjustCost.
  std::vector<const ColumnTerm*> terms() const;
};

// Whether `index` holds every column the statement reads (the rowid and
// its alias aside): no read of the table needed (WHERE_IDX_ONLY).
bool covers(const PlanTable& table, const IndexDefinition& index);

class LoopPlanner {
 public:
  // `where` must stay analyzed, unchanged, while the loops chosen are used.
  LoopPlanner(const WhereTerms& where, const PlanTable& table) : where_(where), table_(table) {}

  // The loop SQLite keeps. First whereShortCut's: a rowid = or IS, else the
  // first UNIQUE index (newest first) of at most three key columns each
  // with an = (or IS, when every key column is NOT NULL), the first such
  // term of each column in the WHERE's order. Else, in SQLite's order, the
  // rowid's loops (its full scan at rSize + 16, each IN list, each lower
  // bound and with it each upper one, each upper bound), then each index
  // newest first (as its index list holds them): its full scan when it
  // covers the statement (a SELECT only, at rSize + 1 + 15 * szIdx /
  // szTab), then depth first a loop for each equality prefix (=, IS, IS
  // NULL, IN: an IN adding LogEst of its values to the rows and the cost)
  // and at each depth the ranges (a lower bound, then with an upper one, or
  // an upper one alone), past the key columns on the rowid the index ends
  // with (not for a PRIMARY KEY's index). An index loop costs
  // LogEstAdd(43, nOut + 1 + 15 * szIdx / szTab), plus nOut + 16 unless the
  // index covers; a rowid loop LogEstAdd(43, nOut + 16). On insertion a
  // loop is adjusted against the loops kept (whereLoopAdjustCost), then
  // dropped if one kept is no costlier in both cost and rows, or it
  // replaces every one it is no costlier than (whereLoopFindLesser); at
  // most 21000 are tried (SQLite's plan limit). The cheapest kept wins, of
  // equal cost the fewer rows, then the first. When the rowid order gives
  // the ORDER BY (PlanTable::rowid_order_sorts), an index only with an
  // equality.
  WhereLoop choose() const;

 private:
  bool shortcut(WhereLoop* loop) const;
  int width_ratio(const IndexDefinition& index) const;
  bool not_null_key(const IndexDefinition& index) const;

  const WhereTerms& where_;
  const PlanTable& table_;
};

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_LOOP_PLANNER_H
