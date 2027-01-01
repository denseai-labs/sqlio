#ifndef SQLIO_API_FILE_CHECK_H
#define SQLIO_API_FILE_CHECK_H

// A compatibility check of a database file (roadmap M6-6b): what sqlio can
// do with a file SQLite wrote, and why not more, without writing anything.
// It asks the engine the same questions its statements ask
// (Database::file_blockers for the file, bind_table for each table), so the
// report cannot drift from what opening and writing do. It is read through
// `PRAGMA sqlio_compatibility` (pragma.h), so every binding has it over the
// C ABI (ADR-0004), and printed by `python -m sqlio --check FILE`.

#include "core/result.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace sqlio {
namespace api {

enum class Access : std::uint8_t {
  kWritable,    // read and written
  kLimited,     // read and written, but some statements or rows refused (the reason says which)
  kReadOnly,    // read; INSERT, UPDATE and DELETE refused
  kUnreadable,  // every statement on it refused
};

struct ObjectCheck {
  std::string type;  // "table", "index", "view", "trigger"
  std::string name;
  Access access = Access::kWritable;  // a view: kUnreadable; an index or trigger: kReadOnly (it blocks writing)
  std::vector<std::string> reasons;   // what is refused, and why; empty when nothing is
  std::string reason;                 // the reasons, separated by "; "
  std::string lifted_by;              // the roadmap tasks that lift them, or why none does, each once
};

struct FileCheck {
  bool writable = false;  // the file may be written (whatever sqlio's opening mode)
  std::vector<std::string> header_reasons;  // the header's reasons it cannot be written, if any
  std::string header;                       // those, separated by "; "
  std::vector<ObjectCheck> objects;  // tables first, in the schema's order, then what blocks writing
};

// The check of `db`'s file, its tables as `txn` sees them.
Result<FileCheck> check_database(Database& db, Transaction& txn);

// The task of the roadmap that lifts a refusal, from the fixed start of the
// engine's reason (docs/roadmap.md); empty if none is known.
std::string lifted_by(const std::string& reason);

// The tasks of several reasons, each once, separated by "; ". Each reason
// is matched alone, so an object name holding "; " changes nothing.
std::string lifted_by(const std::vector<std::string>& reasons);

}  // namespace api
}  // namespace sqlio

#endif  // SQLIO_API_FILE_CHECK_H
