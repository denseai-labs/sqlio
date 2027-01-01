#include "api/pragma.h"

#include "api/file_check.h"

#include "schema/index_schema.h"
#include "schema/table_schema.h"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>

namespace sqlio {
namespace api {
namespace {

using sqlite_format::Value;
using Rows = std::vector<std::vector<Value>>;

const Status kNotSupported(StatusCode::kUnsupported, "this PRAGMA is not supported");
const Status kTempSchema(StatusCode::kUnsupported, "the temp schema is not supported");
const Status kUnknownDatabase(StatusCode::kError, "unknown database");
const Status kNoSuchTable(StatusCode::kError, "no such table");
const Status kForeignKeyCheck(StatusCode::kUnsupported,
                              "PRAGMA foreign_key_check of a table with foreign keys is not supported until M6-11");
const Status kUnenforced(StatusCode::kUnsupported,
                         "writing a table joined by a foreign key while foreign_keys is on is not supported until M6-11");
const Status kConflictClauses(StatusCode::kUnsupported, "PRAGMA index_list of a table with conflict clauses is not supported");
const Status kWithoutRowidIndex(StatusCode::kUnsupported, "PRAGMA index_info of a WITHOUT ROWID table is not supported");

bool same(const std::string& a, const char* b) { return schemadef::same_name(a, b); }

// sqlite3Atoi: sqlite3GetInt32's value, 0 when it fails (hexadecimal up to
// eight digits without the sign bit; decimal up to 2147483647).
std::int64_t atoi32(const std::string& text) {
  const char* z = text.c_str();
  const auto hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
  if (z[0] == '0' && (z[1] == 'x' || z[1] == 'X') && hex(z[2])) {
    z += 2;
    while (z[0] == '0') ++z;
    std::uint32_t u = 0;
    int i = 0;
    for (; i < 8 && hex(z[i]); ++i) {
      const char c = z[i];
      u = u * 16 + static_cast<std::uint32_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return (u & 0x80000000u) == 0 && !hex(z[i]) ? static_cast<std::int64_t>(u) : 0;
  }
  while (z[0] == '0') ++z;
  std::int64_t v = 0;
  int i = 0;
  for (; i < 11 && z[i] >= '0' && z[i] <= '9'; ++i) v = v * 10 + (z[i] - '0');
  return i > 10 || v > 2147483647 ? 0 : v;
}

// sqlite3GetBoolean(z, 0): getSafetyLevel(z, 1, 0) != 0.
bool boolean_value(const std::string& z) {
  if (!z.empty() && std::isdigit(static_cast<unsigned char>(z[0])) != 0) return atoi32(z) != 0;
  for (const char* word : {"on", "yes", "true"}) {
    if (same(z, word)) return true;
  }
  return false;  // off, no, false, and any other word (full and extra are omitted: omitFull)
}

Value text_or_null(const std::optional<std::string>& s) { return s ? Value::of_text(*s) : Value::null(); }

Result<Rows> table_info(const PragmaPlan& plan, Database& db, Transaction& txn) {
  Rows rows;
  if (!plan.argument) return rows;
  Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, *plan.argument);
  if (!found.ok()) return found.status();
  if (!found.value()) return rows;
  const schemadef::TableSchema& t = *found.value()->schema;
  const bool xinfo = plan.kind == PragmaKind::kTableXinfo;
  int hidden_count = 0;
  for (std::size_t i = 0; i < t.columns.size(); ++i) {
    const schemadef::ColumnSchema& c = t.columns[i];
    // COLFLAG_VIRTUAL 2, COLFLAG_STORED 3 (and 1, hidden, only in virtual
    // tables, which sqlio does not open).
    const int hidden = c.generated == schemadef::Generated::kVirtual ? 2
                       : c.generated == schemadef::Generated::kStored ? 3
                                                                      : 0;
    if (!xinfo && hidden != 0) {
      ++hidden_count;
      continue;
    }
    std::vector<Value> row{Value::of_integer(static_cast<std::int64_t>(i) - hidden_count), Value::of_text(c.name),
                           Value::of_text(c.declared_type), Value::of_integer(c.not_null ? 1 : 0),
                           hidden >= 2 ? Value::null() : text_or_null(c.default_text),
                           Value::of_integer(c.pk_position)};
    if (xinfo) row.push_back(Value::of_integer(hidden));
    rows.push_back(std::move(row));
  }
  return rows;
}

// The table named `name` (a table, not an index or a view) and its
// definition, among `entries`.
const catalog::CatalogEntry* find_table(const std::vector<catalog::CatalogEntry>& entries, const std::string& name) {
  for (const catalog::CatalogEntry& e : entries) {
    if (e.type == "table" && schemadef::same_name(e.name, name)) return &e;
  }
  return nullptr;
}

std::string autoindex_name(const std::string& table, std::size_t n) {
  return "sqlite_autoindex_" + table + "_" + std::to_string(n);
}

// sqlite3CreateIndex prepends each index to the table's list: the
// automatic ones (made as the CREATE TABLE is read) come last, the
// newest CREATE INDEX first.
Result<Rows> index_list(const PragmaPlan& plan, Database& db, Transaction& txn) {
  Rows rows;
  if (!plan.argument) return rows;
  Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, *plan.argument);
  if (!found.ok()) return found.status();
  if (!found.value()) return rows;
  const ResolvedTable& table = *found.value();
  const schemadef::TableSchema& t = *table.schema;
  // An index with ON CONFLICT REPLACE is put after the others, not first;
  // such tables are not listed rather than listed in another order.
  if (t.has_conflict_clause) return kConflictClauses;
  Result<std::vector<catalog::CatalogEntry>> entries = db.schema_entries(txn);
  if (!entries.ok()) return entries.status();
  struct Listed {
    std::string name;
    bool unique;
    const char* origin;
    bool partial;
  };
  std::vector<Listed> made;  // in the order sqlite3CreateIndex saw them
  for (std::size_t k = 0; k < t.automatic_indexes.size(); ++k) {
    made.push_back(Listed{autoindex_name(table.entry.name, k + 1), true, t.automatic_indexes[k].primary ? "pk" : "u",
                          false});
  }
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "index" || e.sql.empty() || !schemadef::same_name(e.table_name, table.entry.name)) continue;
    Result<schemadef::IndexSchema> index = schemadef::index_schema(e.sql);
    if (!index.ok()) return index.status();
    made.push_back(Listed{e.name, index.value().unique, "c", index.value().partial});
  }
  std::int64_t seq = 0;
  for (auto it = made.rbegin(); it != made.rend(); ++it) {
    rows.push_back({Value::of_integer(seq++), Value::of_text(it->name), Value::of_integer(it->unique ? 1 : 0),
                    Value::of_text(it->origin), Value::of_integer(it->partial ? 1 : 0)});
  }
  return rows;
}

