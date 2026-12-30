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

-- A flush of only empty documents adds no segment.  It added one with no terms,
-- which no merge could remove, so 128 such flushes filled the directory: every
-- later VACUUM, fts_merge and large insert failed.
CREATE TABLE me_empty (id int, body text) WITH (autovacuum_enabled = off);
CREATE INDEX me_empty_fts ON me_empty USING fts (to_ftsdoc('simple', body));
INSERT INTO me_empty VALUES (0, 'alpha');
SET pg_fts.pending_flush_threshold = 1;		-- every insert flushes
DO $$ BEGIN FOR i IN 1..140 LOOP INSERT INTO me_empty VALUES (i, ''); END LOOP; END $$;
INSERT INTO me_empty VALUES (141, 'beta');
RESET pg_fts.pending_flush_threshold;
SELECT ndocs, nterms FROM fts_index_segments('me_empty_fts');
VACUUM me_empty;
SELECT fts_merge('me_empty_fts');
SELECT fts_count('me_empty_fts', 'alpha | beta'::ftsquery), ndocs FROM fts_index_stats('me_empty_fts');

-- nor does a merge whose documents are all dead
DELETE FROM me_empty;
VACUUM me_empty;
SELECT fts_vacuum('me_empty_fts');
SELECT fts_index_nsegments('me_empty_fts'), ndocs FROM fts_index_stats('me_empty_fts');
INSERT INTO me_empty VALUES (1, 'gamma');
VACUUM me_empty;
SELECT fts_count('me_empty_fts', 'gamma'::ftsquery), fts_index_nsegments('me_empty_fts');
DROP TABLE me_empty;
