// Tables with indexes written (roadmap M6-5a; ADR-0011): the same writes on
// two copies of a file SQLite wrote, one through SQLite and one through
// sqlio, succeed and fail alike (SQLITE_CONSTRAINT_UNIQUE and
// _PRIMARYKEY, collations, NULLs, rowid moves, statement rollback,
// savepoints), leave the same rows and the same index order, and SQLite
// finds sqlio's copy intact. Between connections, a lost uniqueness race
// fails the commit with CONSTRAINT, a key freed meanwhile does not.

#include "sqlio/sqlio.h"

#include "core/test_points.h"
#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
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

// The statements of `sql` up to the first that fails, as sqlite3_exec runs
// them: SQLIO_OK, or that one's extended result code and its message.
int run(sqlio_db* db, const std::string& sql, std::string* message = nullptr) {
  const char* next = sql.c_str();
  while (*next != '\0') {
    sqlio_stmt* s = nullptr;
    const char* tail = nullptr;
    int rc = sqlio_prepare_v2(db, next, -1, &s, &tail);
    if (rc == SQLIO_OK && s != nullptr) {
      while ((rc = sqlio_step(s)) == SQLIO_ROW) {
      }
    }
    sqlio_finalize(s);
    if (rc != SQLIO_OK && rc != SQLIO_DONE) {
      if (message != nullptr) *message = sqlio_errmsg(db);
      return sqlio_extended_errcode(db);
    }
    next = tail;
  }
  return SQLIO_OK;
}

int run(sqlite3* db, const std::string& sql) {
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
  return rc == SQLITE_OK ? SQLITE_OK : sqlite3_extended_errcode(db);
}

void write_file(const std::string& path) {
  OracleDb db(path);
  db.exec(
      "PRAGMA page_size = 1024;"
      "CREATE TABLE t1(a INTEGER PRIMARY KEY, b TEXT, c UNIQUE, d);"
      "CREATE INDEX t1_b ON t1(b);"
      "CREATE INDEX t1_db ON t1(d DESC, b COLLATE NOCASE);"
      "CREATE TABLE t2(x, y, z, PRIMARY KEY (x, y));"
      "CREATE TABLE t3(k TEXT UNIQUE COLLATE NOCASE, v REAL);"
      "CREATE TABLE u(p UNIQUE, q UNIQUE, r);"
      "CREATE TABLE m(a, b, c, UNIQUE (a, b));"
      "CREATE TABLE rt(k TEXT COLLATE RTRIM UNIQUE);"
      "CREATE TABLE plain(a INTEGER PRIMARY KEY, b);"
      "CREATE TABLE pu(a TEXT PRIMARY KEY, b UNIQUE);"
      "CREATE TABLE up(b UNIQUE, a TEXT PRIMARY KEY);"
      "CREATE TABLE ui(a, b); CREATE UNIQUE INDEX ui_b ON ui(b); CREATE UNIQUE INDEX ui_a ON ui(a);"
      "CREATE TABLE pe(a TEXT PRIMARY KEY, b); CREATE UNIQUE INDEX pe_b ON pe(b);"
      "CREATE TABLE big(p UNIQUE, q, r, UNIQUE (q, r));"
      "BEGIN;"
      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)"
      " INSERT INTO t1 SELECT i, 'b' || (i % 23), CASE i % 4 WHEN 0 THEN NULL WHEN 1 THEN i WHEN 2 THEN i + 0.5"
      " ELSE 'c' || i END, CASE i % 3 WHEN 0 THEN NULL ELSE printf('%.*c', i % 90, 'd') END FROM n;"
      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 100)"
      " INSERT INTO t2 SELECT i % 10, i, i * 3 FROM n;"
      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 50)"
      " INSERT INTO t3 SELECT 'Key' || i, i + 0.25 FROM n;"
      "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 20)"
      " INSERT INTO u SELECT i, 'q' || i, i FROM n;"
      "INSERT INTO m VALUES (1, 1, 'x'), (1, 2, 'y'), (NULL, 1, 'n1'), (NULL, 1, 'n2');"
      "INSERT INTO rt VALUES ('a'), ('b ');"
      "INSERT INTO pu VALUES ('k1', 1), ('k2', 2); INSERT INTO up VALUES (1, 'k1'), (2, 'k2');"
      "INSERT INTO ui VALUES (1, 1), (2, 2); INSERT INTO pe VALUES ('k1', 1); INSERT INTO big VALUES (1, 'a', 'b');"
      "COMMIT;");
}

