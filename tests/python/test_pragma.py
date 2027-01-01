"""The PRAGMAs Django uses (M6-3), against CPython's sqlite3: the same
cursor description, rows and exceptions on a database SQLite wrote."""

import sqlite3

import pytest

import sqlio

SCHEMA = """
CREATE TABLE parent(id INTEGER PRIMARY KEY, code TEXT UNIQUE, name TEXT NOT NULL DEFAULT 'x',
                    v REAL DEFAULT (1 + 2), w DEFAULT -5);
CREATE TABLE other(x, y, PRIMARY KEY(y, x));
CREATE TABLE child(a INTEGER REFERENCES parent(id) ON DELETE CASCADE, b TEXT, c, d,
                   UNIQUE(b, a), FOREIGN KEY (c, d) REFERENCES other(x, y) ON UPDATE SET NULL);
CREATE INDEX child_b ON child(b);
CREATE UNIQUE INDEX child_cd ON child(c DESC, d);
CREATE TABLE plain(a, b);
"""

QUERIES = [
    "PRAGMA table_info(parent)",
    "PRAGMA table_xinfo(child)",
    "PRAGMA table_info('other')",
    "PRAGMA table_info(nosuch)",
    "PRAGMA index_list(child)",
    "PRAGMA index_list(parent)",
    "PRAGMA index_info(child_cd)",
    "PRAGMA index_info(sqlite_autoindex_child_1)",
    "PRAGMA foreign_key_list(child)",
    "PRAGMA foreign_key_check(plain)",
    "PRAGMA foreign_key_check(nosuch)",
    "PRAGMA nosuch.table_info(plain)",
    "PRAGMA foreign_keys",
    "PRAGMA legacy_alter_table",
]


def outcome(con, sql):
    try:
        cur = con.execute(sql)
        return [d[0] for d in cur.description or ()], cur.fetchall()
    except Exception as e:  # noqa: BLE001 - compared below
        return type(e).__name__  # sqlio's messages are fixed texts, without names


@pytest.fixture
def database(tmp_path):
    path = tmp_path / "pragma.db"
    con = sqlite3.connect(path)
    con.executescript(SCHEMA)
    con.close()
    return path


@pytest.mark.parametrize("sql", QUERIES)
def test_a_pragma_as_sqlite3(database, sql):
    theirs = sqlite3.connect(database)
    expected = outcome(theirs, sql)
    theirs.close()
    ours = sqlio.connect(database)
    try:
        assert outcome(ours, sql) == expected
    finally:
        ours.close()


def test_the_flags_as_sqlite3():
    steps = ["PRAGMA foreign_keys", "PRAGMA foreign_keys = ON", "PRAGMA foreign_keys",
             "PRAGMA legacy_alter_table = 1", "PRAGMA legacy_alter_table", "PRAGMA foreign_keys = off",
             "PRAGMA foreign_keys"]
    results = []
    for mod in (sqlite3, sqlio):
        con = mod.connect(":memory:", isolation_level=None)
        results.append([outcome(con, sql) for sql in steps])
        # Inside a transaction foreign_keys does not change (SQLite's rule).
        con.execute("BEGIN")
        con.execute("PRAGMA foreign_keys = ON")
        results[-1].append(outcome(con, "PRAGMA foreign_keys"))
        con.execute("COMMIT")
        con.close()
    assert results[1] == results[0]


def test_a_pragma_does_not_begin_a_transaction():
    # Legacy transaction control opens one only before INSERT, UPDATE,
    # DELETE and REPLACE, as sqlite3 does.
    for mod in (sqlite3, sqlio):
        con = mod.connect(":memory:")
        con.execute("CREATE TABLE t(a)")
        con.execute("PRAGMA table_info(t)").fetchall()
        assert not con.in_transaction, mod.__name__
        con.close()


def test_what_sqlio_refuses(database):
    con = sqlio.connect(database)
    try:
        with pytest.raises(sqlio.OperationalError):
            con.execute("PRAGMA cache_size")  # not one of M6-3's: refused, not ignored
        with pytest.raises(sqlio.OperationalError):
            con.execute("PRAGMA foreign_key_check(child)")  # foreign keys are checked from M6-11
    finally:
        con.close()
