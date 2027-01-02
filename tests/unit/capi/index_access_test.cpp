// A WHERE answered through an index (roadmap M6-5c-1; ADR-0011 "Reads"),
// through the C ABI: the read set is the index range read plus the rows it
// led to, so writers to different keys of one indexed table do not
// conflict, a range read conflicts with an insert into it and not outside
// it, and a SELECT still reading at its transaction's commit reads the
// rest first, so that the commit validates it, and returns it afterwards.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

using sqlio::test_support::TempDir;

// The statements of `sql` up to the first that fails: SQLIO_OK, or that
// one's extended result code.
int run(sqlio_db* db, const std::string& sql) {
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
    if (rc != SQLIO_OK && rc != SQLIO_DONE) return sqlio_extended_errcode(db);
    next = tail;
  }
  return SQLIO_OK;
}

struct Fixture {
  TempDir dir;
  std::string path = dir.file("access.db");
  sqlio_db* a = nullptr;
  sqlio_db* b = nullptr;
  Fixture() {
    EXPECT_EQ(sqlio_open_v2(path.c_str(), &a, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
    EXPECT_EQ(sqlio_open_v2(path.c_str(), &b, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    std::string rows = "CREATE TABLE w(id INTEGER PRIMARY KEY, k INTEGER, v); CREATE INDEX w_k ON w(k);"
                       "CREATE TABLE other(x);";
    // More rows than one batch of the scanner (64): a range over many of
    // them is read in several batches.
    for (int i = 1; i <= 200; ++i) rows += "INSERT INTO w VALUES (" + std::to_string(i) + ", " + std::to_string(i) + ", 0);";
    EXPECT_EQ(run(a, rows), SQLIO_OK);
  }
  ~Fixture() {
    sqlio_close(a);
    sqlio_close(b);
    sqlio::test_support::OracleDb theirs(path);
    EXPECT_EQ(theirs.integrity_check(), "ok");
  }
};

TEST(IndexAccessTest, WritersToDifferentKeysOfOneIndexedTableDoNotConflict) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; UPDATE w SET v = v + 1 WHERE k = 1"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "UPDATE w SET v = v + 1 WHERE k = 2"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_OK) << "each read its own key's range and row";
  // Reading every row (NOT INDEXED), the same writers conflict.
  ASSERT_EQ(run(f.a, "BEGIN; UPDATE w NOT INDEXED SET v = v + 1 WHERE k = 1"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "UPDATE w SET v = v + 1 WHERE k = 2"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
}

TEST(IndexAccessTest, ARangeReadConflictsWithAnInsertIntoItAndNotOutsideIt) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; SELECT id FROM w WHERE k BETWEEN 10 AND 20; INSERT INTO other VALUES (1)"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "INSERT INTO w VALUES (400, 30, 0)"), SQLIO_OK);  // outside
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_OK);
  ASSERT_EQ(run(f.a, "BEGIN; SELECT id FROM w WHERE k BETWEEN 10 AND 20; INSERT INTO other VALUES (2)"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "INSERT INTO w VALUES (401, 15, 0)"), SQLIO_OK);  // inside
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
  // A row the range led to, changed by another, conflicts too.
  ASSERT_EQ(run(f.a, "BEGIN; SELECT v FROM w WHERE k = 12; INSERT INTO other VALUES (3)"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "UPDATE w SET v = 7 WHERE id = 12"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
}

// A SELECT through an index stepped across its transaction's COMMIT, its
// range longer than one batch: the rest is read before the commit,
// validated by it (an insert into the unread part of the range, and a
// value-only change to an unread row, which changes no index entry, each
// fail the commit), and returned after it.
TEST(IndexAccessTest, ASelectReadingAtCommitIsValidatedAndGoesOn) {
  Fixture f;
  for (const char* concurrent : {"", "INSERT INTO w VALUES (300, 150, 0)", "UPDATE w SET v = 1 WHERE id = 170"}) {
    SCOPED_TRACE(concurrent);
    ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO other VALUES (9)"), SQLIO_OK);
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id, v FROM w WHERE k > 5 AND k < 190", -1, &s, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    std::vector<long long> ids{sqlio_column_int64(s, 0)};
    if (*concurrent != '\0') {
      ASSERT_EQ(run(f.b, concurrent), SQLIO_OK);
    }
    const int committed = run(f.a, "COMMIT");
    if (*concurrent != '\0') {
      EXPECT_EQ(committed, SQLIO_BUSY_SNAPSHOT) << "the unread part was validated";
      sqlio_finalize(s);
      ASSERT_EQ(run(f.b, "DELETE FROM w WHERE id = 300; UPDATE w SET v = 0 WHERE id = 170"), SQLIO_OK);
      continue;
    }
    ASSERT_EQ(committed, SQLIO_OK);
    int rc = SQLIO_ROW;
    while ((rc = sqlio_step(s)) == SQLIO_ROW) ids.push_back(sqlio_column_int64(s, 0));
    EXPECT_EQ(rc, SQLIO_DONE);
    sqlio_finalize(s);
    EXPECT_EQ(ids.size(), 184u) << "every row, read before the commit";
  }
}

// ROLLBACK TO while a SELECT reads through an index: it drops the rows it
// buffered and reads on right after the last index entry it returned, in
// the restored state, as SQLite re-seeks its cursor (and as a rowid scan
// does): the rows the rollback brings back past that point are returned.
TEST(IndexAccessTest, ASelectThroughAnIndexReadsOnAfterRollbackTo) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; SAVEPOINT s; DELETE FROM w WHERE k BETWEEN 100 AND 150"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k > 10", -1, &s, nullptr), SQLIO_OK);
  std::vector<long long> ids;
  for (int i = 0; i < 5; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    ids.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.a, "ROLLBACK TO s"), SQLIO_OK);
  int rc = SQLIO_ROW;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) ids.push_back(sqlio_column_int64(s, 0));
  EXPECT_EQ(rc, SQLIO_DONE);
  sqlio_finalize(s);
  std::vector<long long> expected;
  for (long long id = 11; id <= 200; ++id) expected.push_back(id);
  EXPECT_EQ(ids, expected) << "each row once, the restored ones included";
  ASSERT_EQ(run(f.a, "ROLLBACK"), SQLIO_OK);
}