// Each statement's outcome is compared, not assumed: the script covers
// what succeeds and what a unique index refuses.
const char* const kWrites[] = {
    "INSERT INTO t1(a, b, c, d) VALUES (401, 'new', 'fresh', 'dd')",
    "INSERT INTO t1(a, b, c) VALUES (402, 'dup', 'c3')",            // UNIQUE c taken
    "INSERT INTO t1(a, b, c) VALUES (402, 'dup', 5)",               // 5 is taken
    "INSERT INTO t1(a, b, c) VALUES (402, 'dup', 2.5)",             // 2.5 is taken (i + 0.5)
    "INSERT INTO t1(a, b, c) VALUES (402, 'dup', 9.0)",             // 9.0 = 9: taken
    "INSERT INTO t1(a, b, c) VALUES (402, 'n1', NULL), (403, 'n2', NULL)",  // NULLs never conflict
    "INSERT INTO t1(b, c) VALUES ('allocated', 'c6')",              // a new rowid, then the unique check
    "INSERT INTO t1(a, b, c) VALUES (1001, 'x', 'u1001'), (1002, 'y', 'u1002'), (1003, 'z', 'c7')",  // the third fails: none stay
    "UPDATE t1 SET c = c || 'x' WHERE typeof(c) = 'text'",
    "UPDATE t1 SET c = 'c11x' WHERE a = 4",                         // taken by row 11 now
    "UPDATE t1 SET b = upper(b) WHERE a % 5 = 0",
    "UPDATE t1 SET a = a + 1000 WHERE a < 10",                      // rowids move, every entry with them
    "UPDATE t1 SET d = NULL WHERE a % 9 = 0",
    "UPDATE t1 SET c = c WHERE a = 13",                             // its own key: no conflict
    "DELETE FROM t1 WHERE a % 7 = 0",
    "INSERT INTO t1(a, b, c) VALUES (404, 'reuse', 14)",            // freed by the delete
    "INSERT INTO t2 VALUES (1, 1, 0)",                              // PRIMARY KEY (x, y) taken
    "INSERT INTO t2 VALUES (NULL, 1, 0), (NULL, 1, 0)",              // a NULL in the key never conflicts
    "INSERT INTO t2 VALUES (1, 1000, 0)",
    "UPDATE t2 SET y = y + 1 WHERE x = 3",                          // row by row: the first move hits the next row
    "UPDATE t2 SET y = y + 1000 WHERE x = 4",
    "DELETE FROM t2 WHERE z % 2 = 0",
    "INSERT INTO t3 VALUES ('KEY1', 0)",                             // NOCASE: 'Key1' is there
    "INSERT INTO t3 VALUES ('key51', 0)",
    "UPDATE t3 SET k = upper(k) WHERE rowid % 3 = 0",               // the same key: its entry rewritten
    "UPDATE t3 SET k = 'KEY2' WHERE k = 'Key3'",
    "INSERT INTO rt VALUES ('a  ')",                                 // RTRIM: 'a' is there
    "INSERT INTO rt VALUES ('b')",                                   // 'b ' is there
    "INSERT INTO rt VALUES (' a')",
    "INSERT INTO u VALUES (1, 'q1', 0)",                             // both keys taken
    "INSERT INTO u VALUES (100, 'q2', 0)",                           // q taken
    "UPDATE u SET p = CASE p WHEN 1 THEN 2 WHEN 2 THEN 1 END WHERE p IN (1, 2)",  // a swap fails row by row
    "UPDATE u SET q = NULL WHERE p < 5",
    "INSERT INTO m VALUES (1, 1, 'dup')",
    "INSERT INTO m VALUES (NULL, 1, 'n3')",
    "INSERT INTO m VALUES (1, 3, 'z')",
    "INSERT INTO t1(a, b, c) SELECT a + 6000, b, c FROM t1 WHERE a = 20",  // from itself: its c taken
    "INSERT INTO t1(a, b, c) SELECT a + 7000, b || 'copy', a + 5000 FROM t1 WHERE a BETWEEN 21 AND 40",
    "BEGIN; INSERT INTO u VALUES (200, 'q200', 0); INSERT INTO u VALUES (200, 'q201', 0)",  // the second fails alone
    "INSERT INTO u VALUES (201, 'q201', 0); COMMIT",
    "BEGIN; SAVEPOINT s; INSERT INTO u VALUES (300, 'q300', 0); ROLLBACK TO s; INSERT INTO u VALUES (300, 'q300', 1); RELEASE s; COMMIT",
    "DELETE FROM u WHERE p = 300; INSERT INTO u VALUES (300, 'again', 2)",
    // Both keys taken: which index SQLite checks first decides the code.
    "INSERT INTO pu(rowid, a, b) VALUES (10, 'k1', 1)",
    "INSERT INTO up(rowid, b, a) VALUES (10, 1, 'k1')",
    "INSERT INTO ui(rowid, a, b) VALUES (10, 1, 1)",
    "INSERT INTO pe(rowid, a, b) VALUES (10, 'k1', 1)",
    "UPDATE pu SET a = 'k1', b = 1 WHERE a = 'k2'",
    "UPDATE up SET a = 'k1', b = 1 WHERE a = 'k2'",
    "INSERT INTO pu(rowid, a, b) VALUES (11, 'k3', 2)",
    "INSERT INTO pu(rowid, a, b) VALUES (12, 'k2', 3)",
    "DELETE FROM t3",
    "INSERT INTO t3 VALUES ('Key1', 1)",
};

