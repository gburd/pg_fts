-- shared_doclen: the server-wide shared copy of a segment's document-length
-- array (1.10.0) must give scores identical to the per-backend copy and to the
-- page-directory cursor, for every document, across deletes, new segments,
-- merges, REINDEX and transactions that see different directories; and every
-- reference a scan takes must be released when it ends.
SET client_min_messages = warning;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
CREATE TABLE sd (id int PRIMARY KEY, d ftsdoc);
INSERT INTO sd SELECT g, to_ftsdoc('simple', 'alpha ' || repeat('w' || (g % 13) || ' ', 1 + (g % 97)) ||
                                   CASE WHEN g % 3 = 0 THEN 'beta' ELSE 'gamma' END)
FROM generate_series(1, 4000) g;
CREATE INDEX sd_fts ON sd USING fts (d);
VACUUM ANALYZE sd;

-- scores for every matching doc, through the ordering scan, under a setting
CREATE FUNCTION sd_scores(q text, shared bool, mb int) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  EXECUTE format('SET LOCAL pg_fts.shared_doclen = %s', shared);
  EXECUTE format('SET LOCAL pg_fts.doclen_cache_mb = %s', mb);
  EXECUTE format('SELECT string_agg(id::text || '':'' || round((1/(d <=> to_ftsquery(''simple'',%L)) - 1)::numeric, 12), '','')
                  FROM (SELECT id, d FROM sd WHERE d @@@ to_ftsquery(''simple'',%L)
                        ORDER BY d <=> to_ftsquery(''simple'',%L) LIMIT 5000) s', q, q, q) INTO r;
  RETURN r;
END $$;
CREATE FUNCTION sd_same(q text) RETURNS boolean LANGUAGE sql AS $$
  SELECT sd_scores(q, true, 64) = sd_scores(q, false, 64)
     AND sd_scores(q, true, 64) = sd_scores(q, false, 0)
     AND length(sd_scores(q, true, 64)) > 0 $$;
-- this database's index's published copies (relfilenumber changes on REINDEX)
CREATE FUNCTION sd_copies(OUT ready int, OUT held int, OUT retired int) LANGUAGE sql AS $$
  SELECT count(*) FILTER (WHERE state = 'ready')::int,
         coalesce(sum(refcnt), 0)::int,
         count(*) FILTER (WHERE s.retired)::int
  FROM fts_shared_doclen_stats() s
  WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database())
    AND relfilenumber = pg_relation_filenode('sd_fts') $$;

-- one segment: shared == private == cursor; a copy is published and, once the
-- statement is over, nobody holds it
SELECT sd_same('alpha') AS one_seg, sd_same('beta | w5') AS one_seg_or;
SELECT ready, held FROM sd_copies();

-- deletes: tombstones mask docs; the shared array is unchanged and still exact
DELETE FROM sd WHERE id % 7 = 0;
VACUUM sd;
SELECT sd_same('alpha') AS after_delete;

-- a second segment (VACUUM flushes the pending rows into a new segment): two
-- copies, both exact
INSERT INTO sd SELECT g, to_ftsdoc('simple', 'alpha delta ' || repeat('z ', g % 50)) FROM generate_series(4001, 6000) g;
VACUUM sd;
SELECT fts_index_nsegments('sd_fts') AS nsegments;
SELECT sd_same('alpha') AS two_segments, sd_same('delta') AS new_docs;
SELECT ready >= 2 AS copy_per_segment, held FROM sd_copies();

-- a reference lives as long as the SCAN (its portal), not the transaction: a
-- finished statement inside an open transaction holds nothing.  (Scans that
-- outlive a merge are covered by the open-cursor case below and by t/011.)
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT count(*) AS rr_before FROM (SELECT id FROM sd WHERE d @@@ to_ftsquery('simple','alpha')
  ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 10) s;
SELECT held AS held_after_statement FROM sd_copies();
COMMIT;
SELECT fts_merge('sd_fts') IS NOT NULL AS merged;
SELECT fts_index_nsegments('sd_fts') AS nsegments_after_merge;
SELECT sd_same('alpha') AS after_merge, sd_same('delta') AS after_merge_new;
-- the merged-away segments' copies are retired and freed; only live ones remain
SELECT ready AS ready_after_merge, held, retired FROM sd_copies();

-- an ERROR inside a scan still releases its reference
DO $$ BEGIN
  PERFORM count(*) FROM (SELECT id FROM sd WHERE d @@@ to_ftsquery('simple','alpha')
    ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 10) s WHERE 1/(id - id) = 0;
EXCEPTION WHEN division_by_zero THEN NULL; END $$;
SELECT held AS held_after_error FROM sd_copies();

-- a cursor left open holds its copies until it is closed
BEGIN;
DECLARE c CURSOR FOR SELECT id FROM sd WHERE d @@@ to_ftsquery('simple','alpha')
  ORDER BY d <=> to_ftsquery('simple','alpha');
