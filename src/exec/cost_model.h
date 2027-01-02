#ifndef SQLIO_EXEC_COST_MODEL_H
#define SQLIO_EXEC_COST_MODEL_H

// SQLite 3.55.0's estimates without ANALYZE (M6-5c-1, M6-5c-2), in LogEst
// units (ten times log2), shared by the loop and the order planners.

#include "sql/value.h"

#include <cstdint>

namespace sqlio {
namespace exec {

// rSize: a table of 2^20 rows (nRowLogEst 200).
constexpr int kRowEstimate = 200;

// estLog: the LogEst of a LogEst, less 33 (0 up to 10).
inline int est_log(int n) { return n <= 10 ? 0 : sql::log_estimate(static_cast<std::uint64_t>(n)) - 33; }

// A seek's cost: estLog(rSize), 43.
inline int seek_cost() { return est_log(kRowEstimate); }

}  // namespace exec
}  // namespace sqlio

#endif  // SQLIO_EXEC_COST_MODEL_H
