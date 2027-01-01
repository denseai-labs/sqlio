// The compatibility check of a database file (roadmap M6-6b; PRAGMA
// sqlio_compatibility, `python -m sqlio --check`): on files SQLite wrote
// with each kind of content sqlio does not handle, the report matches what
// opening and writing do. For every table it lists, "unreadable" holds
// exactly when a SELECT of it is refused. Check the reported limits on
// INSERT, UPDATE and DELETE inside transactions that are rolled back.
// The file's row says whether statements may write the file at all.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

using sqlio::test_support::TempDir;

struct Row {
  std::string type, name, access, reason, lifted_by;
};

std::string text(sqlio_stmt* s, int i) {
  const unsigned char* t = sqlio_column_text(s, i);
  return t == nullptr ? std::string() : std::string(reinterpret_cast<const char*>(t));
}

std::vector<Row> report(sqlio_db* db) {
  std::vector<Row> rows;
  sqlio_stmt* s = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(db, "PRAGMA sqlio_compatibility", -1, &s, nullptr), SQLIO_OK) << sqlio_errmsg(db);
  while (sqlio_step(s) == SQLIO_ROW) rows.push_back(Row{text(s, 0), text(s, 1), text(s, 2), text(s, 3), text(s, 4)});
  sqlio_finalize(s);
  return rows;
}

int run(sqlio_db* db, const std::string& sql) {
  sqlio_stmt* s = nullptr;
  int rc = sqlio_prepare_v2(db, sql.c_str(), -1, &s, nullptr);
  if (rc != SQLIO_OK) return rc;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) {
  }
  sqlio_finalize(s);
  return rc;
}

std::string quoted(const std::string& name) { return "\"" + name + "\""; }

// INSERT INTO t(every column) VALUES (NULL, ...), from PRAGMA table_info.
std::string insert_of_every_column(sqlio_db* db, const std::string& table) {
  std::string columns, values;
  sqlio_stmt* s = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(db, ("PRAGMA table_info(" + quoted(table) + ")").c_str(), -1, &s, nullptr), SQLIO_OK);
  while (sqlio_step(s) == SQLIO_ROW) {
    columns += (columns.empty() ? "" : ", ") + quoted(text(s, 1));
    values += values.empty() ? "NULL" : ", NULL";
  }
  sqlio_finalize(s);
  return "INSERT INTO " + quoted(table) + "(" + columns + ") VALUES (" + values + ")";
}

// Whether a write ran: done, or refused by the table's constraints (a NOT
// NULL or CHECK the values break), not by sqlio.
bool wrote(int rc) { return rc == SQLIO_DONE || rc == SQLIO_CONSTRAINT; }

// The binder's `unwritable` in a reason: INSERT and UPDATE refused, DELETE
// not (the engine's two messages, as transaction/bind_table.cpp words them).
bool refuses_insert_and_update(const std::string& reason) {
  return reason.find("writing a table with ON CONFLICT clauses") != std::string::npos ||
         reason.find("a CHECK of the table is not supported") != std::string::npos;
}

struct Case {
  const char* name;
  const char* schema;                           // run by SQLite
  bool file_writable;                           // the file's row
  std::map<std::string, std::string> access;    // the tables' access, checked against behaviour too
  std::map<std::string, std::string> lifted_by; // some rows' task, by object name
};