Result<Rows> index_info(const PragmaPlan& plan, Database& db, Transaction& txn) {
  Rows rows;
  if (!plan.argument) return rows;
  Result<std::vector<catalog::CatalogEntry>> entries = db.schema_entries(txn);
  if (!entries.ok()) return entries.status();
  const catalog::CatalogEntry* index = nullptr;
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "trigger" && schemadef::same_name(e.name, *plan.argument)) index = &e;
  }
  if (index == nullptr) return rows;
  if (index->type == "table") {
    // SQLite shows a WITHOUT ROWID table's PRIMARY KEY index here.
    Result<std::shared_ptr<const schemadef::TableSchema>> t = db.table_definition(index->sql);
    if (!t.ok()) return t.status();
    if (t.value()->without_rowid) return kWithoutRowidIndex;
    return rows;
  }
  if (index->type != "index") return rows;
  const catalog::CatalogEntry* owner = find_table(entries.value(), index->table_name);
  if (owner == nullptr) return rows;
  Result<std::shared_ptr<const schemadef::TableSchema>> table = db.table_definition(owner->sql);
  if (!table.ok()) return table.status();
  const schemadef::TableSchema& t = *table.value();
  const auto add = [&](std::int64_t seqno, int cid) {
    rows.push_back({Value::of_integer(seqno), Value::of_integer(cid),
                    cid >= 0 ? Value::of_text(t.columns[static_cast<std::size_t>(cid)].name) : Value::null()});
  };
  if (index->sql.empty()) {
    // sqlite_autoindex_<table>_<n>: the table's n-th automatic index.
    const std::string number = index->name.substr(index->name.rfind('_') + 1);
    const std::size_t n = static_cast<std::size_t>(std::strtoull(number.c_str(), nullptr, 10));
    if (n == 0 || n > t.automatic_indexes.size()) return rows;
    const schemadef::IndexKey& key = t.automatic_indexes[n - 1];
    for (std::size_t k = 0; k < key.parts.size(); ++k) add(static_cast<std::int64_t>(k), key.parts[k].column);
    return rows;
  }
  Result<schemadef::IndexSchema> parsed = schemadef::index_schema(index->sql);
  if (!parsed.ok()) return parsed.status();
  for (std::size_t k = 0; k < parsed.value().terms.size(); ++k) {
    const schemadef::IndexTerm& term = parsed.value().terms[k];
    // A term that is not a column is an expression: XN_EXPR, -2 (an index
    // never names the rowid: SQLite refuses it, "no such column").
    const int cid = term.is_name ? t.find_column(term.name) : -1;
    add(static_cast<std::int64_t>(k), cid >= 0 ? cid : -2);
  }
  return rows;
}

