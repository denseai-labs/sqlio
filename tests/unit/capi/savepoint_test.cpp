// Savepoints through the C ABI (roadmap M6-6; FR-TX-10), against SQLite
// 3.55.0: one scenario run on both engines gives the same result of every
// statement (rows, result code, sqlite3_stmt_readonly) and the same
// autocommit state after it: SAVEPOINT outside a transaction begins one,
// RELEASE of that savepoint commits, ROLLBACK TO keeps the savepoint, names
// match case-insensitively (the newest of a name), DDL and DROP TABLE are
// taken back with the rows, and every form of the grammar.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using sqlio::test_support::TempDir;

const char* const kScenario[] = {
    "CREATE TABLE t(a INTEGER PRIMARY KEY, b)",
    "SAVEPOINT s1",  // begins a transaction
    "INSERT INTO t VALUES (1, 'x')",
    "SAVEPOINT s2",
    "INSERT INTO t VALUES (2, 'y')",
    "SELECT * FROM t ORDER BY a",
    "ROLLBACK TO s2",
    "SELECT * FROM t ORDER BY a",
    "INSERT INTO t VALUES (3, 'z')",
    "ROLLBACK TO SAVEPOINT s1",  // s1 stays, and its transaction
    "SELECT * FROM t ORDER BY a",
    "INSERT INTO t VALUES (4, 'w')",
    "RELEASE s1",  // commits
    "SELECT * FROM t ORDER BY a",
    "ROLLBACK TO s1",  // no such savepoint now
    "RELEASE s1",
    // Inside BEGIN: the newest savepoint of a name, in any case.
    "BEGIN",
    "SAVEPOINT a",
    "INSERT INTO t VALUES (5, 'a')",
    "SAVEPOINT b",
    "INSERT INTO t VALUES (6, 'b')",
    "SAVEPOINT \"A\"",
    "INSERT INTO t VALUES (7, 'A')",
    "ROLLBACK TRANSACTION TO SAVEPOINT a",  // the newest, "A"
    "SELECT * FROM t ORDER BY a",
    "RELEASE SAVEPOINT b",  // b and the "A" after it go
    "ROLLBACK TO b",        // no such savepoint now
    "ROLLBACK TO A",        // the first, a
    "SELECT * FROM t ORDER BY a",
    "RELEASE nosuch",
    "ROLLBACK TO nosuch",
    "RELEASE a",  // not the one that began the transaction: no commit
    "SELECT * FROM t ORDER BY a",
    "COMMIT",
    "SELECT * FROM t ORDER BY a",
    // DDL and DROP TABLE are taken back with the rows.
    "SAVEPOINT d",
    "CREATE TABLE u(x)",
    "INSERT INTO u VALUES (1)",
    "SELECT * FROM u",
    "ROLLBACK TO d",
    "SELECT * FROM u",
    "RELEASE d",
    "SELECT name FROM sqlite_schema ORDER BY name",
    "SAVEPOINT e",
    "DROP TABLE t",
    "SELECT * FROM t",
    "ROLLBACK TO e",
    "SELECT * FROM t ORDER BY a",
    "RELEASE e",
    // A table written, then dropped after a savepoint: ROLLBACK TO brings
    // back the table and the writes made before the savepoint.
    "BEGIN",
    "INSERT INTO t VALUES (40, 'before')",
    "SAVEPOINT e2",
    "DROP TABLE t",
    "ROLLBACK TO e2",
    "SELECT * FROM t WHERE a = 40",
    "ROLLBACK",
    // UPDATE and DELETE; a full ROLLBACK ends every savepoint.
    "BEGIN",
    "UPDATE t SET b = 'q' WHERE a = 1",
    "SAVEPOINT f",
    "DELETE FROM t",
    "SELECT * FROM t",
    "ROLLBACK TO f",
    "SELECT * FROM t ORDER BY a",
    "SAVEPOINT g",
    "ROLLBACK",
    "ROLLBACK TO f",
    "SELECT * FROM t ORDER BY a",
    // BEGIN inside a transaction a savepoint began; COMMIT ends savepoints.
    "SAVEPOINT h",
    "BEGIN",
    "SAVEPOINT i",
    "INSERT INTO t VALUES (8, 'h')",
    "COMMIT",
    "RELEASE h",
    "SELECT * FROM t ORDER BY a",
    // A savepoint written as a string, and a statement failing inside one
    // taking back only itself.
    "SAVEPOINT 'quoted'",
    "INSERT INTO t VALUES (9, 'q')",
    "INSERT INTO t VALUES (9, 'again')",
    "RELEASE \"quoted\"",
    "SELECT * FROM t ORDER BY a",
    // A key inserted and taken back is inserted again.
    "SAVEPOINT k",
    "INSERT INTO t VALUES (30, 'k')",
    "ROLLBACK TO k",
    "INSERT INTO t VALUES (30, 'k again')",
    "RELEASE k",
    "SELECT * FROM t WHERE a = 30",
};

