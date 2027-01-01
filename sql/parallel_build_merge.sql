-- parallel_build_merge (1.20.0): a participant of a parallel build has a share of the
-- 128 segments and merges its own when that is used up.  With 127 planned workers the
-- share is one, so a few flushes of 32 MB are enough.  One worker starts, and the leader.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
CREATE TABLE pbm WITH (autovacuum_enabled = off) AS SELECT id, to_ftsdoc('simple', body) AS d FROM (SELECT g AS id,
  CASE WHEN g % 50 = 0 THEN '' ELSE (SELECT string_agg('w' || ((g * 7919 + i * 104729) % 5000), ' ') FROM generate_series(1, 200) i) || ' common' END AS body
  FROM generate_series(1, 20000) g) s;
ALTER TABLE pbm SET (parallel_workers = 127);
SET max_parallel_maintenance_workers = 127;
SET max_parallel_workers = 1;
-- every query by the index and by a function call for each row
CREATE FUNCTION pbm_check() RETURNS TABLE (q text, rows bigint, same boolean) LANGUAGE plpgsql AS $$
BEGIN
  FOREACH q IN ARRAY ARRAY['common', 'w7', 'w7 & w11', 'w7 | w4999', '!w7', '!common', '"w4729 w4458"', 'w49*'] LOOP
    SELECT count(*) INTO rows FROM pbm WHERE fts_match(d, q::ftsquery);
    same := fts_count('pbm_i', q::ftsquery) = rows;
    RETURN NEXT;
  END LOOP;
END $$;
CREATE INDEX pbm_i ON pbm USING fts (d) WITH (positions = on, trigrams = on);
SELECT * FROM pbm_check();
SELECT i.ndocs, i.nterms, round(i.avgdl::numeric) AS avgdl, fts_index_nsegments('pbm_i') AS segments FROM fts_index_stats('pbm_i') i;
DROP INDEX pbm_i;
-- an index too large to become one segment: what the participants leave
SET pg_fts.build_collapse_max_mb = 1;
CREATE INDEX pbm_i ON pbm USING fts (d) WITH (doclen_sidecar = off);
SELECT bool_and(same) AS same FROM pbm_check();
SELECT i.ndocs, i.nterms, fts_index_nsegments('pbm_i') <= 2 AS few_segments FROM fts_index_stats('pbm_i') i;
DROP TABLE pbm;
DROP FUNCTION pbm_check;