// The ids `sql` steps through on `db` after `first` already stepped, to DONE.
std::vector<long long> rest_of(sqlio_stmt* s, std::vector<long long> first) {
  int rc = SQLIO_ROW;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) first.push_back(sqlio_column_int64(s, 0));
  EXPECT_EQ(rc, SQLIO_DONE);
  sqlio_finalize(s);
  return first;
}

std::vector<long long> ids(std::initializer_list<long long> fixed, long long from = 0, long long to = -1) {
  std::vector<long long> out(fixed);
  for (long long id = from; id <= to; ++id) out.push_back(id);
  return out;
}

// ROLLBACK while a SELECT reads through an index: it reads on, as SQLite's
// statements do, from its snapshot without the rolled-back writes, in one
// range and across an IN list's ranges (the transaction is gone by then).
TEST(IndexAccessTest, ASelectThroughAnIndexReadsOnAfterRollback) {
  Fixture f;
  for (const char* query : {"SELECT id FROM w WHERE k > 10", "SELECT id FROM w WHERE k IN (5, 150, 160)"}) {
    SCOPED_TRACE(query);
    ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO w VALUES (900, 155, 0)"), SQLIO_OK);
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(f.a, query, -1, &s, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    const long long first = sqlio_column_int64(s, 0);
    ASSERT_EQ(run(f.a, "ROLLBACK"), SQLIO_OK);
    const std::vector<long long> got = rest_of(s, {first});
    if (std::string(query).find(" IN (") == std::string::npos) {
      EXPECT_EQ(got, ids({}, 11, 200)) << "the rolled-back row 900 not among them";
    } else {
      EXPECT_EQ(got, ids({5, 150, 160}));
    }
  }
}

// ROLLBACK TO when the current range's last batch is buffered (one batch
// for the whole range), and within an IN list: the range is read on after
// the last entry returned, the restored rows included, before the next.
TEST(IndexAccessTest, RollbackToRereadsTheCurrentRangeToItsEnd) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; SAVEPOINT s; DELETE FROM w WHERE k IN (5, 7, 151)"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k BETWEEN 1 AND 10", -1, &s, nullptr), SQLIO_OK);
  std::vector<long long> got;
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    got.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.a, "ROLLBACK TO s; DELETE FROM w WHERE k IN (5, 7, 151)"), SQLIO_OK);
  // After the rollback the deletes ran again: rows 5 and 7 are gone once more.
  EXPECT_EQ(rest_of(s, got), ids({1, 2, 3, 4, 6, 8, 9, 10}));
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k IN (3, 7, 150, 151, 152)", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  const long long first = sqlio_column_int64(s, 0);
  ASSERT_EQ(run(f.a, "ROLLBACK TO s"), SQLIO_OK);  // 7 and 151 come back
  EXPECT_EQ(rest_of(s, {first}), ids({3, 7, 150, 151, 152}));
  ASSERT_EQ(run(f.a, "ROLLBACK"), SQLIO_OK);
}

