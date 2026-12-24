# AGENTS.md

This file provides guidance to coding agents working with code in this repository.

pg_achievements is a PostgreSQL extension in C (PGXS, PostgreSQL 14 to 19) that watches what roles do and awards achievements. README.md documents the user-visible behaviour: settings, every counter and the counting rules, known limitations. Keep it in step with the code.

## Commands

Tests need the test build (`PGA_TESTING=1`), which adds GUCs that fake the clock and inject errors. `make` does not notice a switch between the normal and the test build: run `make clean` in between.

```sh
make PG_CONFIG=/path/to/pg_config PGA_TESTING=1 install       # the tests use the installed library
make PG_CONFIG=... PGA_TESTING=1 installcheck                 # pg_regress + TAP, starts its own servers
make PG_CONFIG=... PGA_TESTING=1 installcheck TAP_TESTS=      # pg_regress only, a few seconds
make PG_CONFIG=... PGA_TESTING=1 installcheck REGRESS= PROVE_TESTS=t/002_worker.pl   # one TAP test

python3 docs/gen_achievements.py > docs/ACHIEVEMENTS.md       # after changing the builtin catalog
bench/run.sh /path/to/pg_config                               # cost against a server without the library, ~20 min
make dist                                                     # release zip from HEAD, so commit first
```

- The regression tests cannot run one by one: roles, scores and "Unlocked by N of M players" lines carry over from test to test. Run the whole suite; a change in an early test may alter the expected output of later ones.
- `test/expected/*_1.out` are the PostgreSQL 14 variants (no `MERGE`). When a test with such a file changes, regenerate both.
- TAP tests need a PostgreSQL built with `--enable-tap-tests` and Perl's IPC::Run. `t/PgaTest.pm` has the helpers.
- A server built with `--enable-cassert` catches mistakes the CI (PGDG packages, no assertions) does not, and `COPT=-Werror` turns warnings into errors.

## Workflow

- Work in a branch and open a pull request; do not push to `main` directly.
- Keep commits small: one action, one commit.
- Write commit messages in the Conventional Commits style, as in the history: `fix(worker): ...`, `docs: ...`, `chore(release): 1.2.3`.

## Architecture

Data flows one way: hooks in a backend → backend-local deltas → per-role atomics in shared memory → tables, written by a background worker. The user's transaction never writes the tables, so a rollback does not take progress back.

- `src/hooks.c` detects events; `src/features.c` works out what an analyzed query contains, `src/utility.c` what a utility command counts. Attempt counters (missing `WHERE`, `= NULL`, `SELECT *`, ...) are bumped at parse analysis; everything else waits as "pending" until the statement succeeds. A prepared statement finds its features again by query id. `nesting_level` with `execute_level` / `fetch_level` decides what counts as top-level.
- `src/counters.c` holds the deltas and the backend's cached view of the shared state, compares counters with thresholds, and claims award bits atomically, so racing sessions of a role produce one award. It runs at every commit: keep that path proportional to what changed.
- `src/shmem.c` has the shared state: role entries keyed by role *name*, never removed while the server runs, so pointers to them may be cached; the catalog snapshot, whose slot numbers are stable because award bitmaps refer to them; the award queue, which only carries exact award times.
- `src/worker.c` has two processes. The launcher starts the flush worker once `pg_achievements.database` exists and restarts it after a failure. The flush worker loads the tables into shared memory once, then runs a cycle per `flush_interval_ms`. It writes increments, never absolute values, and publishes its bookkeeping (`PgaStaged` → `persisted`) only after the commit: running ahead loses events, lagging behind counts them twice.
- `src/notice.c` formats notices. They are mostly sent while a transaction commits or aborts, where catalog lookups are not allowed.

Rules that hold across the files:

- Our own code in hooks runs inside `PGA_GUARD_BEGIN` / `PGA_GUARD_END`: an internal error prints one WARNING and disables tracking for the session, and never breaks the user's query.
- `pga_classify_utility` sees parse trees nobody has validated: nothing there may throw on bad user input.
- Query texts, parameters and object names are never stored or logged.
- Version differences are handled with `PG_VERSION_NUM` checks next to the code they affect.

## Counters and SQL versions

`PGA_COUNTER_LIST` in `src/pg_achievements.h` is the single source of counters. Add new ones at the end and never rename a key: keys are stored in the tables. The set is limited to 64.

The library version (`PGA_VERSION`, `META.json`) and the SQL version (`default_version` in the control file) are separate: a library-only release leaves the SQL version alone (library 1.2.3 with SQL 1.2.2). A change to SQL objects or the builtin catalog needs a new full script `sql/pg_achievements--X.sql`, an update script from the previous version, and the new `default_version`; `test/sql/09_upgrade.sql` checks that updating gives the same catalog as a fresh install. Released scripts must not change. `_catalog_version()` is bumped only when the catalog itself changes.

A new library must keep working with the older SQL objects until `ALTER EXTENSION ... UPDATE` is run.

## Releasing

Pushing a tag `v*` makes the Docker workflow publish the images to GHCR. A release commit bumps `PGA_VERSION`, both versions in `META.json`, the library version in the `00_setup` and `09_upgrade` expected files, and dates the CHANGELOG section. The GitHub release carries the `make dist` zip; the PGXN upload is done by hand.