// sqlite3CreateForeignKey prepends each foreign key to the table's list.
Result<Rows> foreign_key_list(const PragmaPlan& plan, Database& db, Transaction& txn) {
  Rows rows;
  if (!plan.argument) return rows;
  Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, *plan.argument);
  if (!found.ok()) return found.status();
  if (!found.value()) return rows;
  const std::vector<schemadef::ForeignKey>& keys = found.value()->schema->foreign_keys;
  std::int64_t id = 0;
  for (auto it = keys.rbegin(); it != keys.rend(); ++it, ++id) {
    for (std::size_t j = 0; j < it->from.size(); ++j) {
      rows.push_back({Value::of_integer(id), Value::of_integer(static_cast<std::int64_t>(j)), Value::of_text(it->table),
                      Value::of_text(it->from[j]), it->to.empty() ? Value::null() : Value::of_text(it->to[j]),
                      Value::of_text(it->on_update), Value::of_text(it->on_delete), Value::of_text("NONE")});
    }
  }
  return rows;
}

Result<Rows> foreign_key_check(const PragmaPlan& plan, Database& db, Transaction& txn) {
  if (plan.argument) {
    Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, *plan.argument);
    if (!found.ok()) return found.status();
    if (!found.value()) return kNoSuchTable;
    if (!found.value()->schema->foreign_keys.empty()) return kForeignKeyCheck;
    return Rows();
  }
  Result<std::vector<catalog::CatalogEntry>> entries = db.schema_entries(txn);
  if (!entries.ok()) return entries.status();
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "table" || schemadef::is_virtual_table(e.sql)) continue;  // no foreign keys there
    Result<std::shared_ptr<const schemadef::TableSchema>> t = db.table_definition(e.sql);
    if (!t.ok() || !t.value()->foreign_keys.empty()) return kForeignKeyCheck;
  }
  return Rows();
}

const char* access_text(Access access) {
  switch (access) {
    case Access::kWritable: return "writable";
    case Access::kLimited: return "limited";
    case Access::kReadOnly: return "read-only";
    case Access::kUnreadable: return "unreadable";
  }
  return "";
}

Result<Rows> compatibility(Database& db, Transaction& txn) {
  Result<FileCheck> check = check_database(db, txn);
  if (!check.ok()) return check.status();
  const FileCheck& c = check.value();
  Rows rows;
  std::string reason = c.header;
  if (reason.empty() && !c.writable) reason = "an object below keeps the file from being written";
  rows.push_back({Value::of_text("file"), Value::of_text("main"),
                  Value::of_text(c.writable ? "writable" : "read-only"),
                  reason.empty() ? Value::null() : Value::of_text(reason),
                  c.header.empty() ? Value::null() : Value::of_text(lifted_by(c.header_reasons))});
  for (const ObjectCheck& o : c.objects) {
    rows.push_back({Value::of_text(o.type), Value::of_text(o.name), Value::of_text(access_text(o.access)),
                    o.reason.empty() ? Value::null() : Value::of_text(o.reason),
                    o.lifted_by.empty() ? Value::null() : Value::of_text(o.lifted_by)});
  }
  return rows;
}

}  // namespace

