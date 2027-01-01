// The PRAGMAs Django uses (roadmap M6-3), against SQLite 3.55.0: a database
// SQLite wrote, with foreign keys, defaults of every form, composite keys,
// UNIQUE constraints, explicit, expression and partial indexes and
// generated columns, opened by both engines; each PRAGMA gives the same
// result columns, rows (with their types), result code and
// sqlite3_stmt_readonly. What sqlio does differently on purpose is tested
// apart: foreign_key_check of a table with foreign keys and writes to
// tables a foreign key joins while foreign_keys is on (both until M6-11),
// and PRAGMAs it does not have.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using sqlio::test_support::TempDir;

const char* const kSchema =
    "CREATE TABLE parent(id INTEGER PRIMARY KEY, code TEXT UNIQUE, name TEXT NOT NULL DEFAULT 'x', "
    "  v REAL DEFAULT ( 1 + 2 ), w DEFAULT -5, z DEFAULT CURRENT_TIMESTAMP, q DEFAULT 'it''s', r DEFAULT abc);"
    "CREATE TABLE other(x, y, PRIMARY KEY(y, x));"
    "CREATE TABLE child(a INTEGER REFERENCES parent(id) ON DELETE CASCADE ON DELETE SET NULL, "
    "  b TEXT REFERENCES parent MATCH FULL, c, d, PRIMARY KEY(c, d), UNIQUE(b, a), "
    "  FOREIGN KEY (c, d) REFERENCES other(x, y) ON UPDATE SET DEFAULT ON DELETE RESTRICT, "
    "  FOREIGN KEY (d) REFERENCES \"other\" DEFERRABLE INITIALLY DEFERRED);"
    "CREATE INDEX child_b ON child(b);"
    "CREATE UNIQUE INDEX child_cd ON child(c DESC, d COLLATE NOCASE);"
    "CREATE INDEX child_expr ON child(a + 1, b);"
    "CREATE INDEX child_partial ON child(d) WHERE d > 0;"
    "CREATE TABLE gen(a, b AS (a * 2), c INTEGER GENERATED ALWAYS AS (a + 1) STORED, d NOT NULL);"
    "CREATE TABLE plain(a, b);"
    "CREATE TABLE \"Mixed Name\"(\"a b\" TEXT, UNIQUE(\"a b\") );"
    "CREATE TABLE dup(a UNIQUE PRIMARY KEY, b);"
    "CREATE TABLE fkcase(a, FOREIGN KEY(A) REFERENCES parent);";

const char* const kQueries[] = {
    "PRAGMA table_info(parent)",
    "PRAGMA table_info(child)",
    "PRAGMA table_info(other)",
    "PRAGMA table_info(gen)",
    "PRAGMA table_xinfo(gen)",
    "PRAGMA table_xinfo(parent)",
    "PRAGMA table_info(dup)",
    "PRAGMA table_info('parent')",
    "PRAGMA table_info = plain",
    "PRAGMA main.table_info(plain)",
    "PRAGMA TABLE_INFO(PARENT)",
    "PRAGMA table_info(\"Mixed Name\")",
    "PRAGMA table_info(sqlite_schema)",
    "PRAGMA table_info(sqlite_master)",
    "PRAGMA table_info(nosuch)",
    "PRAGMA table_info",
    "PRAGMA index_list(parent)",
    "PRAGMA index_list(child)",
    "PRAGMA index_list(other)",
    "PRAGMA index_list(plain)",
    "PRAGMA index_list(dup)",
    "PRAGMA index_list(\"Mixed Name\")",
    "PRAGMA index_list(nosuch)",
    "PRAGMA index_info(child_b)",
    "PRAGMA index_info(child_cd)",
    "PRAGMA index_info(child_expr)",
    "PRAGMA index_info(child_partial)",
    "PRAGMA index_info(sqlite_autoindex_child_1)",
    "PRAGMA index_info(sqlite_autoindex_child_2)",
    "PRAGMA index_info(sqlite_autoindex_parent_1)",
    "PRAGMA index_info(sqlite_autoindex_other_1)",
    "PRAGMA index_info(sqlite_autoindex_dup_1)",
    "PRAGMA index_info('sqlite_autoindex_Mixed Name_1')",
    "PRAGMA index_info(plain)",
    "PRAGMA index_info(nosuch)",
    "PRAGMA foreign_key_list(child)",
    "PRAGMA foreign_key_list(parent)",
    "PRAGMA foreign_key_list(nosuch)",
    "PRAGMA foreign_key_list(fkcase)",
    "PRAGMA foreign_key_check(plain)",
    "PRAGMA foreign_key_check(parent)",
    "PRAGMA foreign_key_check(nosuch)",
    "PRAGMA nosuch.table_info(plain)",
};