const Case kCases[] = {
    {"plain", "CREATE TABLE t(a INTEGER PRIMARY KEY, b)", true, {{"t", "writable"}}, {}},
    {"an index and UNIQUE",
     "CREATE TABLE t(a INTEGER PRIMARY KEY, b); CREATE INDEX t_b ON t(b); CREATE TABLE u(a, b UNIQUE);"
     "CREATE TABLE plain(a)",
     true,
     // Written, their indexes with them, since M6-5a; dropped with them since M6-5b.
     {{"t", "writable"}, {"u", "writable"}, {"plain", "writable"}},
     {{"t", ""}, {"u", ""}}},
    {"constraints",  // written since M6-4
     "CREATE TABLE t(a, b NOT NULL DEFAULT 0); CREATE TABLE c(a CHECK (a > 0), CONSTRAINT k CHECK (a < 9))", true,
     {{"t", "writable"}, {"c", "writable"}}, {{"t", ""}, {"c", ""}}},
    {"ON CONFLICT", "CREATE TABLE t(a NOT NULL ON CONFLICT IGNORE); INSERT INTO t VALUES (1)",
     true, {{"t", "limited"}}, {{"t", "M6-10 (ON CONFLICT)"}}},
    // The table's own limit stays in its row in a file read-only for sqlio.
    {"ON CONFLICT in a file with a view",
     "CREATE TABLE t(a NOT NULL ON CONFLICT IGNORE); INSERT INTO t VALUES (1); CREATE VIEW v AS SELECT a FROM t",
     false, {{"t", "read-only"}, {"v", "unreadable"}}, {{"t", "the file's row says what; M6-10 (ON CONFLICT)"}}},
    {"a CHECK outside the subset",
     "CREATE TABLE g(a CHECK (a GLOB 'x*'), b DEFAULT 3); INSERT INTO g VALUES ('x', 3); CREATE TABLE plain(a)", true,
     {{"g", "limited"}, {"plain", "writable"}}, {{"g", "M6.5-6 (built-in functions)"}}},
    {"a DEFAULT", "CREATE TABLE t(a INTEGER PRIMARY KEY, b DEFAULT 7); CREATE TABLE plain(a)", true,
     {{"t", "writable"}, {"plain", "writable"}}, {{"t", ""}}},
    {"a rowid with a DEFAULT",
     "CREATE TABLE t(id INTEGER PRIMARY KEY DEFAULT 1, b); INSERT INTO t VALUES (1, 2)", true,
     {{"t", "writable"}}, {{"t", ""}}},
    {"a column ALTER TABLE added with a DEFAULT",  // its old rows read the DEFAULT
     "CREATE TABLE t(a INTEGER PRIMARY KEY); INSERT INTO t VALUES (1); ALTER TABLE t ADD COLUMN b DEFAULT 5", true,
     {{"t", "writable"}}, {{"t", ""}}},
    {"an old row's DEFAULT of a shape ADD COLUMN refuses (written through writable_schema): NULL, as in SQLite",
     "CREATE TABLE t(a INTEGER PRIMARY KEY); INSERT INTO t VALUES (1); ALTER TABLE t ADD COLUMN b DEFAULT 5;"
     "PRAGMA writable_schema = ON; UPDATE sqlite_master SET sql = replace(sql, 'DEFAULT 5', 'DEFAULT (2 + 3)')"
     " WHERE name = 't'",
     true, {{"t", "writable"}}, {{"t", ""}}},
    {"a DEFAULT outside the subset",
     "CREATE TABLE log(id INTEGER PRIMARY KEY, msg, created TEXT DEFAULT (datetime('now')));"
     "CREATE TABLE k(id INTEGER PRIMARY KEY DEFAULT (hex(1)), v)",
     true, {{"log", "limited"}, {"k", "writable"}}, {{"log", "M6.5-6 (built-in functions)"}, {"k", ""}}},
    {"a column ALTER TABLE added with a DEFAULT, in a table whose CHECK is outside the subset",
     "CREATE TABLE t(a INTEGER PRIMARY KEY CHECK (a GLOB '1')); INSERT INTO t VALUES (1);"
     "ALTER TABLE t ADD COLUMN b DEFAULT 5",
     true, {{"t", "limited"}}, {{"t", "M6.5-6 (built-in functions)"}}},
    {"foreign keys",
     "CREATE TABLE p(id INTEGER PRIMARY KEY); CREATE TABLE c(id INTEGER PRIMARY KEY, p REFERENCES p(id));"
     "CREATE TABLE other(a)",
     true, {{"p", "limited"}, {"c", "limited"}, {"other", "writable"}},
     {{"p", "M6-11 (foreign keys)"}, {"c", "M6-11 (foreign keys)"}}},
    {"a view", "CREATE TABLE t(a); CREATE VIEW v AS SELECT a FROM t", false,
     {{"t", "read-only"}, {"v", "unreadable"}}, {{"v", "M6.5 (views, triggers)"}, {"t", "the file's row says what"}}},
    {"a view and a plain index", "CREATE TABLE t(a); CREATE INDEX i ON t(a); CREATE VIEW v AS SELECT a FROM t", false,
     // The view keeps the whole file from being written.
     {{"t", "read-only"}, {"v", "unreadable"}}, {{"t", "the file's row says what"}}},
    {"a trigger and a view (every blocker listed)",
     "CREATE TABLE t(a); CREATE TABLE log(a); CREATE TRIGGER tr AFTER INSERT ON t BEGIN INSERT INTO log VALUES (new.a); END;"
     "CREATE VIEW v2 AS SELECT a FROM log",
     false, {{"t", "read-only"}, {"log", "read-only"}}, {{"tr", "M6.5 (views, triggers)"}, {"v2", "M6.5 (views, triggers)"}}},
    {"an index sqlio matches beside one it does not",
     "CREATE TABLE t(a, b); CREATE INDEX i ON t(a); CREATE INDEX p ON t(b) WHERE b > 0;"
     "CREATE TABLE u(a UNIQUE); CREATE INDEX e ON u(a + 1)",
     false,
     // A table with an index sqlio cannot match is read, whatever its other
     // indexes: sqlio knows none of them (table_definition), and does not
     // write the file.
     {{"t", "read-only"}, {"u", "read-only"}}, {}},
    {"partial and expression indexes",
     "CREATE TABLE t(a); CREATE INDEX idx_STRICT ON t(a) WHERE a > 0; CREATE INDEX e ON t(a + 1);"
     "CREATE TABLE other(b)",
     false,
     // A table whose only indexes are partial or on expressions is read:
     // sqlio does not match those, and does not write the file.
     {{"t", "read-only"}, {"other", "read-only"}},
     {{"idx_STRICT", "not planned yet (ADR-0011 leaves them out)"},
      {"e", "not planned yet (ADR-0011 leaves them out)"}}},
    {"STRICT, and names that look like reasons",
     "CREATE TABLE s(a INTEGER) STRICT; CREATE TABLE STRICT_log(a); CREATE VIEW \"partial index x\" AS SELECT 1", false,
     {{"s", "unreadable"}, {"STRICT_log", "read-only"}, {"partial index x", "unreadable"}},
     {{"s", "not planned yet (ADR-0013: by census)"}, {"STRICT_log", "the file's row says what"},
      {"partial index x", "M6.5 (views, triggers)"}}},
    {"WITHOUT ROWID and generated columns",
     "CREATE TABLE w(a PRIMARY KEY, b) WITHOUT ROWID; CREATE TABLE g(a, b AS (a * 2)); CREATE TABLE plain(a)",
     false, {{"w", "unreadable"}, {"g", "unreadable"}, {"plain", "read-only"}},
     {{"w", "not planned yet (ADR-0013: by census)"}, {"g", "not planned yet (ADR-0013: by census)"}}},
    {"AUTOINCREMENT", "CREATE TABLE t(id INTEGER PRIMARY KEY AUTOINCREMENT, v); INSERT INTO t(v) VALUES (1)", true,
     {{"t", "writable"}, {"sqlite_sequence", "unreadable"}},
     {{"sqlite_sequence", "none needed (AUTOINCREMENT's counters, kept by sqlio)"}}},
    {"UTF-16", "PRAGMA encoding = 'UTF-16le'; CREATE TABLE t(a)", false, {{"t", "unreadable"}},
     {{"main", "not planned yet (file format, ADR-0007)"}, {"t", "not planned yet (file format, ADR-0007)"}}},
    {"auto-vacuum", "PRAGMA auto_vacuum = FULL; CREATE TABLE t(a)", false, {{"t", "read-only"}},
     {{"main", "not planned yet (file format, ADR-0007)"}}},
    {"UTF-16 and auto-vacuum (every header reason listed)",
     "PRAGMA encoding = 'UTF-16le'; PRAGMA auto_vacuum = FULL; CREATE TABLE t(a); CREATE INDEX i ON t(a)", false,
     {{"t", "unreadable"}},
     {{"main", "not planned yet (file format, ADR-0007)"},
      {"t", "not planned yet (file format, ADR-0007)"}}},
    {"ANALYZE", "CREATE TABLE t(a); INSERT INTO t VALUES (1); CREATE INDEX i ON t(a); ANALYZE", true,
     {{"t", "limited"}, {"sqlite_stat1", "unreadable"}},  // not dropped
     {{"t", "not planned yet (ANALYZE)"}, {"sqlite_stat1", "not planned yet (ANALYZE)"}}},
};

