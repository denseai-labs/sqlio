// A WHERE answered through an index (roadmap M6-5c-1; ADR-0011 "Reads")
// against the pinned SQLite 3.55.0, statement by statement: the same rows
// in the same order (SQLite's without ORDER BY is its index's), the same
// errors, and the same rows an error leaves before it, whichever path each
// engine reads (sql_differential.h).

#include "conformance/sql_differential.h"
#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace sqlio {
namespace conformance {
namespace {

using Verdict = SqlDifferential::Verdict;

void same(SqlDifferential& d, const std::string& script) {
  for (const std::string& statement : split_statements(script)) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_TRUE(r.verdict == Verdict::kSame || r.verdict == Verdict::kBothFailed)
        << statement << "\n  " << verdict_name(r.verdict) << ": " << r.detail << "\n  sqlio: " << r.sqlio.message
        << "\n  SQLite: " << r.sqlite.message;
  }
}

// As same(), and the rows in the same order, though the statement has no
// ORDER BY (which SqlDifferential compares as multisets): the order is the
// path's (the rowid's, or an index's), so the two chose the same path.
void same_order(SqlDifferential& d, const std::string& script) {
  for (const std::string& statement : split_statements(script)) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_TRUE(r.verdict == Verdict::kSame || r.verdict == Verdict::kBothFailed)
        << statement << "\n  " << verdict_name(r.verdict) << ": " << r.detail;
    EXPECT_EQ(show_rows(r.sqlio.rows), show_rows(r.sqlite.rows)) << statement << ": a different order, another path";
  }
}

// Rows of mixed types in indexed columns: NULLs, integers, reals, text in
// both cases, blobs.
const char* const kRows =
    "CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT COLLATE NOCASE, c, d REAL);"
    "INSERT INTO t VALUES (1, 1, 'x', 10, 1.5), (2, 2, 'X', 11, 2), (3, NULL, 'abc', NULL, -3),"
    " (4, 1, 'ABC', 13, NULL), (5, 2.5, NULL, 14, 2), (6, '1', 'b', 15, 'q'), (7, 3, x'01', 16, 1.5),"
    " (8, 'a', 'x', 17, 0), (9, -1, 'X', 18, 2), (10, 1, 'y', NULL, 7);";

TEST(IndexAccessDifferentialTest, EqualitiesRangesAndInListsReadThroughIndexes) {
  SqlDifferential d;
  same(d, kRows);
  same(d, "CREATE INDEX t_a ON t(a); CREATE INDEX t_bd ON t(b, d DESC); CREATE UNIQUE INDEX t_c ON t(c);"
          "CREATE INDEX t_ab ON t(a, b);");
  for (const char* where :
       {"a = 1", "a = '1'", "a IS NULL", "a = NULL", "a IN (1, 2, '3', NULL)", "a > 1", "a >= 1 AND a < 3",
        "a BETWEEN 0 AND 2", "b = 'abc'", "b = 'x' AND d > 1", "b = 'x' AND d < 2",
        "b IN ('x', 'abc') AND d BETWEEN -5 AND 2", "c = 13", "c = '13'", "c IN (15, 11, 16)", "a = 2 AND b = 'X'",
        "a = 1 AND b > 'a'", "b = 'abc' COLLATE BINARY", "a > 'a'", "a < 2.5", "a = 2.5", "1 = a", "2 < a",
        "a IN ()", "a = 1 AND rowid > 3", "rowid = 4 AND a = 1", "b > 'A' AND b < 'z'", "c > 14", "c IS 11",
        "a IN (1) AND b IN ('x', 'X')", "+a = 1", "a + 0 = 1",
        // Comparisons SQLite reads no index for (sqlite3IndexAffinityOk, the
        // collation): an index would miss rows or give them in its order.
        "b = CAST(1 AS INTEGER)", "c = CAST(15 AS TEXT)", "b >= 'a' COLLATE BINARY",
        // The rowid's range wins over an index range; IS is an equality.
        "a > 1 AND rowid > 3", "a >= 1 AND rowid < 8", "b IS 'x'",
        // BETWEEN's virtual terms, a column either side; a rowid IN list.
        "2 BETWEEN 1.0 AND a", "1 BETWEEN a AND 3", "rowid IN (9, 2, 4)"}) {
    // d is in no index: a non-covering path, whose order is its own.
    same_order(d, std::string("SELECT id, d FROM t WHERE ") + where);
    // No ORDER BY: SQLite's order is its path's, and so is sqlio's.
    same_order(d, std::string("SELECT id, a, b FROM t WHERE ") + where);
    same(d, std::string("UPDATE t SET d = d WHERE ") + where);
  }
  same(d, "SELECT id FROM t NOT INDEXED WHERE a = 1");
  // Through an index the rows are still sorted for an ORDER BY, an IN on a
  // UNIQUE index included (more than one row).
  same(d, "UPDATE t SET b = '1' WHERE id = 2; SELECT id FROM t WHERE b = CAST(1 AS INTEGER);"
          "SELECT id FROM t WHERE c IN (16, 11, 15) ORDER BY id DESC; SELECT id FROM t WHERE a > 0 ORDER BY id DESC;"
          "SELECT id FROM t WHERE b = 'x' ORDER BY d;");
}

