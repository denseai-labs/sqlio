// NOT NULL, DEFAULT and CHECK in files SQLite wrote (roadmap M6-4): the
// rows written before ALTER TABLE ADD COLUMN read the column's DEFAULT as
// SQLite reads it; the same writes on two copies of a file, one through
// SQLite and one through sqlio, succeed and fail alike and leave the same
// rows, and SQLite finds sqlio's copy intact; a table sqlio creates keeps
// its constraints in the text SQLite reads back.

#include "sqlio/sqlio.h"

#include "support/sqlite_oracle.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <filesystem>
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

// The statements of `sql` on sqlio up to the first that fails, as
// sqlite3_exec runs them: SQLIO_OK, or that one's extended result code and
// its message.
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

// The same on SQLite.
int run(sqlite3* db, const std::string& sql) {
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
  return rc == SQLITE_OK ? SQLITE_OK : sqlite3_extended_errcode(db);
}

void write_file(const std::string& path) {
  OracleDb db(path);
  db.exec(
      "CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT NOT NULL, qty INTEGER DEFAULT 1 CHECK (qty >= 0), note,"
      " CONSTRAINT short CHECK (length(name) < 10));"
      "INSERT INTO p VALUES (1, 'a', 5, NULL), (2, 'b', 0, 'x');"
      // A row breaking a CHECK, as SQLite writes one with its checks off.
      "PRAGMA ignore_check_constraints = 1; INSERT INTO p VALUES (3, 'bad', -4, NULL);"
      "PRAGMA ignore_check_constraints = 0;"
      "CREATE TABLE old(id INTEGER PRIMARY KEY, v); INSERT INTO old VALUES (1, 'one'), (2, 'two');"
      "ALTER TABLE old ADD COLUMN t TEXT DEFAULT 5;"
      "ALTER TABLE old ADD COLUMN i INTEGER DEFAULT '12';"
      "ALTER TABLE old ADD COLUMN r REAL DEFAULT 3;"
      "ALTER TABLE old ADD COLUMN s DEFAULT 'it''s';"
      "ALTER TABLE old ADD COLUMN f TEXT DEFAULT 1.50;"
      "ALTER TABLE old ADD COLUMN n DEFAULT -7;"
      "ALTER TABLE old ADD COLUMN h DEFAULT 0x10;"
      "ALTER TABLE old ADD COLUMN big TEXT DEFAULT 12345678901;"
      "ALTER TABLE old ADD COLUMN bl DEFAULT x'00ff';"
      "ALTER TABLE old ADD COLUMN tr DEFAULT TRUE;"
      "ALTER TABLE old ADD COLUMN nu DEFAULT NULL;"
      "ALTER TABLE old ADD COLUMN neg REAL DEFAULT -2.5;"
      "ALTER TABLE old ADD COLUMN num NUMERIC DEFAULT '0x1F';"
      "ALTER TABLE old ADD COLUMN par DEFAULT (+4);"
      "ALTER TABLE old ADD COLUMN req NOT NULL DEFAULT 0;"
      "ALTER TABLE old ADD COLUMN k1 TEXT DEFAULT 99999999999999999999;"
      "ALTER TABLE old ADD COLUMN k2 DEFAULT 99999999999999999999;"
      "ALTER TABLE old ADD COLUMN k3 TEXT DEFAULT 0x7fffffffff;"
      "ALTER TABLE old ADD COLUMN k4 TEXT DEFAULT -0x10;"
      "ALTER TABLE old ADD COLUMN k5 TEXT DEFAULT 1e2;"
      "ALTER TABLE old ADD COLUMN k6 NUMERIC DEFAULT 1.0;"
      "ALTER TABLE old ADD COLUMN k7 TEXT DEFAULT -9223372036854775808;"
      "ALTER TABLE old ADD COLUMN k8 DEFAULT -9223372036854775808;"
      "ALTER TABLE old ADD COLUMN k9 TEXT DEFAULT TRUE;"
      "ALTER TABLE old ADD COLUMN k10 TEXT DEFAULT 1_000;"
      "ALTER TABLE old ADD COLUMN k11 INTEGER DEFAULT '  7  ';"
      "ALTER TABLE old ADD COLUMN m1 DEFAULT (-(-5));"
      "ALTER TABLE old ADD COLUMN m2 DEFAULT (-'5');"
      "ALTER TABLE old ADD COLUMN m3 TEXT DEFAULT (-'5');"
      "ALTER TABLE old ADD COLUMN m4 DEFAULT (-'abc');"
      "ALTER TABLE old ADD COLUMN m5 DEFAULT (CAST('7' AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m6 INTEGER DEFAULT (CAST('7.0' AS TEXT));"
      "ALTER TABLE old ADD COLUMN m7 DEFAULT (-x'01');"
      "ALTER TABLE old ADD COLUMN m8 DEFAULT (-(-9223372036854775808));"
      "ALTER TABLE old ADD COLUMN m10 DEFAULT (-NULL);"
      "ALTER TABLE old ADD COLUMN m11 DEFAULT (-(TRUE));"
      "ALTER TABLE old ADD COLUMN m12 REAL DEFAULT (- -5);"
      "ALTER TABLE old ADD COLUMN m13 DEFAULT (-(- '5x'));"
      "ALTER TABLE old ADD COLUMN m14 TEXT DEFAULT 0012345678901;"
      "ALTER TABLE old ADD COLUMN m15 DEFAULT (CAST(1.5 AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m16 TEXT DEFAULT (CAST(2.5 AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m17 BLOB DEFAULT 2.0;"
      "ALTER TABLE old ADD COLUMN m18 DEFAULT -2.0;"
      "ALTER TABLE old ADD COLUMN m19 TEXT DEFAULT 0x0000000000000000001;"
      "ALTER TABLE old ADD COLUMN m20 INTEGER DEFAULT (CAST('3.0e+5' AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m21 DEFAULT (CAST(2.0 AS TEXT));"
      // CAST shapes where the operand's own affinity and the target's differ.
      "ALTER TABLE old ADD COLUMN m22 DEFAULT (CAST(99999999999999999999 AS TEXT));"
      "ALTER TABLE old ADD COLUMN m23 DEFAULT (CAST('12abc' AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m24 TEXT DEFAULT (CAST('  9 ' AS REAL));"
      "ALTER TABLE old ADD COLUMN m25 DEFAULT (CAST(x'3132' AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m26 DEFAULT (CAST(1e20 AS INTEGER));"
      "ALTER TABLE old ADD COLUMN m27 DEFAULT (CAST('0x10' AS NUMERIC));"
      "ALTER TABLE old ADD COLUMN m28 DEFAULT (CAST(-0.0 AS TEXT));"
      "ALTER TABLE old ADD COLUMN m29 TEXT DEFAULT (CAST('1e5' AS NUMERIC));"
      "ALTER TABLE old ADD COLUMN m30 REAL DEFAULT (CAST('7' AS TEXT));"
      "CREATE TABLE lg(id INTEGER PRIMARY KEY, msg, created TEXT DEFAULT (datetime('now')));"
      "INSERT INTO lg(id, msg) VALUES (1, 'a');"
      "CREATE TABLE kd(id INTEGER PRIMARY KEY DEFAULT (hex(1)), v);"
      "CREATE TABLE gc(id INTEGER PRIMARY KEY CHECK (id GLOB '*'), v); INSERT INTO gc VALUES (1, 'v');"
      "ALTER TABLE gc ADD COLUMN w DEFAULT 5;"
      "INSERT INTO old(id, v) VALUES (3, 'three');"
      "CREATE TABLE g(a CHECK (a GLOB 'x*'), b DEFAULT 2); INSERT INTO g VALUES ('x1', 1);"
      "CREATE TABLE hx(id INTEGER PRIMARY KEY); INSERT INTO hx VALUES (1);"
      "ALTER TABLE hx ADD COLUMN h1 TEXT DEFAULT 0x10000000000000000;"
      "ALTER TABLE hx ADD COLUMN h2 DEFAULT 0x10000000000000000;"
      "ALTER TABLE hx ADD COLUMN h3 DEFAULT (-0x10000000000000000);");
}