TEST(CompatibilityCheckTest, TheReportMatchesWhatStatementsDo) {
  for (const Case& c : kCases) {
    SCOPED_TRACE(c.name);
    TempDir dir;
    const std::string path = dir.file("check.db");
    sqlite3* theirs = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
    char* error = nullptr;
    ASSERT_EQ(sqlite3_exec(theirs, c.schema, nullptr, nullptr, &error), SQLITE_OK) << (error ? error : "");
    sqlite3_free(error);
    sqlite3_close(theirs);

    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    const std::vector<Row> rows = report(db);
    ASSERT_FALSE(rows.empty());
    EXPECT_EQ(rows[0].type, "file");
    EXPECT_EQ(rows[0].access, c.file_writable ? "writable" : "read-only");
    if (std::string(c.name).rfind("UTF-16 and", 0) == 0) {
      EXPECT_NE(rows[0].reason.find("UTF-16 text encoding; auto-vacuum"), std::string::npos) << rows[0].reason;
    }
    if (std::string(c.name) == "a rowid with a DEFAULT") {
      for (const Row& r : rows) {
        EXPECT_EQ(r.reason.find("a row without a value"), std::string::npos) << r.name << ": " << r.reason;
      }
    }
    std::map<std::string, const Row*> by_name;
    for (const Row& r : rows) by_name[r.name] = &r;
    for (const auto& [name, access] : c.access) {
      ASSERT_TRUE(by_name.count(name)) << name;
      EXPECT_EQ(by_name[name]->access, access) << name << ": " << by_name[name]->reason;
    }
    for (const auto& [name, task] : c.lifted_by) {
      ASSERT_TRUE(by_name.count(name)) << name;
      EXPECT_EQ(by_name[name]->lifted_by, task) << name;
    }
    // Every table row against what statements do.
    ASSERT_EQ(run(db, "PRAGMA foreign_keys = ON"), SQLIO_DONE);
    for (const Row& r : rows) {
      if (r.type != "table") continue;
      SCOPED_TRACE(r.name);
      const bool selected = run(db, "SELECT * FROM " + quoted(r.name)) == SQLIO_DONE;
      EXPECT_EQ(selected, r.access != "unreadable") << r.reason;
      ASSERT_EQ(run(db, "BEGIN"), SQLIO_DONE);
      const int inserted = run(db, "INSERT INTO " + quoted(r.name) + " DEFAULT VALUES");
      // M6-6b, FR-SQL-05: distinguish limits on INSERT from DROP TABLE alone.
      const bool insert_limited = r.reason.find("foreign key") != std::string::npos ||
                                  r.reason.find("whose DEFAULT") != std::string::npos ||
                                  refuses_insert_and_update(r.reason);
      EXPECT_EQ(wrote(inserted), r.access == "writable" || (r.access == "limited" && !insert_limited))
          << r.reason << " (" << inserted << ")";
      ASSERT_EQ(run(db, "ROLLBACK"), SQLIO_DONE);
      // DROP TABLE: a writable table is dropped, its indexes with it; one
      // the report limits for it is not (other tables may be: DROP writes
      // none of their rows).
      const bool drop_limited = r.reason.find("dropping a table") != std::string::npos;
      ASSERT_EQ(run(db, "BEGIN"), SQLIO_DONE);
      const int dropped = run(db, "DROP TABLE " + quoted(r.name));
      if (r.access == "writable") {
        EXPECT_EQ(dropped, SQLIO_DONE) << r.reason;
      }
      if (drop_limited) {
        EXPECT_EQ(dropped, SQLIO_ERROR) << r.reason;  // UNSUPPORTED
      }
      ASSERT_EQ(run(db, "ROLLBACK"), SQLIO_DONE);
    }
    // What a limited table still does, and a read-only one does not.
    ASSERT_EQ(run(db, "PRAGMA foreign_keys = OFF"), SQLIO_DONE);
    for (const Row& r : rows) {
      if (r.type != "table" || r.access == "unreadable") continue;
      SCOPED_TRACE(r.name);
      const std::string insert = insert_of_every_column(db, r.name);
      ASSERT_EQ(run(db, "BEGIN"), SQLIO_DONE);
      const int inserted = run(db, insert);
      const bool restricted = r.access == "limited" && refuses_insert_and_update(r.reason);
      EXPECT_EQ(wrote(inserted), r.access == "writable" || (r.access == "limited" && !restricted))
          << insert << ": " << r.reason << " (" << inserted << ")";
      if (restricted) {
        // Each constraint fixture has a column a and one row.
        EXPECT_EQ(run(db, "UPDATE " + quoted(r.name) + " SET a=a"), SQLIO_ERROR);
        EXPECT_EQ(run(db, "DELETE FROM " + quoted(r.name)), SQLIO_DONE);
        EXPECT_EQ(sqlio_changes64(db), 1);
      } else if (r.access == "read-only") {
        EXPECT_FALSE(wrote(run(db, "DELETE FROM " + quoted(r.name))));
      }
      ASSERT_EQ(run(db, "ROLLBACK"), SQLIO_DONE);
    }
    sqlio_close(db);
  }
}

