# Compatibility matrix

**Status:** M4 (SQL MVP) and M5 (the Python driver), checked against the pinned SQLite 3.55.0 and CPython's `sqlite3` by the differential tests (ADR-0009; [`../sql/spec.md`](../sql/spec.md) is the full subset, [`../python.md`](../python.md) the Python guide). Django comes in M6.
**Levels:** ✅ implemented and tested · 🟡 partial (limits listed) · ❌ unsupported (fails with a clear error, `UNSUPPORTED`) · ⏳ planned for the milestone shown.
**Reference versions:** SQLite 3.55.0 for the differential tests (pinned, ADR-0009), Python 3.11–3.14, Django 5.2 LTS.

## Compatibility at a glance

Per area, as [ADR-0013](../adr/0013-compatibility-strategy.md) measures it. Baseline taken by hand at sqlio 0.0.2 (main `d5d4941`, 2026-12-25); from M6-14 a tool computes it and CI checks it. The goal is full compatibility with SQLite (ADR-0013 as amended 2027-01-01): only commit conflicts, rowids from a counter while several transactions write and the concurrent first AUTOINCREMENT table differ by design; every other difference below is a gap, whose task the differences table names (M6-14 completes the marking). Until the numbers show it, sqlio is not called "100%" compatible.

| Area | Now | Measured by |
|---|---|---|
| File format | SQLite format 3 and its WAL, both ways. Files SQLite wrote: the whole file read-only with views, triggers, virtual tables, expression or partial indexes, UTF-16, auto-vacuum or reserved bytes; `WITHOUT ROWID`, `STRICT` and generated-column tables, `sqlite_sequence` and `sqlite_stat*` not read; tables with indexes (UNIQUE included) read and written, their indexes kept in step (M6-5a; DROP TABLE of one refused until M6-5b); a table one of whose indexes sqlio cannot match (partial, on an expression, another collation) makes the file read-only; tables with `NOT NULL`, `DEFAULT` and `CHECK` written (M6-4), with limits for an unsupported `CHECK` or a constraint with `ON CONFLICT` (INSERT and UPDATE refused, DELETE allowed) and for an unsupported `DEFAULT` (an INSERT omitting the column refused). `python -m sqlio --check FILE` reports it for a given file | SQLite's corpus against both engines (differences in `tests/conformance/manifests/sqlite_corpus.txt`); round trips with SQLite's `integrity_check` |
| SQL | A single-table subset. SQL Logic Test, committed subset (evidence, select1-5, ten random/expr files): 51,569 records pass, 59,746 skipped with reasons, 0 fail: 46.3% of the committed subset's 111,315 records for SQLite run (main `ba2b198`, 2027-01-01; the full SLT has about 7.2 million queries) | SLT (M4-11b); SQLite's TCL tests from M6-14; the ❌ rows below |
| C API | 62 `sqlio_` equivalents of SQLite functions (ADR-0010); SQLite 3.55.0's `sqlite3.h` declares 308 functions (distinct `sqlite3_*` names declared `SQLITE_API`, 9 deprecated and 2 R*Tree among them; many not provided by ADR-0008). Bindings written for SQLite do not link against sqlio (other symbols) | The equivalents of the functions the main bindings call, from M6.5-1's survey |
| Python API | `Cursor` and `Row`: every public name of `sqlite3`'s. `Connection`: 27 of 42; missing `backup`, `blobopen`, `create_aggregate` (registered, evaluated from M6-8b), `create_collation`, `create_window_function`, `serialize`/`deserialize`, `set_authorizer`, `set_progress_handler`, `set_trace_callback`, `getconfig`/`setconfig`, `iterdump`, extension loading. Module: no `Blob`, authorizer and `DBCONFIG` constants, `sqlite_version`/`sqlite_version_info` | The public names of CPython 3.14's `sqlite3`, per class; a registered but unevaluated feature counts as missing |
| Applications | Django 5.2 ([census](../django/census.md), reclassified after M6-4): of the 15,442 statement groups its test suite runs, 7,781 taken (6,151 at 0.0.2, 6,719 after M6-6); of its 8,738 tests that run SQL, 4,061 with every statement taken (198 at 0.0.2, 271 after M6-3, 4,025 after M6-6; blocked first by RETURNING, which `sqlio_django`'s flags avoid, then joins, `COUNT`, conflict clauses, CREATE INDEX) | The census (M6-1), reclassified after each M6 task; Django's agreed suites at Gates M6a and M6b |
| Behaviour | The same results, result codes and transaction outcomes as SQLite in the differential tests, except the intentional differences: the main ones below, all in SQL spec §9 | The differential tests; from M6-14 each difference marked by design (its ADR or decision) or a gap (its task) |

## SQL

| Feature | Status | Milestone | Notes |
|---|---|---|---|
| CREATE TABLE [IF NOT EXISTS] | ✅ | M4 | Columns with any declared type (affinity as SQLite); `INTEGER PRIMARY KEY` in its column and table forms (the rowid), `AUTOINCREMENT` with `sqlite_sequence` (SQLite's exact text); transactional (ADR-0001) |
| DROP TABLE [IF EXISTS] | ✅ | M4 | Transactional; frees the pages at commit; removes the table's `sqlite_sequence` row |
| INSERT | ✅ | M4 | VALUES (several rows), `INSERT ... SELECT`, DEFAULT VALUES, with or without a column list |
| SELECT | ✅ | M4 | One table or none; WHERE; expressions; ORDER BY (COLLATE, NULLS FIRST/LAST, result numbers and aliases); LIMIT/OFFSET and `LIMIT m, n`; `sqlite_schema`/`sqlite_master` read as the transaction sees it |
| UPDATE / DELETE | ✅ | M4 | WHERE; an UPDATE may move a row by its rowid |
| Expressions | 🟡 | M4 | Arithmetic, comparison, logical, bitwise and `\|\|` operators; CAST; CASE; IN lists; BETWEEN; LIKE/ESCAPE; `IS [NOT] DISTINCT FROM`; integer overflow to REAL; NULL logic, as SQLite. ❌: GLOB, REGEXP, MATCH, `->`/`->>`, `IN (SELECT ...)`, `EXISTS` |
| Functions | 🟡 | M4, M6-2 | `abs`, `coalesce`, `ifnull`, `length`, `lower`, `upper`, `nullif`, `round`, `substr`/`substring`, `typeof` (LIKE only as an operator); `quote`, `sqlite_compileoption_used` (M6-2); functions the connection registers, scalar ones (M6-2; aggregates from M6-8b); any other function is ❌ until M6 |
| Collations BINARY, NOCASE, RTRIM | ✅ | M4 | Other collations ❌ |
| Bound parameters `?`, `?NNN`, `:name`, `@name`, `$name`, `#name` | ✅ | M4, M5-5 | Named parameters numbered and named as SQLite (`bind_parameter_name`, `_index`) |
| INTEGER, REAL, TEXT, BLOB, NULL with SQLite affinity rules | ✅ | M4 | SQL on a UTF-16 database is ❌ in M4; such files open read-only |
| BEGIN [DEFERRED / IMMEDIATE / EXCLUSIVE], COMMIT/END, ROLLBACK | ✅ | M4 | `BEGIN IMMEDIATE`/`EXCLUSIVE`: an exclusive transaction that never conflicts; other writers' commits wait while it runs, readers are not blocked (ADR-0008) |
| Tables SQLite wrote | 🟡 | M4 | Read, except `WITHOUT ROWID` and `STRICT` tables, tables with generated columns, `sqlite_sequence` and `sqlite_stat*`; tables with indexes (a UNIQUE or non-rowid PRIMARY KEY makes one) are read, from their own b-tree, and written, every index kept in step and UNIQUE and PRIMARY KEY enforced as SQLite enforces them (M6-5a), dropped with their indexes (M6-5b); a table one of whose indexes sqlio cannot match (partial, on an expression, another collation) makes the file read-only. `NOT NULL`, `DEFAULT` and `CHECK` enforced as SQLite enforces them (M6-4), rows written before `ALTER TABLE ADD COLUMN` gave a column a `DEFAULT` reading it as SQLite does; INSERT and UPDATE refused for tables with conflict clauses (M6-10) or a `CHECK` outside the subset, an INSERT leaving out a column whose `DEFAULT` is outside the subset (M6.5-6); writes to tables joined by a foreign key refused while `foreign_keys` is on (M6-11); writes to `sqlite_sequence` and `sqlite_stat*` refused. `PRAGMA sqlio_compatibility` and `python -m sqlio --check FILE` report, table by table, what applies to a file (M6-6b). `WITHOUT ROWID`, `STRICT`, generated columns, virtual tables, views and triggers make the whole file read-only (`SQLITE_READONLY`) |
| Limits | ✅ | M4 | `SQLITE_LIMIT_LENGTH` checked where SQLite checks it; SQLite's defaults for the SQL text and a value (1,000,000,000 bytes, since M5-5), a lower parser nesting (200 levels); a statement's buffers bounded by `max_result_buffer` (1 GiB) |
| C ABI (`sqlio_*`) and C++ façade | ✅ | M4, M5-5, M6-2 | 62 functions mirroring SQLite's (ADR-0010), with `sqlio_create_function_v2`, `sqlio_value_*`, `sqlio_result_*` and `sqlio_user_data` since M6-2a and `sqlio_column_decltype` since M6-2b; result codes per ADR-0008 |
| Joins, subqueries, compound selects, aggregates, GROUP BY/HAVING, DISTINCT, window functions, `VALUES` as a select | ❌ | M6 | |
| NOT NULL, DEFAULT, CHECK, COLLATE on a column, `CONSTRAINT` names | ✅ | M6-4 | Enforced in SQLite's order with its result codes (`SQLITE_CONSTRAINT_NOTNULL`, `SQLITE_CONSTRAINT_CHECK`), an UPDATE testing only what its `SET` changes; `CURRENT_DATE`, `CURRENT_TIME`, `CURRENT_TIMESTAMP`; fixed messages until M6.6-1; a `CHECK` or `DEFAULT` with a function sqlio lacks, or one the connection defines, `UNSUPPORTED` for what needs it |
| Indexes of SQLite's files kept in step; UNIQUE and a PRIMARY KEY that is not the rowid enforced | ✅ | M6-5a | At the statement as SQLite (`SQLITE_CONSTRAINT_UNIQUE`, `_PRIMARYKEY`, the indexes in SQLite's order) and again at commit, where a lost race for a key still held is a constraint error. A new live entry for a key the writer used and gave up causes `SQLITE_BUSY_SNAPSHOT` (ADR-0011) |
| CREATE INDEX, DROP INDEX; UNIQUE and a PRIMARY KEY that is not the rowid in a new table | ✅ | M6-5b | As `sqlite3CreateIndex` ([SQL spec §2.1, §2.2a](../sql/spec.md)): SQLite's checks, errors and stored text, automatic indexes named `sqlite_autoindex_<table>_<n>`, the index built from the rows the transaction sees (a UNIQUE one over repeated keys fails the statement), DROP TABLE dropping the table's indexes; in transactions and savepoints, as the table's catalog entry (ADR-0011). Expression and partial indexes `UNSUPPORTED`; `NOT INDEXED` accepted, `INDEXED BY` `UNSUPPORTED` |
| A WHERE answered through an index (the planner's index access paths) | 🟡 | M6-5c-1 | For `SELECT`, `UPDATE` and `DELETE`: equalities and `IN` on an index's leading columns, then a range, under SQLite's affinity and collation rules; the path chosen as SQLite chooses it without `ANALYZE` in the common cases, a covering index read for a `SELECT` as SQLite reads one, `UPDATE` in SQLite's row order ([SQL spec §5](../sql/spec.md)); the read set the index range and its rows, so writers to different keys of a table do not conflict (ADR-0011). `NOT INDEXED` honoured, `INDEXED BY` `UNSUPPORTED` |
| An ORDER BY answered by an index's order; benchmarks | 🟡 | M6-5c-2 | The rowid's or an index's order, forwards or backwards, weighed against a sort as SQLite 3.55.0 weighs it (spec §5); a partial order sorted block by block; a LIMIT stopping the reading; a range's end bound evaluated after the seek. Differences (spec §5): NULLS LAST/FIRST over a nullable indexed column is sorted, and SQLite's skip of an IN value's rows under a LIMIT is not done, both changing only which later rows' errors are raised. In review. |
| FOREIGN KEY | ❌ | M6-11 | |
| Conflict clauses, `REPLACE`, upsert, `RETURNING` | ❌ | M6+ | |
| SAVEPOINT / RELEASE / ROLLBACK TO | ✅ | M6-6 | As SQLite ([SQL spec §2.7](../sql/spec.md)), DDL taken back too; the reads since a savepoint stay in the read set after ROLLBACK TO (ADR-0011) |
| ALTER TABLE | ❌ | M6 | Strategy driven by Django's schema editor |
| CTEs (`WITH`), triggers, views | ❌ | M6.5 (ADR-0013) | |
| `PRAGMA` foreign_keys, legacy_alter_table, table_info, table_xinfo, index_list, index_info, foreign_key_list, foreign_key_check | 🟡 | M6-3 | As SQLite ([SQL spec §2.8](../sql/spec.md)); `foreign_key_check` of a table with foreign keys, and writes to tables a foreign key joins while `foreign_keys` is on, `UNSUPPORTED` until M6-11; an `index_list` of a table with conflict clauses `UNSUPPORTED` |
| `PRAGMA sqlio_compatibility` (sqlio's own) | ✅ | M6-6b | A row for the file, then each table and each object keeping the file from being written: access (writable; limited: written, but some statements or rows refused; read-only; unreadable), the engine's reasons and the roadmap tasks that lift them; the same answers statements get. A table that allows DELETE but refuses INSERT and UPDATE is `limited`. The report describes the file, so a read-only connection gets the same report. `python -m sqlio --check FILE` prints it |
| Other `PRAGMA`s, `ATTACH`, `VACUUM`, `ANALYZE`, `REINDEX`, `EXPLAIN` | ❌ | M6+ | Only pragmas the Python driver or applications need (ADR-0008, ADR-0013), each listed here when added; an unknown PRAGMA is `UNSUPPORTED`, where SQLite ignores it: a gap for names SQLite does not know (M6.6-2); one SQLite has stays `UNSUPPORTED` until its task |
| Extensions (FTS5, R*Tree, `load_extension`) | ❌ | M6.6 | Not provided today (ADR-0008; NFR-SEC-01; project specification §2, non-goals). Planned by ADR-0013's amendment, each after a security ADR: virtual tables, FTS5 and R*Tree (M6.6-7). Extension loading deferred, reconsidered after the `sqlite3_*` symbol layer (M6.6-9) |

## Documented intentional differences

| Topic | SQLite | sqlio | Reason |
|---|---|---|---|
| Concurrent writers | One writer at a time | Many; conflicts detected at commit | Product goal; by design (ADR-0013's amendment) |
| Commit of an explicit transaction | Fails only on I/O, constraints, busy | May also fail with a conflict error, reported as `SQLITE_BUSY_SNAPSHOT` so SQLite retry loops apply; the caller retries. A lost uniqueness race is a constraint error. `BEGIN IMMEDIATE` transactions never conflict | ADR-0001, ADR-0008; by design (ADR-0013's amendment) |
| Transaction state | `txn_state` is NONE after a deferred `BEGIN` until the first read | READ from `BEGIN` (the snapshot is taken at begin). In autocommit both engines report READ while a table SELECT is returning rows. | ADR-0008; a gap (M6.6-2) |
| Hooks | `commit_hook`/`update_hook` run inside the commit | Split into a pre-validation hook and a post-commit notification (M9) | ADR-0008; a gap: M9 gives the hooks SQLite's semantics (ADR-0013's amendment) |
| Rowid allocation | `max+1`, may reuse; `AUTOINCREMENT` never reuses, gaps only in some failure cases | Per-table counter outside validation, so concurrent inserts do not conflict; gaps after rollback; explicit rowids advance the counter. After the file is opened the counter starts at `max(rowid)+1` (`sqlite_sequence` for `AUTOINCREMENT`), as in SQLite, because the format has no place for it. Once the counter has handed out `INT64_MAX`, an insert without an explicit rowid picks random free rowids up to 2^62 as SQLite does, `SQLITE_FULL` after 100 taken ones or at once with AUTOINCREMENT (since M5-6) | Requirements §5 item 3, ADR-0007; the counter by design while several transactions write (ADR-0013's amendment); with one writer a gap: SQLite's rowids (M6.6-2) |
| File format | SQLite format 3 | SQLite format 3 and SQLite's WAL format: files created by SQLite 3 open and can be written; our files open in SQLite. Content outside the supported subset (triggers, views, `WITHOUT ROWID`, `STRICT`, virtual tables, generated columns, expression and partial indexes, UTF-16, auto-vacuum, reserved bytes) opens read-only (M3–M4) | CON-08, ADR-0007; the gaps: views and triggers (M6.5-3, M6.5-4), `WITHOUT ROWID` (M6.6-3), `STRICT` and generated columns (M6.6-4), UTF-16 (M6.6-5), auto-vacuum and reserved bytes (M6.6-6), virtual tables (M6.6-7), partial and expression indexes (M6.6-10) |
| Same file used by SQLite and sqlio | Many SQLite processes share a file | One engine at a time: while sqlio has it open, SQLite gets `SQLITE_BUSY`; shared access decided in M8 | ADR-0007; a gap (how it is shared is decided in M8) |
| Multi-process write access | Supported | Second process rejected until M8 | Spec §5.5; a gap (M8) |
| `sqlite_sequence` before a positive rowid | An INSERT into an AUTOINCREMENT table writes `(table, 0)` even if it inserted no row | Written once a rowid above 0 is inserted; then the same value | SQL spec §9; a gap (M6.6-2) |
| Reads of a table dropped after the snapshot | A reader keeps its WAL snapshot of the table until its read transaction ends | `SNAPSHOT_TOO_OLD` (`SQLITE_ABORT`); a DDL commit that fails may have made such readers fail while it ran | SQL spec §9; a gap (M6.6-2) |
| A SELECT whose transaction rolled back | A read-only statement goes on reading unless the schema changed (only cursors that write are tripped, `sqlite3RollbackAll`) | The same after `ROLLBACK` or an interrupted write (since M5-6); after a failed `COMMIT`, `SQLITE_ABORT_ROLLBACK` | SQL spec §4, §9; a gap (M6.6-2) |
| Constants with a function | Computed in the statement's prologue (an `integer overflow` even with `WHERE 0`; any oversized constant under a low `SQLITE_LIMIT_LENGTH`) | Computed when reached | SQL spec §9; a gap (M6.6-2) |
| DDL | — | The first AUTOINCREMENT table created by two concurrent transactions conflicts (`sqlite_sequence` comes with it); several CREATE/DROP in one transaction can give other root pages than SQLite | SQL spec §9; the first AUTOINCREMENT table by design, the root pages a gap (M6.6-2) |
| Parser nesting | 2500 parser-stack entries | 200 levels (a few entries each): every text within sqlio's limit is within SQLite's | SQL spec §9; a gap (M6.6-2) |
| Failed statement | Transaction rolled back on `TOOBIG`, `FULL`, `NOMEM` without a statement journal | Only the statement is taken back | SQL spec §2.6, §9; a gap (M6.6-2) |
| Statement buffers | Sorts spill to temporary files | Each buffer bounded by `max_result_buffer` (1 GiB, C++ setting). When rowid order satisfies ORDER BY, both ASC and DESC stream without buffering the range. | SQL spec §3.9; a gap (M6.6-2) |
| Connections to one file in a process | Each has its own pager | Share one engine; a read-write open fails with `SQLITE_BUSY` while it is open read-only; `:memory:` and the empty name are private databases (at most 1 GiB); a named in-memory database with `cache=shared` is shared by the process's connections to that name, under MVCC rather than shared-cache table locks (M6-2c); `cache=shared` on a file and `vfs=` refused | ADR-0010; a gap (M6.6-2) |
| C ABI calls | Serialized per connection (FULLMUTEX); a read-write open of a read-only file falls back to read-only | A call while another thread is inside a call on the same connection is `SQLITE_MISUSE`; such an open is `SQLITE_CANTOPEN`; unknown open flags are `SQLITE_MISUSE`; `txn_state`/`db_readonly` know only `main` | ADR-0008, ADR-0010, SQL spec §9; a gap (M6.6-2) |
| Error messages | Contain names and values | Fixed texts (threat model T8); from M6.6-1 SQLite's texts by default, fixed ones in safe mode | A gap (M6.6-1) |

An open cursor keeps reading its snapshot after `commit()` (ADR-0001). The per-connection column limit also applies to DDL and multi-row VALUES (SQL spec §7).

The C++ façade prepares ROLLBACK before BEGIN. A limit that prevents preparing ROLLBACK prevents starting the transaction. Lowering the limit later still allows explicit rollback and rollback at scope exit. For BLOBs, `bind_blob(i, nullptr, 0)` binds an empty BLOB and a null buffer with a positive size raises `SQLIO_MISUSE`. Use `bind(i, nullptr)` for SQL NULL.

## Python DB-API

| Feature | Status | Milestone |
|---|---|---|
| `apilevel = "2.0"`, `threadsafety = 1`, `paramstyle = "qmark"` | ✅ | M5-3 |
| `connect` (`timeout`, `isolation_level`, `autocommit`, `uri`, `check_same_thread`, `factory`, `cached_statements`), `Connection`, `Cursor`, `execute`, `executemany`, `executescript`, `fetch*`, iteration, `description`, `rowcount`, `lastrowid`, `arraysize`, `interrupt`, `total_changes` | ✅ | M5-3 |
| `Row`, `row_factory`, `text_factory` | ✅ | M5-3 |
| Context manager, `isolation_level` (legacy implicit transactions), `in_transaction`, `autocommit` (3.12 semantics, on 3.11 too) | ✅ | M5-3 |
| Exception hierarchy with `sqlite_errorcode`/`sqlite_errorname`, the `SQLITE_*` result codes; a conflict is `OperationalError` with `SQLITE_BUSY_SNAPSHOT` | ✅ | M5-4 |
| Named parameters, `complete_statement`, `setlimit`/`getlimit` and the `SQLITE_LIMIT_*` constants | ✅ | M5-5 |
| Threads with their own connections writing at once; the GIL released during engine work; an unknown commit outcome never a success | ✅ | M5-7 |
| `python -m sqlio` shell | ✅ | M5-9 |
| Wheels (`cp311-abi3`: Windows x64, manylinux x86_64/aarch64, macOS arm64/x86_64), built and tested in CI | ✅ | M5-8 |
| Publishing on GitHub Releases and PyPI for a tag | 🟡 | M5-8, M5-8b |
| A connection shared by threads (`check_same_thread=False`), calls waiting their turn | ✅ | M5-3, M5-10 |
| `sqlite_version`, `sqlite_version_info` | ❌ | — |
| `detect_types` (`PARSE_DECLTYPES`, `PARSE_COLNAMES`), adapters and converters (`register_adapter`, `register_converter`, `adapt`, `PrepareProtocol`, the default `datetime` ones) | ✅ | M6-2b. Each parameter is bound before the next adapter runs. Rebinding after an allocation failure refreshes the declared types. |
| `create_function` (with `deterministic`), `enable_callback_tracebacks` | ✅ | M6-2. Registered `like` overrides the operator. A volatile equality keeps the sort key even when SQLite 3.55.0 omits it. See [SQL §4](../sql/spec.md). |
| `create_aggregate` (registered; evaluated from M6-8b), `create_window_function`, `set_progress_handler`, `set_trace_callback` | ❌ | M6 |
| `create_collation`, `set_authorizer` | ❌ | — |
| `backup`, `serialize`/`deserialize`, `blobopen` | ❌ | M9 |
| `iterdump` | ❌ | — |
| `load_extension`, `getconfig`/`setconfig` | ❌ | — |

Notes: the publishing path runs at the first tag, so it is partial until then; `threadsafety` is 1 where `sqlite3` reports 3 with the usual builds; there is `sqlio_version` instead of `sqlite_version`; `create_collation` and `set_authorizer` (and its action constants) have no milestone yet. The full list, with the conflict retry loop, is in the [Python guide](../python.md#differences-from-sqlite3).

## Django

| Feature | Status | Milestone |
|---|---|---|
| Backend `sqlio_django`, `migrate` from empty database | ⏳ | M6 |
| ORM CRUD, lookups, relations, aggregation | ⏳ | M6 |
| `transaction.atomic()`, savepoints | 🟡 | M6-6 (nested blocks, the savepoint API); the rest with M6-15a |
| Multi-threaded single-process deployment | ⏳ | M6 |
| Multi-process deployment (gunicorn/uWSGI workers) | ❌ | M8 |

## Platforms

| Platform | Build | Tests | Wheels |
|---|---|---|---|
| Windows x64, MSVC | ✅ CI | ✅ CI (Debug, Release, conformance) | ✅ CI (M5-8) |
| Linux x64, GCC and Clang | ✅ CI | ✅ CI (ASan+UBSan, TSan, conformance, fuzzing, CMake 3.20) | ✅ CI, manylinux (M5-8) |
| macOS ARM64 and x64, AppleClang | ✅ manual workflow | 🟡 run by hand (hosted runners often unavailable; ADR-0005 amendment) | ✅ for a tag, by hand or with `[macos]` (M5-8) |
| Linux ARM64 | 🟡 the Python package only | 🟡 the Python tests, in the wheel job | ✅ CI, manylinux (M5-8) |
| Windows ARM64 | ⏳ when CI runners are available | | |