FETCH 3 FROM c;
SELECT held > 0 AS held_by_open_cursor FROM sd_copies();
CLOSE c;
COMMIT;
SELECT held AS held_after_close FROM sd_copies();

-- REINDEX: new relfilenumber, new copies, same scores
REINDEX INDEX sd_fts;
SELECT sd_same('alpha') AS after_reindex;
SELECT ready >= 1 AS copies_for_new_relfilenode, held FROM sd_copies();

-- shared off: no shared copies taken, still exact
SET pg_fts.shared_doclen = off;
SELECT sd_scores('gamma', false, 64) = sd_scores('gamma', false, 0) AS shared_off_same;
RESET pg_fts.shared_doclen;

-- the budget is for the memory of each backend, not for the shared copy: lengths
-- larger than it are shared all the same.  Here they take a byte for every row,
-- 1.1 MB, which is 5 per document.
CREATE TABLE sd_big (id int, d ftsdoc) WITH (autovacuum_enabled = off);
INSERT INTO sd_big SELECT g, CASE WHEN g % 154000 = 0 THEN 'rare common'::ftsdoc
                                  WHEN g % 7 = 0 OR g % 20 = 0 THEN 'common'::ftsdoc END
FROM generate_series(1, 1100000) g;
CREATE INDEX sd_big_fts ON sd_big USING fts (d);
CREATE FUNCTION sd_big_buffers(mb int) RETURNS int LANGUAGE plpgsql AS $$
DECLARE l text;
BEGIN
  PERFORM set_config('pg_fts.doclen_cache_mb', mb::text, false);
  FOR l IN EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF, SUMMARY OFF)
    SELECT id FROM sd_big WHERE d @@@ ''rare''::ftsquery AND id % 20 = 0
    ORDER BY d <=> ''rare''::ftsquery LIMIT 5' LOOP
    IF l ~ 'Buffers: shared hit=' THEN
      RETURN substring(l from 'hit=([0-9]+)')::int;
    END IF;
  END LOOP;
END $$;
CREATE FUNCTION sd_big_copy(OUT state text, OUT over_budget bool) LANGUAGE sql AS $$
  SELECT state, bytes > 1024 * 1024 FROM fts_shared_doclen_stats()
  WHERE relfilenumber IN (pg_relation_filenode(to_regclass('sd_big_fts')),
                          pg_relation_filenode(to_regclass('sd_gaps_fts'))) $$;
SELECT sd_big_buffers(1) > 0 AS first_scan;
SELECT * FROM sd_big_copy();
-- a later scan reads what it reads when the budget is no limit
SELECT sd_big_buffers(1) AS small_budget \gset
SELECT sd_big_buffers(64) > 0 AS first_scan;
SELECT sd_big_buffers(64) = :small_budget AS same_buffers;
DROP INDEX sd_big_fts;

-- 20 bytes per document is too much.  The first scan finds that out, later ones
-- do not look again, and a larger budget does.
CREATE INDEX sd_gaps_fts ON sd_big USING fts (d) WHERE id % 20 = 0;
SELECT sd_big_buffers(1) AS first_scan \gset
SELECT * FROM sd_big_copy();
SELECT sd_big_buffers(1) BETWEEN 1 AND :first_scan - 1 AS fewer_buffers;
SELECT sd_big_buffers(64) > 0 AS larger_budget;
SELECT * FROM sd_big_copy();
RESET pg_fts.doclen_cache_mb;
DROP FUNCTION sd_big_buffers(int);
DROP FUNCTION sd_big_copy();
DROP TABLE sd_big;

-- a statement in parallel mode cannot publish a copy.  That must not be recorded
-- as a failure, which would keep every session from publishing one.
REINDEX INDEX sd_fts;
BEGIN;
SET LOCAL enable_seqscan = on;
SET LOCAL enable_indexonlyscan = off;
SET LOCAL parallel_setup_cost = 0;
SET LOCAL parallel_tuple_cost = 0;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
CREATE FUNCTION sd_parallel(q text) RETURNS bool LANGUAGE plpgsql AS $$
DECLARE l text; r bool := false;
BEGIN
  FOR l IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) ' || q LOOP
    r := r OR l ~ 'Workers Planned';
  END LOOP;
  RETURN r;
END $$;
SELECT sd_parallel($$SELECT (SELECT count(*) FROM sd),
  ARRAY(SELECT id FROM sd WHERE d @@@ 'alpha'::ftsquery ORDER BY d <=> 'alpha'::ftsquery LIMIT 10)$$) AS parallel;
DROP FUNCTION sd_parallel(text);
COMMIT;
SELECT count(*) AS left_behind FROM fts_shared_doclen_stats()
WHERE relfilenumber = pg_relation_filenode('sd_fts');
SELECT sd_same('alpha') AS after_parallel;
SELECT ready, held FROM sd_copies();

