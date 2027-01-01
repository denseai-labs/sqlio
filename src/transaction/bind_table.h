#ifndef SQLIO_TRANSACTION_BIND_TABLE_H
#define SQLIO_TRANSACTION_BIND_TABLE_H

// The binder's view of a table (roadmap M4-6): sql::BindTable from the
// catalog, as a transaction sees it (Database::resolve_table, a validated
// read, D22), with what the M4 subset cannot do with it yet:
// - unusable (UNSUPPORTED): sqlite_sequence and the sqlite_stat tables
//   (M6), WITHOUT ROWID and STRICT tables, a table with generated columns;
//   a table a later commit dropped (SNAPSHOT_TOO_OLD);
// - unwritable (UNSUPPORTED, INSERT and UPDATE): ON CONFLICT clauses
//   (M6-10), or a CHECK outside the subset (NOT NULL, CHECK and DEFAULT
//   are enforced since M6-4; a DEFAULT outside the subset refuses only an
//   INSERT that leaves its column out);
// - read_only (UNSUPPORTED, INSERT, UPDATE and DELETE): a table with
//   indexes, read but not written until M6-5 (M6-6c).
// sqlite_schema (also sqlite_master) is read only.

#include "core/result.h"
#include "sql/binder.h"
#include "transaction/database.h"
#include "transaction/transaction_manager.h"

#include <optional>
#include <string>

namespace sqlio {

// The table `name` as `txn` sees it; nothing if there is none.
Result<std::optional<sql::BindTable>> bind_table(Database& db, Transaction& txn, const std::string& name);

// The binder's view of a table already resolved (bind_table without the lookup).
sql::BindTable bind_table_of(const ResolvedTable& resolved);

// The name, columns, rowid alias and AUTOINCREMENT of a table definition,
// as bind_table_of gives them (no refusals, no constraints).
sql::BindTable bind_table_of_schema(const schemadef::TableSchema& schema);

// bind_table as the binder's lookup; `db` and `txn` must outlive it.
sql::TableLookup table_lookup(Database& db, Transaction& txn);

}  // namespace sqlio

#endif  // SQLIO_TRANSACTION_BIND_TABLE_H
