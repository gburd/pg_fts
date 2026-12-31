-- ranked_negation: a document can match a query without holding any of its
-- terms (`!a`, `a | !b`).  The ranked scan walks the terms' postings, which
-- never reach such a document, so it returned fewer rows than the same filter
-- without ORDER BY.  They score 0 and rank last, in TID order.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
LOAD 'pg_fts';
SET max_parallel_workers_per_gather = 0;
SET pg_fts.pending_flush_threshold = 0;

CREATE TABLE rn (id int PRIMARY KEY, body text) WITH (autovacuum_enabled = off);
INSERT INTO rn SELECT g, CASE g % 3 WHEN 0 THEN 'postgres doc' WHEN 1 THEN 'mysql doc' ELSE 'other text doc' END
  FROM generate_series(1, 900) g;
CREATE INDEX rn_fts ON rn USING fts (to_ftsdoc('simple', body)) WITH (positions = on);
CREATE TABLE rn_off AS SELECT * FROM rn ORDER BY id;
CREATE INDEX rn_off_fts ON rn_off USING fts (to_ftsdoc('simple', body));
-- tombstones, pending documents (some in reused slots), and dead rows
DELETE FROM rn WHERE id % 10 = 0;
DELETE FROM rn_off WHERE id % 10 = 0;
VACUUM ANALYZE rn;
VACUUM ANALYZE rn_off;
INSERT INTO rn SELECT g, CASE g % 3 WHEN 0 THEN 'postgres doc' WHEN 1 THEN 'mysql doc' ELSE 'other text doc' END
  FROM generate_series(901, 1000) g;
INSERT INTO rn_off SELECT * FROM rn WHERE id > 900 ORDER BY id;
DELETE FROM rn WHERE id % 17 = 0;
DELETE FROM rn_off WHERE id % 17 = 0;
SELECT fts_index_nsegments('rn_fts') AS segments, sum(ndeleted) > 0 AS tombstones FROM fts_index_segments('rn_fts');

SET enable_seqscan = off;
SET enable_bitmapscan = off;
SET enable_sort = off;
-- For each query and LIMIT: how many rows, whether they are the first rows of
-- (rows holding a positive term by score, then the rest by ctid), and the same
-- for fts_search.
CREATE FUNCTION rn_check(tab text, q text, k int, OUT rows int, OUT same_rows bool, OUT termless_last bool, OUT srf_same bool)
LANGUAGE plpgsql AS $$
DECLARE got tid[]; srf tid[]; truth tid[]; n int; zero tid[];
BEGIN
  EXECUTE format('SELECT array_agg(c) FROM (SELECT ctid AS c FROM %I WHERE to_ftsdoc(''simple'', body) @@@ %L::ftsquery
     ORDER BY to_ftsdoc(''simple'', body) <=> %L::ftsquery LIMIT %s) s', tab, q, q, k) INTO got;
  EXECUTE format('SELECT array_agg(ctid ORDER BY o) FROM fts_search(%L, %L, %s) WITH ORDINALITY f(ctid, score, o)', tab || '_fts', q, k) INTO srf;
  EXECUTE format('SELECT array_agg(ctid) FROM %I WHERE fts_match(to_ftsdoc(''simple'', body), %L::ftsquery)', tab, q) INTO truth;
  EXECUTE format('SELECT array_agg(ctid ORDER BY ctid) FROM %I WHERE fts_match(to_ftsdoc(''simple'', body), %L::ftsquery)
     AND body !~ (SELECT string_agg(m[1], ''|'') FROM regexp_matches(%L, ''[a-z]+'', ''g'') m)', tab, q, q) INTO zero;
  rows := coalesce(cardinality(got), 0);
  same_rows := rows = least(k, coalesce(cardinality(truth), 0)) AND got <@ truth
    AND rows = (SELECT count(DISTINCT u) FROM unnest(got) u);
  n := greatest(rows - (coalesce(cardinality(truth), 0) - coalesce(cardinality(zero), 0)), 0);
  termless_last := coalesce(got[rows - n + 1:], '{}') = coalesce(zero[1:n], '{}');
  srf_same := srf IS NOT DISTINCT FROM got;
END $$;
SELECT t.tab, q.q, k, r.* FROM (VALUES ('rn'), ('rn_off')) t(tab),
  (VALUES (1, '!mysql'), (2, 'postgres | !mysql'), (3, '!(postgres & doc)'), (4, 'text | !(mysql | postgres)'),
          (5, '"other text" | !postgres'), (6, '!"other text"'), (7, '!missing'), (8, 'doc & !mysql'), (9, '!doc'),
          (10, 'mysql* | !postgres')) q(n, q),
  (VALUES (10), (400), (5000)) k(k), LATERAL rn_check(t.tab, q.q, k) r
 ORDER BY tab, q.n, k;
DROP TABLE rn, rn_off;
DROP FUNCTION rn_check;
