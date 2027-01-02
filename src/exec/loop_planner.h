#ifndef SQLIO_EXEC_LOOP_PLANNER_H
#define SQLIO_EXEC_LOOP_PLANNER_H

// The loop SQLite 3.55.0 chooses for one table without ANALYZE (M6-5c-1;
// docs/sql/spec.md §5): whereShortCut, then the loops whereLoopAddBtree and
// whereLoopAddBtreeIndex add, as whereLoopInsert keeps them, with SQLite's
// cost model. Shapes and costs only: no value is evaluated here.

#include "exec/order_planner.h"
#include "exec/row_estimate.h"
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
  // iSortIdx: with an ORDER BY, the loops of the rowid and of each index
  // that might give its order are compared only among themselves
  // (whereLoopFindLesser); 0 for the others.
  int sort_index = 0;

  bool rowid() const noexcept { return position < 0; }
  // The terms it uses (SQLite's aLTerm), for whereLoopAdjustCost.
  std::vector<const ColumnTerm*> terms() const;
};

// Whether `index` holds every column the statement reads (the rowid and
// its alias aside): no read of the table needed (WHERE_IDX_ONLY).
bool covers(const PlanTable& table, const IndexDefinition& index);

// The loop chosen, and what it gives of an ORDER BY.
struct ChosenLoop {
  WhereLoop loop;
  LoopOrder order;  // satisfied: all of the ORDER BY for whereShortCut's loop
  // SQLite's bOrderedInnerLoop: no order from the loop, but one within each
  // of its IN lists' values (order.reverse is that order's direction).
  bool ordered_inner_loop = false;
};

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
  // equal cost the fewer rows, then the first.
  //
  // With an ORDER BY (`order`), as SQLite 3.55.0 weighs it (M6-5c-2): the
  // loops of the rowid and of each index that might give the order
  // (indexMightHelpWithOrderBy) are kept apart from the others (iSortIdx);
  // such an index's full scan is a loop even when it does not cover
  // (costed with a table read per row, less for the WHERE terms it
  // covers); every loop's rows are lowered for the terms it does not use
  // (whereLoopOutputAdjust). Then two passes (wherePathSolver): the
  // cheapest loop without the order, whose rows estimate the sort; if it
  // uses an equality or IN, the loops with no term are set aside
  // (whereInterstageHeuristic); then the cheapest with the sort each would
  // need (whereSortingCost, LogEstAdd with the loop's cost, plus 3), one
  // needing none a little cheaper (2 less of its unsorted cost). Ties of
  // cost, rows and unsorted cost go to the narrower index
  // (whereLoopIsNoBetter).
  // `rows`: given with an ORDER BY, the estimate each loop's rows are
  // lowered by (whereLoopOutputAdjust).
  ChosenLoop choose(const OrderPlanner* order = nullptr, const RowEstimate* rows = nullptr) const;

 private:
  bool shortcut(WhereLoop* loop) const;
  int width_ratio(const IndexDefinition& index) const;
  int index_width(const IndexDefinition& index) const;
  bool not_null_key(const IndexDefinition& index) const;
  bool covered(sql::ExprId id, const IndexDefinition& index) const;
  int lookup_cost(const IndexDefinition& index) const;
  bool no_better(const WhereLoop& candidate, const WhereLoop& baseline) const;

  const WhereTerms& where_;
  const PlanTable& table_;
};

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_LOOP_PLANNER_H