// By content: the rowids sqlio gives new rows differ by design (spec §9).
const char* const kDumps[] = {
    "SELECT a, quote(b), quote(c), quote(d) FROM t1 ORDER BY a",
    "SELECT quote(x), quote(y), z FROM t2 ORDER BY x, y, z",
    "SELECT k, v FROM t3 ORDER BY k, v",
    "SELECT p, q, r FROM u ORDER BY p, q, r",
    "SELECT quote(a), b, c FROM m ORDER BY a, b, c",
    "SELECT quote(k) FROM rt ORDER BY k",
};

TEST(IndexedTableWriteTest, WritesSucceedAndFailAsInSqliteAndLeaveTheSameIndexes) {
  TempDir dir;
  const std::string theirs_path = dir.file("theirs.db");
  const std::string ours_path = dir.file("ours.db");
  write_file(theirs_path);
  std::filesystem::copy_file(theirs_path, ours_path);

  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(theirs_path.c_str(), &theirs), SQLITE_OK);
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlio_open_v2(ours_path.c_str(), &ours, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  int failures = 0;
  for (const char* sql : kWrites) {
    SCOPED_TRACE(sql);
    const int expected = run(theirs, sql);
    std::string message;
    EXPECT_EQ(run(ours, sql, &message), expected) << message;
    failures += expected != SQLITE_OK;
  }
  EXPECT_GE(failures, 15) << "the script exercises the refusals";
  sqlio_close(ours);
  sqlite3_close(theirs);

  OracleDb a(theirs_path);
  OracleDb b(ours_path);
  EXPECT_EQ(b.integrity_check(), "ok");
  for (const char* dump : kDumps) {
    SCOPED_TRACE(dump);
    EXPECT_EQ(b.query(dump), a.query(dump));
  }
  // Each index in its own order, as SQLite reads it.
  for (const char* read : {"SELECT a FROM t1 INDEXED BY t1_b ORDER BY b, a",
                           "SELECT a FROM t1 INDEXED BY t1_db ORDER BY d DESC, b COLLATE NOCASE, a",
                           "SELECT a FROM t1 INDEXED BY sqlite_autoindex_t1_1 ORDER BY c, a",
                           "SELECT x, y, z FROM t2 INDEXED BY sqlite_autoindex_t2_1 ORDER BY x, y, z",
                           "SELECT k FROM t3 INDEXED BY sqlite_autoindex_t3_1 ORDER BY k COLLATE NOCASE"}) {
    SCOPED_TRACE(read);
    EXPECT_EQ(b.query(read), a.query(read));
  }
}