std::string bytes_of(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool exists(const std::string& path) { return std::ifstream(path, std::ios::binary).good(); }

// The check writes nothing: the file is the same bytes after it, through a
// read-only connection as the CLI opens it.
// A DEFAULT SQLite refuses too (its INSERT fails alike on both) is no limit
// of sqlio's: the table is writable.
TEST(CompatibilityCheckTest, ADefaultSqliteRefusesTooIsNoLimit) {
  TempDir dir;
  const std::string path = dir.file("e.db");
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(theirs, "CREATE TABLE e(a, b DEFAULT (abs(1, 2)))", nullptr, nullptr, nullptr), SQLITE_OK);
  EXPECT_NE(sqlite3_exec(theirs, "INSERT INTO e(a) VALUES (1)", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(theirs);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  bool found = false;
  for (const Row& r : report(db)) {
    if (r.name != "e") continue;
    found = true;
    EXPECT_EQ(r.access, "writable") << r.reason;
  }
  EXPECT_TRUE(found);
  EXPECT_EQ(run(db, "INSERT INTO e(a) VALUES (1)"), SQLIO_ERROR);
  EXPECT_EQ(run(db, "INSERT INTO e(a, b) VALUES (1, 2)"), SQLIO_DONE);
  sqlio_close(db);
}

TEST(CompatibilityCheckTest, ItWritesNothing) {
  TempDir dir;
  const std::string path = dir.file("untouched.db");
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(theirs, "CREATE TABLE t(a); CREATE VIEW v AS SELECT 1", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(theirs);
  const std::string before = bytes_of(path);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READONLY, nullptr), SQLIO_OK);
  EXPECT_GE(report(db).size(), 3u);  // the file, t, v
  sqlio_close(db);
  EXPECT_EQ(bytes_of(path), before);
}

// In a WAL-mode file whose log SQLite left unchecked-in (the table is only
// in the log), the check reads the log and changes neither the file nor the
// log, and creates no other file beside them.
TEST(CompatibilityCheckTest, ItLeavesAWalModeFileAndItsLogAlone) {
  TempDir dir;
  const std::string path = dir.file("wal.db");
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(theirs, "PRAGMA journal_mode = WAL; CREATE TABLE t(a); CREATE VIEW v AS SELECT 1;"
                                 "PRAGMA wal_autocheckpoint = 0; INSERT INTO t VALUES (1)",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  int persist = 1;  // keep the log when the connection closes
  ASSERT_EQ(sqlite3_file_control(theirs, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
  ASSERT_EQ(sqlite3_db_config(theirs, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr), SQLITE_OK);
  sqlite3_close(theirs);
  if (!exists(path + "-wal")) GTEST_SKIP() << "SQLite left no log";
  const std::string file_before = bytes_of(path);
  const std::string wal_before = bytes_of(path + "-wal");
  const bool shm_before = exists(path + "-shm");
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READONLY, nullptr), SQLIO_OK);
  const std::vector<Row> rows = report(db);
  sqlio_close(db);
  ASSERT_GE(rows.size(), 3u);
  bool table_seen = false;
  for (const Row& r : rows) table_seen = table_seen || r.name == "t";
  EXPECT_TRUE(table_seen) << "the log was read";
  EXPECT_EQ(bytes_of(path), file_before);
  EXPECT_EQ(bytes_of(path + "-wal"), wal_before);
  EXPECT_EQ(exists(path + "-shm"), shm_before);
  EXPECT_FALSE(exists(path + "-journal"));
}

// The report is of the file, not of the connection: a read-only and a
// read-write connection give the same.
TEST(CompatibilityCheckTest, TheConnectionsModeDoesNotChangeIt) {
  TempDir dir;
  const std::string path = dir.file("modes.db");
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(theirs, "CREATE TABLE t(a INTEGER PRIMARY KEY, b DEFAULT 1); CREATE TABLE u(a);"
                                 "CREATE TABLE w(a, b UNIQUE)",
                         nullptr, nullptr, nullptr),
            SQLITE_OK);
  sqlite3_close(theirs);
  std::vector<std::vector<std::string>> reports;
  for (const int flags : {SQLIO_OPEN_READONLY, SQLIO_OPEN_READWRITE}) {
    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, flags, nullptr), SQLIO_OK);
    std::vector<std::string> lines;
    for (const Row& r : report(db)) lines.push_back(r.type + "|" + r.name + "|" + r.access + "|" + r.reason);
    sqlio_close(db);
    reports.push_back(lines);
  }
  EXPECT_EQ(reports[0], reports[1]);
  EXPECT_EQ(reports[0].size(), 4u);
}

