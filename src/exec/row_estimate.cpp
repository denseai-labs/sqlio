#include "exec/row_estimate.h"

#include "exec/cost_model.h"
#include "exec/loop_planner.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sqlio {
namespace exec {
namespace {

using sql::Expr;
using sql::ExprId;
using sql::ExprKind;
using sql::Tk;

// An integer literal's value when it fits in 32 bits (SQLite's EP_IntValue).
std::optional<std::int64_t> small_literal(const std::string& text) {
  std::int64_t v = 0;
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    for (std::size_t i = 2; i < text.size(); ++i) {
      const char c = text[i];
      const int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
      if (d < 0) return std::nullopt;
      v = v * 16 + d;
      if (v > 0x7fffffff) return std::nullopt;
    }
    return v;
  }
  if (text.empty()) return std::nullopt;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    v = v * 10 + (c - '0');
    if (v > 0x7fffffff) return std::nullopt;
  }
  return v;
}

}  // namespace

std::optional<std::int64_t> sqlite_small_integer(const sql::Statement& st, ExprId id, Evaluator* bound_parameters) {
  std::int64_t sign = 1;
  for (;;) {
    const Expr& e = st.exprs[static_cast<std::size_t>(id)];
    if (e.kind == ExprKind::kInteger) {
      const std::optional<std::int64_t> v = small_literal(e.text);
      if (!v) return std::nullopt;
      return *v * sign;
    }
    if (e.kind == ExprKind::kUnary && (e.op == Tk::kPlus || e.op == Tk::kMinus)) {
      if (e.op == Tk::kMinus) sign = -sign;
      id = e.left;
      bound_parameters = nullptr;  // under a sign, a literal only
      continue;
    }
    if (e.kind == ExprKind::kVariable && bound_parameters != nullptr) {
      Result<Value> v = bound_parameters->evaluate(id, nullptr);
      if (!v.ok() || v.value().type != Value::Type::kInteger) return std::nullopt;
      if (v.value().integer < 0 || v.value().integer > 0x7fffffff) return std::nullopt;
      return v.value().integer;
    }
    return std::nullopt;
  }
}

int RowEstimate::like_pattern_length(ExprId root) const {
  int longest = 0;
  std::vector<ExprId> todo{root};
  while (!todo.empty()) {
    const ExprId id = todo.back();
    todo.pop_back();
    const Expr& e = where_.node(id);
    if (e.kind == ExprKind::kString) {
      int size = 0;
      for (const char c : e.text) {  // as far as a NUL, as SQLite reads its token
        if (c == '\0') break;
        size += c != '%' && c != '_' ? 1 : 0;
      }
      longest = std::max(longest, size);
    }
    for (const ExprId item : e.list) todo.push_back(item);
    if (e.left != sql::kNoExpr) todo.push_back(e.left);
    if (e.right != sql::kNoExpr) todo.push_back(e.right);
  }
  return longest;
}

int RowEstimate::adjusted_rows(const WhereLoop& loop) const {
  std::set<ExprId> used;
  for (const ColumnTerm* t : loop.terms()) used.insert(t->source);
  int rows = loop.rows;
  int reduce = 0;
  for (const ExprId id : where_.conjuncts()) {
    if (used.count(id) != 0 || !where_.refers_to_table(id)) continue;
    --rows;  // truthProb 1: one less
    const Expr& e = where_.node(id);
    if (where_.is_equality(id)) {
      // exprCommute puts the column on the left: the value is the other side.
      const ExprId value = where_.is_column_ref(e.left) ? e.right : e.left;
      const std::optional<std::int64_t> k = sqlite_small_integer(st_, value, &evaluator_);
      reduce = std::max(reduce, k && *k >= -1 && *k <= 1 ? 10 : 20);
    } else if (e.kind == ExprKind::kLike && where_.bound(id).function == sql::Function::kLike && e.list.size() >= 2) {
      rows -= 2 * like_pattern_length(e.list[0]);
    }
  }
  return std::min(rows, kRowEstimate - reduce);
}

}  // namespace exec
}  // namespace sqlio