// One engine's answer to a statement, as text: the result code of prepare
// or step, the readonly flag and column names after prepare, then each
// row's values with their types.
template <typename Db, typename Stmt, typename Int>
struct Engine {
  int (*prepare)(Db*, const char*, int, Stmt**, const char**);
  int (*step)(Stmt*);
  int (*finalize)(Stmt*);
  int (*column_count)(Stmt*);
  const char* (*column_name)(Stmt*, int);
  int (*column_type)(Stmt*, int);
  Int (*column_int64)(Stmt*, int);
  const unsigned char* (*column_text)(Stmt*, int);
  int (*readonly)(Stmt*);

  std::string run(Db* db, const char* sql) const {
    Stmt* s = nullptr;
    int rc = prepare(db, sql, -1, &s, nullptr);
    // Only the code: sqlio's messages are fixed texts without names (NFR-SEC-03).
    if (rc != 0) return "prepare " + std::to_string(rc);
    std::string out = "ro=" + std::to_string(readonly(s) != 0) + " cols=";
    for (int i = 0; i < column_count(s); ++i) out += std::string(column_name(s, i)) + ",";
    while ((rc = step(s)) == 100) {  // SQLITE_ROW
      out += "\n";
      for (int i = 0; i < column_count(s); ++i) {
        switch (column_type(s, i)) {
          case 1: out += "i:" + std::to_string(column_int64(s, i)); break;
          case 3: out += "t:" + std::string(reinterpret_cast<const char*>(column_text(s, i))); break;
          case 5: out += "null"; break;
          default: out += "type" + std::to_string(column_type(s, i)); break;
        }
        out += "|";
      }
    }
    out += "\nend " + std::to_string(rc);
    finalize(s);
    return out;
  }
};

const Engine<sqlite3, sqlite3_stmt, sqlite3_int64> kTheirs{sqlite3_prepare_v2,  sqlite3_step,         sqlite3_finalize,
                                            sqlite3_column_count, sqlite3_column_name, sqlite3_column_type,
                                            sqlite3_column_int64, sqlite3_column_text, sqlite3_stmt_readonly};
const Engine<sqlio_db, sqlio_stmt, sqlio_int64> kOurs{sqlio_prepare_v2,  sqlio_step,         sqlio_finalize,
                                         sqlio_column_count, sqlio_column_name, sqlio_column_type,
                                         sqlio_column_int64, sqlio_column_text, sqlio_stmt_readonly};

std::string written_by_sqlite(const TempDir& dir, const char* schema) {
  const std::string path = dir.file("pragma.db");
  sqlite3* db = nullptr;
  EXPECT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr), SQLITE_OK);
  char* error = nullptr;
  EXPECT_EQ(sqlite3_exec(db, schema, nullptr, nullptr, &error), SQLITE_OK) << (error != nullptr ? error : "");
  sqlite3_free(error);
  sqlite3_close(db);
  return path;
}

TEST(PragmaTest, MatchesSqliteOnAFileSqliteWrote) {
  TempDir dir;
  const std::string path = written_by_sqlite(dir, kSchema);
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open_v2(path.c_str(), &theirs, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
  std::vector<std::string> expected;
  for (const char* sql : kQueries) expected.push_back(kTheirs.run(theirs, sql));
  sqlite3_close(theirs);  // one engine on the file at a time
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &ours, SQLIO_OPEN_READONLY, nullptr), SQLIO_OK);
  for (std::size_t i = 0; i < std::size(kQueries); ++i) {
    EXPECT_EQ(kOurs.run(ours, kQueries[i]), expected[i]) << kQueries[i];
  }
  sqlio_close(ours);
}

