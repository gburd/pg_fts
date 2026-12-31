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