// The same read backwards (M6-5c-2: ORDER BY k DESC through w_k): the
// rest read at COMMIT is validated, a ROLLBACK TO reads on right before the
// last entry returned (in its last batch too, and across an IN list's
// ranges from the last), a ROLLBACK reads on from the snapshot.
TEST(IndexAccessTest, ASelectReadingBackwardsGoesOnAsForwards) {
  Fixture f;
  const auto reversed = [](std::vector<long long> v) {
    std::reverse(v.begin(), v.end());
    return v;
  };
  for (const char* concurrent : {"", "INSERT INTO w VALUES (300, 150, 0)", "UPDATE w SET v = 1 WHERE id = 20"}) {
    SCOPED_TRACE(concurrent);
    ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO other VALUES (9)"), SQLIO_OK);
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id, v FROM w WHERE k > 5 AND k < 190 ORDER BY k DESC", -1, &s, nullptr),
              SQLIO_OK);
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    EXPECT_EQ(sqlio_column_int64(s, 0), 189);
    std::vector<long long> got{sqlio_column_int64(s, 0)};
    if (*concurrent != '\0') {
      ASSERT_EQ(run(f.b, concurrent), SQLIO_OK);
    }
    const int committed = run(f.a, "COMMIT");
    if (*concurrent != '\0') {
      EXPECT_EQ(committed, SQLIO_BUSY_SNAPSHOT) << "the unread part was validated";
      sqlio_finalize(s);
      ASSERT_EQ(run(f.b, "DELETE FROM w WHERE id = 300; UPDATE w SET v = 0 WHERE id = 20"), SQLIO_OK);
      continue;
    }
    ASSERT_EQ(committed, SQLIO_OK);
    EXPECT_EQ(rest_of(s, got), reversed(ids({}, 6, 189)));
  }
  // ROLLBACK TO in the middle of a long range.
  ASSERT_EQ(run(f.a, "BEGIN; SAVEPOINT s; DELETE FROM w WHERE k BETWEEN 100 AND 150"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k > 10 ORDER BY k DESC", -1, &s, nullptr), SQLIO_OK);
  std::vector<long long> got;
  for (int i = 0; i < 5; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    got.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.a, "ROLLBACK TO s"), SQLIO_OK);
  EXPECT_EQ(rest_of(s, got), reversed(ids({}, 11, 200))) << "each row once, the restored ones included";
  // ROLLBACK TO with the range's last batch buffered, and in an IN list.
  ASSERT_EQ(run(f.a, "DELETE FROM w WHERE k IN (5, 7, 151)"), SQLIO_OK);
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k BETWEEN 1 AND 10 ORDER BY k DESC", -1, &s, nullptr),
            SQLIO_OK);
  got.clear();
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    got.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.a, "ROLLBACK TO s; DELETE FROM w WHERE k IN (5, 7, 151)"), SQLIO_OK);
  EXPECT_EQ(rest_of(s, got), ids({10, 9, 8, 6, 4, 3, 2, 1}));
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM w WHERE k IN (3, 7, 150, 151, 152) ORDER BY k DESC", -1, &s, nullptr),
            SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
  const long long first = sqlio_column_int64(s, 0);
  ASSERT_EQ(run(f.a, "ROLLBACK TO s"), SQLIO_OK);  // 7 and 151 come back
  EXPECT_EQ(rest_of(s, {first}), ids({152, 151, 150, 7, 3}));
  ASSERT_EQ(run(f.a, "ROLLBACK"), SQLIO_OK);
  // ROLLBACK: read on from the snapshot, backwards.
  for (const char* query : {"SELECT id FROM w WHERE k > 10 ORDER BY k DESC",
                            "SELECT id FROM w WHERE k IN (5, 150, 160) ORDER BY k DESC"}) {
    SCOPED_TRACE(query);
    ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO w VALUES (900, 155, 0)"), SQLIO_OK);
    ASSERT_EQ(sqlio_prepare_v2(f.a, query, -1, &s, nullptr), SQLIO_OK);
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    const long long head = sqlio_column_int64(s, 0);
    ASSERT_EQ(run(f.a, "ROLLBACK"), SQLIO_OK);
    const std::vector<long long> rest = rest_of(s, {head});
    if (std::string(query).find(" IN (") == std::string::npos) {
      EXPECT_EQ(rest, reversed(ids({}, 11, 200))) << "the rolled-back row 900 not among them";
    } else {
      EXPECT_EQ(rest, ids({160, 150, 5}));
    }
  }
}

