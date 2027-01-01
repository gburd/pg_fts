-- maintenance_edges (1.18.8): builds, merges and VACUUMs at the edges.
SET client_min_messages = warning;

-- An unlogged index writes its empty image to the init fork.  It went to the
-- main fork, so the index was unusable after a crash (t/016 crashes a server).
CREATE UNLOGGED TABLE me_ul (id int, body text);
CREATE INDEX me_ul_fts ON me_ul USING fts (to_ftsdoc('simple', body));
SELECT pg_relation_size('me_ul_fts', 'init') / current_setting('block_size')::int AS init_blocks,
       pg_relation_size('me_ul_fts') / current_setting('block_size')::int AS main_blocks;
DROP TABLE me_ul;

-- A parallel build reports broken HOT chains, as a serial build does: the index
-- lacks the old version of an updated row, so older snapshots must not use it
-- (indcheckxmin).  The scan participant that met the chain is a matter of
-- timing, and only the leader's was reported, so build several times.
CREATE TABLE me_hot (id int, body text) WITH (fillfactor = 50, autovacuum_enabled = off);
INSERT INTO me_hot SELECT g, 'old filler ' || md5(g::text) FROM generate_series(1, 5000) g;
CREATE FUNCTION me_hot_builds(n int) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
  safe bigint := 0;
BEGIN
  FOR i IN 1..n LOOP
    CREATE INDEX me_hot_fts ON me_hot USING fts (to_ftsdoc('simple', body));
    safe := safe + (SELECT count(*) FROM pg_index
                     WHERE indexrelid = 'me_hot_fts'::regclass AND indcheckxmin);
    DROP INDEX me_hot_fts;
  END LOOP;
  RETURN safe;
END $$;
SET min_parallel_table_scan_size = 0;
SET maintenance_work_mem = '256MB';
BEGIN;
UPDATE me_hot SET body = 'new filler' WHERE id = 4990;
SET LOCAL max_parallel_maintenance_workers = 0;
SELECT me_hot_builds(1) AS serial_safe;
SET LOCAL max_parallel_maintenance_workers = 4;
SELECT me_hot_builds(20) AS parallel_safe;
ROLLBACK;
RESET min_parallel_table_scan_size;
RESET maintenance_work_mem;
DROP FUNCTION me_hot_builds(int);
DROP TABLE me_hot;

-- Segments of only empty documents merge like any others.  Until 1.18.8 no merge
-- could remove one, so 128 such flushes filled the directory: every later VACUUM,
-- fts_merge and large insert failed.
CREATE TABLE me_empty (id int, body text) WITH (autovacuum_enabled = off);
CREATE INDEX me_empty_fts ON me_empty USING fts (to_ftsdoc('simple', body));
INSERT INTO me_empty VALUES (0, 'alpha');
SET pg_fts.pending_flush_threshold = 1;		-- every insert flushes
DO $$ BEGIN FOR i IN 1..140 LOOP INSERT INTO me_empty VALUES (i, ''); END LOOP; END $$;
INSERT INTO me_empty VALUES (141, 'beta');
RESET pg_fts.pending_flush_threshold;
SELECT count(*) <= 16 AS few_segments, sum(ndocs) AS ndocs, sum(nterms) AS nterms
  FROM fts_index_segments('me_empty_fts');
VACUUM me_empty;
SELECT fts_merge('me_empty_fts') IS NOT NULL AS merged;	-- VACUUM may have merged
SELECT fts_count('me_empty_fts', 'alpha | beta'::ftsquery), ndocs FROM fts_index_stats('me_empty_fts');

-- a merge whose documents are all dead leaves no segment
DELETE FROM me_empty;
VACUUM me_empty;
SELECT fts_vacuum('me_empty_fts');
SELECT fts_index_nsegments('me_empty_fts'), ndocs FROM fts_index_stats('me_empty_fts');
INSERT INTO me_empty VALUES (1, 'gamma');
VACUUM me_empty;
SELECT fts_count('me_empty_fts', 'gamma'::ftsquery), fts_index_nsegments('me_empty_fts');
DROP TABLE me_empty;

-- fts_merge and fts_vacuum refuse a partitioned index, which has no storage
-- (they failed with "could not open file")
CREATE TABLE me_part (id int, body text) PARTITION BY RANGE (id);
CREATE TABLE me_part1 PARTITION OF me_part FOR VALUES FROM (0) TO (100);
CREATE INDEX me_part_fts ON me_part USING fts (to_ftsdoc('simple', body));
INSERT INTO me_part VALUES (1, 'alpha');
SELECT fts_merge('me_part_fts');
SELECT fts_vacuum('me_part_fts');
SELECT fts_merge('me_part1_to_ftsdoc_idx'), fts_vacuum('me_part1_to_ftsdoc_idx');
DROP TABLE me_part;

