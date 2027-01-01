// The tables with indexes of files SQLite wrote (roadmap M6-6c): read as
// SQLite reads them, from their own b-tree, and not written (INSERT,
// UPDATE, DELETE and DROP TABLE refused) until M6-5 keeps their indexes in
// step. The file's other tables are written as before, and SQLite finds
// the file and the indexes intact afterwards.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using sqlio::test_support::OracleDb;
using sqlio::test_support::TempDir;
using Rows = std::vector<std::vector<std::string>>;

Rows query(sqlio_db* db, const std::string& sql) {
  Rows rows;
  sqlio_stmt* s = nullptr;
  EXPECT_EQ(sqlio_prepare_v2(db, sql.c_str(), -1, &s, nullptr), SQLIO_OK) << sql << ": " << sqlio_errmsg(db);
  int rc;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) {
    std::vector<std::string> row;
    for (int i = 0; i < sqlio_column_count(s); ++i) {
      const unsigned char* text = sqlio_column_text(s, i);
      row.emplace_back(text != nullptr ? reinterpret_cast<const char*>(text) : "NULL");
    }
    rows.push_back(std::move(row));
  }
  EXPECT_EQ(rc, SQLIO_DONE) << sql << ": " << sqlio_errmsg(db);
  sqlio_finalize(s);
  return rows;
}

// The statement's result code, and its message when it fails.
int run(sqlio_db* db, const std::string& sql, std::string* message = nullptr) {
  sqlio_stmt* s = nullptr;
  int rc = sqlio_prepare_v2(db, sql.c_str(), -1, &s, nullptr);
  if (rc == SQLIO_OK) {
    while ((rc = sqlio_step(s)) == SQLIO_ROW) {
    }
  }
  if (message != nullptr) *message = sqlio_errmsg(db);
  sqlio_finalize(s);
  return rc;
}

// A file SQLite wrote: tables with an index, UNIQUE columns and a
// PRIMARY KEY that is not the rowid, rows of every storage class over many
// pages (overflow pages included), some deleted; and a plain table.
void write_file(const std::string& path) {
  OracleDb db(path);
  db.exec(
      "CREATE TABLE t1(a INTEGER PRIMARY KEY, b TEXT, c UNIQUE, d);"
      "CREATE INDEX t1_b ON t1(b);"
      "CREATE INDEX t1_db ON t1(d, b);"
      "CREATE TABLE t2(x, y, z, PRIMARY KEY (x, y));"
      "CREATE TABLE t3(k TEXT UNIQUE COLLATE NOCASE, v REAL);"
      "CREATE TABLE plain(a INTEGER PRIMARY KEY, b);"
      "BEGIN;");
  for (int i = 1; i <= 1500; ++i) {
    const std::string n = std::to_string(i);
    std::string d;
    switch (i % 5) {
      case 0: d = "NULL"; break;
      case 1: d = n + ".25"; break;
      case 2: d = "X'" + std::string(static_cast<std::size_t>(i % 7 + 1) * 2, 'a') + "'"; break;
      case 3: d = "'" + std::string(static_cast<std::size_t>(i % 3 == 0 ? 5000 : 20), 'x') + "'"; break;
      default: d = n; break;
    }
    db.exec("INSERT INTO t1 VALUES (" + n + ", 'b" + std::to_string(i % 37) + "', 'c" + n + "', " + d + ");");
    db.exec("INSERT INTO t2 VALUES (" + std::to_string(i % 50) + ", 'y" + n + "', " + std::to_string(i * 3) + ");");
    if (i <= 300) db.exec("INSERT INTO t3 VALUES ('Key" + n + "', " + n + ".5);");
  }
  db.exec("DELETE FROM t1 WHERE a % 11 = 0; DELETE FROM t2 WHERE z % 7 = 0; INSERT INTO plain VALUES (1, 'p'); COMMIT;");
}

const char* const kReads[] = {
    "SELECT rowid, quote(a), quote(b), quote(c), quote(d) FROM t1 ORDER BY rowid",
    "SELECT a, d FROM t1 WHERE b = 'b5' ORDER BY a",
    "SELECT a FROM t1 WHERE c = 'c777'",
    "SELECT a, typeof(d) FROM t1 WHERE a > 1400 ORDER BY a DESC LIMIT 20",
    "SELECT rowid, quote(x), quote(y), quote(z) FROM t2 ORDER BY rowid",
    "SELECT z FROM t2 WHERE x = 7 AND y = 'y1007'",
    "SELECT rowid, quote(k), quote(v) FROM t3 ORDER BY rowid",
    "SELECT v FROM t3 WHERE k = 'KEY42'",
};

TEST(IndexedReadTest, TheTablesWithIndexesOfASqliteFileReadAsInSqlite) {
  TempDir dir;
  const std::string path = dir.file("indexed.db");
  write_file(path);
  std::vector<Rows> expected;
  {
    OracleDb theirs(path);
    for (const char* sql : kReads) expected.push_back(theirs.query(sql));
  }
  for (const int flags : {SQLIO_OPEN_READWRITE, SQLIO_OPEN_READONLY}) {
    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, flags, nullptr), SQLIO_OK);
    for (std::size_t i = 0; i < std::size(kReads); ++i) {
      SCOPED_TRACE(kReads[i]);
      EXPECT_FALSE(expected[i].empty());
      EXPECT_EQ(query(db, kReads[i]), expected[i]);
    }
    sqlio_close(db);
  }
}