const char* const kOldRows =
    "SELECT id, quote(v), quote(t), typeof(t), quote(i), typeof(i), quote(r), typeof(r), quote(s), quote(f),"
    " quote(n), quote(h), typeof(h), quote(big), typeof(big), quote(bl), quote(tr), quote(nu), quote(neg),"
    " quote(num), typeof(num), quote(par), req, quote(k1), quote(k2), quote(k3), quote(k4), quote(k5), quote(k6),"
    " quote(k7), quote(k8), typeof(k8), quote(k9), quote(k10), quote(k11), quote(m1), quote(m2), quote(m3),"
    " quote(m4), quote(m5), quote(m6), quote(m7), quote(m8), quote(m10), quote(m11), quote(m12),"
    " quote(m13), quote(m14), quote(m15), quote(m16), typeof(m17), 5/m17, typeof(m18), 5/m18, quote(m19),"
    " quote(m20), quote(m21), quote(m22), quote(m23), quote(m24), quote(m25), quote(m26), quote(m27), quote(m28),"
    " quote(m29), quote(m30) FROM old ORDER BY id";
// Hexadecimal DEFAULTs over 64 bits, after which SQLite refuses an INSERT
// that leaves the column out ("hex literal too big"): a table of their own.
const char* const kHexRows = "SELECT id, quote(h1), quote(h2), quote(h3) FROM hx ORDER BY id";

