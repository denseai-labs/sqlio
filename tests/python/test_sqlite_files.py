"""Files SQLite wrote, through the driver (roadmap M6-6c): the tables with
indexes are read as the standard sqlite3 module reads them, and not written
until M6-5; the file's other tables are written, and SQLite finds the file
intact afterwards."""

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


def test_they_are_not_written_and_the_file_stays_intact(sqlite_file):
    theirs = sqlite3.connect(sqlite_file)
    before = rows(theirs, READS[0])
    theirs.close()

    con = sqlio.connect(sqlite_file)
    for sql in ("INSERT INTO users(email) VALUES ('x@example.org')", "UPDATE users SET score = 0",
                "DELETE FROM tags", "DROP TABLE users"):
        with pytest.raises(sqlio.Error, match="M6-5"):
            con.execute(sql)
    con.rollback()
    con.execute("INSERT INTO notes(body) SELECT email FROM users WHERE id <= 3")
    con.commit()
    con.close()

    theirs = sqlite3.connect(sqlite_file)
    try:
        assert rows(theirs, "PRAGMA integrity_check") == [("ok",)]
        assert rows(theirs, READS[0]) == before
        assert rows(theirs, "SELECT body FROM notes ORDER BY id") == [
            ("u1@example.org",), ("u2@example.org",), ("u3@example.org",)]
    finally:
        theirs.close()
