# ADR-0013: Compatibility strategy — measured per area, ordered by real applications, Django first

**Status:** Accepted (2026-12-25, the owner), with M6.5 placed right after Gate M6b. **Amended** 2027-01-01 by the owner: the goal is full compatibility with SQLite, except the differences listed in the amendment below as inherent to concurrent writers. **Requirements:** FR-SQL-05, FR-FMT-05, FR-API-01, FR-PY-01, FR-DJ-01, CON-08, CON-10, CON-11, FR-SQL-06 (added with it). **Spec:** §1.1 (compatibility policy), §1.2 (success criteria), §2 (non-goals), §12 (milestones); builds on [ADR-0007](0007-sqlite-format-3-compatibility.md), [ADR-0008](0008-sqlite-api-equivalents-and-exclusive-transactions.md), [ADR-0009](0009-conformance-and-concurrency-test-toolset.md), [ADR-0012](0012-django-backend.md).

## Context

The owner asked (2026-12-25) whether sqlio can reach 100% compatibility with SQLite, and proposed splitting the question into five directions: the file format, SQL, the APIs, applications and behaviour. The project specification already limits what may be claimed:

- SQL is "an explicitly tested subset of SQLite SQL first; expand incrementally" (§1.1).
- The Python driver aims at "drop-in *source-level* migration for common use cases" (§1.1).
- A SQLite-compatible C ABI is "a later optional compatibility project" (§1.1).
- The standard library's `sqlite3` must not be overwritten or monkey-patched (§1.1).
- FTS5 and R*Tree are initial non-goals (§2). ADR-0008 does not provide the extension and virtual-table APIs (NFR-SEC-01).
- CON-10 forbids claiming full SQL compatibility before a gate proves it.

Where sqlio stands at sqlio 0.0.2 (main `d5d4941`, 2026-12-25):

- **File format.** SQLite format 3 with SQLite's WAL (ADR-0007): files SQLite wrote open, and files sqlio writes open in SQLite, both checked by SQLite's `integrity_check`. SQLite's corpus of damaged databases runs against both engines, with every difference listed and explained in `tests/conformance/manifests/sqlite_corpus.txt`. Limits on files SQLite wrote (the matrix's "Tables SQLite wrote" and "File format" rows):
  - The whole file opens read-only when it uses content outside the supported subset (FR-FMT-05): views, triggers, virtual tables, expression or partial indexes, UTF-16 text, auto-vacuum, reserved bytes.
  - `WITHOUT ROWID` and `STRICT` tables, tables with generated columns, `sqlite_sequence` and `sqlite_stat*` are not read.
  - Tables with indexes, `NOT NULL` beyond the rowid or `CHECK` cannot be written until M6-4 and M6-5.
- **SQL.** A single-table subset: CREATE/DROP TABLE, INSERT, SELECT with one table, UPDATE, DELETE, transactions, a dozen scalar functions and the connection's own functions. The committed subset of SQLite's SQL Logic Test files (evidence, select1-5 and ten random/expr files) runs over it: 51,569 records pass, 59,746 are skipped with a reason in the manifest, and none fails (M4-11b).
  - Joins, aggregates, GROUP BY, subqueries, compound selects, indexes, constraints, ALTER TABLE, savepoints and PRAGMAs are planned in M6 (roadmap).
  - CTEs, views and triggers are left to spec §12's M9, "compatibility expansion". The matrix says "M9+", and the roadmap has no task for them.
- **APIs.** The C ABI has 62 functions, each the equivalent of a SQLite function under an `sqlio_` name (ADR-0010). SQLite 3.55.0's `sqlite3.h` declares 308 functions. The counting rule: distinct `sqlite3_*` names declared `SQLITE_API` in that header. That includes 9 deprecated functions and 2 R*Tree callbacks, and excludes the session and changeset API (`sqlite3session_*`, `sqlite3changeset_*`). Many of the 308 are ones ADR-0008 does not provide: UTF-16 variants, deprecated functions, engine internals, extensions and virtual tables. No binding written for SQLite links against sqlio, because the symbols differ; that would need a `sqlite3_*` symbol layer, which spec §1.1 leaves for later.
  - In Python, `Cursor` and `Row` have every public name of `sqlite3`'s.
  - `Connection` has 27 of 42. `create_aggregate` is registered but not evaluated until M6-8b, so it counts as missing. The others missing: `backup`, `blobopen`, `create_collation`, `create_window_function`, `serialize`/`deserialize`, `set_authorizer`, `set_progress_handler`, `set_trace_callback`, `getconfig`/`setconfig`, `iterdump` and extension loading. `row_factory` and `text_factory` count as present: in sqlio they are instance attributes rather than class descriptors.
  - At module level, `Blob`, the authorizer and `DBCONFIG` constants and `sqlite_version`/`sqlite_version_info` are missing.