-- a copy goes when its index does: the next build of any copy or index looks for
-- those left behind by DROP INDEX, REINDEX and TRUNCATE
CREATE TABLE sd_gone (relfilenumber oid);
CREATE TABLE sd2 AS SELECT id, d FROM sd;
CREATE INDEX sd2_fts ON sd2 USING fts (d);
CREATE FUNCTION sd_top(t regclass) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  EXECUTE 'SELECT string_agg((id & 1)::text, '''') FROM (SELECT id FROM ' || t ||
    ' WHERE d @@@ ''alpha''::ftsquery ORDER BY d <=> ''alpha''::ftsquery LIMIT 10) s' INTO r;
  RETURN r;
END $$;
CREATE FUNCTION sd_left() RETURNS bigint LANGUAGE sql AS $$
  SELECT count(*) FROM fts_shared_doclen_stats() JOIN sd_gone USING (relfilenumber)
  WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) $$;
SELECT length(sd_top('sd')) AS top_sd, length(sd_top('sd2')) AS top_sd2;
INSERT INTO sd_gone VALUES (pg_relation_filenode('sd_fts')), (pg_relation_filenode('sd2_fts'));
SELECT sd_left() AS copies_before;
DROP INDEX sd_fts;
REINDEX INDEX sd2_fts;
SELECT length(sd_top('sd2')) AS top_sd2, sd_left() AS copies_after;
INSERT INTO sd_gone VALUES (pg_relation_filenode('sd2_fts'));
TRUNCATE sd2;
CREATE INDEX sd_fts ON sd USING fts (d);
SELECT sd_left() AS copies_after_truncate;

-- TRUNCATE of a table created in the same transaction builds the index again in
-- the same file: the lengths of the first rows must not rank the second ones
BEGIN;
CREATE TABLE sd3 (id int, d ftsdoc);
CREATE INDEX sd3_fts ON sd3 USING fts (d);
INSERT INTO sd3 SELECT g, to_ftsdoc('simple', 'alpha ' || repeat('x ', CASE g & 1 WHEN 0 THEN 3 ELSE 40 END))
FROM generate_series(1, 200) g;
SELECT fts_merge('sd3_fts') IS NOT NULL AS merged;
SELECT sd_top('sd3') AS even_ids;
SELECT pg_relation_filenode('sd3_fts') AS sd3_node \gset
TRUNCATE sd3;
SELECT pg_relation_filenode('sd3_fts') = :sd3_node AS same_file;
INSERT INTO sd3 SELECT g, to_ftsdoc('simple', 'alpha ' || repeat('x ', CASE g & 1 WHEN 1 THEN 3 ELSE 40 END))
FROM generate_series(1, 200) g;
SELECT fts_merge('sd3_fts') IS NOT NULL AS merged;
SELECT sd_top('sd3') AS odd_ids;
COMMIT;

-- a temporary index has one reader and gets no shared copy
CREATE TEMP TABLE sd4 AS SELECT id, d FROM sd;
CREATE INDEX sd4_fts ON sd4 USING fts (d);
SELECT length(sd_top('sd4')) AS top_temp;
SELECT count(*) AS shared_copies FROM fts_shared_doclen_stats()
WHERE relfilenumber = pg_relation_filenode('sd4_fts');

-- ON COMMIT DELETE ROWS builds the index again inside the commit, where a copy of
-- a dropped index must not be retired: the next transaction lost its deferred
-- triggers, and with them a foreign key check
CREATE TABLE sd_parent (id int PRIMARY KEY);
CREATE TABLE sd_child (id int REFERENCES sd_parent DEFERRABLE INITIALLY DEFERRED);
CREATE TEMP TABLE sd5 (id int, d ftsdoc) ON COMMIT DELETE ROWS;
CREATE INDEX sd5_fts ON sd5 USING fts (d);
SELECT length(sd_top('sd2')) IS NULL AS empty;
INSERT INTO sd2 SELECT id, d FROM sd;
SELECT fts_merge('sd2_fts') IS NOT NULL AS merged;
SELECT length(sd_top('sd2')) AS top_sd2;
INSERT INTO sd_gone VALUES (pg_relation_filenode('sd2_fts'));
SELECT sd_left() AS copies_before;
DROP INDEX sd2_fts;
BEGIN;
INSERT INTO sd5 SELECT id, d FROM sd WHERE id < 100;
COMMIT;
BEGIN;
INSERT INTO sd_child VALUES (1);
SAVEPOINT s1;
INSERT INTO sd_child SELECT generate_series(2, 9);
CREATE TEMP TABLE sd6 (a int, b text);
ROLLBACK TO s1;
COMMIT;
SELECT count(*) AS orphans FROM sd_child;
DROP TABLE sd_child, sd_parent, sd5;

DROP FUNCTION sd_left();
DROP FUNCTION sd_top(regclass);
DROP TABLE sd_gone, sd2, sd3, sd4;

DROP FUNCTION sd_scores(text, bool, int);
DROP FUNCTION sd_same(text);
DROP FUNCTION sd_copies();
DROP TABLE sd;
