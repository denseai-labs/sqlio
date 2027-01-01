#include "api/file_check.h"

#include "schema/table_schema.h"
#include "transaction/bind_table.h"
#include "transaction/database.h"

#include <cstddef>
#include <memory>
#include <set>
#include <utility>

namespace sqlio {
namespace api {
namespace {

// The engine's messages the report repeats, as binder.cpp, executor.cpp and
// pragma.cpp word them.
constexpr const char* kDefaultInsert = "an INSERT leaving out a column whose DEFAULT is not supported";
constexpr const char* kStatDrop = "dropping a table of a database with sqlite_stat tables is not supported";
constexpr const char* kUnenforced =
    "writing a table joined by a foreign key while foreign_keys is on is not supported until M6-11";
constexpr const char* kUtf16 = "SQL on a UTF-16 database is not supported";
constexpr const char* kFileReadOnly = "the file is read-only for sqlio";

std::string text_of(const Status& status) {
  return status.message() != nullptr ? std::string(status.message()) : std::string();
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

std::string joined(const std::vector<std::string>& parts) {
  std::string out;
  for (const std::string& part : parts) {
    if (part.empty()) continue;
    if (!out.empty()) out += "; ";
    out += part;
  }
  return out;
}

// The task lifting one reason, matched on the fixed start of the engine's
// message, never on the object names that follow it.
struct Lift {
  const char* prefix;
  const char* task;
};
constexpr Lift kLifts[] = {
    {"writing a table with ON CONFLICT clauses", "M6-10 (ON CONFLICT)"},
    {"a CHECK of the table is not supported", "M6.5-6 (built-in functions)"},
    {"an INSERT leaving out a column whose DEFAULT", "M6.5-6 (built-in functions)"},
    {"writing a table joined by a foreign key", "M6-11 (foreign keys)"},
    {"view ", "M6.5 (views, triggers)"},
    {"trigger ", "M6.5 (views, triggers)"},
    {"virtual table ", "not planned (virtual tables: ADR-0008)"},
    {"CREATE VIRTUAL TABLE is not supported", "not planned (virtual tables: ADR-0008)"},
    {"temporary table in the file", "not planned yet (ADR-0013: by census)"},
    {"TEMP tables are not supported", "not planned yet (ADR-0013: by census)"},
    {"WITHOUT ROWID table ", "not planned yet (ADR-0013: by census)"},
    {"STRICT table ", "not planned yet (ADR-0013: by census)"},
    {"WITHOUT ROWID and STRICT tables", "not planned yet (ADR-0013: by census)"},
    {"generated column in ", "not planned yet (ADR-0013: by census)"},
    {"tables with generated columns", "not planned yet (ADR-0013: by census)"},
    {"partial index ", "not planned yet (ADR-0011 leaves them out)"},
    {"index on an expression: ", "not planned yet (ADR-0011 leaves them out)"},
    {"an index on an expression", "not planned yet (ADR-0011 leaves them out)"},
    {"collation in ", "not planned yet (only BINARY, NOCASE and RTRIM)"},
    {"collations other than", "not planned yet (only BINARY, NOCASE and RTRIM)"},
    {"the sqlite_stat tables", "not planned yet (ANALYZE)"},
    {"dropping a table of a database with sqlite_stat", "not planned yet (ANALYZE)"},
    {"sqlite_sequence is kept by sqlio", "none needed (AUTOINCREMENT's counters, kept by sqlio)"},
    {"SQL on a UTF-16 database", "not planned yet (file format, ADR-0007)"},
    {"UTF-16 text encoding", "not planned yet (file format, ADR-0007)"},
    {"auto-vacuum", "not planned yet (file format, ADR-0007)"},
    {"incremental vacuum", "not planned yet (file format, ADR-0007)"},
    {"reserved bytes per page", "not planned yet (file format, ADR-0007)"},
    {"file format write version above 2", "not planned yet (file format, ADR-0007)"},
    {"schema format with bytes above", "not planned yet (file format, ADR-0007)"},
    {"the file is read-only for sqlio", "the file's row says what"},
};

const char* lift_of(const std::string& reason) {
  for (const Lift& lift : kLifts) {
    if (starts_with(reason, lift.prefix)) return lift.task;
  }
  return "";
}

}  // namespace

std::string lifted_by(const std::string& reason) { return reason.empty() ? std::string() : lift_of(reason); }

std::string lifted_by(const std::vector<std::string>& reasons) {
  std::vector<std::string> tasks;
  for (const std::string& reason : reasons) {
    const std::string task = lifted_by(reason);
    bool seen = task.empty();
    for (const std::string& t : tasks) seen = seen || t == task;
    if (!seen) tasks.push_back(task);
  }
  return joined(tasks);
}

Result<FileCheck> check_database(Database& db, Transaction& txn) {
  FileCheck check;
  Result<FileBlockers> blockers = db.file_blockers();
  if (!blockers.ok()) return blockers.status();
  check.header_reasons = blockers.value().header;
  check.header = joined(check.header_reasons);
  check.writable = check.header.empty() && blockers.value().objects.empty();

  Result<std::vector<catalog::CatalogEntry>> entries = db.schema_entries(txn);
  if (!entries.ok()) return entries.status();

  // The tables a write refuses while foreign_keys is on, as
  // check_unenforced_foreign_keys (pragma.cpp) decides for one table:
  // those with foreign keys and those referenced by one, found once here,
  // not by a schema scan per table. (It refuses every write when a table's
  // definition cannot be read; such a table makes the file read-only
  // (classify_table), so no table is reported written then anyway.)
  std::set<std::string> joined_tables;  // upper-cased
  const auto key = [](const std::string& name) {
    std::string k = name;
    for (char& ch : k) {
      if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    return k;
  };
  // database.cpp's DROP TABLE refusal in a database with statistics
  // (SQLite would delete the table's rows of them, sqlite3ClearStatTables).
  bool statistics = false;
  for (const catalog::CatalogEntry& e : entries.value()) {
    statistics = statistics || (e.type == "table" && e.name.size() == 12 &&
                                schemadef::same_name(std::string_view(e.name).substr(0, 11), "sqlite_stat") &&
                                e.name[11] >= '1' && e.name[11] <= '4');
  }
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "table" || schemadef::is_virtual_table(e.sql)) continue;
    Result<std::shared_ptr<const schemadef::TableSchema>> t = db.table_definition(e.sql);
    if (!t.ok()) continue;
    if (!t.value()->foreign_keys.empty()) joined_tables.insert(key(e.name));
    for (const schemadef::ForeignKey& fk : t.value()->foreign_keys) joined_tables.insert(key(fk.table));
  }

