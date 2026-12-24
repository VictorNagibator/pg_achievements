-- Counters measured by the executor and at transaction end.
SELECT pga_test_role('t_exec');
CREATE TABLE big (id int);
INSERT INTO big SELECT generate_series(1, 2000);   -- big_table_rows = 1000
CREATE TABLE small (id int PRIMARY KEY);
INSERT INTO small SELECT generate_series(1, 10);
ANALYZE big, small;
GRANT SELECT ON big, small TO t_exec;
SET ROLE t_exec;
\set QUIET on

-- seqscan_big: only a sequential scan of a big table counts
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM small;
SELECT count(*) FROM big;
RESET enable_indexscan;
RESET enable_bitmapscan;

-- query_over_60s / query_over_1h: durations are shifted in the test build
SET pg_achievements.test_time_shift = '61s';
SELECT 1 AS slow;
SET pg_achievements.test_time_shift = '3601s';
SELECT 1 AS very_slow;

-- rollback_long_xact: only ROLLBACK (or abort) of an old transaction
BEGIN;
SELECT 1;
COMMIT;
BEGIN;
SELECT 1;
ROLLBACK;
RESET pg_achievements.test_time_shift;
BEGIN;
ROLLBACK;

-- rows_processed: rows returned by top-level queries (10 + 1 here)
SELECT id FROM small;
SELECT 1 FROM small WHERE id = 1;

-- a prepared statement counts every time it runs, also in later
-- transactions, and EXECUTE counts like the statement itself: 3 more of
-- stmt_select, cte_any 3, a join, 3 more rows
PREPARE p AS WITH s AS (SELECT id FROM small) SELECT count(*) FROM s JOIN small USING (id);
EXECUTE p;
EXECUTE p;
BEGIN;
EXECUTE p;
COMMIT;
DEALLOCATE p;

\set QUIET off
SELECT * FROM pga_counters();
RESET ROLE;

-- rows fetched from cursors count, MOVE returns none: 4 + 6 + 10 rows.
-- Only this counter is checked: before 18 the server does not show the query
-- of DECLARE CURSOR to the extension, so stmt_select depends on the version.
SET ROLE t_exec;
\set QUIET on
SELECT achievements.counter('rows_processed') AS before \gset
BEGIN;
DECLARE c CURSOR FOR SELECT id FROM small;
FETCH 4 FROM c;
FETCH ALL FROM c;
MOVE BACKWARD ALL FROM c;
DECLARE h CURSOR WITH HOLD FOR SELECT id FROM small;
COMMIT;
FETCH ALL FROM h;
CLOSE h;
RESET ROLE;
-- the same with track_nested: 3 + 2 more rows
SET pg_achievements.track_nested = on;
SET ROLE t_exec;
BEGIN;
DECLARE c CURSOR FOR SELECT id FROM small;
FETCH 3 FROM c;
DECLARE h CURSOR WITH HOLD FOR SELECT id FROM small;
COMMIT;
FETCH 2 FROM h;
CLOSE h;
RESET ROLE;
RESET pg_achievements.track_nested;
SET ROLE t_exec;
\set QUIET off
-- 25 rows, not counting the one of the SELECT that read "before"
SELECT achievements.counter('rows_processed') - :before - 1 AS fetched;
RESET ROLE;