// A unique index's check comes before the record's size (OP_MakeRecord):
// a row that both takes a key and is too long is a constraint error, as in
// SQLite with the same length limit, whether its rowid is given or new.
TEST(IndexedTableWriteTest, AUniqueKeyIsCheckedBeforeTheRecordsSize) {
  TempDir dir;
  const std::string theirs_path = dir.file("theirs.db");
  const std::string ours_path = dir.file("ours.db");
  write_file(theirs_path);
  std::filesystem::copy_file(theirs_path, ours_path);
  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(theirs_path.c_str(), &theirs), SQLITE_OK);
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlio_open_v2(ours_path.c_str(), &ours, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  sqlite3_limit(theirs, SQLITE_LIMIT_LENGTH, 100);
  sqlio_limit(ours, SQLIO_LIMIT_LENGTH, 100);
  const std::string half(60, 'h');
  for (const std::string& sql : {// (q, r)'s index is checked first: its entry is too long before p's key is.
                                 "INSERT INTO big(p, q, r) VALUES (1, '" + half + "', '" + half + "')",
                                 "INSERT INTO big(p, q, r) VALUES (1, 'short', '" + half + "')",
                                 "INSERT INTO u(p, q, r) VALUES (1, '" + half + "', '" + half + "')",
                                 "INSERT INTO u(rowid, p, q, r) VALUES (99, 1, '" + half + "', '" + half + "')",
                                 "INSERT INTO u(p, q, r) VALUES (777, '" + half + "', '" + half + "')"}) {
    SCOPED_TRACE(sql);
    const int expected = run(theirs, sql);
    EXPECT_EQ(run(ours, sql), expected);
  }
  sqlio_close(ours);
  sqlite3_close(theirs);
}

TEST(IndexedTableWriteTest, AReadOnlyConnectionStillReadsThemAndRefusesWrites) {
  TempDir dir;
  const std::string path = dir.file("ro.db");
  write_file(path);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READONLY, nullptr), SQLIO_OK);
  EXPECT_EQ(query(db, "SELECT p FROM u WHERE p = 3"), (Rows{{"3"}}));
  EXPECT_EQ(run(db, "INSERT INTO u VALUES (50, 'q50', 0)"), SQLIO_READONLY);
  sqlio_close(db);
}

// Two connections of one database (ADR-0011 "Uniqueness"): the key one
// commits first is taken, the other's commit fails with CONSTRAINT; a key
// taken and freed again before the second commit is free.
TEST(IndexedTableWriteTest, AUniquenessRaceIsLostAtCommitAndAFreedKeyIsNot) {
  TempDir dir;
  const std::string path = dir.file("race.db");
  write_file(path);
  sqlio_db* first = nullptr;
  sqlio_db* second = nullptr;
  sqlio_db* third = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &first, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &second, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &third, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);

  ASSERT_EQ(run(first, "BEGIN; INSERT INTO u VALUES (500, 'q500', 1)"), SQLIO_OK);
  ASSERT_EQ(run(second, "BEGIN; INSERT INTO u VALUES (500, 'other', 2)"), SQLIO_OK) << "not committed yet";
  ASSERT_EQ(run(first, "COMMIT"), SQLIO_OK);
  EXPECT_EQ(run(second, "COMMIT") & 0xff, SQLIO_CONSTRAINT) << "the race is lost at commit";
  EXPECT_EQ(query(second, "SELECT q FROM u WHERE p = 500"), (Rows{{"q500"}}));

  // Once committed, the key fails the statement at once, even in a
  // transaction whose snapshot is older.
  ASSERT_EQ(run(second, "BEGIN; SELECT 1"), SQLIO_OK);
  ASSERT_EQ(run(first, "INSERT INTO u VALUES (501, 'q501', 1)"), SQLIO_OK);
  EXPECT_EQ(run(second, "INSERT INTO u VALUES (501, 'x', 2)"), SQLIO_CONSTRAINT_UNIQUE);
  ASSERT_EQ(run(second, "ROLLBACK"), SQLIO_OK);

  ASSERT_EQ(run(second, "BEGIN; INSERT INTO u VALUES (600, 'q600', 2)"), SQLIO_OK);
  ASSERT_EQ(run(first, "INSERT INTO u VALUES (600, 'taken', 1)"), SQLIO_OK);
  ASSERT_EQ(run(third, "DELETE FROM u WHERE p = 600"), SQLIO_OK);
  EXPECT_EQ(run(second, "COMMIT"), SQLIO_OK) << "taken and freed before the commit: free";
  EXPECT_EQ(query(first, "SELECT q FROM u WHERE p = 600"), (Rows{{"q600"}}));
  sqlio_close(first);
  sqlio_close(second);
  sqlio_close(third);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
}

