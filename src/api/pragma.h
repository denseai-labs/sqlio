#ifndef SQLIO_API_PRAGMA_H
#define SQLIO_API_PRAGMA_H

// The PRAGMAs Django uses (roadmap M6-3), as SQLite 3.55.0's pragma.c runs
// them: foreign_keys and legacy_alter_table (flags of the connection),
// table_info, table_xinfo, index_list, index_info, foreign_key_list and
// foreign_key_check. Any other PRAGMA is UNSUPPORTED (SQLite ignores a name
// it does not know; sqlio refuses it rather than do nothing, FR-SQL-04),
// except sqlio's own `sqlio_compatibility` (M6-6b): a row for the file
// (type "file", name "main"), then each table and each object that keeps
// the file from being written, with its access (writable, limited,
// read-only, unreadable), the reasons and the tasks that lift them
// (file_check.h).
//
// - Only the main schema: `temp.` is UNSUPPORTED, any other "unknown
//   database" (SQLITE_ERROR), as sqlite3TwoPartName.
// - A flag is set, and read, when the statement is prepared, as SQLite
//   compiles it into the statement (PragTyp_FLAG): setting foreign_keys
//   inside a transaction is a no-op (db->autoCommit==0), legacy_alter_table
//   is set anyway. The value is read as sqlite3GetBoolean: a leading digit
//   its number, else on/yes/true or off/no/false, anything else off.
// - The table and index PRAGMAs give the schema as the transaction sees it
//   when the statement runs (SQLite re-prepares a statement whose schema
//   changed). An unknown name gives no rows; a view is UNSUPPORTED, as
//   views are (resolve_table).
// - foreign_key_check is exact for tables without foreign keys (no rows);
//   a table that has some is UNSUPPORTED until M6-11 checks them.
// - foreign keys are not enforced until M6-11: while foreign_keys is on, a
//   write to a table that has foreign keys, or that one references, is
//   UNSUPPORTED rather than done unchecked (check_unenforced_foreign_keys).

#include "core/result.h"
#include "format/sqlite_codec.h"
#include "sql/ast.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sqlio {
namespace api {

// A connection's PRAGMA flags (SQLite's db->flags bits SQLITE_ForeignKeys
// and SQLITE_LegacyAlter); both off by default, as SQLite's defaults.
struct PragmaFlags {
  bool foreign_keys = false;
  bool legacy_alter_table = false;
};

enum class PragmaKind : std::uint8_t {
  kForeignKeys,
  kLegacyAlterTable,
  kTableInfo,
  kTableXinfo,
  kIndexList,
  kIndexInfo,
  kForeignKeyList,
  kForeignKeyCheck,
  kSqlioCompatibility,  // sqlio's own (M6-6b): file_check.h
};

struct PragmaPlan {
  PragmaKind kind = PragmaKind::kForeignKeys;
  bool sets = false;   // a flag with a value: no result columns
  bool flag = false;   // the value set, or the value read at prepare
  std::optional<std::string> argument;  // the table or index a PRAGMA names
  std::vector<std::string> columns;     // the result columns' names
};

// What `pragma` is, checked when it is prepared. `flags` are the
// connection's now; a flag PRAGMA's value is read here (a query) or
// applied by the caller (PragmaPlan::sets).
Result<PragmaPlan> plan_pragma(const sql::Pragma& pragma, const PragmaFlags& flags);

// What SQLite checks while it prepares the PRAGMA, in `txn`: a table
// foreign_key_check names must exist ("no such table").
Status check_pragma(const PragmaPlan& plan, Database& db, Transaction& txn);

// The rows of a PRAGMA that has result columns, read in `txn`.
Result<std::vector<std::vector<sqlite_format::Value>>> pragma_rows(const PragmaPlan& plan, Database& db,
                                                                   Transaction& txn);

// While foreign_keys is on (foreign keys unenforced until M6-11): OK for a
// table no foreign key joins, UNSUPPORTED for one that has foreign keys or
// that a foreign key references.
Status check_unenforced_foreign_keys(Database& db, Transaction& txn, const std::string& table);

}  // namespace api
}  // namespace sqlio

#endif  // SQLIO_API_PRAGMA_H