TEST(ConstraintsTest, RowsOlderThanTheirColumnReadItsDefaultAsInSqlite) {
  TempDir dir;
  const std::string path = dir.file("old.db");
  write_file(path);
  Rows expected;
  Rows expected_hex;
  {
    OracleDb theirs(path);
    expected = theirs.query(kOldRows);
    expected_hex = theirs.query(kHexRows);
  }
  EXPECT_EQ(expected_hex, (Rows{{"1", "'0x10000000000000000'", "'0x10000000000000000'", "0"}}));
  ASSERT_EQ(expected.size(), 3u);
  EXPECT_EQ(expected[0][2], "'5'") << "a DEFAULT takes its column's affinity";
  EXPECT_EQ(expected[0][9], "'1.5'") << "a REAL literal is its value, then TEXT";
  for (const int flags : {SQLIO_OPEN_READWRITE, SQLIO_OPEN_READONLY}) {
    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, flags, nullptr), SQLIO_OK);
    EXPECT_EQ(query(db, kOldRows), expected);
    EXPECT_EQ(query(db, kHexRows), expected_hex);
    EXPECT_EQ(query(db, "SELECT id FROM old WHERE t = '5' AND i = 12 AND req = 0 ORDER BY id"),
              (Rows{{"1"}, {"2"}, {"3"}}));
    sqlio_close(db);
  }
}

// M6-4, M6-5a, FR-FMT-01/02: a row older than the indexed column has
// no stored y. Its old index key must come from exactly SQLite's DEFAULT.
TEST(ConstraintsTest, WritesUseTheOriginalIndexKeyForACastDefault) {
  for (const char* sql : {"UPDATE t SET x='b'", "UPDATE t SET y=2", "DELETE FROM t"}) {
    SCOPED_TRACE(sql);
    TempDir dir;
    const std::string path = dir.file("old.db");
    const std::string reference = dir.file("reference.db");
    OracleDb(path).exec("CREATE TABLE t(id INTEGER PRIMARY KEY, x TEXT); INSERT INTO t VALUES (1,'a');"
                        "ALTER TABLE t ADD COLUMN y INTEGER DEFAULT (CAST('1e5' AS INTEGER));"
                        "CREATE UNIQUE INDEX idx ON t(y)");
    std::filesystem::copy_file(path, reference);
    OracleDb expected(reference);
    expected.exec(sql);
    sqlio_db* db = nullptr;
    ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
    EXPECT_EQ(query(db, "SELECT y FROM t"), (Rows{{"1"}}));
    EXPECT_EQ(run(db, sql), SQLIO_OK);
    sqlio_close(db);
    OracleDb actual(path);
    for (const char* read : {"SELECT * FROM t NOT INDEXED", "SELECT y, id FROM t INDEXED BY idx ORDER BY y"}) {
      EXPECT_EQ(actual.query(read), expected.query(read));
    }
    EXPECT_EQ(actual.integrity_check(), "ok");
  }
}