// M6-5b: a transaction whose snapshot still lists an index that a later
// commit dropped (its object released, its pages freed) never opens it
// again at its old root: its write is SNAPSHOT_TOO_OLD (SQLITE_ABORT), and
// the file stays intact.
TEST(IndexedTableWriteTest, AnIndexDroppedByALaterCommitIsNotReopened) {
  TempDir dir;
  const std::string path = dir.file("dropped.db");
  sqlio_db* old = nullptr;
  sqlio_db* dropper = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &old, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &dropper, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(old, "CREATE TABLE w(a INTEGER PRIMARY KEY, b); CREATE INDEX w_b ON w(b); INSERT INTO w VALUES (1, 1)"),
            SQLIO_OK);
  sqlio_close(old);  // the index object is opened again from the file below
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &old, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(old, "BEGIN; SELECT a FROM w"), SQLIO_OK);  // its snapshot lists w_b; the index is not opened
  ASSERT_EQ(run(dropper, "DROP INDEX w_b"), SQLIO_OK);
  ASSERT_EQ(run(dropper, "CREATE TABLE filler(x); INSERT INTO filler VALUES (x'0102')"), SQLIO_OK);  // reuses pages
  std::string message;
  EXPECT_EQ(run(old, "INSERT INTO w VALUES (2, 2)", &message), SQLIO_ABORT) << message;
  EXPECT_EQ(message, "the index was dropped by a later commit");
  ASSERT_EQ(run(old, "ROLLBACK"), SQLIO_OK);
  sqlio_close(old);
  sqlio_close(dropper);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
}

// M6-5b: DROP TABLE and CREATE TABLE of the same name in one commit, whose
// new automatic index takes the old one's name: a transaction of an older
// snapshot that wrote the old table (so holds its index) never walks the
// old index's freed pages, in any order of its statement's reads.
TEST(IndexedTableWriteTest, AReplacedTableNeverExposesItsOldIndexPages) {
  TempDir dir;
  const std::string path = dir.file("replaced.db");
  sqlio_db* old = nullptr;
  sqlio_db* ddl = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &old, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &ddl, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  std::string rows = "CREATE TABLE t0(id INTEGER PRIMARY KEY, c0, c3 UNIQUE); CREATE INDEX t0_c0 ON t0(c0);";
  for (int i = 1; i <= 100; ++i) {
    rows += "INSERT INTO t0 VALUES (" + std::to_string(i) + ", " + std::to_string(i) + ", 'u" + std::to_string(i) + "');";
  }
  ASSERT_EQ(run(old, rows), SQLIO_OK);
  ASSERT_EQ(run(old, "BEGIN; INSERT INTO t0 VALUES (500, 500, 'u500')"), SQLIO_OK);
  std::string replace = "BEGIN; DROP TABLE t0; CREATE TABLE t0(id INTEGER PRIMARY KEY, c0, c1, c3 UNIQUE);";
  for (int i = 1; i <= 100; ++i) replace += "INSERT INTO t0 VALUES (" + std::to_string(i) + ", 1, 2, 'x" + std::to_string(i) + "');";
  ASSERT_EQ(run(ddl, replace + "COMMIT"), SQLIO_OK);  // reuses the freed pages
  for (const char* statement : {"INSERT INTO t0 VALUES (600, 600, 'u1')", "INSERT INTO t0 VALUES (3, 1, 'x')",
                                "UPDATE t0 SET c3 = 'u2' WHERE id = 500"}) {
    std::string message;
    const int rc = run(old, statement, &message);
    EXPECT_EQ(rc, SQLIO_ABORT) << statement << ": " << message;
  }
  std::string message;  // its own row only: deleted, or refused, never a freed page
  EXPECT_NE(run(old, "DELETE FROM t0 WHERE id = 500", &message) & 0xff, SQLIO_CORRUPT) << message;
  ASSERT_EQ(run(old, "ROLLBACK"), SQLIO_OK);
  sqlio_close(old);
  sqlio_close(ddl);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
}