Result<PragmaPlan> plan_pragma(const sql::Pragma& pragma, const PragmaFlags& flags) {
  if (!pragma.schema.empty() && !same(pragma.schema, "main")) {
    return same(pragma.schema, "temp") ? kTempSchema : kUnknownDatabase;
  }
  PragmaPlan plan;
  const std::string& name = pragma.name;
  if (same(name, "foreign_keys") || same(name, "legacy_alter_table")) {
    const bool fk = same(name, "foreign_keys");
    plan.kind = fk ? PragmaKind::kForeignKeys : PragmaKind::kLegacyAlterTable;
    if (pragma.has_value) {
      plan.sets = true;
      plan.flag = boolean_value(pragma.value);
    } else {
      plan.flag = fk ? flags.foreign_keys : flags.legacy_alter_table;
      plan.columns = {fk ? "foreign_keys" : "legacy_alter_table"};
    }
    return plan;
  }
  if (pragma.has_value) plan.argument = pragma.value;
  if (same(name, "table_info") || same(name, "table_xinfo")) {
    plan.kind = same(name, "table_info") ? PragmaKind::kTableInfo : PragmaKind::kTableXinfo;
    plan.columns = {"cid", "name", "type", "notnull", "dflt_value", "pk"};
    if (plan.kind == PragmaKind::kTableXinfo) plan.columns.push_back("hidden");
  } else if (same(name, "index_list")) {
    plan.kind = PragmaKind::kIndexList;
    plan.columns = {"seq", "name", "unique", "origin", "partial"};
  } else if (same(name, "index_info")) {
    plan.kind = PragmaKind::kIndexInfo;
    plan.columns = {"seqno", "cid", "name"};
  } else if (same(name, "foreign_key_list")) {
    plan.kind = PragmaKind::kForeignKeyList;
    plan.columns = {"id", "seq", "table", "from", "to", "on_update", "on_delete", "match"};
  } else if (same(name, "foreign_key_check")) {
    plan.kind = PragmaKind::kForeignKeyCheck;
    plan.columns = {"table", "rowid", "parent", "fkid"};
  } else if (same(name, "sqlio_compatibility") && !pragma.has_value) {
    plan.kind = PragmaKind::kSqlioCompatibility;
    plan.columns = {"type", "name", "access", "reason", "lifted_by"};
  } else {
    return kNotSupported;
  }
  return plan;
}

Status check_pragma(const PragmaPlan& plan, Database& db, Transaction& txn) {
  if (plan.kind != PragmaKind::kForeignKeyCheck || !plan.argument) return Status::Ok();
  Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, *plan.argument);
  if (!found.ok()) return found.status();
  return found.value() ? Status::Ok() : kNoSuchTable;
}

Result<std::vector<std::vector<Value>>> pragma_rows(const PragmaPlan& plan, Database& db, Transaction& txn) {
  switch (plan.kind) {
    case PragmaKind::kForeignKeys:
    case PragmaKind::kLegacyAlterTable: return Rows{{Value::of_integer(plan.flag ? 1 : 0)}};
    case PragmaKind::kTableInfo:
    case PragmaKind::kTableXinfo: return table_info(plan, db, txn);
    case PragmaKind::kIndexList: return index_list(plan, db, txn);
    case PragmaKind::kIndexInfo: return index_info(plan, db, txn);
    case PragmaKind::kForeignKeyList: return foreign_key_list(plan, db, txn);
    case PragmaKind::kForeignKeyCheck: return foreign_key_check(plan, db, txn);
    case PragmaKind::kSqlioCompatibility: return compatibility(db, txn);
  }
  return Rows();
}

Status check_unenforced_foreign_keys(Database& db, Transaction& txn, const std::string& table) {
  // The table itself: the read the statement makes anyway.
  Result<std::optional<ResolvedTable>> found = db.resolve_table(txn, table);
  if (!found.ok() || !found.value()) return Status::Ok();  // the statement reports it
  if (!found.value()->schema->foreign_keys.empty()) return kUnenforced;
  // Whether another table references it, from the committed schema, read
  // apart from `txn` so that its validation depends on no other table: a
  // table created since, by `txn` or a commit, has no foreign keys before
  // M6-4 (Database::foreign_keys_possible).
  Result<bool> possible = db.foreign_keys_possible();
  if (!possible.ok()) return possible.status();
  if (!possible.value()) return Status::Ok();
  std::unique_ptr<Transaction> committed = db.manager().begin();
  Result<std::vector<catalog::CatalogEntry>> entries = db.schema_entries(*committed);
  (void)db.manager().commit(*committed);  // it read only
  if (!entries.ok()) return entries.status();
  for (const catalog::CatalogEntry& e : entries.value()) {
    if (e.type != "table" || schemadef::is_virtual_table(e.sql)) continue;
    Result<std::shared_ptr<const schemadef::TableSchema>> t = db.table_definition(e.sql);
    if (!t.ok()) return kUnenforced;  // its foreign keys cannot be known: not written unchecked
    for (const schemadef::ForeignKey& fk : t.value()->foreign_keys) {
      if (schemadef::same_name(fk.table, found.value()->entry.name)) return kUnenforced;
    }
  }
  return Status::Ok();
}

}  // namespace api
}  // namespace sqlio
