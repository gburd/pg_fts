-- ranked_windows: ranked queries over several terms visit few blocks of common
-- terms, and return exactly what scoring every posting returns.
SET client_min_messages = warning;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
-- VACUUM neither marks pages all-visible nor removes rows while another session's
-- snapshot could see them, and both are counted here (as in corpus_stats)
CREATE FUNCTION pg_temp.wait_other_snapshots() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  FOR i IN 1..600 LOOP
    PERFORM pg_stat_clear_snapshot();
    EXIT WHEN NOT EXISTS (SELECT 1 FROM pg_stat_activity
                           WHERE (backend_xmin IS NOT NULL OR backend_xid IS NOT NULL)
                             AND pid <> pg_backend_pid());
    PERFORM pg_sleep(0.1);
  END LOOP;
END $$;

-- Every block of 128 postings of a and of b has a long document with a high
-- term frequency and a short one with a low frequency.  One (frequency, length)
-- pair for the block must then assume a short document with the high frequency,
-- which scores more than the best documents here, so no block could be skipped.
CREATE TABLE rw (id int PRIMARY KEY, d ftsdoc);
INSERT INTO rw SELECT g, to_ftsdoc('simple', CASE
    WHEN g % 64 = 1 THEN repeat('a b ', 20) || repeat('y ', 1500)
    WHEN g % 64 = 2 THEN repeat('a b ', 2)
    WHEN g % 1500 = 7 THEN repeat('a b ', 6) || 'y'
    ELSE 'a b ' || repeat('y ', 20 + g % 9) END)
  FROM generate_series(1, 19200) g;
CREATE INDEX rw_i ON rw USING fts (d);
SELECT pg_temp.wait_other_snapshots();
VACUUM ANALYZE rw;
CREATE FUNCTION rw_reads(q text) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE j json;
BEGIN
  EXECUTE format('EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) SELECT id FROM rw WHERE d @@@ %1$L::ftsquery ORDER BY d <=> %1$L::ftsquery LIMIT 10', q) INTO j;
  IF j->0->'Plan'->'Plans'->0->>'Node Type' <> 'Index Scan' THEN
    RAISE EXCEPTION 'not an index scan: %', j;
  END IF;
  RETURN (j->0->'Plan'->>'Shared Hit Blocks')::bigint + (j->0->'Plan'->>'Shared Read Blocks')::bigint;
END $$;
SELECT fts_index_df('rw_i', 'a | b'::ftsquery) AS df;	-- 150 blocks each
SELECT sum(rw_reads(q)) > 0 AS warm FROM unnest(ARRAY['a', 'a & b', 'a | b']) q;
SELECT q, rw_reads(q) < 160 AS skips_most FROM unnest(ARRAY['a', 'a & b', 'a | b']) q;
DROP TABLE rw;

-- documents that all score the same: once k are found, a block with higher TIDs
-- cannot have a better one
CREATE TABLE rw AS SELECT g AS id, to_ftsdoc('simple', CASE WHEN g % 2 = 0 THEN 'a x' ELSE 'b x' END) AS d FROM generate_series(1, 40000) g;
CREATE INDEX rw_i ON rw USING fts (d);
SELECT pg_temp.wait_other_snapshots();
VACUUM ANALYZE rw;
SELECT fts_index_df('rw_i', 'a | x'::ftsquery) AS df;
SELECT sum(rw_reads(q)) > 0 AS warm FROM unnest(ARRAY['a | x', 'a & x']) q;
SELECT q, rw_reads(q) < 100 AS skips_ties FROM unnest(ARRAY['a | x', 'a & x']) q;	-- 806 without
SELECT array_agg(id) AS lowest FROM (SELECT id FROM rw WHERE d @@@ 'a | x'::ftsquery ORDER BY d <=> 'a | x'::ftsquery LIMIT 10) s;
DROP TABLE rw;

-- more words than are sorted by insertion
CREATE TABLE rw AS SELECT g AS id, to_ftsdoc('simple', 't' || (g % 150) || ' t' || (g * 7 % 90) || ' ' || repeat('y ', g % 13)) AS d FROM generate_series(1, 6000) g;
CREATE INDEX rw_i ON rw USING fts (d);
SELECT string_agg('t' || i, ' | ') AS many FROM generate_series(0, 149) i \gset
SELECT array_agg(ctid || ' ' || score ORDER BY score DESC, ctid) AS all_words FROM fts_search('rw_i', :'many'::ftsquery, 200) \gset
SET pg_fts.bestfirst = off;
SELECT cardinality(a) AS rows, a = :'all_words'::text[] AS same FROM (SELECT array_agg(ctid || ' ' || score ORDER BY score DESC, ctid) AS a FROM fts_search('rw_i', :'many'::ftsquery, 200)) s;
RESET pg_fts.bestfirst;
DROP TABLE rw;