// A partial sort whose LIMIT stopped its reading at a block's end reads
// nothing more at COMMIT: an insert into the part it never read does not
// make the commit conflict.
TEST(IndexAccessTest, APartialSortThatStoppedReadsNothingAtCommit) {
  Fixture f;
  // p_acb covers the SELECT and gives a, not b (SQLite: USE TEMP B-TREE
  // FOR LAST TERM OF ORDER BY).
  std::string rows = "CREATE TABLE p(id INTEGER PRIMARY KEY, a, b, c); CREATE INDEX p_acb ON p(a, c, b);";
  for (int i = 1; i <= 300; ++i) {
    rows += "INSERT INTO p VALUES (" + std::to_string(i) + ", " + std::to_string((i - 1) / 100 + 1) + ", " +
            std::to_string(300 - i) + ", " + std::to_string(i % 7) + ");";
  }
  ASSERT_EQ(run(f.a, rows), SQLIO_OK);
  ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO other VALUES (1)"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id FROM p ORDER BY a, b LIMIT 5", -1, &s, nullptr), SQLIO_OK);
  std::vector<long long> got;
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    got.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.b, "INSERT INTO p VALUES (1000, 3, 7, 0)"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_OK) << "the rows past the LIMIT were never read";
  EXPECT_EQ(rest_of(s, got), ids({100, 99, 98, 97, 96}));
}

