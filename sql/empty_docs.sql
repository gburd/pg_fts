-- empty_docs (1.19.0): documents with no terms.  They had no posting, so a
-- negation did not find them through the index: `!zzz` returned 900 of these
-- 1000 rows, and 1000 by a sequential scan.  They are now listed in a dictionary
-- entry of their own, which only a negation may see.  A document can also hold an
-- empty string as a term (rows 101 to 150), which is not the same thing.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
LOAD 'pg_fts';
SET max_parallel_workers_per_gather = 0;

CREATE FUNCTION ed_doc(g int) RETURNS ftsdoc LANGUAGE sql IMMUTABLE AS $$
  SELECT CASE WHEN g <= 50 THEN '' WHEN g <= 100 THEN to_ftsdoc('english', 'the of and')
              WHEN g <= 150 THEN $q$'':1 'b':2$q$ WHEN g % 2 = 0 THEN ('a b w' || g)::ftsdoc
              ELSE 'a hello'::ftsdoc END $$;
-- the same rows, and the same ctids, under two kinds of index
CREATE TABLE ed_on (id int, d ftsdoc) WITH (autovacuum_enabled = off);
INSERT INTO ed_on SELECT g, ed_doc(g) FROM generate_series(1, 1000) g;
CREATE TABLE ed_off WITH (autovacuum_enabled = off) AS SELECT * FROM ed_on ORDER BY id;
CREATE INDEX ed_on_fts ON ed_on USING fts (d) WITH (positions = on, trigrams = on);
CREATE INDEX ed_off_fts ON ed_off USING fts (d) WITH (doclen_sidecar = off);

-- A query for the empty string has no text form: version 2, one plain item of
-- length 0.
CREATE TABLE ed_q (n serial, q ftsquery);
INSERT INTO ed_q (q) SELECT q::ftsquery
  FROM unnest(ARRAY['!zzz', '!a & !b', 'a | !b', '!(a & b)', '!a*', '!"a b"', '!/.*/', '!a~1',
                    'zzz', 'a*', '/.*/', '/^$/', 'a~1', '/hel+o/', '"a b"']) q;
DO $$
DECLARE
  msg bytea := '\x000200000001010000000000000000000000';
  o oid := lo_from_bytea(0, '\x5047434f50590aff0d0a000000000000000000'::bytea || '\x0001'::bytea ||
                            int4send(octet_length(msg)) || msg || '\xffff'::bytea);
BEGIN
  PERFORM lo_export(o, '/tmp/pg_fts_ed.bin');
  PERFORM lo_unlink(o);
END $$;
COPY ed_q (q) FROM '/tmp/pg_fts_ed.bin' (FORMAT binary);

