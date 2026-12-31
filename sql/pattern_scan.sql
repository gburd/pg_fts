-- pattern_scan: fuzzy, regex, prefix, and negated terms are answered from the
-- dictionary and the postings of the terms they match.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
LOAD 'pg_fts';
SET max_parallel_workers_per_gather = 0;
CREATE TABLE ps (id int PRIMARY KEY, body text) WITH (autovacuum_enabled = off);
INSERT INTO ps SELECT g, 'common w' || g || ' v' || (g % 50) FROM generate_series(1, 5000) g;
CREATE INDEX ps_off ON ps USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE ps;
SET enable_seqscan = off;
-- rows found, and documents the scan had to read and reject.  A regex with no
-- usable trigram (every regex, without trigrams = on) read all 5,000.
CREATE FUNCTION ps_try(q text, OUT rows int, OUT rejected int) LANGUAGE plpgsql AS $$
DECLARE j json;
BEGIN
  EXECUTE format('EXPLAIN (ANALYZE, FORMAT json) SELECT id FROM ps WHERE to_ftsdoc(''simple'', body) @@@ %L::ftsquery', q) INTO j;
  rows := (j -> 0 -> 'Plan' ->> 'Actual Rows')::float8;
  rejected := coalesce((j -> 0 -> 'Plan' ->> 'Rows Removed by Index Recheck')::int, 0);
END $$;
SELECT q, r.*, (SELECT count(*) FROM ps WHERE fts_match(to_ftsdoc('simple', body), q::ftsquery)) AS truth
  FROM unnest(ARRAY['/^w49.$/', '/^v[12]$/', '/(w1|w2)$/', '/./', '/^nothing$/', 'w4999~1']) WITH ORDINALITY u(q, o), LATERAL ps_try(q) r
 ORDER BY o;
DROP INDEX ps_off;
CREATE INDEX ps_on ON ps USING fts (to_ftsdoc('simple', body)) WITH (trigrams = on);
SELECT q, r.*, (SELECT count(*) FROM ps WHERE fts_match(to_ftsdoc('simple', body), q::ftsquery)) AS truth
  FROM unnest(ARRAY['/^w49.$/', '/^v[12]$/', '/(w1|w2)$/', '/ommo/']) WITH ORDINALITY u(q, o), LATERAL ps_try(q) r
 ORDER BY o;
DROP TABLE ps;
DROP FUNCTION ps_try;

-- a pattern whose terms' postings add up to many times the documents: 4.8
-- million here, more than the scan holds before it merges them
CREATE TABLE pw (id int, d ftsdoc) WITH (autovacuum_enabled = off);
INSERT INTO pw SELECT g, w.d FROM generate_series(1, 3000) g,
  (SELECT to_ftsdoc('simple', string_agg('a' || i, ' ')) AS d FROM generate_series(1, 1600) i) w;
INSERT INTO pw SELECT g, to_ftsdoc('simple', 'b' || g) FROM generate_series(3001, 3100) g;
CREATE INDEX pw_fts ON pw USING fts (d);
VACUUM pw;
SELECT q, fts_count('pw_fts', q::ftsquery) FROM unnest(ARRAY['a*', '/^a/', '!a*', '!zz', 'a* & b*', 'a1* | b*']) WITH ORDINALITY u(q, o) ORDER BY o;
DROP TABLE pw;