// ROLLBACK TO and then COMMIT with a row of a taken-back insert buffered:
// the rest read before the commit is the state after the ROLLBACK TO.
TEST(IndexAccessTest, RollbackToThenCommitReturnsNoTakenBackRow) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; SAVEPOINT s; INSERT INTO w VALUES (500, 50, 0); UPDATE w SET v = 7 WHERE id = 60"),
            SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id, v FROM w WHERE k > 0", -1, &s, nullptr), SQLIO_OK);
  ASSERT_EQ(sqlio_step(s), SQLIO_ROW);  // the first batch, 500 among it, is buffered
  std::vector<long long> got{sqlio_column_int64(s, 0)};
  ASSERT_EQ(run(f.a, "ROLLBACK TO s; COMMIT"), SQLIO_OK);
  int rc = SQLIO_ROW;
  while ((rc = sqlio_step(s)) == SQLIO_ROW) {
    got.push_back(sqlio_column_int64(s, 0));
    if (sqlio_column_int64(s, 0) == 60) {
      EXPECT_EQ(sqlio_column_int64(s, 1), 0) << "the update was taken back";
    }
  }
  EXPECT_EQ(rc, SQLIO_DONE);
  sqlio_finalize(s);
  EXPECT_EQ(got, ids({}, 1, 200));
}

// A covering path reads its index alone: a change to a column it does not
// read (in no index entry) does not conflict; its index range still does.
TEST(IndexAccessTest, ACoveringPathReadsTheIndexAlone) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; SELECT k FROM w WHERE k BETWEEN 10 AND 20; INSERT INTO other VALUES (1)"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "UPDATE w SET v = 9 WHERE id = 15"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_OK);
  ASSERT_EQ(run(f.a, "BEGIN; SELECT id FROM w WHERE k BETWEEN 10 AND 20; INSERT INTO other VALUES (2)"), SQLIO_OK);
  ASSERT_EQ(run(f.b, "UPDATE w SET k = 300 WHERE id = 15"), SQLIO_OK);
  EXPECT_EQ(run(f.a, "COMMIT"), SQLIO_BUSY_SNAPSHOT);
}

// A SELECT whose LIMIT is used up reads nothing more at COMMIT.
TEST(IndexAccessTest, ASelectWithItsLimitReachedIsNotDrained) {
  Fixture f;
  ASSERT_EQ(run(f.a, "BEGIN; INSERT INTO other VALUES (1)"), SQLIO_OK);
  sqlio_stmt* s = nullptr;
  ASSERT_EQ(sqlio_prepare_v2(f.a, "SELECT id, v FROM w WHERE k > 0 LIMIT 3", -1, &s, nullptr), SQLIO_OK);
  std::vector<long long> got;
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(sqlio_step(s), SQLIO_ROW);
    got.push_back(sqlio_column_int64(s, 0));
  }
  ASSERT_EQ(run(f.a, "COMMIT"), SQLIO_OK);
  EXPECT_EQ(rest_of(s, got), ids({1, 2, 3}));
}

// In a file SQLite wrote, a REAL column's integral value is an integer in
// its index record (OP_MakeRecord); read through a covering index it is
// still REAL (OP_RealAffinity), as read from the table.
TEST(IndexAccessTest, ACoveringPathReadsSqlitesIntegralRealsAsReal) {
  TempDir dir;
  const std::string path = dir.file("reals.db");
  {
    sqlio::test_support::OracleDb theirs(path);
    theirs.exec("CREATE TABLE r(id INTEGER PRIMARY KEY, x REAL, pad TEXT); CREATE INDEX r_x ON r(x);"
                "INSERT INTO r VALUES (1, 2.0, 'a'), (2, 2.5, 'b'), (3, -4, 'c');");
  }
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  for (const char* query : {"SELECT x, typeof(x) FROM r WHERE x > -10", "SELECT x, typeof(x) FROM r"}) {
    SCOPED_TRACE(query);
    sqlio_stmt* s = nullptr;
    ASSERT_EQ(sqlio_prepare_v2(db, query, -1, &s, nullptr), SQLIO_OK);
    int rows = 0;
    while (sqlio_step(s) == SQLIO_ROW) {
      ++rows;
      EXPECT_STREQ(reinterpret_cast<const char*>(sqlio_column_text(s, 1)), "real");
    }
    sqlio_finalize(s);
    EXPECT_EQ(rows, 3);
  }
  sqlio_close(db);
}

}  // namespace
