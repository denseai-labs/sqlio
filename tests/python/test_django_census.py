"""FR-DJ-01. Replaying Django SQL against the current engine."""

import importlib.util
from pathlib import Path

import pytest

import sqlio


@pytest.fixture(scope="module")
def census():
    path = Path(__file__).resolve().parents[2] / "tools" / "django_census" / "classify.py"
    if not path.exists():  # the wheel and sdist tests run without the repository's tools
        pytest.skip("tools/django_census is in the repository only")
    spec = importlib.util.spec_from_file_location("django_census_classify", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_quoted_identifiers_survive_simplification(census):
    groups = {"ddl": {"sample": 'CREATE TABLE "my""table" ("my""col" INTEGER PRIMARY KEY, v TEXT)'}}
    tables = census.simplified_tables(groups)
    con = sqlio.connect(":memory:")
    try:
        con.execute(tables['my"table'])
        assert con.execute('SELECT "my""col" FROM "my""table"').description[0][0] == 'my"col'
    finally:
        con.close()


def test_a_rebuilt_table_has_the_columns_its_rebuild_added(census):
    # Django's schema editor adds a column by rebuilding the table: "new__t"
    # with the column, then ALTER TABLE "new__t" RENAME TO "t". An index on
    # that column must bind to the column, not read it as a string literal
    # (an index on an expression, which sqlio refuses).
    groups = {
        "t": {"sample": 'CREATE TABLE "schema_author" ("id" integer NOT NULL PRIMARY KEY AUTOINCREMENT, "name" text)'},
        "new": {"sample": 'CREATE TABLE "new__schema_author" ("id" integer NOT NULL PRIMARY KEY AUTOINCREMENT, '
                          '"name" text, "CamelCase" integer NULL)'},
        "rename": {"sample": 'ALTER TABLE "new__schema_author" RENAME TO "schema_author"'},
        "add": {"sample": 'ALTER TABLE "schema_author" ADD COLUMN "later" text NULL'},
        "late_pk": {"sample": 'CREATE TABLE "late" ("data" text NULL, "id" integer NOT NULL PRIMARY KEY)'},
    }
    tables = census.simplified_tables(groups)
    assert '"id" INTEGER PRIMARY KEY' in tables["schema_author"]
    assert '"id" INTEGER PRIMARY KEY' in tables["late"], "the rowid alias, wherever its column is"
    con = sqlio.connect(":memory:", isolation_level=None)
    try:
        for ddl in tables.values():
            con.execute(ddl)
        assert census.classify(con, 'CREATE INDEX "CamelCaseIndex" ON "schema_author" ("CamelCase")') is None
        assert census.classify(con, 'SELECT "later", "name" FROM "schema_author"') is None
    finally:
        con.close()


def _simplified(census, *samples):
    return census.simplified_tables({str(i): {"sample": s} for i, s in enumerate(samples)})


@pytest.mark.parametrize("ddl, alias", [
    ('CREATE TABLE "t" ("id" integer NOT NULL PRIMARY KEY, "v" text)', True),  # Django's spelling
    ('CREATE TABLE "t" ("v" text, "id" integer NOT NULL PRIMARY KEY)', True),  # not the first column
    ('CREATE TABLE "t" ("v" text, "id" INTEGER, PRIMARY KEY ("id"))', True),   # a table constraint
    ('CREATE TABLE "t" ("id" int PRIMARY KEY, "v" text)', False),             # INT: not the rowid in SQLite
    ('CREATE TABLE "t" ("id" integer, "v" integer, PRIMARY KEY ("id", "v"))', False),  # two columns
    ('CREATE TABLE "t" ("id" bigint NOT NULL PRIMARY KEY, "v" text)', False),  # another type
])
def test_the_rowid_alias_is_kept_exactly_where_sqlite_has_one(census, ddl, alias):
    table = _simplified(census, ddl)["t"]
    assert ('"id" INTEGER PRIMARY KEY' in table) == alias, table


def test_the_rowid_alias_comes_from_the_first_definition_only(census):
    # A later version cannot turn an ordinary column into the rowid, or the
    # other way round: the first CREATE TABLE of the name decides.
    tables = _simplified(census, 'CREATE TABLE "t" ("id" integer NOT NULL PRIMARY KEY, "v" text)',
                         'CREATE TABLE "t" ("v" text, "w" integer NOT NULL PRIMARY KEY)')
    assert tables["t"] == 'CREATE TABLE "t" ("id" INTEGER PRIMARY KEY, "v" TEXT, "w" INTEGER)'


def test_versions_merge_their_columns_case_insensitively(census):
    tables = _simplified(census, 'CREATE TABLE "t" ("Name" text)', 'CREATE TABLE "t" ("name" text, "extra" real)')
    assert tables["t"] == 'CREATE TABLE "t" ("Name" TEXT, "extra" REAL)'


def test_alters_apply_whatever_their_captured_order(census):
    # Grouping loses the order: an ADD COLUMN on "t" may come before the
    # rename that makes "t" out of "new__t", and RENAME COLUMN keeps both names.
    tables = _simplified(census,
                         'ALTER TABLE "t" ADD COLUMN "late" text',
                         'ALTER TABLE "t" RENAME COLUMN "mid" TO "renamed"',
                         'ALTER TABLE "new__t" RENAME TO "t"',
                         'CREATE TABLE "new__t" ("id" integer NOT NULL PRIMARY KEY, "mid" text)',
                         'CREATE TABLE "t" ("id" integer NOT NULL PRIMARY KEY)')
    # The columns' order follows the ALTERs' (binding does not depend on it).
    assert tables["t"].startswith('CREATE TABLE "t" ("id" INTEGER PRIMARY KEY, ')
    assert sorted(tables["t"][len('CREATE TABLE "t" ("id" INTEGER PRIMARY KEY, '):-1].split(", ")) == [
        '"late" TEXT', '"mid" TEXT', '"renamed" TEXT']


def test_a_rename_target_with_quotes_is_found(census):
    tables = _simplified(census, 'CREATE TABLE "a""b" ("x" text)', 'CREATE TABLE "new__a""b" ("x" text, "y" text)',
                         'ALTER TABLE "new__a""b" RENAME TO "a""b"')
    assert tables['a"b'] == 'CREATE TABLE "a""b" ("x" TEXT, "y" TEXT)'


def test_a_table_sqlite_cannot_recreate_does_not_stop_the_alters(census):
    # "T" and "t" are two keys here but one name to SQLite: recreating both
    # fails once, and the ALTER must still apply.
    tables = _simplified(census, 'CREATE TABLE "T" ("a" text)', 'CREATE TABLE "t" ("b" text)',
                         'CREATE TABLE "u" ("id" integer NOT NULL PRIMARY KEY)', 'ALTER TABLE "u" ADD COLUMN "c" text')
    assert tables["u"] == 'CREATE TABLE "u" ("id" INTEGER PRIMARY KEY, "c" TEXT)'


def test_supported_functions_are_not_reported_as_blockers(census):
    sql = "SELECT quote(1), sqlite_compileoption_used('x'), unsupported_fn(1)"
    con = sqlio.connect(":memory:")
    try:
        assert census.classify(con, sql)[0] == "functions: unsupported_fn"
    finally:
        con.close()
