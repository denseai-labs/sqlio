// NOT NULL, DEFAULT, CHECK and COLLATE on a column (roadmap M6-4), against
// the pinned SQLite 3.55.0 statement by statement (the SQL differential
// harness): the same rows, the same changes, and the same result codes,
// SQLITE_CONSTRAINT_NOTNULL and SQLITE_CONSTRAINT_CHECK included, where a
// statement fails. The texts of the errors differ by design (spec §6).

#include "conformance/sql_differential.h"

#include <gtest/gtest.h>

#include <string>

namespace sqlio {
namespace conformance {
namespace {

using Verdict = SqlDifferential::Verdict;

constexpr int kNotNull = 1299;  // SQLITE_CONSTRAINT_NOTNULL
constexpr int kCheck = 275;     // SQLITE_CONSTRAINT_CHECK

// Every statement of `script` the same on both engines: both ran alike, or
// both failed with the same codes.
void same(SqlDifferential& d, const std::string& script) {
  for (const std::string& statement : split_statements(script)) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_TRUE(r.verdict == Verdict::kSame || r.verdict == Verdict::kBothFailed)
        << statement << "\n  " << verdict_name(r.verdict) << ": " << r.detail << "\n  sqlio: " << r.sqlio.message
        << "\n  SQLite: " << r.sqlite.message;
  }
}

// `statement` fails on both with the extended code `extended`.
void fails(SqlDifferential& d, const std::string& statement, int extended) {
  const SqlDifferential::Result r = d.run(statement);
  EXPECT_EQ(r.verdict, Verdict::kBothFailed) << statement << ": " << r.detail << " / " << r.sqlio.message;
  EXPECT_EQ(r.sqlite.extended, extended) << statement << ": " << r.sqlite.message;
  EXPECT_EQ(r.sqlio.extended, extended) << statement << ": " << r.sqlio.message;
}

TEST(ConstraintsDifferentialTest, NotNull) {
  SqlDifferential d;
  same(d, "CREATE TABLE t(id INTEGER PRIMARY KEY NOT NULL, a NOT NULL, b TEXT NOT NULL DEFAULT 'x', c);");
  fails(d, "INSERT INTO t(id, a) VALUES (1, NULL)", kNotNull);
  fails(d, "INSERT INTO t(id, b) VALUES (1, 'y')", kNotNull);  // a left out, no DEFAULT
  fails(d, "INSERT INTO t DEFAULT VALUES", kNotNull);
  fails(d, "INSERT INTO t(id, a, b) VALUES (1, 1, NULL)", kNotNull);  // an explicit NULL is not the DEFAULT
  same(d,
       "INSERT INTO t(id, a) VALUES (1, 1);"
       "INSERT INTO t(id, a, c) VALUES (NULL, 0, NULL);"  // NULL for the INTEGER PRIMARY KEY: a new rowid
       "UPDATE t SET id = 2 WHERE id <> 1;"  // whatever rowid each engine gave (spec §9)
       "INSERT INTO t VALUES (3, 'three', 'b', NULL);"
       "SELECT a, b, c, typeof(a) FROM t;");
  fails(d, "UPDATE t SET a = NULL WHERE id = 1", kNotNull);
  fails(d, "UPDATE t SET b = NULL", kNotNull);
  same(d, "UPDATE t SET c = NULL; UPDATE t SET a = a || 'z' WHERE id = 3; SELECT * FROM t WHERE id <> 2;");
  // A statement that fails on a later row takes back its earlier rows.
  fails(d, "INSERT INTO t(id, a) VALUES (10, 1), (11, 2), (12, NULL)", kNotNull);
  fails(d, "INSERT INTO t(id, a) SELECT id + 100, c FROM t", kNotNull);
  same(d, "SELECT id FROM t;");
  fails(d, "UPDATE t SET a = CASE WHEN id = 3 THEN NULL ELSE a END", kNotNull);
  same(d, "SELECT a FROM t WHERE id = 1;");
  // In a transaction: the failed statement alone is taken back.
  same(d, "BEGIN; INSERT INTO t(id, a) VALUES (20, 20);");
  fails(d, "INSERT INTO t(id, a) VALUES (21, NULL)", kNotNull);
  same(d, "COMMIT; SELECT id, a FROM t WHERE id >= 20;");
}

TEST(ConstraintsDifferentialTest, DefaultsTakeTheColumnsAffinity) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE d(id INTEGER PRIMARY KEY DEFAULT 99,"
       " i INTEGER DEFAULT '12', r REAL DEFAULT 5, t TEXT DEFAULT 1.50, n NUMERIC DEFAULT '3.0', b BLOB DEFAULT 7,"
       " x DEFAULT -1, h DEFAULT 0x10, nh DEFAULT -0x10, big DEFAULT 9223372036854775807,"
       " huge DEFAULT 99999999999999999999, s DEFAULT 'it''s', bl DEFAULT x'00ff', nu DEFAULT NULL,"
       " tr DEFAULT true, fa DEFAULT FALSE, nm DEFAULT abc, ex DEFAULT (1 + 2 * 3), fn DEFAULT (lower('ABC')),"
       " pl DEFAULT +4, pf DEFAULT (-(2.5)), ca DEFAULT (CAST('7' AS INTEGER)), co DEFAULT ('a' COLLATE nocase),"
       " ts TEXT DEFAULT (round(2.567, 2)), tt TEXT DEFAULT ((true)));"
       "INSERT INTO d(id) VALUES (1);"
       "INSERT INTO d DEFAULT VALUES;"
       "UPDATE d SET id = 2 WHERE id <> 1;"  // whatever rowid each engine gave (spec §9)
       "INSERT INTO d(id, i, s) VALUES (3, NULL, NULL);"  // explicit NULLs stay NULL
       "INSERT INTO d(id, x) SELECT id + 10, id FROM d;"
       "SELECT * FROM d ORDER BY id;"
       "SELECT typeof(i), typeof(r), typeof(t), typeof(n), typeof(b), typeof(tr), typeof(ts), typeof(tt) FROM d;");
  // The INTEGER PRIMARY KEY's DEFAULT is never evaluated: a new rowid is taken.
  same(d,
       "CREATE TABLE z(id INTEGER PRIMARY KEY DEFAULT (abs(-9223372036854775808)), v);"
       "INSERT INTO z(v) VALUES (1); INSERT INTO z DEFAULT VALUES; SELECT v FROM z;");
  // A DEFAULT is for a column left out, whatever the others.
  same(d,
       "CREATE TABLE e(a, b DEFAULT 'b', c DEFAULT 'c');"
       "INSERT INTO e(c) VALUES (1); INSERT INTO e(b, a) VALUES (2, 3); INSERT INTO e VALUES (4, 5, 6);"
       "SELECT * FROM e;");
}

TEST(ConstraintsDifferentialTest, ChecksInSqlitesOrder) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE c(id INTEGER PRIMARY KEY, a CHECK (a > 0), b CHECK (b <> a) CONSTRAINT named CHECK (b < 100),"
       " x INTEGER CHECK (typeof(x) IN ('integer', 'null')),"
       " CHECK (a + b < 50), CONSTRAINT both CHECK (coalesce(a, 0) <= coalesce(b, 99)));");
  fails(d, "INSERT INTO c(id, a, b) VALUES (1, 0, 5)", kCheck);
  fails(d, "INSERT INTO c(id, a, b) VALUES (1, 5, 5)", kCheck);
  fails(d, "INSERT INTO c(id, a, b) VALUES (1, 5, 200)", kCheck);
  fails(d, "INSERT INTO c(id, a, b) VALUES (1, 30, 40)", kCheck);
  fails(d, "INSERT INTO c(id, a, b) VALUES (1, 10, 5)", kCheck);
  fails(d, "INSERT INTO c(id, a, b, x) VALUES (1, 1, 2, 'abc')", kCheck);
  same(d,
       // NULL passes a CHECK; the affinity comes first ('7' is an integer by then).
       "INSERT INTO c(id, a, b) VALUES (1, NULL, NULL);"
       "INSERT INTO c(id, a, b, x) VALUES (2, 1, 2, '7');"
       "INSERT INTO c(id, a, b, x) VALUES (3, '2', '3', 7.0);"
       "SELECT id, a, b, x, typeof(x) FROM c;");
  fails(d, "UPDATE c SET a = -1 WHERE id = 2", kCheck);
  fails(d, "UPDATE c SET b = a", kCheck);
  same(d, "UPDATE c SET x = 8 WHERE id = 2; UPDATE c SET a = 2, b = 4 WHERE id = 2; SELECT * FROM c;");
  // A CHECK's truth: 0, 0.0, '' and 'abc' are false, '1x' and 0.5 true.
  same(d, "CREATE TABLE tr(v CHECK (v));");
  for (const char* value : {"0", "0.0", "''", "'abc'", "x'00'"}) fails(d, std::string("INSERT INTO tr VALUES (") + value + ")", kCheck);
  same(d, "INSERT INTO tr VALUES ('1x'); INSERT INTO tr VALUES (0.5); INSERT INTO tr VALUES (NULL); SELECT * FROM tr;");
  // AND, OR and NOT as a CHECK tests them (jumps, NULL passing).
  same(d, "CREATE TABLE lo(p, q, CHECK (p AND q), CHECK (NOT (p = 2) OR q > 5));");
  fails(d, "INSERT INTO lo VALUES (1, 0)", kCheck);
  fails(d, "INSERT INTO lo VALUES (2, 3)", kCheck);
  same(d, "INSERT INTO lo VALUES (1, NULL); INSERT INTO lo VALUES (NULL, 0); INSERT INTO lo VALUES (2, 9);"
          "SELECT * FROM lo;");
}

