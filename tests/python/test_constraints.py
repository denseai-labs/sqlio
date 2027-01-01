"""NOT NULL, DEFAULT and CHECK through the driver (roadmap M6-4): the same
results and the same exceptions as the standard sqlite3 module, its
extended result codes included, on the schema Django writes for them."""

import sqlite3

import pytest

import sqlio

# As Django 5.2's SQLite schema editor creates a model with a
# PositiveIntegerField, a BooleanField, a default and a CheckConstraint.
SCHEMA = (
    'CREATE TABLE "shop_item" ("id" integer NOT NULL PRIMARY KEY AUTOINCREMENT,'
    ' "name" varchar(40) NOT NULL, "stock" integer unsigned NOT NULL CHECK ("stock" >= 0),'
    ' "active" bool NOT NULL, "price" decimal NOT NULL DEFAULT 0, "note" text NULL,'
    ' CONSTRAINT "price_positive" CHECK ("price" >= 0))'
)

STATEMENTS = [
    ("INSERT INTO shop_item(name, stock, active) VALUES (?, ?, ?)", ("pen", 3, True)),
    ("INSERT INTO shop_item(name, stock, active, price) VALUES (?, ?, ?, ?)", ("ink", 0, False, "2.50")),
    ("INSERT INTO shop_item(name, stock, active) VALUES (?, ?, ?)", (None, 1, True)),
    ("INSERT INTO shop_item(name, stock, active) VALUES (?, ?, ?)", ("neg", -1, True)),
    ("INSERT INTO shop_item(name, stock, active, price) VALUES (?, ?, ?, ?)", ("cheap", 1, True, -0.5)),
    ("UPDATE shop_item SET stock = stock - 1", ()),
    ("UPDATE shop_item SET note = ? WHERE name = ?", ("fine", "ink")),
    ("UPDATE shop_item SET active = NULL", ()),
    ("SELECT name, stock, active, price, typeof(price), note FROM shop_item ORDER BY name", ()),
]


def outcome(con, sql, args):
    try:
        cur = con.execute(sql, args)
        return ("ok", cur.fetchall(), cur.rowcount)
    except Exception as e:  # compared by class and code
        return (type(e).__name__, e.sqlite_errorcode, e.sqlite_errorname)


@pytest.mark.parametrize("isolation_level", [None, "DEFERRED"])
def test_the_same_outcomes_as_sqlite3(tmp_path, isolation_level):
    results = []
    for module, name in ((sqlite3, "theirs.db"), (sqlio, "ours.db")):
        con = module.connect(tmp_path / name, isolation_level=isolation_level)
        con.execute(SCHEMA)
        results.append([outcome(con, sql, args) for sql, args in STATEMENTS])
        con.commit()
        con.close()
    assert results[0] == results[1]
    names = [r[2] for r in results[1] if r[0] == "IntegrityError"]
    assert names == ["SQLITE_CONSTRAINT_NOTNULL", "SQLITE_CONSTRAINT_CHECK", "SQLITE_CONSTRAINT_CHECK",
                     "SQLITE_CONSTRAINT_CHECK", "SQLITE_CONSTRAINT_NOTNULL"]


def test_a_failed_statement_in_a_transaction_takes_back_only_itself(tmp_path):
    results = []
    for module, name in ((sqlite3, "theirs.db"), (sqlio, "ours.db")):
        con = module.connect(tmp_path / name)
        con.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v NOT NULL)")
        con.execute("INSERT INTO t VALUES (1, 'a')")
        with pytest.raises(module.IntegrityError) as e:
            con.executemany("INSERT INTO t VALUES (?, ?)", [(2, "b"), (3, None)])
        assert e.value.sqlite_errorname == "SQLITE_CONSTRAINT_NOTNULL"
        assert con.in_transaction
        con.commit()
        results.append(con.execute("SELECT id, v FROM t ORDER BY id").fetchall())
        con.close()
    assert results[0] == results[1]


def test_a_file_sqlite_wrote_with_constraints_is_written(tmp_path):
    path = tmp_path / "app.db"
    theirs = sqlite3.connect(path)
    theirs.execute(SCHEMA)
    theirs.execute("INSERT INTO shop_item(name, stock, active) VALUES ('old', 1, 1)")
    theirs.execute("ALTER TABLE shop_item ADD COLUMN colour text NOT NULL DEFAULT 'red'")
    theirs.commit()
    theirs.close()

    ours = sqlio.connect(path)
    assert ours.execute("SELECT name, colour FROM shop_item").fetchall() == [("old", "red")]
    ours.execute("INSERT INTO shop_item(name, stock, active, colour) VALUES ('new', 2, 0, 'blue')")
    with pytest.raises(sqlio.IntegrityError):
        ours.execute("UPDATE shop_item SET stock = -5 WHERE name = 'old'")
    ours.commit()
    ours.close()

    theirs = sqlite3.connect(path)
    assert theirs.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
    assert theirs.execute("SELECT name, stock, colour FROM shop_item ORDER BY id").fetchall() == [
        ("old", 1, "red"), ("new", 2, "blue")]
    theirs.close()