-- fts_merge of a temporary table's index with three or more segments: parallel
-- workers cannot read it
CREATE TEMP TABLE me_temp (id int, body text);
CREATE INDEX me_temp_fts ON me_temp USING fts (to_ftsdoc('simple', body));
INSERT INTO me_temp
  SELECT t, (SELECT string_agg('w' || t || 'x' || g, ' ') FROM generate_series(1, 1000) g)
    FROM generate_series(1, 4) t;
SELECT fts_index_nsegments('me_temp_fts');
SET max_parallel_maintenance_workers = 2;
SELECT fts_merge('me_temp_fts');
RESET max_parallel_maintenance_workers;
SELECT fts_index_nsegments('me_temp_fts'), fts_count('me_temp_fts', 'w3x7'::ftsquery);
DROP TABLE me_temp;

-- VACUUM rewrites a segment once half its documents are dead, even when it is
-- the only one.  It kept every deleted document of an index that was a single
-- segment, which is what a build makes, however many VACUUMs ran.
CREATE TABLE me_dead (id int, body text) WITH (autovacuum_enabled = off);
INSERT INTO me_dead SELECT g, 'alpha w' || g FROM generate_series(1, 2000) g;
CREATE INDEX me_dead_fts ON me_dead USING fts (to_ftsdoc('simple', body));
DELETE FROM me_dead WHERE id <= 900;
VACUUM (PARALLEL 0) me_dead;
SELECT ndocs, ndeleted FROM fts_index_segments('me_dead_fts');	-- under half: kept
DELETE FROM me_dead WHERE id <= 1000;
VACUUM (PARALLEL 0) me_dead;
SELECT ndocs, ndeleted FROM fts_index_segments('me_dead_fts');
SELECT fts_count('me_dead_fts', 'alpha'::ftsquery), ndocs FROM fts_index_stats('me_dead_fts');
DROP TABLE me_dead;

-- fts_vacuum() called from inside a scan of the same index, by the index
-- expression that the scan's recheck of a phrase evaluates: the lock it takes does
-- not keep out its own session, so the scan has to start again
CREATE FUNCTION me_doc(t text) RETURNS ftsdoc LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_setting('me.fire', true) = 'on' THEN
    PERFORM set_config('me.fire', 'off', false);
    PERFORM public.fts_vacuum('me_own_ix');
  END IF;
  RETURN public.to_ftsdoc('simple', t);
END $$;
CREATE TABLE me_own (id int, body text);
INSERT INTO me_own SELECT g, 'red green w' || g FROM generate_series(1, 5000) g;
CREATE INDEX me_own_ix ON me_own USING fts (me_doc(body));
INSERT INTO me_own SELECT g, 'red green w' || g FROM generate_series(5001, 9000) g;
SELECT fts_merge('me_own_ix');
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SET me.fire = 'on';
SELECT count(*), min(id), max(id) FROM (SELECT id FROM me_own
  WHERE me_doc(body) @@@ '"red green"'::ftsquery ORDER BY me_doc(body) <=> '"red green"'::ftsquery LIMIT 300) s;
SHOW me.fire;
RESET enable_seqscan;
RESET enable_bitmapscan;
DROP TABLE me_own;
DROP FUNCTION me_doc(text);

-- the index expression makes the backend drop what it caches about the index,
-- while a ranked phrase scan is in its recheck.  The scan went on with the freed
-- memory: wrong documents came first, and a smaller table crashed the server.
CREATE FUNCTION me_analyze() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO me_inval SELECT g, 'blue' FROM generate_series(1, 500) g;
  ANALYZE me_inval;
END $$;
CREATE FUNCTION me_doc(t text) RETURNS ftsdoc LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_setting('me.fire', true) = 'on' THEN
    PERFORM set_config('me.fire', 'off', false);
    PERFORM me_analyze();
  END IF;
  RETURN public.to_ftsdoc('simple', t);
END $$;
CREATE TABLE me_inval (id int, body text) WITH (autovacuum_enabled = off);
INSERT INTO me_inval SELECT g, 'red green w' || g || repeat(' y', g % 9) FROM generate_series(1, 5000) g;
CREATE INDEX me_inval_ix ON me_inval USING fts (me_doc(body));
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*), sum(id) FROM (SELECT id FROM me_inval
  WHERE me_doc(body) @@@ '"red green"'::ftsquery ORDER BY me_doc(body) <=> '"red green"'::ftsquery LIMIT 50) s;
SET me.fire = 'on';
SELECT count(*), sum(id) FROM (SELECT id FROM me_inval
  WHERE me_doc(body) @@@ '"red green"'::ftsquery ORDER BY me_doc(body) <=> '"red green"'::ftsquery LIMIT 50) s;
SHOW me.fire;
RESET enable_seqscan;
RESET enable_bitmapscan;
DROP TABLE me_inval;
DROP FUNCTION me_doc(text), me_analyze();
