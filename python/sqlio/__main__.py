"""A simple SQL shell for sqlio: ``python -m sqlio [filename] [sql]`` (roadmap M5-9).

Written after CPython's ``python -m sqlite3`` (Lib/sqlite3/__main__.py, added
in 3.12), so it behaves as that one does: with an SQL argument it executes
it, prints the rows and exits (1 on an error); without one it starts a REPL,
a thin wrapper around ``code.InteractiveConsole``, that runs each complete
statement (``complete_statement``) with ``execute()`` on a cursor of a
connection in autocommit mode (``isolation_level=None``). The differences:
it names sqlio and its version where CPython names SQLite's, and passes
argparse's ``color=`` only from 3.14, which added it (the package supports
3.11+).
"""

import os
import urllib.parse
import sys
from argparse import ArgumentParser
from code import InteractiveConsole
from textwrap import dedent

import sqlio

# IDLE uses CTRL-D for EOF on all platforms (gh-102628).
if sys.platform == "win32" and "idlelib.run" not in sys.modules:
    EOF_KEY = "CTRL-Z"
else:
    EOF_KEY = "CTRL-D"


def execute(c, sql, suppress_errors=True):
    """Execute sql on c (a cursor or a connection) and print the rows.

    An error is printed to stderr as "<class> (<error name>): <message>";
    unless suppress_errors (the REPL), the process then exits with 1.
    """
    try:
        for row in c.execute(sql):
            print(row)
    except sqlio.Error as e:
        tp = type(e).__name__
        try:
            print(f"{tp} ({e.sqlite_errorname}): {e}", file=sys.stderr)
        except AttributeError:
            print(f"{tp}: {e}", file=sys.stderr)
        if not suppress_errors:
            sys.exit(1)


class SqlioInteractiveConsole(InteractiveConsole):
    """A simple SQL REPL."""

    def __init__(self, connection):
        super().__init__()
        self._con = connection
        self._cur = connection.cursor()

    def runsource(self, source, filename="<input>", symbol="single"):
        """Run source if it is complete; return True if it needs more input."""
        if not source or source.isspace():
            return False
        if source[0] == ".":
            command = source[1:].strip()
            if command == "version":
                print(sqlio.sqlio_version)
            elif command == "help":
                print("Enter SQL code and press enter.")
            elif command == "quit":
                sys.exit(0)
            elif command:
                self.write(f'Error: unknown command or invalid arguments:  "{command}".\n')
        else:
            if not sqlio.complete_statement(source):
                return True
            execute(self._cur, source)
        return False


def file_uri(filename):
    """A `file:` URI naming `filename` as sqlio's open reads it
    (open_target.h): the path absolute, with forward slashes, %-escaped
    (so '?', '#' and '%' stay in it), after an empty authority: "file:///C:/x"
    for a drive path, "file:////server/share/x" for a UNC one."""
    path = os.path.abspath(filename)
    if os.sep != "/":
        path = path.replace(os.sep, "/")
    if not path.startswith("/"):
        path = "/" + path  # a drive path: "/C:/x" names "C:/x"
    # As bytes: a POSIX name that is not UTF-8 keeps its bytes.
    return "file://" + urllib.parse.quote(os.fsencode(path), safe="/:")


def check(filename):
    """`--check FILE` (M6-6b): what sqlio can do with a database file, and
    why not more, from PRAGMA sqlio_compatibility; the file is opened
    read-only (a missing one is not created) and nothing is written. Exit
    status: 0 when the file and every table may be written without limits,
    3 when something is limited, read-only or unreadable (2 is argparse's
    usage error), 1 when the file could not be checked."""
    uri = file_uri(filename) + "?mode=ro"
    try:
        con = sqlio.connect(uri, uri=True)
        try:
            rows = con.execute("PRAGMA sqlio_compatibility").fetchall()
        finally:
            con.close()
    except sqlio.Error as e:
        print(f"sqlio cannot check {filename!r}: {e}", file=sys.stderr)
        return 1
    print(f"sqlio compatibility check of {filename!r} (sqlio {sqlio.sqlio_version})")
    everything_writable = True
    for kind, name, access, reason, lifted in rows:
        if access != "writable":
            everything_writable = False
        label = "file" if kind == "file" else f"{kind} {name}"
        line = f"  {label}: {access}"
        if reason:
            line += f": {reason}"
        if lifted:
            line += f" (lifted by {lifted})"
        print(line)
    return 0 if everything_writable else 3


def main(*args):
    color = {"color": True} if sys.version_info >= (3, 14) else {}
    parser = ArgumentParser(description="Python sqlio CLI", prog="python -m sqlio", **color)
    parser.add_argument(
        "filename", type=str, default=":memory:", nargs="?",
        help=(
            "Database to open (defaults to ':memory:'). "
            "A new database is created if the file does not previously exist."
        ),
    )
    parser.add_argument(
        "sql", type=str, nargs="?",
        help="An SQL query to execute. Any returned rows are printed to stdout.",
    )
    parser.add_argument(
        "--check", action="store_true",
        help=("Report what sqlio can do with the database file (which tables it reads and writes, "
              "and why not more), without writing it."),
    )
    parser.add_argument(
        "-v", "--version", action="version",
        version=f"sqlio version {sqlio.sqlio_version}",
        help="Print the sqlio version",
    )
    args = parser.parse_args(*args)
    if args.check:
        if args.filename == ":memory:" or args.sql:
            parser.error("--check takes one database file")
        sys.exit(check(args.filename))

    if args.filename == ":memory:":
        db_name = "a transient in-memory database"
    else:
        db_name = repr(args.filename)

    banner = dedent(f"""
        sqlio shell, running on sqlio version {sqlio.sqlio_version}
        Connected to {db_name}

        Each command will be run using execute() on the cursor.
        Type ".help" for more information; type ".quit" or {EOF_KEY} to quit.
    """).strip()
    sys.ps1 = "sqlio> "
    sys.ps2 = "   ... "

    con = sqlio.connect(args.filename, isolation_level=None)
    try:
        if args.sql:
            # SQL given on the command line: execute it directly.
            execute(con, args.sql, suppress_errors=False)
        else:
            # No SQL given: start the REPL.
            console = SqlioInteractiveConsole(con)
            try:
                import readline  # noqa: F401
            except ImportError:
                pass
            console.interact(banner, exitmsg="")
    finally:
        con.close()

    sys.exit(0)


if __name__ == "__main__":
    main(sys.argv[1:])