- **Applications.** The Django census (M6-1, [`docs/django/census.md`](../django/census.md), reclassified with this ADR on 0.0.2) has 15,442 groups of statements from Django 5.2.20's test suite. sqlio takes 6,151 of them (6,093 at M6-1). Still only 198 of the 8,738 tests that run SQL have every statement taken, as at M6-1. These blockers stop the rest, most of them while Django creates its test databases:
  - PRAGMA: 8,138 tests;
  - SAVEPOINT: 7,780 tests;
  - RETURNING: 2,932 tests;
  - joins: 1,274 tests;
  - `COUNT`: 942 tests as their first blocker.
- **Behaviour.** The differential tests compare results, result codes and transaction outcomes with SQLite and CPython's `sqlite3`. The matrix lists the main intentional differences, and SQL spec §9 lists all of them. Some follow from the product's purpose, concurrent writers under optimistic transactions (ADR-0001), and cannot be removed without giving it up:
  - a commit can fail with a conflict, reported as `SQLITE_BUSY_SNAPSHOT`;
  - rowids come from a counter outside validation;
  - two concurrent creations of the first AUTOINCREMENT table conflict.

  Others are deliberate choices that could be revisited without giving that purpose up:
  - error messages are fixed texts without names or values (threat model T8);
  - a reader of a table dropped after its snapshot gets `SNAPSHOT_TOO_OLD` (the owner's option В, 2026-12-21);
  - the parser nests at most 200 levels.

  So "100% compatible" cannot be true in the behavioural area by design (superseded by the amendment below: only the differences of its point 2 are by design). As one number it would also be unmeasurable, because the areas move independently. Every compatibility statement needs evidence (CON-10).

## Options considered

**A. Full parity with SQLite, feature by feature.** Work through SQLite's SQL, PRAGMAs, C API and behaviour as SQLite's documentation lists them.
- Advantages: nothing is left out by choice.
- Costs: years before any given application runs, because its needs are scattered through the list. The intentional differences make the end state false anyway (see the amendment below: full compatibility is now the goal, reached in option D's order).

**B. The status quo.** Django is the only target, everything else is left to spec §12's M9, and the matrix shows only features.
- Advantages: no new work, and M7 and M8 come sooner.
- Costs: no measure of overall progress. CTEs, views and triggers have no plan. After Django, the next work would have no ranking.

**C. Conformance-suite-driven.** Maximise the pass rates of SQLite's own suites: the SQL Logic Test files and the TCL tests through `testfixture` (M6-14).
- Advantages: objective and comparable.
- Costs: SQLite's TCL tests exercise internals, PRAGMAs, extensions and error texts that applications rarely depend on, so a high rate would not mean an application runs.

**D. Application-driven, measured per area.** Choose target applications. Capture the SQL and API calls they make, as the Django census does. Build what blocks them in the order of how much each blocks. Measure each area with its own numbers.
- Advantages: each step makes something real run. The numbers show progress honestly.
- Costs: features no target uses wait. The targets have to be chosen and revisited. A census and a scorecard need upkeep.

## Decision

Option D orders the work and option C measures it. Option A is rejected as a way of ordering the work. (As first accepted, it was rejected as a goal too: sqlio was to be "SQLite-compatible within the documented subset and the documented differences". The amendment of 2027-01-01 below makes full compatibility the goal, with only the differences inherent to concurrent writers left; claims still never say "100% compatible" or an unqualified "drop-in" before the scorecard shows it.) Option B is rejected because it leaves the question with no measure and the next work with no order.

**1. Areas, each with its own target and measure:**

| Area | Target | Measured by |
|---|---|---|
| File format | Every SQLite format 3 file opens. A file whose content is in the supported subset is also writable. Files sqlio writes always open in SQLite. | The corpus test (images where both engines agree; every difference in the manifest with a reason); round trips with SQLite's `integrity_check`; the "Tables SQLite wrote" and "File format" rows narrowing |
| SQL | SQLite's grammar and semantics for what the target applications emit first, then breadth | The SQL Logic Test records of the committed subset passed and skipped; TCL tests passed once `testfixture` runs (M6-14); the matrix's ❌ rows |
| C API | `sqlio_` equivalents of the SQLite functions the main bindings call, among those ADR-0008 provides | Equivalents implemented, of those the bindings survey ranks (M6.5-1) and of `sqlite3.h`'s functions by the counting rule above. It does not mean those bindings run: that needs a `sqlite3_*` symbol layer (see Revisit when). |
| Python API | The public names of CPython's `sqlite3` | Names implemented, per class and at module level; a registered but unevaluated feature counts as missing |
| Applications | Each target application's own test suite, run as stated in point 4 | Its tests passing, with the skip list in the matrix; its census (statements taken, tests unblocked) |
| Behaviour | The same results, result codes and transaction outcomes as SQLite, except the listed intentional differences | The differential tests; every difference marked either *by design* (its ADR or decision) or *gap* (the task that closes it) |

**2. A scorecard in the compatibility matrix.** A section "Compatibility at a glance" at the top of `docs/compatibility/matrix.md` gives the numbers above, with the commit and date they were taken at. It is filled by hand with this ADR, as a baseline.

M6-14 adds a tool that computes it, and a CI check that fails when it is stale. The tool counts:
- the C ABI against `sqlite3.h`, by the counting rule;
- the Python names against `sqlite3`;
- the SLT and TCL results;
- the census figures, from the committed `docs/django/census.md`. The capture itself is too large to commit and takes Django's whole suite to make, so CI does not run it.

The marking of each intentional difference as *by design* or *gap* comes with that task too.

**3. Django is the only target application until Gate M6b.**
- M6a and M6b keep their order, which comes from the census: the owner's M6 plan of 2026-12-24 and the census decisions of 2026-12-25.
- After each M6 task is merged, the census is reclassified on the new engine. Reclassifying a saved capture takes about a minute. A new capture is needed only for a new Django version, following `tools/django_census/README.md`.
- The regenerated `census.md` is committed with the task. Its statements taken and tests unblocked go into the task's progress row.

**4. How other applications run.** An application is a target only if it can run on sqlio without replacing or patching the standard `sqlite3` module (spec §1.1; ADR-0012 rejected `sys.modules["sqlite3"]` and a faked `sqlite_version_info`). One of these must hold:

- **(a)** It accepts a DB-API module or a connection factory. An example is SQLAlchemy's `creator=` or `module=` argument. Where the application reads `sqlite_version_info`, a dialect of its own, as in (b), sets the features instead.
- **(b)** sqlio ships a small adapter for it, as `sqlio_django` is for Django: a subclass of the application's SQLite dialect or backend, with its own feature flags. An example is a SQLAlchemy dialect `sqlite+sqlio`.
- **(c)** Neither holds. Then the application is still censused, its SQL captured on SQLite and classified by sqlio, but it is not a gate target.

M6.5-1 records which form each candidate takes.

**5. A new milestone after Gate M6b: M6.5, SQL completeness.** It is in the roadmap, refined at Gate M6b as every milestone is. It brings forward the part of spec §12's M9 "compatibility expansion" that the next applications need:
- the next target applications and their census, as M6-1 did for Django. Candidates: sqlite-utils, Datasette, SQLAlchemy with Alembic, Peewee. Each is run in a form from point 4;
- a survey of the C functions the main bindings call;
- a decision on how triggers run under optimistic transactions (read and write sets, the autocommit retry), as M6-0 decided for constraints (ADR-0011);
- views, triggers, and CTEs including recursive ones. Views and triggers also narrow the "Tables SQLite wrote" row, since today they make SQLite's files read-only;
- the built-in functions, PRAGMAs and C ABI equivalents the censuses and the survey rank. JSON1 is decided there by its rank; M6-0 deferred it. So are window functions, if Gate M6b defers them;
- a gate: the agreed suites of the chosen applications pass.

A new requirement, **FR-SQL-06** (accepted with this ADR), states this scope: views, triggers and CTEs, and the built-in functions and PRAGMAs ranked by the target applications' censuses (M6.5). FR-SQL-03, the ORM baseline, covers M6 only.

**Placement and its cost.** By CON-11 a milestone starts only after the previous gate passes. M6.5 before M7 therefore delays M7, the scaling benchmarks and the product's purpose, and M8, multi-worker Django, by its own length. The alternative is M6.5 after M8: scaling and multi-process access first, then SQL breadth. The owner placed it right after Gate M6b when accepting this ADR (2026-12-25), so the gap between "Django runs" and "other applications run" stays short, accepting the delay to M7 and M8; milestones were inserted the same way for M4.5 (2026-12-23) and M10 (2026-12-21).

**6. What stays out** (as first accepted; the amendment below plans these, and keeps only its point 2's differences). FTS5, R*Tree, other virtual tables and `load_extension` stay out (ADR-0008's "not provided", NFR-SEC-01; spec §2 lists them as initial non-goals). The intentional differences that follow from concurrent writers stay. The deliberate choices among the differences stay until the owner changes the decision that made them. Multi-process access stays in M8.

**7. Claims follow the scorecard.** The README, the PyPI description and release notes describe compatibility with the scorecard's numbers and the matrix, never as "100%" or an unqualified "drop-in" (CON-10).

## Amendment (2027-01-01): full compatibility as the goal

After M6-6b the owner found the context's conclusion, that "100% compatible" cannot be true by design, at odds with the project's aim, and decided points 1 to 5 below, taking the project's recommendations on the hooks, unknown PRAGMAs and the content to plan. Point 6, the placement, is for Gate M6b.

**1. The goal is full compatibility with SQLite**, in every area of point 1, not compatibility within a subset. The order of the work stays as decided (option D: by real applications' censuses; option C measures it), and so does the rule that claims follow the scorecard (point 7, CON-10). This supersedes the context's conclusion above and option A's "the end state false anyway".

**2. Only these differences are by design**, because they come from the product's purpose, concurrent writers under optimistic transactions (ADR-0001), and removing them would remove that purpose:

- a commit can fail with a conflict (`SQLITE_BUSY_SNAPSHOT`), where SQLite, with one writer, makes the other wait;
- while several transactions write, new rowids come from a per-table counter outside validation, so concurrent inserts do not conflict;
- two concurrent transactions that each create the first AUTOINCREMENT table of a database conflict, since `sqlite_sequence` comes with it.

All three show only when transactions write at the same time. Today the counter also shows with one writer: after a rollback, a retry or the deletion of the highest row, the next rowid is higher than SQLite's `max(rowid) + 1`. The owner decided (2027-01-01) that this is a gap: with one writer, rowids are SQLite's (`max(rowid) + 1`, and SQLite's rule once `INT64_MAX` is used); M6.6-2 designs how the engine knows there is one writer without making concurrent inserts conflict.

**3. Every other difference is a gap, with a task that closes it.** That includes the deliberate choices of the context above and the other entries of SQL spec §9 and of the matrix's differences table. Some have tasks already: multi-process access between sqlio processes (M8, which also decides how a file is shared with SQLite), `SQLITE_LOCKED` for DROP TABLE (M6-13), views and triggers (M6.5); the roadmap's M6.6 takes the rest, and M6-14's marking (point 2) names each one's task. Entries of SQL spec §9 that are not differences of behaviour (what the tests do not compare, what SQLite leaves undefined) are marked so, not as gaps. The owner also decided: the hooks are a gap. SQLite's `update_hook` runs for each row a statement changes, before the commit, and its `commit_hook` runs before the commit completes and may turn it into a rollback; M9 gives the hooks SQLite's semantics, ADR-0008's split staying inside the engine. The owner's condition: the hooks must not cost concurrency. INV-06 therefore stays without exception (no user code inside the commit critical section, ADR-0008), and the mechanism, decided by M9 in an amendment of ADR-0008, keeps it. The recommended one: the commit hook runs before validation, outside the commit's lock, and may turn the commit into a rollback; a conflict found after it returns is a commit failing after its hook, as a SQLite commit can fail after its hook (an I/O error), so the semantics hold and no other commit waits for user code. An update hook fired per row runs in the statement, outside any commit lock; M9 decides what it sees of a discarded autocommit attempt or a conflicted transaction, as ADR-0008 buffers those events today. And a PRAGMA name SQLite does not know is ignored, as in SQLite; a PRAGMA SQLite has and sqlio does not yet is `UNSUPPORTED` until its task, since ignoring it would silently approximate (FR-SQL-04, reworded to say so).

**4. Safety becomes an option, not the default.** By default sqlio's error messages are SQLite's: they name tables, columns and values as SQLite's do. A *safe mode*, chosen per connection, keeps today's fixed texts without names or values (threat model T8); applications that handle secrets turn it on. The default therefore discloses in its messages what SQLite's disclose, which follows from the owner's decision to keep the fixed texts as an option. M6.6-1 proposes its exact scope and the way it is chosen (an open flag or configuration call in the C ABI, an argument of `connect` in Python) for the owner's approval. Nothing else changes by this point: FR-SQL-04 holds in both modes (an unsupported construct fails with `UNSUPPORTED`; nothing is approximated), and NFR-SEC-03, about logs, is unchanged.

**5. What point 6 kept out gets a plan.** The owner decided tasks for `WITHOUT ROWID` tables, `STRICT` tables and UTF-16 databases, virtual tables and FTS5, and, on the project's recommendation, generated columns (Django 5's `GeneratedField`), partial indexes and indexes on expressions (ADR-0011 left them out; Django makes partial indexes for `UniqueConstraint(condition=...)`), auto-vacuum and incremental vacuum, reserved bytes per page (low priority: encrypted databases use them), R*Tree after virtual tables, and the `sqlite3_*` symbol layer as M6.6's last task, so that bindings written for SQLite link against sqlio (spec §1.1's "later optional compatibility project"). Extension loading is deferred, not planned: it is the largest security risk, and SQLite's extensions call SQLite through `sqlite3_api_routines`, which needs the symbol layer first; it is revisited after that layer. Virtual tables, FTS5 and R*Tree each need an ADR of their own on security first: until those are accepted, NFR-SEC-01, spec §2 and §10 and threat model T9 stand as written.

**6. Placement, proposed.** The tasks form a milestone M6.6, proposed after M6.5. As a milestone it would delay M7 and M8 by its length (CON-11), so its tasks are ordered by the censuses, and its placement, and which of its tasks move ahead of Gate M6b or into M6.5, are for the owner to decide at Gate M6b, when M6.5 is refined. M6-6c (reading the tables with indexes of SQLite's files before M6-5) comes at once, before M6-4, as the owner decided the same day.

Spec §1.1's compatibility policy table, marked "proposed; owner may revise", is read with ADR-0007 (the file format) and this amendment (the goal).

## Consequences

- The question "how compatible is sqlio?" gets numbers per area instead of a yes or no, and the numbers move only with evidence.
- Work goes where a real application needs it. `SELECT COUNT(*)` comes with M6-8b because Django ranks it high, not because it appears early in SQLite's documentation.
- CTEs, views and triggers get a place in the plan (M6.5) instead of an open-ended "M9+".
- M7 and M8 start later by M6.5's length, as the owner accepted (point 5).
- Features no target application uses may wait a long time. Users see them as ❌ in the matrix instead of discovering them at run time: every unsupported construct fails with `UNSUPPORTED` (in both modes, after the amendment).
- Applications that only use `sqlite3` directly cannot be gate targets without an adapter. Their census still shows what they would need.
- Upkeep: a regenerated `census.md` per M6 task, the scorecard tool and its CI check (M6-14), and a census per new target application.
- After the amendment: the roadmap grows by M6.6, whose placement the owner decides at Gate M6b; Django's milestones keep their order. Error messages change by default, once M6.6-1 is done, for callers that compared them; safe mode keeps the old ones.

## Verification

- The scorecard section exists and states its commit and date. After M6-14, a CI check fails when its numbers differ from the tool's.
- Every M6 task commits a reclassified `census.md`, and its progress row records statements taken and tests unblocked.
- After M6-14, each intentional difference in the matrix names its ADR or decision, and each gap names its task. After the amendment, only the three differences of its point 2 are marked by design.
- Gates M6a and M6b are judged on Django's agreed suites (ADR-0012). M6.5's gate is judged on the chosen applications' suites, run in a form from point 4.

## Revisit when

- A target application depends on one of the three differences the amendment keeps: the owner decides, with the ways to serialize its writers (ADR-0008's exclusive transactions) in view.
- The symbol layer (M6.6-9) is done: extension loading is reconsidered.
- Gate M6b: the owner places M6.6 (point 6).
- A task of M6.6 turns out to need giving up concurrent writers: it comes back to the owner before it is done.
- Gate M6b is reached: M6.5's targets and scope are refined then.