// A virtual table: its schema row as SQLite writes one (the module need not
// be in the SQLite at hand; sqlio opens none).
TEST(CompatibilityCheckTest, AVirtualTableIsUnreadable) {
  TempDir dir;
  const std::string path = dir.file("virtual.db");
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  char* error = nullptr;
  ASSERT_EQ(sqlite3_exec(theirs,
                         "CREATE TABLE plain(a); PRAGMA writable_schema = ON;"
                         "INSERT INTO sqlite_schema VALUES ('table', 'vt', 'vt', 0, 'CREATE VIRTUAL TABLE vt USING "
                         "fts5(x)'); PRAGMA writable_schema = OFF",
                         nullptr, nullptr, &error),
            SQLITE_OK)
      << (error ? error : "");
  sqlite3_free(error);
  sqlite3_close(theirs);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READONLY, nullptr), SQLIO_OK);
  const std::vector<Row> rows = report(db);
  sqlio_close(db);
  bool found = false;
  for (const Row& r : rows) {
    if (r.name != "vt") continue;
    found = true;
    EXPECT_EQ(r.access, "unreadable") << r.reason;
    EXPECT_EQ(r.lifted_by, "not planned (virtual tables: ADR-0008)") << r.reason;
  }
  EXPECT_TRUE(found);
  EXPECT_EQ(rows[0].access, "read-only");
}

}  // namespace
