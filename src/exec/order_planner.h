#ifndef SQLIO_EXEC_ORDER_PLANNER_H
#define SQLIO_EXEC_ORDER_PLANNER_H

// A SELECT's ORDER BY against the loops of its one table (M6-5c-2;
// docs/sql/spec.md §5), as SQLite 3.55.0 weighs it: whether a loop gives
// the order (wherePathSatisfiesOrderBy), what a sort would cost
// (whereSortingCost), which indexes might give the order
// (indexMightHelpWithOrderBy), and the rows a loop is estimated to leave
// once the WHERE's other terms are tested (whereLoopOutputAdjust, which
// SQLite applies to one table only with an ORDER BY).

#include "exec/evaluator.h"
#include "exec/where_terms.h"
#include "sql/binder.h"
#include "storage/schema.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace sqlio {
namespace exec {

struct WhereLoop;

// What the planner needs of a SELECT's ORDER BY and LIMIT.
struct OrderRequest {
  const std::vector<sql::OrderItem>* items = nullptr;  // not empty
  std::size_t result_columns = 0;                      // after `*` is expanded
  // SQLite's iLimit: the LogEst of a LIMIT it uses in its costs
  // (SF_FixedLimit, see sqlite_small_integer), else none.
  std::optional<int> limit;
};

// What a loop gives of the order.
struct LoopOrder {
  // SQLite's isOrdered: how many leading ORDER BY terms the loop's order
  // gives, all of them for no sort; -1 when it is order-distinct but some
  // term is none of its (no sort cost counted, yet sorted: SQLite's way).
  int satisfied = 0;
  bool reverse = false;  // read backwards (revMask)
  // The ORDER BY's first term not given by an equality has NULLS LAST on
  // an ascending order (or NULLS FIRST on a descending one) and the loop's
  // next column answers it: the NULL entries are read after the others
  // (WHERE_BIGNULL_SORT).
  bool nulls_apart = false;
};

// The value of `id` as SQLite's sqlite3ExprIsInteger sees it when it plans:
// an integer literal that fits in 32 bits, under unary + and -; or, with
// `bound_parameters`, a parameter bound to an INTEGER from 0 to 2^31-1.
std::optional<std::int64_t> sqlite_small_integer(const sql::Statement& statement, const sql::BoundStatement& bound,
                                                 sql::ExprId id, Evaluator* bound_parameters);

class OrderPlanner {
 public:
  // `where` analyzed for the statement's table; `evaluator` reads bound
  // parameters for whereLoopOutputAdjust's heuristic. Both must outlive it.
  OrderPlanner(const WhereTerms& where, const OrderRequest& request, const sql::Statement& statement,
               const sql::BoundStatement& bound, Evaluator& evaluator);

  std::size_t size() const noexcept { return terms_.size(); }

  // indexMightHelpWithOrderBy: an ORDER BY term is a key column of `index`
  // (null: the rowid's loops), or the rowid.
  bool might_help(const IndexDefinition* index) const;

  // wherePathSatisfiesOrderBy for one loop (`index` its index, null for the
  // rowid's). `in_as_equality`: its WHERE_ORDERBY_LIMIT re-check, where an
  // IN list counts as an equality.
  LoopOrder order_of(const WhereLoop& loop, const IndexDefinition* index, bool in_as_equality) const;

  // whereSortingCost of `rows` rows (LogEst) whose first `sorted` terms are
  // in order already.
  int sorting_cost(int rows, int sorted) const;

  // whereLoopOutputAdjust: `loop`'s rows lowered for each WHERE term on the
  // table it does not use (one each; at most rSize - 10 or - 20 for an = or
  // IS; twice a LIKE pattern's length for a LIKE).
  int adjusted_rows(const WhereLoop& loop) const;

 private:
  // An ORDER BY term.
  struct Term {
    bool is_column = false;  // a column of the table, or the rowid
    bool rowid = false;
    int column = -1;
    sql::Collation collation = sql::Collation::kBinary;
    bool descending = false;
    bool nulls_apart = false;   // KEYINFO_ORDER_BIGNULL
    bool uses_table = false;    // refers to a column or the rowid
    bool constant = false;
  };
  // The first WHERE term (joined by AND) `column = constant`, `IS` or `IS
  // NULL` (and IN for `in_as_equality`) holds term `t` constant for `loop`.
  bool held_by_where(const Term& t, const WhereLoop& loop, bool in_as_equality) const;
  Term term_of(const sql::OrderItem& item) const;
  bool refers_to_table(sql::ExprId id) const;
  int like_pattern_length(sql::ExprId pattern) const;

  const WhereTerms& where_;
  const OrderRequest& request_;
  const sql::Statement& st_;
  const sql::BoundStatement& b_;
  Evaluator& evaluator_;
  std::vector<Term> terms_;
};

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_ORDER_PLANNER_H
