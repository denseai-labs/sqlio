"""Files SQLite wrote, through the driver (roadmap M6-6c, M6-5a): the tables
with indexes are read as the standard sqlite3 module reads them and written
as it writes them, their indexes kept in step; SQLite finds the file intact
afterwards."""

import sqlite3

import pytest

import sqlio


@pytest.fixture
def sqlite_file(tmp_path):
    path = tmp_path / "app.db"
    con = sqlite3.connect(path)
    con.executescript(
        "CREATE TABLE users(id INTEGER PRIMARY KEY, email TEXT UNIQUE, name TEXT, score REAL);"
        "CREATE INDEX users_name ON users(name);"
        "CREATE TABLE tags(user_id, tag, PRIMARY KEY (user_id, tag));"
        "CREATE TABLE notes(id INTEGER PRIMARY KEY, body);"
    )
    con.executemany("INSERT INTO users(email, name, score) VALUES (?, ?, ?)",
                    [(f"u{i}@example.org", f"name{i % 9}", i / 4) for i in range(1, 400)])
    con.executemany("INSERT INTO tags VALUES (?, ?)", [(i % 40, f"t{i}") for i in range(200)])
    con.commit()
    con.close()
    return path


def rows(con, sql):
    return con.execute(sql).fetchall()


READS = [
    "SELECT id, email, name, score FROM users ORDER BY id",
    "SELECT id FROM users WHERE name = 'name3' ORDER BY id",
    "SELECT score FROM users WHERE email = 'u77@example.org'",
    "SELECT rowid, user_id, tag FROM tags ORDER BY rowid",
]


def test_tables_with_indexes_read_as_sqlite3_reads_them(sqlite_file):
    # One engine at a time: sqlio holds the file while it has it open.
    theirs = sqlite3.connect(sqlite_file)
    expected = [rows(theirs, sql) for sql in READS]
    theirs.close()
    ours = sqlio.connect(sqlite_file)
    try:
        for sql, want in zip(READS, expected):
            assert want, sql
            assert rows(ours, sql) == want, sql
    finally:
        ours.close()


def test_they_are_written_as_sqlite3_writes_them(sqlite_file, tmp_path):
    # The same writes on a copy through sqlite3 (M6-5a keeps the indexes in
    # step), then DROP TABLE of a table with indexes (M6-5b).
    import shutil
    copy = tmp_path / "theirs.db"
    shutil.copy(sqlite_file, copy)
    writes = [
        ("INSERT INTO users(id, email, name) VALUES (1000, ?, 'n')", ("x@example.org",)),
        ("INSERT INTO users(id, email, name) VALUES (1001, ?, 'n')", ("u5@example.org",)),  # UNIQUE email
        ("UPDATE users SET score = 0 WHERE id % 3 = 0", ()),
        ("UPDATE users SET email = 'u7@example.org' WHERE id = 8", ()),  # taken
        ("DELETE FROM tags WHERE user_id = 3", ()),
        ("INSERT INTO tags(rowid, user_id, tag) VALUES (500, 1, 't1')", ()),  # PRIMARY KEY (user_id, tag) taken
        ("INSERT INTO tags(rowid, user_id, tag) VALUES (501, 1, 'fresh')", ()),  # rowids given (spec §9)
    ]
    outcomes = []
    for module, path in ((sqlite3, copy), (sqlio, sqlite_file)):
        con = module.connect(path, isolation_level=None)
        got = []
        for sql, args in writes:
            try:
                con.execute(sql, args)
                got.append("ok")
            except module.IntegrityError as e:
                got.append(e.sqlite_errorname)
        con.close()
        outcomes.append(got)
    assert outcomes[0] == outcomes[1]
    assert "SQLITE_CONSTRAINT_UNIQUE" in outcomes[1] and "SQLITE_CONSTRAINT_PRIMARYKEY" in outcomes[1]

    theirs = sqlite3.connect(copy)
    ours = sqlite3.connect(sqlite_file)
    try:
        assert rows(ours, "PRAGMA integrity_check") == [("ok",)]
        for sql in READS:
            assert rows(ours, sql) == rows(theirs, sql), sql
    finally:
        theirs.close()
        ours.close()

    for module, path in ((sqlite3, copy), (sqlio, sqlite_file)):
        con = module.connect(path, isolation_level=None)
        con.execute("DROP TABLE users")  # its indexes, automatic and explicit, go with it
        con.close()
    theirs = sqlite3.connect(copy)
    ours = sqlite3.connect(sqlite_file)
    try:
        assert rows(ours, "PRAGMA integrity_check") == [("ok",)]
        schema = "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY name"
        assert rows(ours, schema) == rows(theirs, schema)
        assert not [r for r in rows(ours, schema) if r[2] == "users"]
    finally:
        theirs.close()
        ours.close()