-- The same rows and scores as from scoring everything, for a large segment with
-- deleted rows, small ones, and pending rows; with lengths in a sidecar, inline,
-- or both.
CREATE TABLE rx (id int, d ftsdoc);
CREATE TABLE rx_docs AS SELECT g AS id, to_ftsdoc('simple',
    repeat('w' || (g * 7 % 11) || ' ', 1 + (g * g) % 13) || repeat('w' || (g * 5 % 7) || ' ', 1 + g % 3) ||
    CASE WHEN g % 2 = 0 THEN 'c ' ELSE '' END || CASE WHEN g % 3 > 0 THEN 'e c ' ELSE '' END ||
    CASE WHEN g % 211 = 0 THEN 'r ' ELSE '' END || CASE WHEN g % 50 = 9 THEN '' ELSE repeat('y ', (g * 31) % 97) END) AS d
  FROM generate_series(1, 6000) g;
CREATE TABLE rx_q (q text);
INSERT INTO rx_q VALUES ('c | e'), ('c | r'), ('w1 | w2 | w3 | w4'), ('c | e | r | w1 | w2 | w3 | w4 | w5 | c'),
  ('c & e'), ('c & r'), ('w1 & w2 & c'), ('c & (w1 | r)'), ('(w1 | w2) & (w3 | c)'), ('c & !e'), ('w1 & !(w2 | c)'),
  ('!(r & e) & c'), ('c | !e'), ('e <-> c'), ('w1 <-> w1 <2> c'), ('(e <-> c) & r'), ('w1* | r'), ('c | nosuch'), ('r');
-- k above the number of matches keeps every posting, so nothing can be skipped
CREATE FUNCTION rx_diff(OUT queries bigint, OUT nonempty bigint, OUT differ bigint) LANGUAGE plpgsql AS $$
DECLARE r record; k int; want text[]; got text[];
BEGIN
  queries := 0; nonempty := 0; differ := 0;
  FOR r IN SELECT q FROM rx_q LOOP
    SET LOCAL pg_fts.bestfirst = off;
    SELECT array_agg(s.ctid || ' ' || s.score ORDER BY s.score DESC, s.ctid) INTO want FROM fts_search('rx_i', r.q::ftsquery, 1000000) s;
    SET LOCAL pg_fts.bestfirst = on;
    FOREACH k IN ARRAY ARRAY[1, 10, 200] LOOP
      SELECT array_agg(s.ctid || ' ' || s.score ORDER BY s.n) INTO got
        FROM (SELECT row_number() OVER () AS n, f.ctid, f.score FROM fts_search('rx_i', r.q::ftsquery, k) f) s;
      queries := queries + 1;
      nonempty := nonempty + (cardinality(got) > 0)::int;
      differ := differ + (got IS DISTINCT FROM want[1:k])::int;
    END LOOP;
  END LOOP;
END $$;
CREATE FUNCTION rx_load(opts text, later text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
  TRUNCATE rx;
  DROP INDEX IF EXISTS rx_i;
  INSERT INTO rx SELECT * FROM rx_docs WHERE id <= 4500;
  EXECUTE format('CREATE INDEX rx_i ON rx USING fts (d) WITH (positions = on, %s)', opts);
  EXECUTE format('ALTER INDEX rx_i SET (%s)', later);
  DELETE FROM rx WHERE id % 5 = 2 OR id BETWEEN 1500 AND 1750;
  RETURN opts || ' then ' || later;
END $$;
CREATE PROCEDURE rx_more() LANGUAGE plpgsql AS $$
BEGIN
  FOR i IN 0..3 LOOP
    PERFORM set_config('pg_fts.pending_flush_threshold', '250', false);
    INSERT INTO rx SELECT * FROM rx_docs WHERE id > 4500 + 250 * i AND id <= 4750 + 250 * i;
  END LOOP;
  PERFORM set_config('pg_fts.pending_flush_threshold', '0', false);
  INSERT INTO rx SELECT * FROM rx_docs WHERE id > 5500;
END $$;
SELECT rx_load('doclen_sidecar = on', 'doclen_sidecar = on');
SELECT pg_temp.wait_other_snapshots();
VACUUM rx;
CALL rx_more();
SELECT count(*) > 1 AS several, bool_or(ndeleted > 0) AS deleted, bool_and(doclen_sidecar) AS sidecar FROM fts_index_segments('rx_i');
SELECT * FROM rx_diff();

SELECT rx_load('doclen_sidecar = off', 'doclen_sidecar = off');
SELECT pg_temp.wait_other_snapshots();
VACUUM rx;
CALL rx_more();
SELECT count(*) > 1 AS several, bool_or(ndeleted > 0) AS deleted, bool_or(doclen_sidecar) AS sidecar FROM fts_index_segments('rx_i');
SELECT * FROM rx_diff();

SELECT rx_load('doclen_sidecar = off', 'doclen_sidecar = on');
SELECT pg_temp.wait_other_snapshots();
VACUUM rx;
CALL rx_more();
SELECT count(*) > 1 AS several, bool_or(ndeleted > 0) AS deleted, count(DISTINCT doclen_sidecar) AS kinds FROM fts_index_segments('rx_i');
SELECT * FROM rx_diff();

DROP TABLE rx, rx_docs, rx_q;
DROP FUNCTION rw_reads(text), rx_diff(), rx_load(text, text);
DROP PROCEDURE rx_more();