// M6-5b (found by the SQL histories under ASan): a commit dropping a table
// frees its index trees while a writer of an older snapshot, past the
// table's checks, is about to write the indexes. The indexes are marked
// dropped before their pages go, so the writer fails with SNAPSHOT_TOO_OLD
// instead of walking a freed page (CORRUPT, "not a b-tree page").
TEST(IndexedTableWriteTest, AWriterNeverWalksAnIndexAConcurrentDropFreed) {
  if (!sqlio::test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TempDir dir;
  const std::string path = dir.file("window.db");
  sqlio_db* writer = nullptr;
  sqlio_db* dropper = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &writer, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &dropper, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  // t0_i sorts after t0: the commit reaches the table's entry first, whose
  // drop frees every index tree of the table (entries go in name order),
  // and it is the only index, so the writer's unique check reads it.
  std::string rows = "CREATE TABLE t0(id INTEGER PRIMARY KEY, c3); CREATE UNIQUE INDEX t0_i ON t0(c3);";
  for (int i = 1; i <= 300; ++i) rows += "INSERT INTO t0 VALUES (" + std::to_string(i) + ", 'u" + std::to_string(i) + "');";
  ASSERT_EQ(run(writer, rows), SQLIO_OK);
  ASSERT_EQ(run(writer, "BEGIN; INSERT INTO t0 VALUES (500, 'u500')"), SQLIO_OK);  // holds the index

  std::mutex mutex;
  std::condition_variable changed;
  bool at_indexes = false, freed = false, written = false;
  const std::thread::id writer_thread_holder{};
  std::atomic<std::thread::id> writer_thread{writer_thread_holder};
  const auto wait_for = [&](const bool& flag) {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(10), [&] { return flag; });
  };
  const auto set = [&](bool& flag) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      flag = true;
    }
    changed.notify_all();
  };
  std::atomic<bool> writer_waited{false}, commit_waited{false};  // neither wait timed out
  sqlio::test_points::ScopedHandler before_indexes("exec.executor.write_index_entries", [&] {
    if (std::this_thread::get_id() != writer_thread.load() || at_indexes) return;
    set(at_indexes);
    writer_waited = wait_for(freed);  // the drop's pages are gone now
  });
  sqlio::test_points::ScopedHandler after_free("transaction.database.drop.table_freed", [&] {
    set(freed);
    commit_waited = wait_for(written);  // the writer reads the indexes inside this window
  });
  int rc = SQLIO_OK;
  std::string message;
  std::thread thread([&] {
    writer_thread.store(std::this_thread::get_id());
    rc = run(writer, "INSERT INTO t0 VALUES (600, 'u600')", &message);
    set(written);
  });
  // No ASSERT before the join: the thread must never outlive the test.
  EXPECT_TRUE(wait_for(at_indexes));
  EXPECT_EQ(run(dropper, "DROP TABLE t0"), SQLIO_OK);
  thread.join();
  EXPECT_TRUE(writer_waited.load()) << "the writer ran before the pages were freed";
  EXPECT_TRUE(commit_waited.load()) << "the commit went on before the writer read the index";
  EXPECT_NE(rc & 0xff, SQLIO_CORRUPT) << message;
  EXPECT_EQ(rc, SQLIO_ABORT) << message;
  (void)run(writer, "ROLLBACK");
  sqlio_close(writer);
  sqlio_close(dropper);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
}

