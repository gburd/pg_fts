-- ranked_segments: a ranked OR over several segments returns what it returns
-- over one, and skips as much.
--
-- Small segments are what an index has while rows are inserted or updated.  The
-- walk used to take the cursors of all segments together: every segment added
-- its bounds to the sum that decides what can be skipped, so a few small ones
-- made the query score nearly all of the large one.  Here that shows in the
-- buffers read: the rare terms are in the first rows only, so only the first
-- blocks of the common term c can matter.
SET client_min_messages = warning;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
CREATE TABLE rs (id int PRIMARY KEY, d ftsdoc);
-- c is in a third of the documents, r1 to r4 are in a few early ones
CREATE FUNCTION rs_doc(g int) RETURNS ftsdoc LANGUAGE sql IMMUTABLE AS $$
  SELECT to_ftsdoc('simple', 'x' || (g % 7) ||
    CASE WHEN g % 1000 = 999 THEN ' c c c' WHEN g % 3 = 0 THEN ' c' ELSE '' END ||
    CASE WHEN g < 2000 AND g % 97 = 0 THEN ' r1' ELSE '' END ||
    CASE WHEN g < 2000 AND g % 89 = 0 THEN ' r2' ELSE '' END ||
    CASE WHEN g < 2000 AND g % 83 = 0 THEN ' r3' ELSE '' END ||
    CASE WHEN g < 2000 AND g % 79 = 0 THEN ' r4' ELSE '' END || repeat(' y', g % 5)) $$;
-- buffers one ranked query reads, and its rows
CREATE FUNCTION rs_reads(q text) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE j json;
BEGIN
  EXECUTE format('EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) SELECT id FROM rs WHERE d @@@ %1$L::ftsquery ORDER BY d <=> %1$L::ftsquery LIMIT 10', q) INTO j;
  IF j->0->'Plan'->'Plans'->0->>'Node Type' <> 'Index Scan' THEN
    RAISE EXCEPTION 'not an index scan: %', j;
  END IF;
  RETURN (j->0->'Plan'->>'Shared Hit Blocks')::bigint + (j->0->'Plan'->>'Shared Read Blocks')::bigint;
END $$;
CREATE TABLE rs_q (q text);
INSERT INTO rs_q VALUES ('r1 | r2 | r3 | c'), ('r1 | c'), ('r1 | r2 | r3 | r4 | c | y'),
  ('x1 | x2'), ('x1 | x2 | x3 | x4'), ('c & (r1 | y)'), ('(r1 | c) & !y'), ('c | nosuch');
CREATE VIEW rs_top AS SELECT q, t.* FROM rs_q,
  LATERAL (SELECT row_number() OVER () AS n, id, dist FROM
    (SELECT id, d <=> q::ftsquery AS dist FROM rs WHERE d @@@ q::ftsquery ORDER BY d <=> q::ftsquery LIMIT 25) s) t;

INSERT INTO rs SELECT g, CASE WHEN g % 50 > 0 THEN rs_doc(g) END FROM generate_series(1, 40000) g;
CREATE INDEX rs_ix ON rs USING fts (d);
-- six small segments, in heap slots between those of the large one, so that
-- documents that tie come in any order (the rows removed were not indexed:
-- deleted documents would count in the statistics until the merge)
DELETE FROM rs WHERE d IS NULL;
VACUUM rs;
DO $$ BEGIN
  FOR i IN 1..6 LOOP
    PERFORM set_config('pg_fts.pending_flush_threshold', '0', false);
    INSERT INTO rs SELECT 100000 + 1000 * i + g, rs_doc(g) FROM generate_series(1, 99) g;
    PERFORM set_config('pg_fts.pending_flush_threshold', '1', false);
    INSERT INTO rs SELECT 100000 + 1000 * i, rs_doc(100);
  END LOOP;
END $$;
VACUUM ANALYZE rs;
SELECT count(*) > 1 AS several, max(ndocs) > 39000 AS one_large FROM fts_index_segments('rs_ix');
SELECT sum(rs_reads(q)) > 0 AS warm FROM rs_q;
-- the reads are about the docid-order walks, the rows about both kinds
SET pg_fts.bestfirst = off;
CREATE TABLE rs_many AS SELECT q, rs_reads(q) AS reads FROM rs_q;
CREATE TABLE rs_top_many AS SELECT 'docid order' AS walk, * FROM rs_top;
RESET pg_fts.bestfirst;
INSERT INTO rs_top_many SELECT 'windows', * FROM rs_top;

SELECT fts_merge('rs_ix');
SELECT count(*) AS segments FROM fts_index_segments('rs_ix');
SELECT sum(rs_reads(q)) > 0 AS warm FROM rs_q;
-- each small segment costs a few reads of its own
SET pg_fts.bestfirst = off;
SELECT q, m.reads <= rs_reads(q) + 60 AS skips_as_much FROM rs_many m
WHERE q ~ '^r1' ORDER BY q COLLATE "C";
RESET pg_fts.bestfirst;
SELECT walk, count(*) AS rows, count(*) FILTER (WHERE m.id IS DISTINCT FROM o.id OR m.dist IS DISTINCT FROM o.dist) AS differ
FROM rs_top_many m FULL JOIN (SELECT walk, o.* FROM rs_top o, (VALUES ('docid order'), ('windows')) v(walk)) o USING (walk, q, n)
GROUP BY walk ORDER BY walk;

DROP VIEW rs_top;
DROP TABLE rs, rs_q, rs_many, rs_top_many;
DROP FUNCTION rs_doc(int), rs_reads(text);