template <typename Db, typename Stmt, typename Int>
struct Engine {
  int (*prepare)(Db*, const char*, int, Stmt**, const char**);
  int (*step)(Stmt*);
  int (*finalize)(Stmt*);
  int (*column_count)(Stmt*);
  int (*column_type)(Stmt*, int);
  Int (*column_int64)(Stmt*, int);
  const unsigned char* (*column_text)(Stmt*, int);
  int (*readonly)(Stmt*);
  int (*autocommit)(Db*);

  std::string run(Db* db, const char* sql) const {
    Stmt* s = nullptr;
    int rc = prepare(db, sql, -1, &s, nullptr);
    std::string out;
    if (rc != 0) {
      out = "prepare " + std::to_string(rc);  // messages differ by design (fixed texts)
    } else {
      out = "ro=" + std::to_string(readonly(s) != 0);
      while ((rc = step(s)) == 100) {
        out += " |";
        for (int i = 0; i < column_count(s); ++i) {
          if (column_type(s, i) == 1) {
            out += std::to_string(column_int64(s, i)) + ",";
          } else if (column_type(s, i) == 3) {
            out += std::string(reinterpret_cast<const char*>(column_text(s, i))) + ",";
          } else {
            out += "?,";
          }
        }
      }
      out += " end " + std::to_string(rc);
      finalize(s);
    }
    return out + " auto=" + std::to_string(autocommit(db));
  }
};

const Engine<sqlite3, sqlite3_stmt, sqlite3_int64> kTheirs{
    sqlite3_prepare_v2, sqlite3_step, sqlite3_finalize,    sqlite3_column_count, sqlite3_column_type,
    sqlite3_column_int64, sqlite3_column_text, sqlite3_stmt_readonly, sqlite3_get_autocommit};
const Engine<sqlio_db, sqlio_stmt, sqlio_int64> kOurs{
    sqlio_prepare_v2,  sqlio_step,         sqlio_finalize,      sqlio_column_count, sqlio_column_type,
    sqlio_column_int64, sqlio_column_text, sqlio_stmt_readonly, sqlio_get_autocommit};

TEST(SavepointTest, MatchesSqlite) {
  sqlite3* theirs = nullptr;
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
  ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  for (const char* sql : kScenario) EXPECT_EQ(kOurs.run(ours, sql), kTheirs.run(theirs, sql)) << sql;
  sqlite3_close(theirs);
  sqlio_close(ours);
}