TEST(ConstraintsDifferentialTest, ChecksReadTheRowid) {
  SqlDifferential d;
  // A new rowid is taken before the CHECKs, which see it.
  same(d, "CREATE TABLE f(id INTEGER PRIMARY KEY CHECK (id > 10), v); CREATE TABLE g(v, CHECK (rowid <> 2));");
  fails(d, "INSERT INTO f(v) VALUES (1)", kCheck);
  same(d, "INSERT INTO f(id, v) VALUES (11, 1), (12, 2); SELECT * FROM f;");
  fails(d, "UPDATE f SET id = 5 WHERE id = 11", kCheck);
  fails(d, "UPDATE f SET rowid = 1", kCheck);
  same(d, "UPDATE f SET v = 3; SELECT * FROM f;");
  same(d, "INSERT INTO g(rowid, v) VALUES (1, 'a');");
  // A CHECK that only the true new rowid passes.
  same(d, "CREATE TABLE h(v, CHECK (rowid > 0)); INSERT INTO h(v) VALUES ('x'); SELECT v FROM h;");
  fails(d, "UPDATE g SET rowid = 2", kCheck);
  same(d, "SELECT rowid, v FROM g;");
}

TEST(ConstraintsDifferentialTest, NotNullBeforeChecksAndChecksInOrder) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE o1(b CHECK (b > 0), a NOT NULL);"
       "CREATE TABLE o2(a CHECK (a > 0), b, CHECK (abs(b) > 0));");
  fails(d, "INSERT INTO o1 VALUES (0, NULL)", kNotNull);  // every NOT NULL before any CHECK
  fails(d, "INSERT INTO o2 VALUES (0, -9223372036854775808)", kCheck);  // the first CHECK fails first
  const SqlDifferential::Result overflow = d.run("INSERT INTO o2 VALUES (1, -9223372036854775808)");
  EXPECT_EQ(overflow.verdict, Verdict::kBothFailed) << overflow.detail;
  EXPECT_EQ(overflow.sqlite.code, 1) << overflow.sqlite.message;  // abs: integer overflow
}