// M6-5b, ADR-0011 ("Index DDL"): CREATE INDEX and DROP INDEX write the
// table's catalog entry, and CREATE INDEX reads every row, so each
// conflicts with a concurrent writer of the table: a writer that read the
// old list of indexes, and an index built from rows another commit changed,
// never both commit. The file stays one SQLite accepts.
TEST(IndexedTableWriteTest, IndexDdlConflictsWithConcurrentWriters) {
  TempDir dir;
  const std::string path = dir.file("ddl_race.db");
  sqlio_db* a = nullptr;
  sqlio_db* b = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(a, "CREATE TABLE w(id INTEGER PRIMARY KEY, v); INSERT INTO w VALUES (1, 'x'), (2, 'y')"), SQLIO_OK);

  // A writer that predates a new UNIQUE index: the index wins, the writer
  // (whose row would repeat a key) conflicts, and the index holds every row.
  ASSERT_EQ(run(a, "BEGIN; INSERT INTO w VALUES (3, 'x')"), SQLIO_OK);
  ASSERT_EQ(run(b, "CREATE UNIQUE INDEX w_v ON w(v)"), SQLIO_OK);
  EXPECT_EQ(run(a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
  EXPECT_EQ(run(a, "INSERT INTO w VALUES (3, 'x')"), SQLIO_CONSTRAINT_UNIQUE);

  // An index built from rows a concurrent commit then changed conflicts.
  ASSERT_EQ(run(a, "BEGIN; CREATE INDEX w_id ON w(id, v)"), SQLIO_OK);
  ASSERT_EQ(run(b, "INSERT INTO w VALUES (4, 'z')"), SQLIO_OK);
  EXPECT_EQ(run(a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
  EXPECT_EQ(query(a, "SELECT name FROM sqlite_master WHERE name = 'w_id'"), Rows{});

  // DROP INDEX against a writer that still writes the index: its writes
  // would go to freed pages, so its commit is SNAPSHOT_TOO_OLD, as for a
  // dropped table (owner decision, spec §9).
  ASSERT_EQ(run(a, "BEGIN; INSERT INTO w VALUES (5, 'q')"), SQLIO_OK);
  ASSERT_EQ(run(b, "DROP INDEX w_v"), SQLIO_OK);
  std::string message;
  EXPECT_EQ(run(a, "COMMIT", &message), SQLIO_ABORT);
  EXPECT_EQ(message, "the table was dropped by a later commit");
  ASSERT_EQ(run(a, "INSERT INTO w VALUES (5, 'x')"), SQLIO_OK) << "no UNIQUE index now";
  sqlio_close(a);
  sqlio_close(b);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
}

// M6-5b: an interrupted CREATE INDEX (its build reads the table) rolls the
// whole explicit transaction back, as sqlite3VdbeHalt does for a statement
// that writes, and leaves no index.
TEST(IndexedTableWriteTest, AnInterruptedIndexBuildRollsTheTransactionBack) {
  if (!sqlio::test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  TempDir dir;
  const std::string path = dir.file("interrupt.db");
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  std::string rows = "CREATE TABLE big(a INTEGER PRIMARY KEY, b); CREATE TABLE other(x);";
  for (int i = 1; i <= 200; ++i) rows += "INSERT INTO big VALUES (" + std::to_string(i) + ", " + std::to_string(i) + ");";
  ASSERT_EQ(run(db, rows), SQLIO_OK);
  sqlio_close(db);  // the rows are read from the file's b-tree below
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(db, "BEGIN; INSERT INTO other VALUES (1)"), SQLIO_OK);
  {
    sqlio::test_points::ScopedHandler interrupt("storage.durable_table.scan.row", [&] { sqlio_interrupt(db); });
    EXPECT_EQ(run(db, "CREATE INDEX big_b ON big(b)"), SQLIO_INTERRUPT);
  }
  EXPECT_EQ(sqlio_get_autocommit(db), 1) << "the transaction is rolled back";
  EXPECT_EQ(query(db, "SELECT x FROM other"), Rows{});
  EXPECT_EQ(query(db, "SELECT name FROM sqlite_master WHERE type = 'index'"), Rows{});
  sqlio_close(db);
}

// M6-5a, FR-TX-04: neither serial order allows both first INSERTs to
// succeed. The second committer must retry, even though the final keys differ.
TEST(IndexedTableWriteTest, ExchangingUniqueKeysCannotCommitBothTransactions) {
  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    TempDir dir;
    const std::string path = dir.file("exchange.db");
    OracleDb(path).exec("CREATE TABLE t(id INTEGER PRIMARY KEY, k TEXT UNIQUE)");
    sqlio_db* a = nullptr;
    sqlio_db* b = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    ASSERT_EQ(run(a, "BEGIN; INSERT INTO t VALUES(1, 'x')"), SQLIO_OK);
    ASSERT_EQ(run(b, "BEGIN; INSERT INTO t VALUES(2, 'y')"), SQLIO_OK);
    ASSERT_EQ(run(a, "UPDATE t SET k='y' WHERE id=1"), SQLIO_OK);
    ASSERT_EQ(run(b, "UPDATE t SET k='x' WHERE id=2"), SQLIO_OK);
    EXPECT_EQ(run(reverse ? b : a, "COMMIT"), SQLIO_OK);
    sqlio_db* loser = reverse ? a : b;
    EXPECT_EQ(run(loser, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
    EXPECT_EQ(sqlio_get_autocommit(loser), 1);
    sqlio_close(a);
    sqlio_close(b);
    OracleDb actual(path);
    EXPECT_EQ(actual.query("SELECT id, k FROM t"), (reverse ? Rows{{"2", "x"}} : Rows{{"1", "y"}}));
    EXPECT_EQ(actual.integrity_check(), "ok");
  }
}

// Threads on connections of their own insert and delete overlapping
// UNIQUE keys while a reader scans (for ThreadSanitizer: index tables
// opened, resolved, validated, installed and collected concurrently). No
// key ends up twice, every failure is a constraint or a conflict, and
// SQLite finds the file intact.
TEST(IndexedTableWriteTest, ConcurrentWritersNeverDuplicateAUniqueKey) {
  TempDir dir;
  const std::string path = dir.file("threads.db");
  write_file(path);
  constexpr int kWriters = 4;
  constexpr int kRounds = 150;
  std::atomic<int> constraints{0};
  std::atomic<int> commits{0};
  std::atomic<bool> unexpected{false};
  std::atomic<bool> done{false};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w]() {
      sqlio_db* db = nullptr;
      if (sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr) != SQLIO_OK) {
        unexpected = true;
        return;
      }
      std::mt19937 rng(static_cast<unsigned>(w + 1));
      for (int i = 0; i < kRounds; ++i) {
        const int key = 1000 + static_cast<int>(rng() % 40);
        const std::string sql = rng() % 4 == 0 ? "BEGIN; DELETE FROM u WHERE p = " + std::to_string(key) + "; COMMIT"
                                               : "BEGIN; INSERT INTO u(p, q, r) VALUES (" + std::to_string(key) +
                                                     ", NULL, " + std::to_string(w) + "); COMMIT";
        const int rc = run(db, sql);
        if (rc == SQLIO_OK) {
          ++commits;
          continue;
        }
        if ((rc & 0xff) == SQLIO_CONSTRAINT) {
          ++constraints;
        } else if ((rc & 0xff) != SQLIO_BUSY) {
          unexpected = true;
        }
        (void)run(db, "ROLLBACK");  // after a failed statement the transaction may still be open
      }
      sqlio_close(db);
    });
  }
  std::thread reader([&]() {
    sqlio_db* db = nullptr;
    if (sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr) != SQLIO_OK) return;
    while (!done) (void)query(db, "SELECT p, q FROM u WHERE p >= 1000 ORDER BY p");
    sqlio_close(db);
  });
  for (std::thread& t : threads) t.join();
  done = true;
  reader.join();
  EXPECT_FALSE(unexpected.load());
  EXPECT_GT(commits.load(), 0);
  EXPECT_GT(constraints.load(), 0) << "the writers raced for keys";
  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
  EXPECT_EQ(theirs.query("SELECT p FROM u GROUP BY p HAVING count(*) > 1"), Rows{});
}

}  // namespace