// What a savepoint's writes do to others: taken back, they never commit;
// released, they commit with the transaction. The reads made since a
// savepoint stay in the read set after ROLLBACK TO (ADR-0011 "Savepoints":
// stricter than SQLite needs, never wrong), so a row read and then taken
// back still conflicts with a concurrent change to it.
TEST(SavepointTest, WritesTakenBackNeverCommitAndReadsStay) {
  TempDir dir;
  const std::string path = dir.file("savepoints.db");
  sqlio_db* a = nullptr;
  sqlio_db* b = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  const auto run = [](sqlio_db* db, const char* sql) { return kOurs.run(db, sql); };
  run(a, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)");
  run(a, "INSERT INTO t VALUES (1, 'one'), (2, 'two')");

  run(a, "SAVEPOINT outer");
  run(a, "INSERT INTO t VALUES (10, 'kept')");
  run(a, "SAVEPOINT inner");
  run(a, "INSERT INTO t VALUES (11, 'taken back')");
  run(a, "ROLLBACK TO inner");
  EXPECT_EQ(run(b, "SELECT a FROM t ORDER BY a"), "ro=1 |1, |2, end 101 auto=1");  // nothing yet
  EXPECT_EQ(run(a, "RELEASE outer"), "ro=1 end 101 auto=1");
  EXPECT_EQ(run(b, "SELECT a FROM t ORDER BY a"), "ro=1 |1, |2, |10, end 101 auto=1");

  // A row read since a savepoint, then taken back: the read stays. With no
  // write left the transaction reads only, and its snapshot is consistent:
  // it commits (ADR-0001). With another write left, the read is validated.
  for (const bool other_write : {false, true}) {
    SCOPED_TRACE(other_write);
    run(a, "BEGIN");
    run(a, "SAVEPOINT s");
    run(a, "UPDATE t SET b = 'mine' WHERE a = 1");
    run(a, "ROLLBACK TO s");
    if (other_write) run(a, "INSERT INTO t VALUES (20, 'other')");
    EXPECT_EQ(run(b, "UPDATE t SET b = 'theirs' WHERE a = 1"), "ro=0 end 101 auto=1");
    // SQLITE_BUSY (extended SQLITE_BUSY_SNAPSHOT): rolled back.
    EXPECT_EQ(run(a, "COMMIT"), other_write ? "ro=1 end 5 auto=1" : "ro=1 end 101 auto=1");
    EXPECT_EQ(run(b, "SELECT b FROM t WHERE a = 1"), "ro=1 |theirs, end 101 auto=1");
    EXPECT_EQ(run(b, "SELECT a FROM t WHERE a = 20"), "ro=1 end 101 auto=1");  // never committed
  }

  // A key inserted and taken back, then inserted by another connection: the
  // commit (which still writes) fails on the key's absence it checked, as
  // a conflict, not as a lost uniqueness race (ADR-0011 "Savepoints").
  run(a, "BEGIN");
  run(a, "SAVEPOINT s");
  run(a, "INSERT INTO t VALUES (50, 'mine')");
  run(a, "ROLLBACK TO s");
  run(a, "INSERT INTO t VALUES (51, 'other')");
  EXPECT_EQ(run(b, "INSERT INTO t VALUES (50, 'theirs')"), "ro=0 end 101 auto=1");
  EXPECT_EQ(run(a, "COMMIT"), "ro=1 end 5 auto=1");  // SQLITE_BUSY, not SQLITE_CONSTRAINT (19)
  sqlio_close(a);
  sqlio_close(b);
}

// AUTOINCREMENT's sqlite_sequence follows ROLLBACK TO: a row id inserted
// and taken back does not reach it (read back by SQLite from the file).
TEST(SavepointTest, RollbackToTakesBackTheSequence) {
  TempDir dir;
  const std::string path = dir.file("sequence.db");
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  for (const char* sql : {"CREATE TABLE ai(id INTEGER PRIMARY KEY AUTOINCREMENT, v)", "SAVEPOINT j",
                          "INSERT INTO ai VALUES (10, 'x')", "ROLLBACK TO j", "INSERT INTO ai VALUES (3, 'y')",
                          "RELEASE j"}) {
    EXPECT_NE(kOurs.run(db, sql).find("end 101"), std::string::npos) << sql;
  }
  sqlio_close(db);
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &theirs), SQLITE_OK);
  EXPECT_EQ(kTheirs.run(theirs, "SELECT name, seq FROM sqlite_sequence"), "ro=1 |ai,3, end 101 auto=1");
  EXPECT_EQ(kTheirs.run(theirs, "SELECT id FROM ai"), "ro=1 |3, end 101 auto=1");
  sqlite3_close(theirs);
}

// A SELECT reading across ROLLBACK TO, against SQLite: without a schema
// change it reads on in the restored state (SQLite re-seeks its cursor; 100
// rows, past a batch of sqlio's cursor); after one it fails with
// SQLITE_ABORT_ROLLBACK.
template <typename Db, typename Stmt, typename Int>
std::string select_across_rollback_to(const Engine<Db, Stmt, Int>& e, Db* db, bool schema_change) {
  std::string setup = "CREATE TABLE t(a INTEGER PRIMARY KEY, b)";
  e.run(db, setup.c_str());
  e.run(db, "BEGIN");
  for (int i = 1; i <= 100; ++i) e.run(db, ("INSERT INTO t VALUES (" + std::to_string(i) + ", 'old')").c_str());
  if (schema_change) e.run(db, "CREATE TABLE u(x)");
  e.run(db, "SAVEPOINT s");
  e.run(db, "UPDATE t SET b = 'new'");
  e.run(db, "INSERT INTO t VALUES (200, 'new row')");
  Stmt* select = nullptr;
  e.prepare(db, "SELECT a, b FROM t", -1, &select, nullptr);
  std::string out;
  int rc = e.step(select);
  out += std::to_string(rc) + ":" + std::string(reinterpret_cast<const char*>(e.column_text(select, 1))) + " ";
  out += e.run(db, "ROLLBACK TO s") + " ";
  int news = 0;
  int olds = 0;
  while ((rc = e.step(select)) == 100) {
    const std::string b = reinterpret_cast<const char*>(e.column_text(select, 1));
    if (b == "old") ++olds; else ++news;
  }
  out += "old=" + std::to_string(olds) + " new=" + std::to_string(news) + " end=" + std::to_string(rc);
  e.finalize(select);
  e.run(db, "ROLLBACK");
  return out;
}