TEST(IndexedReadTest, TheyAreNotWrittenAndTheFileStaysIntact) {
  TempDir dir;
  const std::string path = dir.file("indexed.db");
  write_file(path);
  Rows before;
  {
    OracleDb theirs(path);
    before = theirs.query(kReads[0]);
  }
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  const char* const refused[] = {
      "INSERT INTO t1(b, c) VALUES ('new', 'cnew')",
      "UPDATE t1 SET d = 0 WHERE a = 1",
      "DELETE FROM t1 WHERE a = 2",
      "DELETE FROM t2",
      "INSERT INTO t3 VALUES ('other', 1)",
      "INSERT INTO t3 VALUES ('a', 1), ('b', 2)",
      "INSERT INTO t1(b, c) SELECT b, a FROM plain",
      "DROP TABLE t1",
      "DROP TABLE IF EXISTS t3",
  };
  for (const char* sql : refused) {
    SCOPED_TRACE(sql);
    std::string message;
    EXPECT_EQ(run(db, sql, &message), SQLIO_ERROR);
    EXPECT_NE(message.find("M6-5"), std::string::npos) << message;
  }
  // In a transaction, the refused statement fails alone; the plain
  // table's writes commit.
  ASSERT_EQ(run(db, "BEGIN"), SQLIO_DONE);
  ASSERT_EQ(run(db, "INSERT INTO plain VALUES (2, 'q')"), SQLIO_DONE);
  EXPECT_EQ(run(db, "UPDATE t1 SET b = 'x'"), SQLIO_ERROR);
  EXPECT_EQ(run(db, "DELETE FROM t3 WHERE rowid = 1"), SQLIO_ERROR);
  ASSERT_EQ(run(db, "INSERT INTO plain SELECT a + 100, b FROM t1 WHERE a < 10"), SQLIO_DONE);
  ASSERT_EQ(run(db, "COMMIT"), SQLIO_DONE);
  ASSERT_EQ(run(db, "DELETE FROM plain WHERE a = 1"), SQLIO_DONE);
  EXPECT_EQ(query(db, "SELECT a FROM plain ORDER BY a"),
            (Rows{{"2"}, {"101"}, {"102"}, {"103"}, {"104"}, {"105"}, {"106"}, {"107"}, {"108"}, {"109"}}));
  sqlio_close(db);

  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
  EXPECT_EQ(theirs.query(kReads[0]), before);
  EXPECT_EQ(theirs.query("SELECT a FROM t1 INDEXED BY t1_b WHERE b = 'b5' ORDER BY a"),
            theirs.query("SELECT a FROM t1 NOT INDEXED WHERE b = 'b5' ORDER BY a"));
  EXPECT_EQ(theirs.query("SELECT count(*) FROM plain"), (Rows{{"10"}}));
}

// Where nothing may be written anyway (a read-only connection, a file
// that is read-only for sqlio), a write to such a table is refused as
// SQLite refuses it: the statement prepares, and fails with
// SQLITE_READONLY when it runs.
TEST(IndexedReadTest, WhereNothingMayBeWrittenTheRefusalIsReadOnly) {
  TempDir dir;
  const std::string path = dir.file("indexed.db");
  write_file(path);
  const std::string view_path = dir.file("with_view.db");
  {
    OracleDb db(view_path);
    db.exec("CREATE TABLE t(a UNIQUE); INSERT INTO t VALUES (1); CREATE VIEW v AS SELECT a FROM t;");
  }
  struct Case {
    const char* file;
    int flags;
    bool engine_writable;  // another connection has the file open for writing
  };
  const Case cases[] = {{"indexed", SQLIO_OPEN_READONLY, false},
                        {"indexed", SQLIO_OPEN_READONLY, true},
                        {"with_view", SQLIO_OPEN_READWRITE, false}};
  for (const Case& c : cases) {
    SCOPED_TRACE(std::string(c.file) + (c.engine_writable ? ", beside a writer" : ""));
    const std::string file = std::string(c.file) == "indexed" ? path : view_path;
    sqlio_db* writer = nullptr;
    if (c.engine_writable) {
      ASSERT_EQ(sqlio_open_v2(file.c_str(), &writer, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    }
    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(file.c_str(), &db, c.flags, nullptr), SQLIO_OK);
    const std::string table = std::string(c.file) == "indexed" ? "t1" : "t";
    for (const std::string& sql : {"DELETE FROM " + table, "UPDATE " + table + " SET rowid = rowid",
                                   "INSERT INTO " + table + " DEFAULT VALUES", "DROP TABLE " + table}) {
      SCOPED_TRACE(sql);
      sqlio_stmt* s = nullptr;
      ASSERT_EQ(sqlio_prepare_v2(db, sql.c_str(), -1, &s, nullptr), SQLIO_OK) << sqlio_errmsg(db);
      EXPECT_EQ(sqlio_step(s), SQLIO_READONLY) << sqlio_errmsg(db);
      sqlio_finalize(s);
    }
    EXPECT_FALSE(query(db, "SELECT * FROM " + table).empty());
    sqlio_close(db);
    if (writer != nullptr) sqlio_close(writer);
  }
}

}  // namespace