TEST(ConstraintsDifferentialTest, ChecksRunBeforeTheRowidConflict) {
  SqlDifferential d;
  same(d, "CREATE TABLE k(id INTEGER PRIMARY KEY, v NOT NULL CHECK (v > 0)); INSERT INTO k VALUES (1, 1);");
  fails(d, "INSERT INTO k VALUES (1, NULL)", kNotNull);
  fails(d, "INSERT INTO k VALUES (1, -1)", kCheck);
  fails(d, "INSERT INTO k VALUES (1, 2)", 1555);  // SQLITE_CONSTRAINT_PRIMARYKEY
  same(d, "INSERT INTO k VALUES (2, 2);");
  fails(d, "UPDATE k SET id = 1, v = 0 WHERE id = 2", kCheck);
  fails(d, "UPDATE k SET id = 1 WHERE id = 2", 1555);
}

TEST(ConstraintsDifferentialTest, CollationsOfColumns) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE co(id INTEGER PRIMARY KEY, n TEXT COLLATE NOCASE, r TEXT COLLATE rtrim, b COLLATE BINARY,"
       " CHECK (n <> 'forbidden'));"
       "INSERT INTO co VALUES (1, 'Abc', 'x  ', 'Q'), (2, 'abc', 'x', 'q'), (3, 'ABD', 'y ', 'R');"
       "SELECT id FROM co WHERE n = 'ABC'; SELECT id FROM co WHERE r = 'x'; SELECT id FROM co WHERE b = 'q';"
       "SELECT id, n FROM co ORDER BY n, id; SELECT id FROM co ORDER BY r DESC, id;");
  fails(d, "INSERT INTO co(n) VALUES ('FORBIDDEN')", kCheck);  // the column's NOCASE holds in the CHECK
}