TEST(SavepointTest, ASelectAcrossRollbackToAsSqlite) {
  for (const bool schema_change : {false, true}) {
    SCOPED_TRACE(schema_change);
    sqlite3* theirs = nullptr;
    sqlio_db* ours = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &theirs), SQLITE_OK);
    ASSERT_EQ(sqlio_open_v2(":memory:", &ours, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
    sqlite3_extended_result_codes(theirs, 1);
    sqlio_extended_result_codes(ours, 1);
    const std::string expected = select_across_rollback_to(kTheirs, theirs, schema_change);
    EXPECT_EQ(select_across_rollback_to(kOurs, ours, schema_change), expected);
    if (!schema_change) {
      EXPECT_NE(expected.find("old=99 new=0 end=101"), std::string::npos) << expected;
    }
    sqlite3_close(theirs);
    sqlio_close(ours);
  }
}

// RELEASE of the savepoint that began the transaction commits it: a wait for
// the exclusive writer that times out keeps the transaction and its
// savepoints (RELEASE and ROLLBACK TO run again); a conflict rolls it back
// and ends them.
TEST(SavepointTest, AReleaseThatCommitsAsCommitDoes) {
  TempDir dir;
  const std::string path = dir.file("release.db");
  sqlio_db* a = nullptr;
  sqlio_db* x = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &x, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  const auto run = [](sqlio_db* db, const char* sql) { return kOurs.run(db, sql); };
  run(a, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)");
  run(a, "INSERT INTO t VALUES (1, 'one')");
  ASSERT_EQ(sqlio_busy_timeout(a, 50), SQLIO_OK);

  run(a, "SAVEPOINT s");
  run(a, "INSERT INTO t VALUES (2, 'two')");
  EXPECT_EQ(run(x, "BEGIN IMMEDIATE"), "ro=0 end 101 auto=0");
  EXPECT_EQ(run(a, "RELEASE s"), "ro=1 end 5 auto=0");  // SQLITE_BUSY: still in the transaction
  EXPECT_EQ(run(x, "COMMIT"), "ro=1 end 101 auto=1");
  EXPECT_EQ(run(a, "ROLLBACK TO s"), "ro=1 end 101 auto=0");  // the savepoint is still there
  run(a, "INSERT INTO t VALUES (3, 'three')");
  EXPECT_EQ(run(a, "RELEASE s"), "ro=1 end 101 auto=1");
  EXPECT_EQ(run(x, "SELECT a FROM t ORDER BY a"), "ro=1 |1, |3, end 101 auto=1");

  run(a, "SAVEPOINT s");
  run(a, "UPDATE t SET b = 'mine' WHERE a = 1");
  EXPECT_EQ(run(x, "UPDATE t SET b = 'theirs' WHERE a = 1"), "ro=0 end 101 auto=1");
  EXPECT_EQ(run(a, "RELEASE s"), "ro=1 end 5 auto=1");  // a conflict: rolled back
  EXPECT_EQ(run(a, "RELEASE s"), "ro=1 end 1 auto=1");  // no such savepoint
  sqlio_close(a);
  sqlio_close(x);
}

// An interrupted write rolls the transaction back (SQL spec §9) and ends
// its savepoints.
TEST(SavepointTest, AnInterruptedWriteEndsTheSavepoints) {
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(":memory:", &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  kOurs.run(db, "CREATE TABLE t(a)");
  kOurs.run(db, "INSERT INTO t VALUES (1), (2), (3)");
  kOurs.run(db, "SAVEPOINT s");
  kOurs.run(db, "INSERT INTO t VALUES (4)");
  sqlio_stmt* select = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(db, "SELECT a FROM t", -1, &select, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(select), SQLIO_ROW);  // keeps the interrupt flag set while it runs
  sqlio_interrupt(db);
  EXPECT_EQ(kOurs.run(db, "INSERT INTO t VALUES (5)"), "ro=0 end 9 auto=1");  // SQLITE_INTERRUPT
  sqlio_finalize(select);
  EXPECT_EQ(kOurs.run(db, "RELEASE s"), "ro=1 end 1 auto=1");  // no such savepoint
  EXPECT_EQ(kOurs.run(db, "SELECT a FROM t"), "ro=1 |1, |2, |3, end 101 auto=1");
  sqlio_close(db);
}

}  // namespace