// What each statement does, on SQLite's copy and on sqlio's.
const char* const kWrites[] = {
    "INSERT INTO p(id, name) VALUES (4, 'd')",             // qty's DEFAULT
    "INSERT INTO p(id, qty) VALUES (5, 1)",                // NOT NULL
    "INSERT INTO p(id, name, qty) VALUES (5, 'e', -1)",    // CHECK
    "INSERT INTO p(id, name) VALUES (5, 'a long name')",   // the named CHECK
    "INSERT INTO p(id, name, qty) VALUES (1, 'dup', 1)",   // the rowid taken
    "UPDATE p SET note = 'n' WHERE id = 3",                // no CHECK reads note: the bad row stays
    "UPDATE p SET qty = qty WHERE id = 3",                 // qty's CHECK runs
    "UPDATE p SET name = upper(name)",                     // the bad row again, its qty unread
    "UPDATE p SET qty = qty + 1 WHERE id <> 3",
    "UPDATE p SET name = NULL WHERE id = 1",
    "INSERT INTO old(id, v) VALUES (4, 'four')",
    "UPDATE old SET v = v || '!' WHERE id = 1",            // an old row written whole
    "UPDATE old SET req = NULL WHERE id = 2",
    "DELETE FROM old WHERE id = 3",
    "INSERT INTO g(a) VALUES ('x2')",                      // a CHECK outside the subset: not written
    "UPDATE g SET b = 3",
    "DELETE FROM g WHERE b = 9",                           // DELETE checks nothing
    "BEGIN; INSERT INTO p(id, name) VALUES (6, 'f'); INSERT INTO p(id, name, qty) VALUES (7, 'g', -1)",
    "INSERT INTO p(id, name) VALUES (8, 'h'); COMMIT",
};

TEST(ConstraintsTest, WritesSucceedAndFailAsInSqliteAndTheFileStaysIntact) {
  TempDir dir;
  const std::string theirs_path = dir.file("theirs.db");
  const std::string ours_path = dir.file("ours.db");
  write_file(theirs_path);
  std::filesystem::copy_file(theirs_path, ours_path);

  sqlite3* theirs = nullptr;
  ASSERT_EQ(sqlite3_open(theirs_path.c_str(), &theirs), SQLITE_OK);
  sqlio_db* ours = nullptr;
  ASSERT_EQ(sqlio_open_v2(ours_path.c_str(), &ours, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  for (const char* sql : kWrites) {
    SCOPED_TRACE(sql);
    const int expected = run(theirs, sql);
    std::string message;
    const int got = run(ours, sql, &message);
    if (std::string(sql).find("INTO g") != std::string::npos || std::string(sql).find("UPDATE g") != std::string::npos) {
      EXPECT_EQ(expected, SQLITE_OK);
      EXPECT_EQ(got, SQLIO_ERROR) << "UNSUPPORTED";
      EXPECT_NE(message.find("a CHECK of the table"), std::string::npos) << message;
      ASSERT_EQ(run(theirs, "DELETE FROM g WHERE a = 'x2'; UPDATE g SET b = 1"), SQLITE_OK);  // undone there
      continue;
    }
    EXPECT_EQ(got, expected) << message;
  }
  sqlio_close(ours);
  sqlite3_close(theirs);

  OracleDb a(theirs_path);
  OracleDb b(ours_path);
  // SQLite's integrity_check tests CHECK constraints too: the bad row
  // fails it on both copies, and nothing else.
  EXPECT_EQ(b.integrity_check(), "CHECK constraint failed in p");
  EXPECT_EQ(b.integrity_check(), a.integrity_check());
  for (const std::string& read : {std::string("SELECT * FROM p ORDER BY id"), std::string(kOldRows),
                                  std::string("SELECT * FROM g ORDER BY rowid")}) {
    SCOPED_TRACE(read);
    EXPECT_EQ(b.query(read), a.query(read));
  }
  EXPECT_EQ(b.query("SELECT id, qty FROM p WHERE NOT (qty >= 0)"), (Rows{{"3", "-4"}})) << "only the old bad row";
  b.exec("DELETE FROM p WHERE id = 3");
  EXPECT_EQ(b.integrity_check(), "ok");
}

// One expression outside the subset refuses only what needs it: a DEFAULT
// an INSERT that leaves its column out (UPDATE, and an INSERT naming the
// column, are written), none the INTEGER PRIMARY KEY's, which SQLite never
// evaluates; a CHECK every INSERT and UPDATE, while the table's rows,
// older ones included, are read.
TEST(ConstraintsTest, AnExpressionOutsideTheSubsetRefusesOnlyWhatNeedsIt) {
  TempDir dir;
  const std::string path = dir.file("partial.db");
  write_file(path);
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE, nullptr), SQLIO_OK);
  std::string message;
  EXPECT_EQ(run(db, "INSERT INTO lg(id, msg) VALUES (2, 'b')", &message), SQLIO_ERROR);
  EXPECT_NE(message.find("DEFAULT is not supported"), std::string::npos) << message;
  EXPECT_EQ(run(db, "INSERT INTO lg(id, msg, created) VALUES (2, 'b', 'then')"), SQLIO_OK);
  EXPECT_EQ(run(db, "UPDATE lg SET msg = 'c' WHERE id = 1"), SQLIO_OK);
  EXPECT_EQ(run(db, "INSERT INTO kd(v) VALUES (1)"), SQLIO_OK);
  EXPECT_EQ(query(db, "SELECT id, v, w FROM gc"), (Rows{{"1", "v", "5"}}));
  EXPECT_EQ(run(db, "UPDATE gc SET v = 'x'"), SQLIO_ERROR);
  EXPECT_EQ(run(db, "DELETE FROM gc"), SQLIO_OK);
  sqlio_close(db);
  OracleDb theirs(path);
  EXPECT_EQ(theirs.query("SELECT id, msg, created FROM lg WHERE id = 2"), (Rows{{"2", "b", "then"}}));
  EXPECT_EQ(theirs.query("SELECT msg FROM lg WHERE id = 1"), (Rows{{"c"}}));
}

