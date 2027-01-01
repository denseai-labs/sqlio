// Index DDL (roadmap M6-5b; ADR-0011) against the pinned SQLite 3.55.0,
// statement by statement: CREATE [UNIQUE] INDEX and DROP INDEX, UNIQUE and
// a PRIMARY KEY that is not the rowid in new tables (their automatic
// indexes), DROP TABLE with its indexes, all in transactions and
// savepoints, with the same rows, result codes, schema rows and PRAGMA
// index_list / index_info answers.

#include "conformance/sql_differential.h"

#include <gtest/gtest.h>

#include <string>

namespace sqlio {
namespace conformance {
namespace {

using Verdict = SqlDifferential::Verdict;

constexpr int kUnique = 2067;      // SQLITE_CONSTRAINT_UNIQUE
constexpr int kPrimaryKey = 1555;  // SQLITE_CONSTRAINT_PRIMARYKEY

void same(SqlDifferential& d, const std::string& script) {
  for (const std::string& statement : split_statements(script)) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_TRUE(r.verdict == Verdict::kSame || r.verdict == Verdict::kBothFailed)
        << statement << "\n  " << verdict_name(r.verdict) << ": " << r.detail << "\n  sqlio: " << r.sqlio.message
        << "\n  SQLite: " << r.sqlite.message;
  }
}

void fails(SqlDifferential& d, const std::string& statement, int extended) {
  const SqlDifferential::Result r = d.run(statement);
  EXPECT_EQ(r.verdict, Verdict::kBothFailed) << statement << ": " << r.detail << " / " << r.sqlio.message;
  EXPECT_EQ(r.sqlite.extended, extended) << statement << ": " << r.sqlite.message;
  EXPECT_EQ(r.sqlio.extended, extended) << statement << ": " << r.sqlio.message;
}

const char* const kSchemaRows = "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY name";

TEST(IndexDdlDifferentialTest, KeysAreCheckedBeforeTheChecksAsInSqlite) {
  SqlDifferential d;
  fails(d, "CREATE TABLE k1(a, CHECK (nosuch > 0), UNIQUE(a COLLATE nosuch))", 257);  // MISSING_COLLSEQ first
  fails(d, "CREATE TABLE k2(a, CHECK (nosuch > 0), UNIQUE(b))", 1);
  const SqlDifferential::Result r = d.run("CREATE TABLE k3(a, UNIQUE(b))");
  EXPECT_EQ(r.verdict, Verdict::kBothFailed) << r.detail;
  EXPECT_NE(r.sqlio.message.find("no such column"), std::string::npos) << r.sqlio.message;
  EXPECT_NE(r.sqlite.message.find("no such column"), std::string::npos) << r.sqlite.message;
  same(d, kSchemaRows);
}

TEST(IndexDdlDifferentialTest, UniqueAndPrimaryKeysOfNewTables) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE u(id INTEGER PRIMARY KEY, a UNIQUE, b TEXT COLLATE NOCASE UNIQUE, c, d, UNIQUE (c, d));"
       "CREATE TABLE p(k TEXT PRIMARY KEY, v);"
       "CREATE TABLE q(x, y, z, PRIMARY KEY (y DESC, x), UNIQUE (z) , UNIQUE (z));"  // the second UNIQUE makes none
       "CREATE TABLE r(a INTEGER PRIMARY KEY DESC, b);");                        // DESC: not the rowid
  same(d, kSchemaRows);
  same(d,
       "INSERT INTO u VALUES (1, 'a1', 'Bee', 1, 1), (2, 'a2', 'cat', 1, 2), (3, NULL, NULL, NULL, 1), (4, NULL, NULL, NULL, 1);"
       "INSERT INTO p VALUES ('k1', 1), ('k2', 2); INSERT INTO q VALUES (1, 1, 'z1'), (1, 2, 'z2');"
       "INSERT INTO r VALUES (5, 'five');");
  fails(d, "INSERT INTO u VALUES (5, 'a1', 'x', 9, 9)", kUnique);
  fails(d, "INSERT INTO u VALUES (5, 'a9', 'BEE', 9, 9)", kUnique);  // NOCASE
  fails(d, "INSERT INTO u VALUES (5, 'a9', 'x', 1, 2)", kUnique);
  fails(d, "INSERT INTO p VALUES ('k1', 9)", kPrimaryKey);
  fails(d, "INSERT INTO q VALUES (1, 1, 'z9')", kPrimaryKey);
  fails(d, "INSERT INTO q VALUES (7, 7, 'z1')", kUnique);
  fails(d, "INSERT INTO r VALUES (5, 'again')", kPrimaryKey);
  fails(d, "UPDATE u SET a = 'a2' WHERE id = 1", kUnique);
  same(d, "UPDATE u SET b = upper(b); UPDATE p SET k = k || 'x'; DELETE FROM u WHERE id = 2;"
          "INSERT INTO u VALUES (6, 'a2', 'CAT', 1, 2); SELECT * FROM u ORDER BY id; SELECT * FROM p ORDER BY k;");
  for (const char* t : {"u", "p", "q", "r"}) {
    same(d, std::string("PRAGMA index_list(") + t + ")");
  }
  same(d, "PRAGMA index_info(sqlite_autoindex_q_1); PRAGMA index_info(sqlite_autoindex_u_3)");
}