  // Each table as a statement sees it.
  const bool utf16 = db.text_encoding() == 2 || db.text_encoding() == 3;
  struct Limits {
    std::vector<std::string> write;  // statements refused on a table otherwise written
    std::vector<std::string> read;   // rows refused on a table otherwise read
    // The binder's `unwritable`: INSERT and UPDATE refused, DELETE not. It is
    // the table's own limit, so it is reported whether the table is written
    // or read-only for another reason (the file's), as `read` is.
    std::vector<std::string> insert_update;
  };
  std::vector<Limits> limits;
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "table") continue;
    ObjectCheck table{e.type, e.name, Access::kWritable, {}, "", ""};
    Limits limit;
    Result<std::optional<sql::BindTable>> bound = bind_table(db, txn, e.name);
    if (!bound.ok()) {
      table.access = Access::kUnreadable;
      table.reasons.push_back(text_of(bound.status()));
    } else if (bound.value() && !bound.value()->unusable.ok()) {
      table.access = Access::kUnreadable;
      table.reasons.push_back(text_of(bound.value()->unusable));
    } else if (bound.value()) {
      const sql::BindTable& b = *bound.value();
      if (!b.read_only.ok()) {
        table.access = Access::kReadOnly;
        table.reasons.push_back(text_of(b.read_only));
      }
      // The binder bypasses these constraints for DELETE (binder.cpp): the
      // engine's message as the refused statements give it.
      if (!b.unwritable.ok()) limit.insert_update.push_back(text_of(b.unwritable));
      // binder.cpp's kDefaultUnsupported: a DEFAULT (not the rowid's)
      // outside the subset refuses an INSERT that leaves its column out (one
      // SQLite refuses too gives SQLite's error: no limit of sqlio's).
      bool default_refused = false;
      for (std::size_t j = 0; j < b.columns.size() && b.constraints != nullptr; ++j) {
        if (static_cast<std::int32_t>(j) == b.rowid_alias) continue;
        default_refused = default_refused || b.constraints->default_status[j].code() == StatusCode::kUnsupported;
      }
      if (default_refused) limit.write.emplace_back(kDefaultInsert);
      if (statistics) limit.write.emplace_back(kStatDrop);
      if (joined_tables.count(key(e.name)) != 0) limit.write.emplace_back(kUnenforced);
    }
    // The executor runs no SQL on a UTF-16 database (exec::run_select,
    // run_write): its tables cannot be read, whatever else holds.
    if (utf16) {
      table.access = Access::kUnreadable;
      table.reasons.emplace_back(kUtf16);
      limit = Limits();
    }
    check.objects.push_back(std::move(table));
    limits.push_back(std::move(limit));
  }

  // What keeps the whole file from being written: a table's own reason is
  // kept with the table; the others (indexes, views, triggers) follow. A
  // view is not read either (M6.5).
  for (const FileBlockers::Object& blocker : blockers.value().objects) {
    bool merged = false;
    for (ObjectCheck& table : check.objects) {
      if (blocker.type != "table" || table.type != "table" || !schemadef::same_name(table.name, blocker.name)) continue;
      if (table.access == Access::kWritable) {
        table.access = Access::kReadOnly;
        table.reasons.push_back(blocker.reason);
      }
      merged = true;
    }
    if (!merged) {
      const Access access = blocker.type == "view" ? Access::kUnreadable : Access::kReadOnly;
      check.objects.push_back(ObjectCheck{blocker.type, blocker.name, access, {blocker.reason}, "", ""});
    }
  }

  for (std::size_t i = 0; i < limits.size(); ++i) {
    ObjectCheck& table = check.objects[i];
    // A table sqlio could write is read-only in a file it may not write.
    if (!check.writable && table.access == Access::kWritable) {
      table.access = Access::kReadOnly;
      table.reasons.emplace_back(kFileReadOnly);
    }
    const std::vector<std::string>& insert_update = limits[i].insert_update;
    if (table.access == Access::kReadOnly) {
      table.reasons.insert(table.reasons.end(), insert_update.begin(), insert_update.end());
      table.reasons.insert(table.reasons.end(), limits[i].read.begin(), limits[i].read.end());
    } else if (table.access == Access::kWritable &&
               (!insert_update.empty() || !limits[i].write.empty() || !limits[i].read.empty())) {
      table.access = Access::kLimited;
      table.reasons = insert_update;
      table.reasons.insert(table.reasons.end(), limits[i].write.begin(), limits[i].write.end());
      table.reasons.insert(table.reasons.end(), limits[i].read.begin(), limits[i].read.end());
    }
  }
  for (ObjectCheck& object : check.objects) {
    object.reason = joined(object.reasons);
    object.lifted_by = lifted_by(object.reasons);
  }
  return check;
}

}  // namespace api
}  // namespace sqlio