// Between two usable indexes SQLite takes the cheaper by its estimates
// without ANALYZE (whereLoopAddBtreeIndex), and of equal cost the newest:
// an IN list costs more than one equality, IS NULL twice the rows of =, a
// closed range a quarter of an open one. Each index is created so that
// the newest would win a tie the estimate breaks.
TEST(IndexAccessDifferentialTest, TheCheaperIndexByItsEstimateWins) {
  SqlDifferential d;
  same(d, "CREATE TABLE e(id INTEGER PRIMARY KEY, p, q, r, s);"
          "INSERT INTO e VALUES (1, 1, 2, 3, 9), (2, 2, 2, NULL, 8), (3, 3, 2, 1, 7), (4, 1, 1, 2, 6),"
          " (5, 2, 2, 5, 5), (6, NULL, 2, 4, 4), (7, 1, 2, 2, 3);"
          "CREATE INDEX e_q ON e(q DESC); CREATE INDEX e_r ON e(r); CREATE INDEX e_p ON e(p DESC);");
  same_order(d, "SELECT id, s FROM e WHERE p IN (1, 2, 3) AND q = 2;");   // = over IN: e_q, not the newer e_p
  same_order(d, "SELECT id, s FROM e WHERE p IS NULL AND q = 2;");       // = over IS NULL
  same_order(d, "SELECT id, s FROM e WHERE p > 1 AND r BETWEEN 1 AND 4;");  // the closed range: e_r
  same(d, "CREATE INDEX e_q2 ON e(q);");
  same_order(d, "SELECT id, s FROM e WHERE q > 0;");  // of equal cost the newest: e_q2, not e_q
  // whereLoopAdjustCost: an index using a cheaper proper subset of
  // another's terms (m_a's a = 1 within m_ab's) lowers the other to its
  // cost, with fewer rows, so the superset wins (a foreign key's index
  // beside a unique_together, in Django).
  same(d, "CREATE TABLE m(id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c); CREATE INDEX m_ab ON m(a, b);"
          "CREATE INDEX m_a ON m(a); INSERT INTO m VALUES (1, 1, 'y', 0), (2, 1, 'x', 0), (3, 1, 'w', 0);");
  same_order(d, "SELECT id, c FROM m WHERE a = 1 AND b IN ('x', 'y'); SELECT id, c FROM m WHERE a = 1 AND b > 'a';"
                "UPDATE m SET c = c + 1 WHERE a = 1 AND b IN ('x', 'y');");
  // A loop for each equality prefix, kept or dropped as SQLite keeps them
  // (whereLoopFindLesser): q_ab's a = ? loop beats q_c, and its a = ? AND
  // b IN (...) loop is lowered to that and wins.
  same(d, "CREATE TABLE q(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER); CREATE INDEX q_ab ON q(a, b);"
          "CREATE INDEX q_c ON q(c); INSERT INTO q VALUES (1, 1, 3, 6), (2, 1, 1, 5), (3, 1, 2, 6), (4, 1, 4, 5);");
  same_order(d, "SELECT id FROM q WHERE a = 1 AND b IN (1, 2, 3, 4) AND c IN (5, 6);"
                "SELECT id FROM q WHERE a = 1 AND b IN (1, 2) AND c = 5;");
  // A PRIMARY KEY's index ends with no usable rowid (SQLite does not recurse
  // onto it), nor does an index holding the rowid already.
  same(d, "CREATE TABLE pk(a PRIMARY KEY, v); INSERT INTO pk VALUES (1, 1), (2, 2);");
  same_order(d, "SELECT * FROM pk WHERE a = 1 AND rowid > 0;");
  // The rowid's cheapest loop: an IN list over a range.
  same_order(d, "SELECT id, s FROM e WHERE rowid IN (3, 1, 2) AND rowid > 0 AND p IN (1, 2);");
  // After every column's equality, a range on the rowid the index ends with.
  same_order(d, "SELECT id, s FROM e WHERE p IN (1, 2) AND rowid > 1; SELECT id, s FROM e WHERE q = 2 AND rowid < 6;"
                "SELECT id, s FROM e WHERE q = 2 AND rowid BETWEEN 2 AND 6; SELECT id, s FROM e WHERE p = 1 AND rowid > 2.5;");
  // A UNIQUE index's full equality is one row: it wins over a newer one.
  same(d, "CREATE UNIQUE INDEX e_s ON e(s); CREATE INDEX e_p2 ON e(p);");
  same_order(d, "SELECT id, q FROM e WHERE s = 5 AND p = 2; SELECT id, q FROM e WHERE p ISNULL;"
                "SELECT id, q FROM e WHERE p IS NULL AND r IS NOT NULL;");
}

// A UNIQUE index holds any number of NULLs: an equality chain by IS NULL
// or IS (a NULL parameter) is not one row, so an ORDER BY still sorts
// (SQLite's WHERE_ONEROW: = on a one-column index, or every column NOT
// NULL). Django's filter(f__isnull=True).order_by(...).
TEST(IndexAccessDifferentialTest, AUniqueIndexHoldsManyNulls) {
  SqlDifferential d;
  same(d, "CREATE TABLE t(id INTEGER PRIMARY KEY, u UNIQUE, w, v, nn NOT NULL DEFAULT 0, UNIQUE (u, w));"
          "CREATE UNIQUE INDEX t_nn ON t(nn, id);"
          "INSERT INTO t VALUES (1, NULL, NULL, 2, 1), (2, NULL, NULL, 1, 2), (3, 5, 1, 3, 3), (4, NULL, 7, 0, 4);");
  for (const char* query :
       {"SELECT id FROM t WHERE u IS NULL ORDER BY v", "SELECT id FROM t WHERE u IS NULL ORDER BY v LIMIT 1",
        "SELECT id FROM t WHERE u IS NULL AND w IS NULL ORDER BY v DESC", "SELECT id FROM t WHERE u = 5 ORDER BY v",
        "SELECT id FROM t WHERE u ISNULL ORDER BY v", "SELECT id FROM t WHERE nn = 2 AND id = 2 ORDER BY v"}) {
    same(d, query);
  }
}

// Before the first row SQLite evaluates only the chosen path's values; the
// other terms are tested on each row. On an empty table a failing value
// (abs() of the smallest integer) fails the statement only if its term is
// the chosen path's: so the error shows which path each engine chose,
// where equalities of one key give the rows in the same order anyway.
TEST(IndexAccessDifferentialTest, OnlyTheChosenPathsValuesAreEvaluatedFirst) {
  SqlDifferential d;
  same(d, "CREATE TABLE e0(id INTEGER PRIMARY KEY, p, q, s);"
          "CREATE UNIQUE INDEX e0_s ON e0(s); CREATE INDEX e0_q ON e0(q); CREATE INDEX e0_p ON e0(p);"
          "CREATE TABLE z(id INTEGER PRIMARY KEY, b TEXT COLLATE NOCASE, d); CREATE INDEX z_bd ON z(b, d DESC);");
  same(d, "CREATE TABLE nn(id INTEGER PRIMARY KEY, u NOT NULL, a); CREATE UNIQUE INDEX nn_u ON nn(u);"
          "CREATE INDEX nn_a ON nn(a); CREATE INDEX e0_pq ON e0(p, q);");
  const std::string fails = "abs(-9223372036854775808)";
  // IS NULL on a NOT NULL column is no index term (SQLite skips it); a
  // NULL equality stops the seek before later values (OP_IsNull).
  same(d, "SELECT id FROM nn WHERE u IS NULL AND a = " + fails);
  same(d, "SELECT id FROM e0 WHERE p = NULL AND q = " + fails);
  // A NULL start bound ends the seek before the end bound; the start bound
  // is evaluated first.
  same(d, "SELECT id FROM e0 WHERE q > NULL AND q < " + fails);
  same(d, "SELECT id FROM e0 WHERE q < NULL AND q > " + fails);
  for (const std::string& where :
       {"s = " + fails + " AND p = 2",        // a UNIQUE equality is one row: e0_s, not the newer e0_p
        "p IS NULL AND q = " + fails,         // = before IS NULL (twice the rows): e0_q
        "p = " + fails + " AND q IS NULL",    // and the other way round
        "b IS NULL AND d = " + fails,         // IS NULL on a NOCASE column, then d: z_bd's two columns
        "q = 1 AND p = " + fails}) {          // of equal cost the newest: e0_p
    same(d, "SELECT id FROM " + std::string(where[0] == 'b' ? "z" : "e0") + " WHERE " + where);
  }
}