-- The rows of a query by the index (bitmap, count, ranked, fts_search and
-- fts_count) against fts_match() on the table.
CREATE FUNCTION ed_check(tab text, q ftsquery, OUT heap bigint, OUT same boolean)
LANGUAGE plpgsql AS $$
DECLARE truth tid[]; got tid[]; cnt bigint;
BEGIN
  EXECUTE format('SELECT coalesce(array_agg(ctid ORDER BY ctid), ''{}'') FROM %I WHERE fts_match(d, $1)', tab)
    INTO truth USING q;
  heap := cardinality(truth);
  SET LOCAL enable_seqscan = off;
  SET LOCAL enable_indexscan = off;
  SET LOCAL enable_bitmapscan = on;
  EXECUTE format('SELECT coalesce(array_agg(ctid ORDER BY ctid), ''{}'') FROM %I WHERE d @@@ $1', tab)
    INTO got USING q;
  same := got = truth;
  EXECUTE format('SELECT count(*) FROM %I WHERE d @@@ $1', tab) INTO cnt USING q;
  same := same AND cnt = heap;
  SET LOCAL enable_indexscan = on;
  SET LOCAL enable_bitmapscan = off;
  SET LOCAL enable_sort = off;
  EXECUTE format('SELECT coalesce(array_agg(ctid ORDER BY ctid), ''{}'') FROM
                    (SELECT ctid FROM %I WHERE d @@@ $1 ORDER BY d <=> $1) s', tab) INTO got USING q;
  same := same AND got = truth;
  SELECT coalesce(array_agg(ctid ORDER BY ctid), '{}') INTO got FROM fts_search(tab || '_fts', q, 100000);
  same := same AND got = truth AND fts_count(tab || '_fts', q) = heap;
END $$;
-- One line per index: do all queries agree, and do the statistics count only the
-- documents that have terms?
CREATE FUNCTION ed_state(tab text, OUT queries_agree boolean, OUT rows bigint, OUT stats_right boolean)
LANGUAGE plpgsql AS $$
DECLARE n bigint; len float8;
BEGIN
  SELECT bool_and(c.same) INTO queries_agree FROM ed_q, ed_check(tab, q) c;
  EXECUTE format('SELECT count(*), count(*) FILTER (WHERE d::text <> ''''),
                    coalesce(avg(ftsdoc_length(d)) FILTER (WHERE d::text <> ''''), 0) FROM %I', tab) INTO rows, n, len;
  SELECT s.ndocs = n AND abs(s.avgdl - len) < 0.001 INTO stats_right FROM fts_index_stats(tab || '_fts') s;
END $$;

SELECT q, c.heap, c.same AS bitmap_ranked_count_agree, o.same AS inline_lengths_agree
  FROM ed_q, ed_check('ed_on', q) c, ed_check('ed_off', q) o ORDER BY n;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
-- the 100 documents without terms are counted by the segment only, and their
-- dictionary entry is not a term (428 words and the empty string are)
SELECT i.ndocs, i.nterms, s.ndocs AS segment_ndocs, s.nterms AS segment_nterms
  FROM fts_index_stats('ed_on_fts') i, fts_index_segments('ed_on_fts') s;
SELECT fts_index_df('ed_on_fts', q) AS empty_string_df FROM ed_q WHERE q::text = $$''$$;
SELECT rarest_term, min_df, count(*) FROM fts_anomalous_docs('ed_on_fts', 1000, 200)
 WHERE rarest_term IN ('', 'b') GROUP BY 1, 2;

-- pending documents, then segments of their own, one in four without terms
INSERT INTO ed_on SELECT g, ed_doc(CASE WHEN g % 4 = 0 THEN 1 ELSE g END) FROM generate_series(1001, 1400) g;
INSERT INTO ed_off SELECT * FROM ed_on WHERE id > 1000 ORDER BY id;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
-- tombstones: a third of the documents, with and without terms
DELETE FROM ed_on WHERE id % 3 = 0;
DELETE FROM ed_off WHERE id % 3 = 0;
VACUUM ed_on;
VACUUM ed_off;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
SELECT ndocs, ndeleted FROM fts_index_segments('ed_on_fts');
-- the freed slots go to documents of the other kind
INSERT INTO ed_on SELECT g, ed_doc(CASE WHEN g % 2 = 0 THEN 1 ELSE g END) FROM generate_series(2001, 2400) g;
INSERT INTO ed_off SELECT * FROM ed_on WHERE id > 2000 ORDER BY id;
VACUUM ed_on;
VACUUM ed_off;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
SELECT fts_vacuum('ed_on_fts') IS NOT NULL AS vacuumed_on, fts_merge('ed_off_fts') IS NOT NULL AS merged_off;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
-- only documents without terms, then none
DELETE FROM ed_on WHERE d::text <> '';
DELETE FROM ed_off WHERE d::text <> '';
VACUUM ed_on;
VACUUM ed_off;
SELECT t, s.* FROM unnest('{ed_on,ed_off}'::text[]) t, ed_state(t) s;
DELETE FROM ed_on;
VACUUM ed_on;
SELECT fts_index_nsegments('ed_on_fts') AS segments, s.* FROM ed_state('ed_on') s;

-- 200 flushes of a single document without terms: merges keep up
SET pg_fts.pending_flush_threshold = 1;		-- every insert flushes
DO $$ BEGIN FOR i IN 1..200 LOOP INSERT INTO ed_on VALUES (i, ''); END LOOP; END $$;
RESET pg_fts.pending_flush_threshold;
SELECT fts_index_nsegments('ed_on_fts') <= 16 AS few_segments, s.* FROM ed_state('ed_on') s;

-- other builds: parallel, concurrent and partial
DROP TABLE ed_off;
CREATE TABLE ed_off WITH (autovacuum_enabled = off, parallel_workers = 2) AS
  SELECT g AS id, ed_doc(1 + g % 1000) AS d FROM generate_series(1, 4000) g;
SET min_parallel_table_scan_size = 0;
SET max_parallel_maintenance_workers = 2;
CREATE INDEX ed_off_fts ON ed_off USING fts (d);
SELECT * FROM ed_state('ed_off');
DROP INDEX ed_off_fts;
CREATE INDEX CONCURRENTLY ed_off_fts ON ed_off USING fts (d);
SELECT * FROM ed_state('ed_off');
CREATE INDEX ed_off_part ON ed_off USING fts (d) WHERE id > 3000;
SELECT fts_count('ed_off_part', '!zzz'), ndocs FROM fts_index_stats('ed_off_part');
RESET min_parallel_table_scan_size;
RESET max_parallel_maintenance_workers;

-- a document without terms at the last line pointer of a page (heap_last_offset)
CREATE TABLE ed_last (d ftsdoc, body text) WITH (autovacuum_enabled = off);
INSERT INTO ed_last SELECT NULL, NULL FROM generate_series(1, 5000);
SELECT max((ctid::text::point)[1])::int AS lastoff FROM ed_last WHERE (ctid::text::point)[0] = 0 \gset
TRUNCATE ed_last;
CREATE INDEX ed_last_fts ON ed_last USING fts (to_ftsdoc('simple', body));
INSERT INTO ed_last SELECT NULL, NULL FROM generate_series(1, :lastoff - 1);
INSERT INTO ed_last VALUES (NULL, '');
INSERT INTO ed_last SELECT NULL, '' FROM generate_series(1, 9);
SET enable_seqscan = off;
VACUUM ed_last;
SELECT ctid FROM ed_last WHERE to_ftsdoc('simple', body) @@@ '!zzz' ORDER BY ctid LIMIT 2;
DELETE FROM ed_last WHERE ctid = format('(0,%s)', :lastoff)::tid;
VACUUM ed_last;
INSERT INTO ed_last VALUES (NULL, 'word');
SELECT ctid, body FROM ed_last WHERE to_ftsdoc('simple', body) @@@ 'word';
SELECT count(*) FROM ed_last WHERE to_ftsdoc('simple', body) @@@ '!word';
VACUUM ed_last;
SELECT fts_count('ed_last_fts', 'word') AS word, fts_count('ed_last_fts', '!word') AS not_word;

-- An index of an earlier release, which left documents without terms out: the same
-- bytes as one that was not maintained while they were inserted.  It keeps format
-- version 4 until a segment lists such a document.  Then releases that would take
-- that entry for a term must refuse it: they check the segment count everywhere
-- (at most 128, in 4 bytes), but not the version.
CREATE FUNCTION ed_format(idx regclass, OUT version int, OUT old_release_refuses boolean) LANGUAGE sql AS $$
  SELECT get_byte(b, 4) + get_byte(b, 7), greatest(get_byte(b, 24), get_byte(b, 27)) >= 128
    FROM pg_read_binary_file(pg_relation_filepath(idx), 24, 32) b $$;
CREATE TABLE ed_v4 (id int, d ftsdoc) WITH (autovacuum_enabled = off);
CREATE INDEX ed_v4_fts ON ed_v4 USING fts (d);
INSERT INTO ed_v4 SELECT g, 'a b' FROM generate_series(1, 100) g;
UPDATE pg_index SET indisready = false WHERE indexrelid = 'ed_v4_fts'::regclass;
INSERT INTO ed_v4 SELECT g, '' FROM generate_series(101, 110) g;
UPDATE pg_index SET indisready = true WHERE indexrelid = 'ed_v4_fts'::regclass;
VACUUM ed_v4;
CHECKPOINT;
SELECT f.*, fts_count('ed_v4_fts', '!a') AS found, s.ndocs FROM ed_format('ed_v4_fts') f, fts_index_stats('ed_v4_fts') s;
INSERT INTO ed_v4 SELECT g, 'a c' FROM generate_series(111, 210) g;
VACUUM ed_v4;
CHECKPOINT;
SELECT f.*, fts_count('ed_v4_fts', '!a') AS found, s.ndocs FROM ed_format('ed_v4_fts') f, fts_index_stats('ed_v4_fts') s;
INSERT INTO ed_v4 SELECT g, '' FROM generate_series(211, 215) g;
VACUUM ed_v4;
SELECT fts_merge('ed_v4_fts') IS NOT NULL AS merged;
CHECKPOINT;
SELECT f.*, fts_count('ed_v4_fts', '!a') AS found, s.ndocs, fts_index_nsegments('ed_v4_fts') AS segments
  FROM ed_format('ed_v4_fts') f, fts_index_stats('ed_v4_fts') s;
REINDEX INDEX ed_v4_fts;
SELECT fts_count('ed_v4_fts', '!a') AS found, ndocs FROM fts_index_stats('ed_v4_fts');
DELETE FROM ed_v4 WHERE d::text = '';
VACUUM ed_v4;
REINDEX INDEX ed_v4_fts;
CHECKPOINT;
SELECT * FROM ed_format('ed_v4_fts');

DROP TABLE ed_on, ed_off, ed_last, ed_q, ed_v4;
DROP FUNCTION ed_doc, ed_check, ed_state, ed_format;