// The flags, on a connection of each engine: read, set in its forms, not
// changed by foreign_keys inside a transaction, read when prepared.
TEST(PragmaTest, FlagsMatchSqlite) {
  const char* const steps[] = {
      "PRAGMA foreign_keys",        "PRAGMA foreign_keys = ON",     "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = off",  "PRAGMA foreign_keys",          "PRAGMA foreign_keys('yes')",
      "PRAGMA foreign_keys",        "PRAGMA foreign_keys = 0",      "PRAGMA foreign_keys = 2",
      "PRAGMA foreign_keys",        "PRAGMA foreign_keys = full",   "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = true", "PRAGMA foreign_keys = -1",     "PRAGMA foreign_keys",
      "BEGIN",                      "PRAGMA foreign_keys = 1",      "PRAGMA foreign_keys",
      "COMMIT",                     "PRAGMA foreign_keys",          "PRAGMA main.foreign_keys = 1",
      "PRAGMA foreign_keys",        "PRAGMA legacy_alter_table",    "PRAGMA legacy_alter_table = ON",
      "PRAGMA legacy_alter_table",  "BEGIN",                        "PRAGMA legacy_alter_table = OFF",
      "PRAGMA legacy_alter_table",  "ROLLBACK",                     "PRAGMA Legacy_Alter_Table",
      "PRAGMA foreign_keys = 0x1",  "PRAGMA foreign_keys",          "PRAGMA foreign_keys = 0x0",
      "PRAGMA foreign_keys",        "PRAGMA foreign_keys = 007",    "PRAGMA foreign_keys",
      "PRAGMA foreign_keys = 2147483648", "PRAGMA foreign_keys",    "PRAGMA foreign_keys = 1",
      "PRAGMA foreign_keys = 99999999999", "PRAGMA foreign_keys",   "PRAGMA foreign_keys = 0x80000000",
      "PRAGMA foreign_keys",        "PRAGMA foreign_keys = 0x7fffffff", "PRAGMA foreign_keys",
  };
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
  ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  for (const char* sql : steps) EXPECT_EQ(kOurs.run(ours, sql), kTheirs.run(theirs, sql)) << sql;

  // A flag is read, and set, when the statement is prepared.
  for (const int on : {0, 1}) {
    SCOPED_TRACE(on);
    std::string results[2];
    for (int e = 0; e < 2; ++e) {
      const auto exec = [&](const char* sql) {
        return e == 0 ? kTheirs.run(theirs, sql) : kOurs.run(ours, sql);
      };
      exec(on ? "PRAGMA foreign_keys = 1" : "PRAGMA foreign_keys = 0");
      if (e == 0) {
        sqlite3_stmt* read = nullptr;
        sqlite3_stmt* set = nullptr;
        sqlite3_prepare_v2(theirs, "PRAGMA foreign_keys", -1, &read, nullptr);
        sqlite3_prepare_v2(theirs, on ? "PRAGMA foreign_keys = 0" : "PRAGMA foreign_keys = 1", -1, &set, nullptr);
        sqlite3_step(read);
        results[e] = std::to_string(sqlite3_column_int64(read, 0)) + " then " + exec("PRAGMA foreign_keys");
        sqlite3_finalize(read);
        sqlite3_finalize(set);
      } else {
        sqlio_stmt* read = nullptr;
        sqlio_stmt* set = nullptr;
        sqlio_prepare_v2(ours, "PRAGMA foreign_keys", -1, &read, nullptr);
        sqlio_prepare_v2(ours, on ? "PRAGMA foreign_keys = 0" : "PRAGMA foreign_keys = 1", -1, &set, nullptr);
        sqlio_step(read);
        results[e] = std::to_string(sqlio_column_int64(read, 0)) + " then " + exec("PRAGMA foreign_keys");
        sqlio_finalize(read);
        sqlio_finalize(set);
      }
    }
    EXPECT_EQ(results[1], results[0]);
  }
  sqlite3_close(theirs);
  sqlio_close(ours);
}

// Statements run again through reset, as a statement cache reuses them: a
// flag PRAGMA that runs expires every statement (OP_Expire), so a reused
// read gives the value now and a reused set sets it again.
template <typename Db, typename Stmt, typename Int>
std::string reuse(const Engine<Db, Stmt, Int>& e, Db* db, int (*reset)(Stmt*), const std::string& name) {
  Stmt* on = nullptr;
  Stmt* off = nullptr;
  Stmt* read = nullptr;
  e.prepare(db, ("PRAGMA " + name + " = ON").c_str(), -1, &on, nullptr);
  e.prepare(db, ("PRAGMA " + name + " = OFF").c_str(), -1, &off, nullptr);
  e.prepare(db, ("PRAGMA " + name).c_str(), -1, &read, nullptr);
  std::string out;
  for (Stmt* set : {on, off, on, on, off, off, on}) {
    e.step(set);
    reset(set);
    e.step(read);
    out += std::to_string(e.column_int64(read, 0));
    reset(read);
  }
  e.finalize(on);
  e.finalize(off);
  e.finalize(read);
  return out;
}