// A range's end bound is evaluated only once the seek to its start found
// an entry (M6-5c-2), in the index or the table: on an empty one, or past
// its last entry, not at all; a NULL end makes the range empty. The start
// bound always is (the upper one on a DESC column or in reverse).
TEST(IndexAccessDifferentialTest, TheEndBoundIsEvaluatedAfterTheSeek) {
  SqlDifferential d;
  const std::string fails = "abs(-9223372036854775808)";
  same(d, "CREATE TABLE e(id INTEGER PRIMARY KEY, p, q, b TEXT, c); CREATE INDEX e_q ON e(q);"
          "CREATE INDEX e_pq ON e(p, q); CREATE INDEX e_bc ON e(b, c DESC);");
  const std::pair<std::string, Verdict> empty[] = {
      {"SELECT id FROM e WHERE q < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE q > 1 AND q < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE q > " + fails + " AND q < 1", Verdict::kBothFailed},  // the start
      {"SELECT id FROM e WHERE b = 'x' AND c > " + fails, Verdict::kSame},           // DESC: the end
      {"SELECT id FROM e WHERE b = 'x' AND c < " + fails, Verdict::kBothFailed},     // DESC: the start
      {"SELECT id FROM e WHERE p IN (1, 2) AND q < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid > 5 AND rowid < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid > 5 AND rowid > " + fails, Verdict::kSame},   // a filter: not the loop's
      {"SELECT id FROM e WHERE rowid IN (1, 2) AND rowid > " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid IN (1, " + fails + ")", Verdict::kBothFailed},  // IN values first
      {"SELECT id FROM e WHERE rowid > " + fails + " ORDER BY rowid DESC", Verdict::kSame},  // reverse: the end
      {"SELECT id FROM e WHERE rowid < " + fails + " ORDER BY rowid DESC", Verdict::kBothFailed},
  };
  for (const auto& [statement, verdict] : empty) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  same(d, "INSERT INTO e VALUES (100, 1, 100, 'x', 5);");
  const std::pair<std::string, Verdict> one_row[] = {
      {"SELECT id FROM e WHERE q > 5 AND q < " + fails, Verdict::kBothFailed},   // an entry after the start
      {"SELECT id FROM e WHERE q > 150 AND q < " + fails, Verdict::kSame},       // none: not evaluated
      {"SELECT id FROM e WHERE q > 5 AND q < NULL", Verdict::kSame},
      {"SELECT id FROM e WHERE b = 'x' AND c > " + fails, Verdict::kBothFailed},
      {"SELECT id FROM e WHERE p IN (1, 2) AND q < " + fails, Verdict::kBothFailed},
      {"SELECT id FROM e WHERE p IN (5, 6) AND q < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid > 5 AND rowid < " + fails, Verdict::kBothFailed},
      {"SELECT id FROM e WHERE rowid > 500 AND rowid < " + fails, Verdict::kSame},
      {"SELECT id FROM e WHERE rowid > " + fails + " ORDER BY rowid DESC", Verdict::kBothFailed},
  };
  for (const auto& [statement, verdict] : one_row) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  // The seek is SQLite's: > past the bound's own entries (OP_SeekGT), and
  // with only an end bound past the NULLs (bSeekPastNull), where the scan
  // begins among them; a DESC column read forwards begins at its largest.
  same(d, "CREATE TABLE s(id INTEGER PRIMARY KEY, a); CREATE INDEX s_a ON s(a); INSERT INTO s VALUES (1, 5);"
          "CREATE TABLE sn(id INTEGER PRIMARY KEY, a); CREATE INDEX sn_a ON sn(a); INSERT INTO sn VALUES (1, NULL), (2, NULL);"
          "CREATE TABLE sd(id INTEGER PRIMARY KEY, a); CREATE INDEX sd_a ON sd(a DESC); INSERT INTO sd VALUES (1, NULL);");
  const std::pair<std::string, Verdict> seeks[] = {
      {"SELECT a FROM s WHERE a > 5 AND a < " + fails, Verdict::kSame},
      {"SELECT a FROM s WHERE a >= 5 AND a < " + fails, Verdict::kBothFailed},
      {"SELECT a FROM s WHERE a < 5 AND a > " + fails + " ORDER BY a DESC", Verdict::kSame},
      {"SELECT a FROM s WHERE a <= 5 AND a > " + fails + " ORDER BY a DESC", Verdict::kBothFailed},
      {"SELECT a FROM sn WHERE a < " + fails, Verdict::kSame},
      {"SELECT a FROM sn WHERE a < " + fails + " ORDER BY a DESC", Verdict::kBothFailed},
      {"SELECT a FROM sd WHERE a < " + fails, Verdict::kBothFailed},
      {"SELECT a FROM sd WHERE a > " + fails, Verdict::kBothFailed},
  };
  for (const auto& [statement, verdict] : seeks) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  // UPDATE and DELETE read the same way.
  same(d, "UPDATE e SET c = 1 WHERE q > 150 AND q < " + fails + "; DELETE FROM e WHERE rowid > 500 AND rowid < " + fails +
          "; UPDATE e SET c = 2 WHERE q > 5 AND q < " + fails);
  // Keys moved away before the range leave removed entries in front of
  // the ones that remain: the seek still finds these.
  same(d, "INSERT INTO e VALUES (15, 2, 15, 'y', 1), (18, 3, 18, 'y', 1); UPDATE e SET id = id + 1, q = q + 1;"
          "UPDATE e SET c = 9 WHERE id BETWEEN 10 AND 19; UPDATE e SET c = 8 WHERE q > 10 AND q < 20;"
          "BEGIN; DELETE FROM e WHERE id = 16; SELECT id FROM e WHERE id > 10 AND id < 30;"
          "SELECT id FROM e WHERE q > 10 AND q < 30; COMMIT; SELECT id, c FROM e;");
}

// The loops SQLite keeps, seen on empty tables through which values are
// evaluated before the first row: only the chosen loop's.
TEST(IndexAccessDifferentialTest, TheLoopsAreKeptAsSqliteKeepsThem) {
  SqlDifferential d;
  const std::string fails = "abs(-9223372036854775808)";
  same(d, "CREATE TABLE e0(id INTEGER PRIMARY KEY, p, q, s);"
          "CREATE UNIQUE INDEX e0_s ON e0(s); CREATE INDEX e0_q ON e0(q); CREATE INDEX e0_pq ON e0(p, q);");
  // One index, fewer equalities: a subset whatever its terms (case 1 of
  // whereLoopCheaperProperSubset). p = 1 AND q IN (2, 3) takes
  // p = 1 AND q > x's cost, in either order, and wins: x is not evaluated.
  // (Not q = 2: SQLite would put 2 for q in q > x, a constant term
  // evaluated before the loop.)
  same(d, "SELECT id FROM e0 WHERE p = 1 AND q > " + fails + " AND q IN (2, 3)");
  same(d, "SELECT id FROM e0 WHERE p = 1 AND q IN (2, 3) AND q > " + fails);
  // The rowid's equality is the cheapest: not e0_s's.
  same(d, "SELECT id FROM e0 WHERE s = " + fails + " AND id = 1");
  // The rowid's closed range is cheaper than e0_q's covering range, which is
  // cheaper than either rowid bound alone.
  same(d, "SELECT id FROM e0 WHERE q > " + fails + " AND id > 1 AND id < 5");
  // A PRIMARY KEY's index has no loop on the rowid after its key: not
  // c = 'x' AND rowid > x.
  same(d, "CREATE TABLE k(c TEXT PRIMARY KEY, v);");
  same(d, "SELECT v FROM k WHERE c = 'x' AND rowid > " + fails);
  // An older, narrower v_a's a = 1 is cheaper than the newer v_abt's
  // a = 1 AND b = x but has more rows: still a cheaper subset, so it takes
  // that loop's cost and a row more (whereLoopAdjustCost) and is dropped.
  same(d, "CREATE TABLE v(id INTEGER PRIMARY KEY, a, b, c, t1 TEXT, t2 TEXT, t3 TEXT);"
          "CREATE INDEX v_a ON v(a); CREATE INDEX v_abt ON v(a, b, t1, t2, t3);");
  same(d, "SELECT * FROM v WHERE a = 1 AND b = " + fails);
  // A covering loop is no subset of a loop that is not: w_acb's a = 1 stays
  // beside the newer w_ab's a = 1 AND b = x, and is cheaper.
  same(d, "CREATE TABLE w(id INTEGER PRIMARY KEY, a, b, c); CREATE INDEX w_acb ON w(a, c, b);"
          "CREATE INDEX w_ab ON w(a, b);");
  same(d, "SELECT c FROM w WHERE a = 1 AND b = " + fails);
}

// A WHERE of many repeated IN lists on a five-column index makes millions
// of loops; SQLite tries 21000 (SQLITE_QUERY_PLANNER_LIMIT and its
// increment) and chooses among those kept, as sqlio does. (Repeated
// equalities would not: SQLite puts the constant for the column in the
// others, constant terms then.)
TEST(IndexAccessDifferentialTest, ASearchOfTooManyLoopsEndsAtSqlitesLimit) {
  SqlDifferential d;
  same(d, "CREATE TABLE h(id INTEGER PRIMARY KEY, a, b, c, d, e, x); CREATE INDEX h_x ON h(x);"
          "CREATE INDEX h_abcde ON h(a, b, c, d, e);");
  std::string where = "id > 0";
  for (const char* column : {"a", "b", "c", "d", "e"}) {
    for (int i = 0; i < 20; ++i) where += std::string(" AND ") + column + " IN (1, 2)";
  }
  // The search ends in the newer h_abcde's loops before the older, cheaper
  // h_x's x = ... is tried: on an empty table, that value is not evaluated.
  const std::string late = "SELECT id FROM h WHERE " + where + " AND x = abs(-9223372036854775808)";
  EXPECT_EQ(d.run(late).verdict, Verdict::kSame);
  same(d, "INSERT INTO h VALUES (1, 1, 1, 1, 1, 1, 0), (2, 1, 1, 1, 1, 2, 0), (3, 2, 1, 1, 1, 1, 0),"
          " (4, 1, 1, 1, 1, 3, 0);");
  same_order(d, "SELECT id FROM h WHERE " + where + " AND x = 0");
  EXPECT_EQ(d.run("SELECT id FROM h WHERE " + where + " AND x = 0").verdict, Verdict::kSame);
}

// whereShortCut: before any cost, a rowid = or IS is the path, else the
// first UNIQUE index (newest first) of at most three key columns, each with
// an = (an IS too when they are NOT NULL).
TEST(IndexAccessDifferentialTest, SqlitesShortCutComesBeforeTheCosts) {
  SqlDifferential d;
  const std::string fails = "abs(-9223372036854775808)";
  same(d, "CREATE TABLE s(id INTEGER PRIMARY KEY, a INTEGER, b, c, d TEXT); CREATE INDEX s_a ON s(a);"
          "CREATE UNIQUE INDEX s_bc ON s(b, c); CREATE UNIQUE INDEX s_d ON s(d);"
          "CREATE TABLE n(id INTEGER PRIMARY KEY, a NOT NULL, b NOT NULL, c NOT NULL, d NOT NULL, x);"
          "CREATE UNIQUE INDEX n_abcd ON n(a, b, c, d); CREATE UNIQUE INDEX n_ab ON n(a, b);");
  // On the empty table an error shows the path's values evaluated: kSame
  // where SQLite's path leaves the failing value to the row test.
  const std::pair<std::string, Verdict> cases[] = {
      {"a = " + fails + " AND rowid = 5", Verdict::kSame},         // the rowid, not s_a's (a, rowid) loop
      {"a = " + fails + " AND id IS 5", Verdict::kSame},           // IS on the rowid too
      {"rowid = 5 AND b = " + fails, Verdict::kSame},
      {"b = 1 AND c = 2 AND d = " + fails, Verdict::kBothFailed},  // s_d, the newest: not the covering s_bc
      {"d = " + fails + " AND b = 1 AND c = 2", Verdict::kBothFailed},
      {"b = 1 AND c = 2 AND d = 3 AND a = " + fails, Verdict::kSame},  // s_d, a not evaluated
      {"d IS 'x' AND b = 1 AND c = " + fails, Verdict::kBothFailed},   // IS on a column that may be NULL: s_bc
      {"d IN ('x') AND b = 1 AND c = " + fails, Verdict::kSame},       // a one-value IN is an =: s_d
  };
  for (const auto& [where, verdict] : cases) {
    const SqlDifferential::Result r = d.run("SELECT b, c FROM s WHERE " + where);
    EXPECT_EQ(r.verdict, verdict) << where << ": " << r.detail;
  }
  // A rowid IN list is an index term too: past t_a's key, a = 1 AND
  // rowid IN (...) takes a = 1's cost (case 1) and beats the rowid's IN
  // loop when t_a covers; on an index holding the rowid alias it is that
  // key column's term. Any collation fits the rowid.
  same(d, "CREATE TABLE r(id INTEGER PRIMARY KEY, a INTEGER, b, c, d TEXT); CREATE INDEX r_a ON r(a);"
          "CREATE TABLE ri(id INTEGER PRIMARY KEY, a, b); CREATE INDEX ri_ai ON ri(a, id);");
  const std::pair<std::string, Verdict> rowid_cases[] = {
      {"SELECT a FROM r WHERE a = " + fails + " AND rowid IN (1, 2)", Verdict::kBothFailed},  // r_a
      {"SELECT a FROM r WHERE a = 1 AND rowid IN (1, " + fails + ")", Verdict::kBothFailed},
      {"SELECT * FROM r WHERE a = " + fails + " AND rowid IN (1, 2)", Verdict::kSame},  // the rowid's IN
      {"SELECT a FROM r WHERE a = 1 AND rowid > " + fails + " COLLATE NOCASE", Verdict::kBothFailed},
      {"SELECT a FROM ri WHERE a = " + fails + " AND id IN (1, 2)", Verdict::kSame},
      {"SELECT a FROM ri WHERE a = 1 AND id > " + fails, Verdict::kBothFailed},  // ri_ai (a, id > ...)
  };
  for (const auto& [statement, verdict] : rowid_cases) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  same(d, "INSERT INTO r VALUES (1, 1, 0, 0, 'x'), (2, 1, 0, 0, 'y'), (3, 2, 0, 0, 'z');"
          "INSERT INTO ri VALUES (1, 1, 0), (2, 1, 0), (3, 2, 0);");
  same_order(d, "SELECT a, id FROM r WHERE a = 1 AND rowid IN (2, 1, 3); SELECT a, id FROM ri WHERE a = 1 AND id > 0;"
                "SELECT a, id FROM ri WHERE a = 1 AND id IN (2, 1)");
  // n_ab's IS counts (NOT NULL columns).
  EXPECT_EQ(d.run("SELECT x FROM n WHERE a IS 1 AND b IS 2 AND x = " + fails).verdict, Verdict::kSame);
  // Four key columns: no shortcut by the newer m_abcd; the older m_ab's.
  same(d, "CREATE TABLE m(id INTEGER PRIMARY KEY, a, b, c, d); CREATE UNIQUE INDEX m_ab ON m(a, b);"
          "CREATE UNIQUE INDEX m_abcd ON m(a, b, c, d);");
  EXPECT_EQ(d.run("SELECT id FROM m WHERE a = 1 AND b = 2 AND c = 3 AND d = " + fails).verdict, Verdict::kSame);
}

// SQLite answers `col LIKE 'ab%'` on a NOCASE column through its index (the
// LIKE optimization); sqlio reads the table (spec section 5), so a SELECT
// without ORDER BY gives the rows in another order. Pinned so that
// modelling it shows here.
TEST(IndexAccessDifferentialTest, TheLikeOptimizationIsNotModelled) {
  SqlDifferential d;
  same(d, "CREATE TABLE k(id INTEGER PRIMARY KEY, b TEXT COLLATE NOCASE); CREATE INDEX k_b ON k(b);"
          "INSERT INTO k VALUES (1, 'abz'), (2, 'aba'), (3, 'ABc');");
  const SqlDifferential::Result r = d.run("SELECT id FROM k WHERE b LIKE 'ab%'");
  EXPECT_EQ(r.verdict, Verdict::kSame) << r.detail;  // the same rows
  EXPECT_NE(show_rows(r.sqlio.rows), show_rows(r.sqlite.rows));  // in another order
}

// An ORDER BY answered by an index's order (M6-5c-2): no sort, the index
// read forwards or backwards, ties in its order, a LIMIT stopping the
// reading; a partial order sorted block by block.
TEST(IndexAccessDifferentialTest, AnOrderByReadsInAnIndexsOrder) {
  SqlDifferential d;
  same(d, "CREATE TABLE o(id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c, n); CREATE INDEX o_a ON o(a);"
          "CREATE INDEX o_ab ON o(a, b DESC);"
          "INSERT INTO o VALUES (1, 2, 'x', 1, NULL), (2, 1, 'y', 2, 1), (3, 2, 'x', 3, NULL), (4, 1, 'z', 4, 2),"
          " (5, NULL, 'w', 5, 3), (6, 3, 'x', -9223372036854775808, 4), (7, 2, 'Y', 7, NULL), (8, 1, 'y', 8, 5);");
  same(d, "SELECT id, a FROM o ORDER BY a; SELECT id, a FROM o ORDER BY a DESC; SELECT id FROM o ORDER BY a, b DESC;"
          "SELECT id FROM o ORDER BY a DESC, b; SELECT id FROM o ORDER BY a, b; SELECT id FROM o WHERE a = 2 ORDER BY b;"
          "SELECT id FROM o WHERE a = 2 ORDER BY b DESC; SELECT id FROM o WHERE a = 2 ORDER BY rowid DESC;"
          "SELECT id FROM o WHERE a = 1 ORDER BY rowid; SELECT id FROM o WHERE a > 1 ORDER BY a DESC LIMIT 2;"
          "SELECT id FROM o ORDER BY a LIMIT 3 OFFSET 2; SELECT id FROM o WHERE a IN (1, 2) ORDER BY a, b DESC;"
          "SELECT id FROM o WHERE a IN (1, 2) ORDER BY a DESC, b; SELECT id FROM o WHERE a IN (2, 1) ORDER BY b;"
          "SELECT id FROM o WHERE a IN (1, 2) ORDER BY a, b; SELECT id FROM o ORDER BY b COLLATE NOCASE, id;"
          "SELECT id FROM o ORDER BY a NULLS LAST; SELECT id FROM o ORDER BY a DESC NULLS FIRST;"
          "SELECT id FROM o ORDER BY a NULLS FIRST; SELECT id FROM o ORDER BY rowid DESC NULLS FIRST LIMIT 3;"
          "SELECT id FROM o WHERE a BETWEEN 1 AND 2 ORDER BY a DESC, b; SELECT a, b FROM o ORDER BY a, b DESC LIMIT 4;");
  // The sixth row (a = 3, the largest) overflows abs(c): read in o_a's
  // order, a LIMIT stops before it; backwards it is the first.
  const std::pair<std::string, Verdict> limits[] = {
      {"SELECT abs(c) FROM o ORDER BY a LIMIT 3", Verdict::kSame},
      {"SELECT abs(c) FROM o WHERE a < 3 ORDER BY a DESC LIMIT 2", Verdict::kSame},
      {"SELECT abs(c) FROM o ORDER BY a DESC LIMIT 1", Verdict::kBothFailed},
  };
  for (const auto& [statement, verdict] : limits) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  // A partial order (p_ac gives a, not abs(c)): each block of equal a
  // sorted when the next begins; with a LIMIT the reading stops at a
  // block's end once enough rows are kept, the next block's first row read
  // (its ORDER BY keys evaluated) and not kept.
  same(d, "CREATE TABLE p(id INTEGER PRIMARY KEY, a, c); CREATE INDEX p_ac ON p(a, c);"
          "INSERT INTO p VALUES (1, 1, 3), (2, 1, -1), (3, 1, 2), (4, 2, 5), (5, 3, -9223372036854775808), (6, 3, 1);");
  const std::pair<std::string, Verdict> blocks[] = {
      {"SELECT a, c FROM p ORDER BY a, abs(c) LIMIT 2", Verdict::kSame},      // stops at block 2's first row
      {"SELECT a, c FROM p ORDER BY a, abs(c) LIMIT 3", Verdict::kSame},      // the same
      {"SELECT a, c FROM p ORDER BY a, abs(c) LIMIT 4", Verdict::kBothFailed},  // reads block 3's first row
      {"SELECT a, c FROM p ORDER BY a, abs(c) LIMIT 1 OFFSET 3", Verdict::kBothFailed},
      {"SELECT a, c FROM p ORDER BY a DESC, abs(c) LIMIT 1", Verdict::kBothFailed},
      {"SELECT a, c FROM p WHERE a < 3 ORDER BY a, -c", Verdict::kSame},
  };
  for (const auto& [statement, verdict] : blocks) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
  // With a partial order SQLite makes each row's sorter record before the
  // LIMIT test, its result columns computed: the second row of block a = 1,
  // passed over, still overflows abs(x). A full sort passes it over first.
  same(d, "CREATE TABLE q(id INTEGER PRIMARY KEY, a, y, x, b, pad); CREATE INDEX q_ayxb ON q(a, y, x, b);"
          "INSERT INTO q VALUES (1, 1, 1, 1, 1, 0), (2, 1, 2, -9223372036854775808, 5, 0), (3, 2, 1, 1, 1, 0);");
  // The next block's first row too: its record is made before the block
  // test, so its overflow comes before the block before is returned (no
  // row before the error), whether or not the LIMIT is reached.
  same(d, "CREATE TABLE r(id INTEGER PRIMARY KEY, a, y, x, b, pad); CREATE INDEX r_ayxb ON r(a, y, x, b);"
          "INSERT INTO r VALUES (1, 1, 1, 1, 2, 0), (2, 1, 2, 3, 1, 0), (3, 2, 1, -9223372036854775808, 1, 0),"
          " (4, 3, 1, 1, 1, 0);");
  const std::pair<std::string, Verdict> records[] = {
      {"SELECT abs(x) FROM q ORDER BY a, b LIMIT 1", Verdict::kBothFailed},
      {"SELECT abs(x) FROM q WHERE a = 1 ORDER BY b LIMIT 1", Verdict::kSame},
      {"SELECT abs(x) FROM r ORDER BY a, b LIMIT 1", Verdict::kBothFailed},
      {"SELECT abs(x) FROM r ORDER BY a, b LIMIT 2", Verdict::kBothFailed},
      {"SELECT abs(x) FROM r ORDER BY a, b LIMIT 5", Verdict::kBothFailed},
      {"SELECT abs(x) FROM r ORDER BY a, b", Verdict::kBothFailed},
  };
  for (const auto& [statement, verdict] : records) {
    const SqlDifferential::Result r = d.run(statement);
    EXPECT_EQ(r.verdict, verdict) << statement << ": " << r.detail;
  }
}

// Read backwards, a range starts at the last entry before its end, a key
// that may be no entry's (a prefix's end) and may even decode as another:
// on a tree of several pages, every bound keeps its own entries; a range
// open above (only a lower bound, evaluated after the seek) too.
TEST(IndexAccessDifferentialTest, ABackwardsRangeStartsAtItsEnd) {
  SqlDifferential d;
  std::string rows = "CREATE TABLE w(id INTEGER PRIMARY KEY, k INTEGER, v); CREATE INDEX w_k ON w(k);";
  for (int i = 1; i <= 200; ++i) rows += "INSERT INTO w VALUES (" + std::to_string(i) + ", " + std::to_string(i) + ", 0);";
  same(d, rows);
  std::string reads;
  for (const int n : {1, 2, 5, 9, 10, 50, 100, 150, 199, 200}) {
    reads += "SELECT id FROM w WHERE k <= " + std::to_string(n) + " ORDER BY k DESC LIMIT 2;";
    reads += "SELECT id FROM w WHERE k BETWEEN 1 AND " + std::to_string(n) + " ORDER BY k DESC LIMIT 2;";
  }
  reads += "SELECT id FROM w WHERE k > 190 ORDER BY k DESC; SELECT id FROM w WHERE k IN (3, 7, 150, 151, 152) ORDER BY k DESC;"
           "BEGIN; DELETE FROM w WHERE k IN (5, 7, 151); SELECT id FROM w WHERE k BETWEEN 1 AND 10 ORDER BY k DESC;"
           "SELECT id FROM w WHERE k IN (3, 7, 150, 151, 152) ORDER BY k DESC; ROLLBACK;";
  same(d, reads);
}

// An index read across its pages (M6-5g: one descent, then the cursor
// walks on): trees three and four levels deep, whose interior cells hold
// entries too (forwards a child's subtree, then the interior entry after
// it), keys long enough to spill to overflow pages, DESC, NOCASE and RTRIM
// keys, a prefix's run over many pages, in both directions, from the first
// entry, from bounds between entries and exactly on them, and from a
// prefix's end.
TEST(IndexAccessDifferentialTest, AnIndexIsReadInOrderAcrossItsPages) {
  // Files, reopened after the load: the rows come from the b-trees alone,
  // no version of them left in memory.
  const test_support::TempDir dir;
  SqlDifferential d(dir.path().string());
  same(d, "CREATE TABLE d(id INTEGER PRIMARY KEY, p INTEGER, k TEXT, n TEXT COLLATE NOCASE, r TEXT COLLATE RTRIM);"
          "CREATE INDEX d_k ON d(k); CREATE INDEX d_kd ON d(k DESC); CREATE INDEX d_pk ON d(p, k);"
          "CREATE INDEX d_n ON d(n); CREATE INDEX d_r ON d(r);");
  const auto number_of = [](int i) {
    const std::string n = std::to_string((i * 7919) % 20011);
    return std::string(5 - n.size(), '0') + n;
  };
  // Every 97th key spills to overflow pages (past the ~1000 bytes an index
  // keeps on a 4096-byte page).
  const auto key_of = [&](int i) {
    return "x" + number_of(i) + std::string(i % 97 == 0 ? 1500 : 280, static_cast<char>('a' + i % 26));
  };
  std::string rows = "BEGIN;";
  for (int i = 1; i <= 2000; ++i) {
    const std::string number = number_of(i);
    const std::string n = (i % 2 == 0 ? "AbC" : "aBc") + number + std::string(200, 'q');
    const std::string r = "r" + number + std::string(static_cast<std::size_t>(i % 3), ' ') + std::string(150, 'z');
    rows += "INSERT INTO d VALUES (" + std::to_string(i) + ", " + std::to_string(i % 5) + ", '" + key_of(i) + "', '" +
            n + "', '" + r + "');";
  }
  same(d, rows + "COMMIT;");
  d.reopen();
  same(d, "SELECT id FROM d ORDER BY k; SELECT id FROM d ORDER BY k DESC;"
          "SELECT id FROM d WHERE k > 'x10000' ORDER BY k LIMIT 300; SELECT id FROM d WHERE k < 'x10000' ORDER BY k DESC LIMIT 300;"
          "SELECT id FROM d WHERE k >= 'x05000' AND k < 'x06000' ORDER BY k;"
          "SELECT id FROM d WHERE k >= 'x05000' AND k < 'x06000' ORDER BY k DESC;"
          "SELECT id FROM d WHERE p = 3 ORDER BY k; SELECT id FROM d WHERE p = 3 ORDER BY k DESC;"
          "SELECT id FROM d WHERE p IN (1, 4) ORDER BY p DESC, k DESC; SELECT id FROM d WHERE p = 2 AND k > 'x10000' ORDER BY k DESC;"
          "SELECT id FROM d WHERE n >= 'abc1' ORDER BY n LIMIT 200; SELECT id FROM d WHERE n < 'ABC1' ORDER BY n DESC LIMIT 200;"
          "SELECT id FROM d WHERE r > 'r1' ORDER BY r; SELECT id FROM d WHERE r < 'r1' ORDER BY r DESC;");
  // Bounds between entries, and exactly on entries (overflowing ones too),
  // each side, each direction.
  std::vector<std::string> bounds = {"x00007", "x07919", "x15838", "x20010"};
  for (const int i : {2, 97, 194, 1000, 1999}) bounds.push_back(key_of(i));
  for (const std::string& bound : bounds) {
    same(d, "SELECT id FROM d WHERE k > '" + bound + "' ORDER BY k LIMIT 40;"
            "SELECT id FROM d WHERE k >= '" + bound + "' ORDER BY k LIMIT 40;"
            "SELECT id FROM d WHERE k < '" + bound + "' ORDER BY k DESC LIMIT 40;"
            "SELECT id FROM d WHERE k <= '" + bound + "' ORDER BY k DESC LIMIT 40;");
  }
}

// With no usable term, a SELECT reads a narrower covering index instead of
// the table, as SQLite does: its order, and so which rows a LIMIT keeps.
// Not when the rowid order gives the ORDER BY: SQLite keeps the table
// then, and stops at the LIMIT before a later row's error.
TEST(IndexAccessDifferentialTest, CoveringScansAndTheRowidOrder) {
  SqlDifferential d;
  same(d, kRows);
  same(d, "CREATE INDEX t_b ON t(b);");
  same_order(d, "SELECT id FROM t; SELECT id, b FROM t; SELECT id FROM t LIMIT 3; SELECT b FROM t WHERE d > 0;"
                "SELECT id, a FROM t LIMIT 3;");  // a is not in the index: the table
  // The third row's abs() overflows: a sort would reach it, the rowid
  // order with LIMIT 2 does not, though an index (t_a) covers the SELECT.
  same(d, "CREATE INDEX t_a ON t(a); UPDATE t SET a = -9223372036854775808 WHERE id = 3;"
          "SELECT abs(a) FROM t ORDER BY id LIMIT 2; SELECT abs(a) FROM t ORDER BY rowid DESC LIMIT 7;");
  same(d, "SELECT b FROM t ORDER BY id LIMIT 2;");
  // An index no narrower than the table (numeric columns, two of them in
  // the index) is not read instead of it.
  same(d, "CREATE TABLE n(id INTEGER PRIMARY KEY, x INTEGER, y INTEGER); CREATE INDEX n_xy ON n(x, y);"
          "INSERT INTO n VALUES (1, 3, 1), (2, 1, 1), (3, 2, 1);");
  same_order(d, "SELECT x, y FROM n; SELECT id FROM n;");
}

// A covering path reads a column's value from the index entry: a REAL
// column's integral values, stored as integers, still read as REAL there
// (OP_RealAffinity), through a covering range and a covering full scan.
TEST(IndexAccessDifferentialTest, ACoveringPathReadsRealColumnsAsReal) {
  SqlDifferential d;
  same(d, "CREATE TABLE r(id INTEGER PRIMARY KEY, x REAL, pad TEXT, n NUMERIC); CREATE INDEX r_x ON r(x);"
          "CREATE INDEX r_n ON r(n); INSERT INTO r VALUES (1, 2.0, 'a', 2.0), (2, 2.5, 'b', 3), (3, -4, 'c', 4.0);");
  same_order(d, "SELECT x, typeof(x), x / 4 FROM r WHERE x > -10; SELECT x, typeof(x) FROM r;"
                "SELECT n, typeof(n), n / 4 FROM r WHERE n > 0; SELECT id, x FROM r WHERE x = 2;");
}

// UPDATE visits rows in the order SQLite does: its index's when it updates
// in one pass, ascending rowids when the rowid or a column of that index
// changes (its RowSet), which decides which row a conflict stops at.
TEST(IndexAccessDifferentialTest, UpdatesVisitRowsInSqlitesOrder) {
  SqlDifferential d;
  same(d, "CREATE TABLE u(id INTEGER PRIMARY KEY, k, v UNIQUE); CREATE INDEX u_k ON u(k DESC);"
          "INSERT INTO u VALUES (1, 5, 'a'), (2, 9, 'b'), (3, 7, 'c'), (4, 1, 'd');");
  for (const char* update : {"UPDATE u SET id = id + 1 WHERE k > 0", "UPDATE u SET id = id - 1 WHERE k > 0",
                             "UPDATE u SET k = k + 1 WHERE k > 0", "UPDATE u SET v = 'b' WHERE k > 6",
                             "UPDATE u SET v = v || 'x' WHERE k IN (9, 5)", "DELETE FROM u WHERE k < 8"}) {
    same(d, std::string("BEGIN; ") + update);
    same(d, "SELECT * FROM u NOT INDEXED ORDER BY id; ROLLBACK;");
  }
  // A changed column of the index read through: ascending rowids (k 1 to 2
  // meets k 2 still there), where the index's order would succeed.
  same(d, "CREATE TABLE u2(id INTEGER PRIMARY KEY, k); CREATE UNIQUE INDEX u2_k ON u2(k DESC);"
          "INSERT INTO u2 VALUES (1, 1), (2, 2), (3, 3);");
  same(d, "UPDATE u2 SET k = k + 1 WHERE k > 0; SELECT * FROM u2 NOT INDEXED ORDER BY id;");
  // An UPDATE reads the table, never a covering index (SQLite wants one
  // pass): the row order decides whether CHECK or UNIQUE fails first.
  same(d, "CREATE TABLE x(id INTEGER PRIMARY KEY, k, v UNIQUE CHECK (v <> 'bad')); CREATE INDEX x_k ON x(k DESC);"
          "INSERT INTO x VALUES (1, 1, 'p'), (2, 3, 'q'), (3, 2, 'r');");
  same(d, "UPDATE x SET v = CASE id WHEN 1 THEN 'bad' ELSE 'dup' END; SELECT * FROM x NOT INDEXED ORDER BY id;");
}

// An index's definition is kept by what it is parsed from (M6-5g): the
// table's and the index's SQL text. An index dropped and created again
// under its name on other columns, a table created again with its columns
// in another order under the same CREATE INDEX text, and an automatic
// index of the same name on a table created again, are each parsed anew:
// the path, and so the order of the rows, is the new index's.
TEST(IndexAccessDifferentialTest, AnIndexCreatedAgainUnderItsNameIsReadAsItIsNow) {
  const test_support::TempDir dir;
  SqlDifferential d(dir.path().string());
  same(d, "CREATE TABLE t(id INTEGER PRIMARY KEY, a, b);"
          "INSERT INTO t VALUES (1, 3, 'z'), (2, 1, 'y'), (3, 2, 'x'), (4, 1, 'w');"
          "CREATE INDEX t_i ON t(a);");
  same_order(d, "SELECT id, a FROM t WHERE a > 0");
  same(d, "DROP INDEX t_i; CREATE INDEX t_i ON t(b);");
  same_order(d, "SELECT id, b FROM t WHERE b > 'a';"
                "SELECT id, a FROM t WHERE a > 0");

  // The same CREATE INDEX text on a table whose columns are now in another order.
  same(d, "DROP TABLE t; CREATE TABLE t(id INTEGER PRIMARY KEY, b, a);"
          "INSERT INTO t VALUES (1, 'z', 3), (2, 'y', 1), (3, 'x', 2), (4, 'w', 1);"
          "CREATE INDEX t_i ON t(b);");
  same_order(d, "SELECT id, b FROM t WHERE b > 'a';"
                "SELECT id, a FROM t WHERE a > 0");

  // sqlite_autoindex_u_1, of no CREATE INDEX text, on another column.
  same(d, "CREATE TABLE u(id INTEGER PRIMARY KEY, a UNIQUE, b);"
          "INSERT INTO u VALUES (1, 3, 'z'), (2, 1, 'y'), (3, 2, 'x');");
  same_order(d, "SELECT id, a FROM u WHERE a > 0");
  same(d, "DROP TABLE u; CREATE TABLE u(id INTEGER PRIMARY KEY, a, b UNIQUE);"
          "INSERT INTO u VALUES (1, 3, 'z'), (2, 1, 'y'), (3, 2, 'x');");
  same_order(d, "SELECT id, b FROM u WHERE b > 'a';"
                "SELECT id, a FROM u WHERE a > 0");
  same(d, "INSERT INTO u VALUES (4, 3, 'w'); INSERT INTO u VALUES (5, 4, 'w');");
  same_order(d, "SELECT id, b FROM u WHERE b > 'a'");

  // Writes keep each index as it is now: SQLite checks sqlio's file.
  same(d, "UPDATE t SET b = 'v' WHERE id = 2; DELETE FROM t WHERE a = 2; INSERT INTO t VALUES (9, 'a', 0);");
  same_order(d, "SELECT id, b FROM t WHERE b > ''");
  d.close_sqlio();
  test_support::OracleDb file(dir.file("sqlio.db"));
  EXPECT_EQ(file.integrity_check(), "ok");
}

}  // namespace
}  // namespace conformance
}  // namespace sqlio
