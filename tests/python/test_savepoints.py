"""Savepoints (M6-6) through the DB-API, against CPython's sqlite3: the
same rows, exceptions and in_transaction in each transaction mode."""

import sqlite3
import sys

import pytest

import sqlio

STEPS = [
    "CREATE TABLE t(a INTEGER PRIMARY KEY, b)",
    "SAVEPOINT s1",
    "INSERT INTO t VALUES (1, 'x')",
    "SAVEPOINT s2",
    "INSERT INTO t VALUES (2, 'y')",
    "ROLLBACK TO s2",
    "SELECT * FROM t ORDER BY a",
    "RELEASE s1",
    "SELECT * FROM t ORDER BY a",
    "RELEASE s1",
    "ROLLBACK TO nosuch",
    "BEGIN",
    "SAVEPOINT a",
    "DELETE FROM t",
    "ROLLBACK TO SAVEPOINT a",
    "SELECT * FROM t ORDER BY a",
    "RELEASE SAVEPOINT a",
    "COMMIT",
]

MODES = [{"isolation_level": None}, {}]
if sys.version_info >= (3, 12):
    MODES += [{"autocommit": True}, {"autocommit": False}]


def run(mod, kwargs):
    con = mod.connect(":memory:", **kwargs)
    out = []
    for sql in STEPS:
        try:
            out.append((sql, con.execute(sql).fetchall(), con.in_transaction))
        except Exception as e:  # noqa: BLE001 - compared below
            out.append((sql, type(e).__name__, con.in_transaction))
    con.close()
    return out


@pytest.mark.parametrize("kwargs", MODES, ids=str)
def test_savepoints_as_sqlite3(kwargs):
    assert run(sqlio, kwargs) == run(sqlite3, kwargs)


def test_commit_and_rollback_end_the_savepoints():
    for mod in (sqlite3, sqlio):
        con = mod.connect(":memory:", isolation_level=None)
        con.execute("CREATE TABLE t(a)")
        con.execute("SAVEPOINT s")
        con.execute("INSERT INTO t VALUES (1)")
        con.commit()  # ends the transaction a SAVEPOINT began
        assert not con.in_transaction, mod.__name__
        with pytest.raises(mod.OperationalError):
            con.execute("RELEASE s")
        con.execute("SAVEPOINT s")
        con.execute("INSERT INTO t VALUES (2)")
        con.rollback()
        assert con.execute("SELECT a FROM t").fetchall() == [(1,)], mod.__name__
        con.close()