TEST(PragmaTest, ReusedStatementsAreExpiredAsInSqlite) {
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
  ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  const std::string expected = reuse(kTheirs, theirs, sqlite3_reset, "foreign_keys");
  // The first read was prepared after both sets were: it reads off, is
  // expired by the first step of `on` (whose flag was set when it was
  // prepared, then undone by preparing `off`), and read again as off.
  EXPECT_EQ(expected, "0011001");
  EXPECT_EQ(reuse(kOurs, ours, sqlio_reset, "foreign_keys"), expected);
  EXPECT_EQ(reuse(kOurs, ours, sqlio_reset, "legacy_alter_table"),
            reuse(kTheirs, theirs, sqlite3_reset, "legacy_alter_table"));
  sqlite3_close(theirs);
  sqlio_close(ours);
}

// Transaction state while a PRAGMA's rows are read: a table PRAGMA reads
// the schema in a transaction (READ), a flag's value in none.
TEST(PragmaTest, TransactionStateAsSqlite) {
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
  ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  kTheirs.run(theirs, "CREATE TABLE t(a, b)");
  kOurs.run(ours, "CREATE TABLE t(a, b)");
  for (const char* sql : {"PRAGMA table_info(t)", "PRAGMA foreign_keys"}) {
    SCOPED_TRACE(sql);
    sqlite3_stmt* a = nullptr;
    sqlio_stmt* b = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(theirs, sql, -1, &a, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlio_prepare_v2(ours, sql, -1, &b, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlite3_step(a), SQLITE_ROW);
    ASSERT_EQ(sqlio_step(b), SQLIO_ROW);
    EXPECT_EQ(sqlio_txn_state(ours, nullptr), sqlite3_txn_state(theirs, nullptr));
    sqlite3_finalize(a);
    sqlio_finalize(b);
    EXPECT_EQ(sqlio_txn_state(ours, nullptr), sqlite3_txn_state(theirs, nullptr));
  }
  sqlite3_close(theirs);
  sqlio_close(ours);
}

// With foreign_keys on, a write reads no more of the schema than its own
// table: it does not conflict with a commit that creates another table
// (with and without foreign keys somewhere in the database).
TEST(PragmaTest, AWriteWithForeignKeysOnConflictsWithNoOtherDdl) {
  for (const bool with_foreign_keys : {false, true}) {
    SCOPED_TRACE(with_foreign_keys);
    TempDir dir;
    const std::string path = written_by_sqlite(
        dir, with_foreign_keys ? "CREATE TABLE p(id INTEGER PRIMARY KEY); CREATE TABLE c(a REFERENCES p);"
                                 "CREATE TABLE t(x);"
                               : "CREATE TABLE t(x);");
    sqlio_db* a = nullptr;
    sqlio_db* b = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    EXPECT_EQ(kOurs.run(a, "PRAGMA foreign_keys = ON"), "ro=1 cols=\nend 101");
    kOurs.run(a, "BEGIN");
    EXPECT_EQ(kOurs.run(a, "INSERT INTO t VALUES (1)"), "ro=0 cols=\nend 101");
    EXPECT_EQ(kOurs.run(b, "CREATE TABLE unrelated(y)"), "ro=0 cols=\nend 101");
    EXPECT_EQ(kOurs.run(a, "COMMIT"), "ro=1 cols=\nend 101");
    sqlio_close(a);
    sqlio_close(b);
  }
}

// A table created in a transaction is seen by the PRAGMAs of that
// transaction, and by nobody else's until it commits.
TEST(PragmaTest, TheSchemaAsTheTransactionSeesIt) {
  TempDir dir;
  const std::string path = dir.file("txn.db");
  sqlio_db* a = nullptr;
  sqlio_db* b = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  const auto rows = [](sqlio_db* db, const char* sql) { return kOurs.run(db, sql); };
  rows(a, "BEGIN");
  rows(a, "CREATE TABLE t(x INTEGER PRIMARY KEY, y)");
  EXPECT_NE(rows(a, "PRAGMA table_info(t)").find("t:y"), std::string::npos);
  EXPECT_EQ(rows(b, "PRAGMA table_info(t)").find("t:y"), std::string::npos);
  rows(a, "COMMIT");
  EXPECT_NE(rows(b, "PRAGMA table_info(t)").find("t:y"), std::string::npos);
  sqlio_close(a);
  sqlio_close(b);
}

// What sqlio does differently, on purpose.
TEST(PragmaTest, DifferencesByDesign) {
  TempDir dir;
  const std::string path = written_by_sqlite(
      dir,
      "CREATE TABLE p(id INTEGER PRIMARY KEY);"
      "CREATE TABLE c(a INTEGER REFERENCES p(id));"
      "CREATE TABLE lone(a);"
      "CREATE TABLE pp(a);"
      "CREATE TABLE q(a, b, FOREIGN KEY(b) REFERENCES \"PP\"(a));");
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  const auto code = [&](const char* sql) {
    sqlio_stmt* s = nullptr;
    int rc = sqlio_prepare_v2(db, sql, -1, &s, nullptr);
    if (rc == SQLIO_OK) {
      while ((rc = sqlio_step(s)) == SQLIO_ROW) {
      }
      sqlio_finalize(s);
    }
    return rc;
  };
  // A write prepared while foreign_keys was on stays checked until a flag
  // PRAGMA runs (SQLite compiled its foreign key work in).
  EXPECT_EQ(code("PRAGMA foreign_keys = ON"), SQLIO_DONE);
  {
    sqlio_stmt* insert = nullptr;
    sqlio_stmt* off = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(db, "INSERT INTO c VALUES (3)", -1, &insert, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_prepare_v2(db, "PRAGMA foreign_keys = OFF", -1, &off, nullptr), SQLIO_OK);  // set, not run
    EXPECT_EQ(sqlio_step(insert), SQLIO_ERROR);
    sqlio_finalize(insert);
    sqlio_finalize(off);
  }
  EXPECT_EQ(code("PRAGMA foreign_keys = OFF"), SQLIO_DONE);
  // A PRAGMA sqlio does not have is refused (SQLite runs or ignores it).
  EXPECT_EQ(code("PRAGMA cache_size"), SQLIO_ERROR);
  EXPECT_EQ(code("PRAGMA no_such_pragma"), SQLIO_ERROR);
  EXPECT_EQ(code("PRAGMA temp.table_info(p)"), SQLIO_ERROR);
  // foreign_key_check of a table with foreign keys waits for M6-11.
  EXPECT_EQ(code("PRAGMA foreign_key_check(c)"), SQLIO_ERROR);
  EXPECT_EQ(code("PRAGMA foreign_key_check"), SQLIO_ERROR);
  EXPECT_EQ(code("PRAGMA foreign_key_check(lone)"), SQLIO_DONE);
  // Foreign keys unenforced: with foreign_keys off, writes go as in SQLite.
  EXPECT_EQ(code("INSERT INTO p VALUES (1)"), SQLIO_DONE);
  EXPECT_EQ(code("INSERT INTO c VALUES (7)"), SQLIO_DONE);
  // With it on, a table a foreign key joins is not written unchecked.
  EXPECT_EQ(code("PRAGMA foreign_keys = ON"), SQLIO_DONE);
  EXPECT_EQ(code("INSERT INTO c VALUES (1)"), SQLIO_ERROR);
  EXPECT_EQ(code("UPDATE p SET id = 2"), SQLIO_ERROR);
  EXPECT_EQ(code("DELETE FROM p"), SQLIO_ERROR);
  EXPECT_EQ(code("DROP TABLE p"), SQLIO_ERROR);
  EXPECT_EQ(code("INSERT INTO lone VALUES (1)"), SQLIO_DONE);
  EXPECT_EQ(code("INSERT INTO c SELECT a FROM lone"), SQLIO_ERROR);
  EXPECT_EQ(code("INSERT INTO q VALUES (1)"), SQLIO_ERROR);   // a table-level FOREIGN KEY
  EXPECT_EQ(code("INSERT INTO pp VALUES (1)"), SQLIO_ERROR);  // referenced as "PP"
  EXPECT_EQ(code("BEGIN"), SQLIO_DONE);
  EXPECT_EQ(code("INSERT INTO c VALUES (1)"), SQLIO_ERROR);
  EXPECT_EQ(code("INSERT INTO lone VALUES (2)"), SQLIO_DONE);
  EXPECT_EQ(code("COMMIT"), SQLIO_DONE);
  EXPECT_EQ(code("PRAGMA foreign_keys = OFF"), SQLIO_DONE);
  EXPECT_EQ(code("INSERT INTO c VALUES (2)"), SQLIO_DONE);
  sqlio_close(db);
}

}  // namespace

