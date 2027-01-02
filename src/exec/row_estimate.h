#ifndef SQLIO_EXEC_ROW_ESTIMATE_H
#define SQLIO_EXEC_ROW_ESTIMATE_H

// The rows a loop is estimated to leave once the WHERE's other terms are
// tested (SQLite 3.55.0's whereLoopOutputAdjust, M6-5c-2), and the integer
// values SQLite reads from a statement when it plans (sqlite3ExprIsInteger).
// Estimates only: nothing of the statement is evaluated but a bound
// parameter's value.

#include "exec/evaluator.h"
#include "exec/where_terms.h"
#include "sql/ast.h"

#include <cstdint>
#include <optional>

namespace sqlio {
namespace exec {

struct WhereLoop;

// The value of `id` as SQLite's sqlite3ExprIsInteger sees it when it plans:
// an integer literal that fits in 32 bits, under unary + and -; or, with
// `bound_parameters`, a parameter bound to an INTEGER from 0 to 2^31-1.
std::optional<std::int64_t> sqlite_small_integer(const sql::Statement& statement, sql::ExprId id,
                                                 Evaluator* bound_parameters);

// whereLoopOutputAdjust, which SQLite applies to one table's loops only
// with an ORDER BY.
class RowEstimate {
 public:
  // `where` analyzed for the statement's table; `evaluator` reads bound
  // parameters. Both must outlive it.
  RowEstimate(const WhereTerms& where, const sql::Statement& statement, Evaluator& evaluator)
      : where_(where), st_(statement), evaluator_(evaluator) {}

  // `loop`'s rows lowered for each WHERE term on the table it does not use:
  // one each; at most rSize less 10 (an = or IS with an integer from -1 to
  // 1) or 20 (another = or IS); twice a LIKE pattern's length for a LIKE.
  int adjusted_rows(const WhereLoop& loop) const;

 private:
  int like_pattern_length(sql::ExprId pattern) const;

  const WhereTerms& where_;
  const sql::Statement& st_;
  Evaluator& evaluator_;
};

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_ROW_ESTIMATE_H