// The programs are bound to the built-in functions: a connection that
// defines or removed a function a CHECK or DEFAULT calls, which SQLite
// would then call, does not write the table.
void upper_x(sqlio_context* ctx, int, sqlio_value**) { sqlio_result_text(ctx, "X", 1, SQLIO_TRANSIENT); }

TEST(ConstraintsTest, AConnectionsOwnFunctionInACheckRefusesTheWrite) {
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(":memory:", &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(db, "CREATE TABLE t(a CHECK (lower(a) <> 'x'), b DEFAULT (abs(-1)), c)"), SQLIO_OK);
  ASSERT_EQ(run(db, "INSERT INTO t(a) VALUES ('y')"), SQLIO_OK);
  ASSERT_EQ(sqlio_create_function_v2(db, "lower", 1, SQLIO_UTF8, nullptr, upper_x, nullptr, nullptr, nullptr), SQLIO_OK);
  std::string message;
  EXPECT_EQ(run(db, "INSERT INTO t(a) VALUES ('z')", &message), SQLIO_ERROR);
  EXPECT_NE(message.find("function the connection defines"), std::string::npos) << message;
  EXPECT_EQ(run(db, "UPDATE t SET c = 1"), SQLIO_ERROR);
  EXPECT_EQ(run(db, "DELETE FROM t"), SQLIO_OK);
  ASSERT_EQ(sqlio_create_function_v2(db, "lower", 1, SQLIO_UTF8, nullptr, nullptr, nullptr, nullptr, nullptr), SQLIO_OK);
  EXPECT_EQ(run(db, "INSERT INTO t(a) VALUES ('z')"), SQLIO_ERROR) << "a removed one hides the built-in";
  sqlio_close(db);
}

