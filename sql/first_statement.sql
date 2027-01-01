-- first_statement: what the first statement of a session reads from an index must
-- not grow with the number of documents.  Counts the index's own pages
-- (pg_statio), so catalog reads of a new session do not matter.
SET client_min_messages = warning;
CREATE TABLE fs (id int, d ftsdoc) WITH (autovacuum_enabled = off);
-- 'rare' in 10 documents; about 50 pages of document lengths
INSERT INTO fs SELECT g, (CASE WHEN g % 20000 = 0 THEN 'rare common' ELSE 'common' END)::ftsdoc
FROM generate_series(1, 200000) g;
CREATE INDEX fs_fts ON fs USING fts (d);
VACUUM ANALYZE fs;

CREATE FUNCTION fs_ids() RETURNS text LANGUAGE plpgsql
SET enable_seqscan = off SET enable_bitmapscan = off AS $$
DECLARE r text;
BEGIN
  SELECT string_agg(id::text, ',' ORDER BY id) INTO r FROM (SELECT id FROM fs
    WHERE d @@@ 'rare'::ftsquery ORDER BY d <=> 'rare'::ftsquery LIMIT 20) s;
  RETURN r;
END $$;
CREATE TABLE fs_reads (what text, n bigint);
CREATE PROCEDURE fs_note(w text) LANGUAGE sql AS $$
  INSERT INTO fs_reads SELECT w, idx_blks_hit + idx_blks_read
  FROM pg_statio_all_indexes WHERE indexrelid = 'fs_fts'::regclass $$;

-- the first ranked statement of the server reads every length, to share them
SELECT pg_stat_force_next_flush();
CALL fs_note('start');
SELECT fs_ids();
SELECT pg_stat_force_next_flush();
CALL fs_note('publish');

-- planning
\c -
EXPLAIN (COSTS OFF) SELECT id FROM fs WHERE d @@@ 'rare'::ftsquery ORDER BY d <=> 'rare'::ftsquery LIMIT 10;
SELECT pg_stat_force_next_flush();
CALL fs_note('plan');

-- planning and execution, with the shared lengths
\c -
SELECT fs_ids();
SELECT pg_stat_force_next_flush();
CALL fs_note('ranked');

SELECT what, pages >= 50 AS many, pages BETWEEN 1 AND 25 AS few
FROM (SELECT what, n - lag(n) OVER (ORDER BY ctid) AS pages FROM fs_reads) s
WHERE what IN ('publish', 'plan', 'ranked');

DROP PROCEDURE fs_note(text);
DROP FUNCTION fs_ids();
DROP TABLE fs, fs_reads;
