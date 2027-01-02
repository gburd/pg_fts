-- Calls that took time quadratic in their input, or could not be cancelled
-- (1.18.8).  Each of these ran for 12 to 27 seconds; the timeout is for a slow
-- machine.
\set VERBOSITY terse
SET statement_timeout = '4s';
SELECT length(fts_snippet(string_agg('w' || g, ' '), 'w200000', max_tokens => 200000)) > 0 AS snippet
  FROM generate_series(1, 400000) g;
SELECT length(string_agg('w' || g, ' ')::ftsquery::text) > 0 AS print_query
  FROM generate_series(1, 300000) g;
SELECT to_ftsquery(repeat($$\'$$, 100000) || ' x')::text AS unclosed_quotes;
SELECT ('''' || repeat('a', 100000) || 'b'':1')::ftsdoc @@@ (repeat('a', 100000) || '~50000')::ftsquery AS fuzzy;
SELECT length((repeat('a', 2047) || '~1')::ftsquery::text) AS longest_fuzzy;
RESET statement_timeout;

-- the snippet is still the first window with the most matches
SELECT fts_snippet('a b x c x d x x e f', 'x', '[', ']', '...', n) FROM unnest(ARRAY[0, 1, 2, 4, 6, 10, 2147483647]) n;
SELECT fts_snippet('a b c', 'x', '[', ']', '...', 2);
-- and printing is unchanged: every operator, nesting on both sides
SELECT q::ftsquery AS printed, q::ftsquery::text::ftsquery::text = q::ftsquery::text AS reparses
  FROM unnest(ARRAY['a', '!a', '!!a', 'a b c', 'a & (b | !c)', '!(a | b) & c', '"a b c"', 'a <3> b <0> c',
    '(a | b) w/3 c p/2 d', 'NEAR(a b c, 4)', 'a* b~2 c:AB d*:D /e.f/', $$'it''s' 'b\\c'$$, '']) q;

-- A query that reads the whole index can be cancelled (1.19.0).  The dictionary
-- page stayed locked while the postings of all its words were read, and a buffer
-- lock holds a cancel off: with few words, that is the whole query.  Cancelled at
-- a fifth of its run time, each must stop before three fifths; the best of two
-- tries, for a busy machine.
CREATE TABLE cc (d ftsdoc) WITH (autovacuum_enabled = off);
-- 4.4 million postings: past the 4 million at which they are first sorted, which
-- happened under the lock.  The sort after the walk could always be cancelled.
INSERT INTO cc SELECT (SELECT string_agg('t' || i, ' ') FROM generate_series(1, 200) i)::ftsdoc
  FROM generate_series(1, 22000);
CREATE INDEX cc_fts ON cc USING fts (d);
CREATE TABLE cc_run (q text, try int, ms float8);
CREATE FUNCTION cc_time(q text) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE t timestamptz := clock_timestamp();
BEGIN
  PERFORM fts_count('cc_fts', q::ftsquery);
  RETURN extract(epoch FROM clock_timestamp() - t) * 1000;
END $$;
-- for each try: note the time, run under the timeout, record how long it took
-- (not echoed: the statements contain times)
\o /dev/null
\set ECHO none
SELECT format('SET statement_timeout = %s', ceil(ms / 5)),
       'SELECT set_config(''cc.t0'', clock_timestamp()::text, false)',
       format('SELECT fts_count(''cc_fts'', %L)', q),
       'RESET statement_timeout',
       format('INSERT INTO cc_run SELECT %L, %s, extract(epoch FROM clock_timestamp() - current_setting(''cc.t0'')::timestamptz) * 1000 / %s',
              q, try, ms)
  FROM (SELECT q, least(cc_time(q), cc_time(q)) AS ms FROM unnest(ARRAY['!zzz', 't*']) q) s,
       generate_series(1, 2) try ORDER BY q, try \gexec
\set ECHO all
\o
SELECT q, count(*) AS tries, min(ms) < 0.6 AS stops FROM cc_run GROUP BY q ORDER BY q;

-- a ranked OR of very many words, none of them common, is one window of the index:
-- it stops within it as well (1.20.0)
TRUNCATE cc, cc_run;
DROP INDEX cc_fts;
INSERT INTO cc SELECT (SELECT string_agg('t' || (g * 7 + i * 131) % 3000, ' ') FROM generate_series(1, 30) i)::ftsdoc
  FROM generate_series(1, 15000) g;
CREATE INDEX cc_fts ON cc USING fts (d);
CREATE OR REPLACE FUNCTION cc_time(q text) RETURNS float8 LANGUAGE plpgsql AS $$
DECLARE t timestamptz := clock_timestamp();
BEGIN
  PERFORM count(*) FROM fts_search('cc_fts', q::ftsquery, 10);
  RETURN extract(epoch FROM clock_timestamp() - t) * 1000;
END $$;
SELECT string_agg('t' || i, ' | ') AS many FROM generate_series(0, 2999) i \gset
\o /dev/null
\set ECHO none
SELECT format('SET statement_timeout = %s', ceil(ms / 5)),
       'SELECT set_config(''cc.t0'', clock_timestamp()::text, false)',
       format('SELECT count(*) FROM fts_search(''cc_fts'', %L, 10)', :'many'),
       'RESET statement_timeout',
       format('INSERT INTO cc_run SELECT ''many'', %s, extract(epoch FROM clock_timestamp() - current_setting(''cc.t0'')::timestamptz) * 1000 / %s', try, ms)
  FROM (SELECT least(cc_time(:'many'), cc_time(:'many')) AS ms) s, generate_series(1, 2) try ORDER BY try \gexec
\set ECHO all
\o
SELECT q, count(*) AS tries, min(ms) < 0.6 AS stops FROM cc_run GROUP BY q ORDER BY q;
DROP TABLE cc, cc_run;
DROP FUNCTION cc_time;