TEST(IndexDdlDifferentialTest, CreateAndDropIndex) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b TEXT, c REAL);"
       "INSERT INTO t VALUES (1, 1, 'x', 1.5), (2, 2, 'X', 2.5), (3, 2, 'y', NULL), (4, NULL, NULL, NULL);"
       "CREATE INDEX t_a ON t(a);"
       "CREATE INDEX IF NOT EXISTS t_a ON t(b);"
       "CREATE INDEX main.t_bc ON t(b COLLATE NOCASE DESC, c);"
       "CREATE UNIQUE INDEX t_c ON t(c);"
       "CREATE INDEX \"t quoted\" ON \"t\" ( id ) ;");
  same(d, kSchemaRows);
  fails(d, "CREATE UNIQUE INDEX t_au ON t(a)", kUnique);       // rows 2 and 3 share a
  fails(d, "CREATE UNIQUE INDEX t_bu ON t(b COLLATE NOCASE)", kUnique);  // 'x' and 'X'
  same(d, "CREATE UNIQUE INDEX t_bu ON t(b)");                  // BINARY: distinct
  for (const char* bad : {"CREATE INDEX t_a ON t(b)", "CREATE INDEX t ON t(a)", "CREATE INDEX i ON nosuch(a)",
                          "CREATE INDEX i ON t(nosuch)", "CREATE INDEX sqlite_i ON t(a)",
                          "CREATE INDEX i ON sqlite_master(name)", "CREATE INDEX i ON t(a COLLATE nosuch)",
                          "CREATE INDEX i ON t(a NULLS FIRST)", "CREATE INDEX nosuch.i ON t(a)",
                          "DROP INDEX nosuch", "DROP INDEX sqlite_autoindex_x_1", "DROP INDEX t",
                          "DROP INDEX nosuch.t_a"}) {
    const SqlDifferential::Result r = d.run(bad);
    EXPECT_EQ(r.verdict, Verdict::kBothFailed) << bad << ": " << r.detail << " / " << r.sqlio.message;
  }
  fails(d, "INSERT INTO t VALUES (5, 9, 'z', 1.5)", kUnique);  // t_c
  same(d,
       "INSERT INTO t VALUES (5, 9, 'z', 9.5); UPDATE t SET c = c + 10 WHERE c IS NOT NULL;"
       "DROP INDEX t_bc; DROP INDEX IF EXISTS t_bc; DROP INDEX IF EXISTS nosuch.t_a; DROP INDEX \"t quoted\";"
       "INSERT INTO t VALUES (6, 1, 'x', NULL);");
  same(d, kSchemaRows);
  same(d, "PRAGMA index_list(t); PRAGMA index_info(t_a); SELECT * FROM t ORDER BY id;");

  // The automatic indexes stay; a sqlite_ table takes none.
  same(d, "CREATE TABLE u(a UNIQUE, b); CREATE TABLE s(id INTEGER PRIMARY KEY AUTOINCREMENT);");
  fails(d, "DROP INDEX sqlite_autoindex_u_1", 1);
  fails(d, "CREATE INDEX s_i ON sqlite_sequence(name)", 1);
  same(d, kSchemaRows);

  // A partial index is sqlio's refusal alone (SQLite's one dropped again).
  EXPECT_EQ(d.run("CREATE INDEX p ON t(a) WHERE a > 0").sqlio.message, "UNSUPPORTED: partial indexes are not supported");
  EXPECT_EQ(d.run("DROP INDEX p").sqlite.extended, 0);
  same(d, kSchemaRows);
}