TEST(ConstraintsDifferentialTest, CreateTableRefusesWhatSqliteRefuses) {
  SqlDifferential d;
  fails(d, "CREATE TABLE x(a COLLATE nosuch)", 257);  // SQLITE_ERROR_MISSING_COLLSEQ
  fails(d, "CREATE TABLE x(a DEFAULT (b) COLLATE nosuch)", 1);  // each as written
  fails(d, "CREATE TABLE x(a COLLATE nosuch DEFAULT (b))", 257);
  fails(d, "CREATE TABLE x(a, a COLLATE nosuch)", 1);  // the duplicate first
  for (const char* sql : {"CREATE TABLE x(a DEFAULT (b))", "CREATE TABLE x(a DEFAULT (?1))",
                          "CREATE TABLE x(a CHECK (b > 0))", "CREATE TABLE x(a CHECK (a > ?))",
                          "CREATE TABLE x(a COLLATE nosuch)", "CREATE TABLE x(a, CHECK (x.b))"}) {
    const SqlDifferential::Result r = d.run(sql);
    EXPECT_EQ(r.verdict, Verdict::kBothFailed) << sql << ": " << r.detail << " / " << r.sqlio.message;
  }
  // A DEFAULT is only checked for constness at CREATE; its function is
  // resolved by an INSERT that leaves the column out.
  same(d, "CREATE TABLE x2(a DEFAULT (abs(1, 2)), b); INSERT INTO x2(a, b) VALUES (1, 1); UPDATE x2 SET b = 2;");
  fails(d, "INSERT INTO x2(b) VALUES (1)", 1);
  same(d,
       "CREATE TABLE x(a CONSTRAINT one NOT NULL CONSTRAINT two DEFAULT 1 NULL, b, CHECK (x.a > main.x.b));"
       "INSERT INTO x(b) VALUES (0); SELECT * FROM x;");
  fails(d, "INSERT INTO x(b) VALUES (5)", kCheck);
}

TEST(ConstraintsDifferentialTest, CurrentTimeKeywords) {
  SqlDifferential d;
  same(d,
       "SELECT typeof(CURRENT_TIMESTAMP), length(CURRENT_TIMESTAMP), length(CURRENT_DATE), length(CURRENT_TIME);"
       "SELECT substr(CURRENT_TIMESTAMP, 1, 10) = CURRENT_DATE, substr(CURRENT_TIMESTAMP, 12) = CURRENT_TIME;"
       "SELECT CURRENT_DATE LIKE '____-__-__', CURRENT_TIME LIKE '__:__:__';"
       "CREATE TABLE ct(id INTEGER PRIMARY KEY, d DEFAULT CURRENT_DATE, t TEXT DEFAULT (CURRENT_TIME),"
       " s DEFAULT CURRENT_TIMESTAMP CHECK (length(s) = 19));"
       "INSERT INTO ct(id) VALUES (1), (2);"
       "SELECT id, typeof(d), length(d), length(t), length(s), s = d || ' ' || t FROM ct;");
}

}  // namespace
}  // namespace conformance
}  // namespace sqlio