// A table sqlio creates stores SQLite's text: SQLite reads back the same
// definition and enforces the same constraints on it.
TEST(ConstraintsTest, ATableSqlioCreatesKeepsItsConstraintsForSqlite) {
  TempDir dir;
  const std::string path = dir.file("made.db");
  const std::string create =
      "CREATE TABLE made(id INTEGER PRIMARY KEY, a TEXT NOT NULL COLLATE NOCASE, b INTEGER DEFAULT (2 + 3)"
      " CONSTRAINT positive CHECK (b > 0), c DEFAULT CURRENT_TIMESTAMP, d REAL NOT NULL DEFAULT -1.5,"
      " e NULL, CHECK (a <> 'no'))";
  sqlio_db* db = nullptr;
  ASSERT_EQ(sqlio_open_v2(path.c_str(), &db, SQLIO_OPEN_READWRITE | SQLIO_OPEN_CREATE, nullptr), SQLIO_OK);
  ASSERT_EQ(run(db, create), SQLIO_OK);
  ASSERT_EQ(run(db, "INSERT INTO made(id, a) VALUES (1, 'x')"), SQLIO_OK);
  EXPECT_EQ(run(db, "INSERT INTO made(id, a) VALUES (2, 'NO')"), SQLIO_CONSTRAINT_CHECK) << "NOCASE in the CHECK";
  EXPECT_EQ(run(db, "INSERT INTO made(id, a, d) VALUES (2, 'y', NULL)"), SQLIO_CONSTRAINT_NOTNULL);
  EXPECT_EQ(run(db, "CREATE TABLE bad(a COLLATE nosuch)"), SQLIO_ERROR_MISSING_COLLSEQ);
  EXPECT_EQ(run(db, "CREATE TABLE bad(a DEFAULT (b) COLLATE nosuch)"), SQLIO_ERROR) << "the DEFAULT first, as SQLite";
  EXPECT_EQ(run(db, "CREATE TABLE bad(a COLLATE nosuch DEFAULT (b))"), SQLIO_ERROR_MISSING_COLLSEQ) << "as written";
  // A CHECK on the rowid sees the new one; the INTEGER PRIMARY KEY's DEFAULT
  // is never evaluated, as in SQLite.
  ASSERT_EQ(run(db, "CREATE TABLE h(v, CHECK (rowid > 0)); INSERT INTO h(v) VALUES ('x')"), SQLIO_OK);
  ASSERT_EQ(run(db, "CREATE TABLE z(id INTEGER PRIMARY KEY DEFAULT (abs(-9223372036854775808)), v NOT NULL DEFAULT 1);"
                    "INSERT INTO z DEFAULT VALUES"),
            SQLIO_OK);
  EXPECT_EQ(query(db, "SELECT v FROM h"), (Rows{{"x"}}));
  EXPECT_EQ(query(db, "SELECT v FROM z"), (Rows{{"1"}}));
  // NOT NULL on the INTEGER PRIMARY KEY: NULL is a new rowid. A CHECK on the
  // rowid runs when an UPDATE changes it; NULL passes a CHECK; every CHECK
  // comes before the rowid's uniqueness.
  ASSERT_EQ(run(db, "CREATE TABLE k(id INTEGER PRIMARY KEY NOT NULL CHECK (id < 10), v CHECK (v > 0));"
                    "INSERT INTO k VALUES (NULL, 1), (5, NULL)"),
            SQLIO_OK);
  EXPECT_EQ(run(db, "UPDATE k SET id = 20 WHERE id = 5"), SQLIO_CONSTRAINT_CHECK);
  EXPECT_EQ(run(db, "INSERT INTO k VALUES (5, -1)"), SQLIO_CONSTRAINT_CHECK);
  EXPECT_EQ(run(db, "INSERT INTO k VALUES (5, 1)"), SQLIO_CONSTRAINT_PRIMARYKEY);
  sqlio_close(db);

  OracleDb theirs(path);
  EXPECT_EQ(theirs.integrity_check(), "ok");
  EXPECT_EQ(theirs.query("SELECT sql FROM sqlite_master WHERE name = 'made'"), (Rows{{create}}));
  EXPECT_EQ(theirs.query("SELECT id, a, b, length(c), d FROM made"), (Rows{{"1", "x", "5", "19", "-1.5"}}));
  sqlite3* raw = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
  EXPECT_EQ(run(raw, "INSERT INTO made(id, a, b) VALUES (3, 'z', 0)"), SQLITE_CONSTRAINT_CHECK);
  EXPECT_EQ(run(raw, "INSERT INTO made(id) VALUES (3)"), SQLITE_CONSTRAINT_NOTNULL);
  EXPECT_EQ(run(raw, "INSERT INTO made(id, a) VALUES (3, 'z')"), SQLITE_OK);
  sqlite3_close(raw);
}

}  // namespace