// An index over more rows than one batch of the build, and DROP INDEX of
// an index the transaction wrote (its writes forgotten, not committed).
TEST(IndexDdlDifferentialTest, BigBuildsAndDroppingWrittenIndexes) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE t(id INTEGER PRIMARY KEY, a);"
       "INSERT INTO t VALUES (1, 1), (2, 2), (3, 3), (4, 4);"
       "INSERT INTO t SELECT id + 4, a + 4 FROM t NOT INDEXED;"
       "INSERT INTO t SELECT id + 8, a + 8 FROM t NOT INDEXED;"
       "INSERT INTO t SELECT id + 16, a + 16 FROM t NOT INDEXED;"
       "INSERT INTO t SELECT id + 32, a + 32 FROM t NOT INDEXED;"
       "INSERT INTO t SELECT id + 64, a + 64 FROM t NOT INDEXED;"
       "INSERT INTO t SELECT id + 128, a + 128 FROM t NOT INDEXED;"  // 256 rows
       "INSERT INTO t VALUES (1000, 1);");
  fails(d, "CREATE UNIQUE INDEX t_a ON t(a)", kUnique);  // the repeat is in the last batch
  same(d,
       "DELETE FROM t WHERE id = 1000; CREATE UNIQUE INDEX t_a ON t(a);"
       "BEGIN; CREATE INDEX t_new ON t(a DESC); INSERT INTO t VALUES (1001, 1001); DROP INDEX t_new;"
       "INSERT INTO t VALUES (1002, 1002); DROP INDEX t_a; COMMIT;");
  same(d, kSchemaRows);
  same(d, "CREATE UNIQUE INDEX t_a ON t(a); SELECT id, a FROM t NOT INDEXED ORDER BY id;");
}

TEST(IndexDdlDifferentialTest, DdlInTransactionsAndSavepoints) {
  SqlDifferential d;
  same(d,
       "CREATE TABLE t(id INTEGER PRIMARY KEY, a);"
       "INSERT INTO t VALUES (1, 1), (2, 2);"
       // Taken back with its transaction.
       "BEGIN; CREATE UNIQUE INDEX t_a ON t(a); INSERT INTO t VALUES (3, 3);");
  fails(d, "INSERT INTO t VALUES (4, 1)", kUnique);  // the new index holds in its own transaction
  same(d, "ROLLBACK;");
  same(d, kSchemaRows);
  same(d, "INSERT INTO t VALUES (3, 1); SELECT * FROM t ORDER BY id;");  // no index now
  // A failed CREATE UNIQUE INDEX leaves nothing; the transaction goes on.
  same(d, "BEGIN;");
  fails(d, "CREATE UNIQUE INDEX t_a ON t(a)", kUnique);
  same(d, "CREATE INDEX t_a ON t(a); COMMIT;");
  same(d, kSchemaRows);
  // A savepoint takes back an index, and a table with its automatic ones.
  same(d,
       "BEGIN; SAVEPOINT s; CREATE INDEX t_id ON t(id); CREATE TABLE v(x UNIQUE); INSERT INTO v VALUES (1);"
       "ROLLBACK TO s; CREATE TABLE v(y PRIMARY KEY); INSERT INTO v VALUES (1); RELEASE s; COMMIT;");
  same(d, kSchemaRows);
  fails(d, "INSERT INTO v VALUES (1)", kPrimaryKey);
  // DROP TABLE takes its indexes; the names are free again.
  same(d, "BEGIN; DROP TABLE t; CREATE TABLE t_a(z); CREATE INDEX v_y ON v(y); COMMIT;");
  same(d, kSchemaRows);
  same(d, "DROP TABLE v; CREATE TABLE t(a UNIQUE, b); INSERT INTO t VALUES (1, 1);");
  fails(d, "INSERT INTO t VALUES (1, 2)", kUnique);
  same(d, kSchemaRows);
}

}  // namespace
}  // namespace conformance
}  // namespace sqlio
