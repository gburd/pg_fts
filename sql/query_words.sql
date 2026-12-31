-- A query word stands for the terms the document analyzer makes of it (1.18.8).
\set VERBOSITY terse

-- words that give several terms, addresses, and words joined by - . /
CREATE TABLE qw (t text);
INSERT INTO qw VALUES ('joe@example.com'), ('http://example.com/a/b.html'), ('https://example.com'),
  ('pkg-config'), ('state-of-the-art'), ('foo' || U&'\2014' || 'bar'), ('foo/bar'), ('python3.14'), ('x-ray tube'),
  ('user@host'), ('the-end'), (U&'\00C9COLE'), ('quick');
-- (how the words that are not ASCII are split and folded depends on the locale)
SELECT t, to_ftsquery('english', t) AS configured, to_ftsquery(t) AS plain FROM qw
 WHERE octet_length(t) = length(t) ORDER BY t COLLATE "C";
-- every one of them finds itself, with and without a configuration, and as a phrase
SELECT t, to_ftsdoc('english', 'see ' || t || ' now') @@@ to_ftsquery('english', t) AS english,
       to_ftsdoc('simple', 'see ' || t || ' now') @@@ to_ftsquery('simple', t) AS simple,
       to_ftsdoc('see ' || t || ' now') @@@ to_ftsquery(t) AS plain,
       to_ftsdoc('english', 'see ' || t || ' now') @@@ to_ftsquery('english', '"see ' || t || ' now"') AS phrase
  FROM qw WHERE t !~ '//' OR t ~ 'https' ORDER BY t COLLATE "C";
-- an address still matches a document that has its parts as words
SELECT to_ftsdoc('english', 'joe at example.com') @@@ to_ftsquery('english', 'joe@example.com') AS parts,
       to_ftsdoc('english', 'joe alone') @@@ to_ftsquery('english', 'joe@example.com') AS one_part;
-- a leading / still opens a regex, so a path has to be quoted
SELECT to_ftsquery('english', '/etc/passwd') AS bare, to_ftsquery('english', $$'/etc/passwd'$$) AS quoted,
       to_ftsdoc('english', 'cat /etc/passwd') @@@ to_ftsquery('english', $$'/etc/passwd'$$) AS found;
-- negation excludes only a document that has the whole word
SELECT d, to_ftsdoc(d) @@@ '!pkg-config'::ftsquery AS plain,
       to_ftsdoc('english', d) @@@ to_ftsquery('english', '!pkg-config') AS english
  FROM unnest(ARRAY['pkg-config', 'pkg only', 'other']) d;
-- ... also when the lexer sees several words, up to white space, query syntax or a weight
SELECT q, to_ftsquery('english', q) AS english, to_ftsquery(q) AS plain,
       to_ftsdoc('english', 'meeting at noon') @@@ to_ftsquery('english', 'meeting ' || q) AS without,
       to_ftsdoc('english', 'meeting ' || substr(q, 2)) @@@ to_ftsquery('english', 'meeting ' || q) AS with
  FROM unnest(ARRAY['-10:30', '-std::vector', '-k1=v1', '-c++11', $$-o'brien$$, '-10:30*', '-x.com:8080', '-foo:A', '-foo;bar baz']) q;
SELECT q, to_ftsquery('english', q) AS parsed
  FROM unnest(ARRAY['-x1|y1', '-x1&y1', '-x1=-5', '-x1="y1 z1"', '-x1:or:y1', '10:30', 'not 10:30', '!!10:30', '"see 10:30"']) q;
-- without a configuration a quoted literal is one term, so printed queries reload
SELECT q::text AS printed, q::text::ftsquery::text = q::text AS reloads
  FROM unnest(ARRAY[to_ftsquery('english', 'pkg-config'), $$'a-b' <-> c-d$$::ftsquery]) q;
-- a phrase agrees with phraseto_tsquery(), stopwords and word parts included
WITH p(t) AS (VALUES ('x-ray tube'), ('the x-ray tube'), ('tool x-ray'), ('see joe@example.com now'),
  ('state-of-the-art tool'), ('a the-end b'), ('pkg-config'), ('a pkg-config b'), ('x ray tube'), ('joe example.com now'),
  ('a foo/bar b'), ('the tool of the trade'))
SELECT count(*) AS pairs,
       count(*) FILTER (WHERE (to_tsvector('english', d.t) @@ phraseto_tsquery('english', q.t)) IS DISTINCT FROM
         (to_ftsdoc('english', d.t) @@@ to_ftsquery('english', '"' || q.t || '"'))) AS disagree
  FROM p d, p q;
-- ... and operators, which are punctuation there; a sign belongs to its number
WITH p(t) AS (VALUES ('covid -19'), ('covid-19'), ('covid 19'), ('due 2024-02-01'), ('due 2024 02 01'), ('AT&T bill'), ('at & t bill'),
  ('salt | pepper'), ('salt, pepper'), ('stop! now'), ('stop (now)'), ('stop now'), ('size < 5'), ('size 5'), ('size +5'), ('salt !pepper - now'))
SELECT count(*) AS pairs, count(*) FILTER (WHERE to_tsvector('english', d.t) @@ phraseto_tsquery('english', q.t)) AS matches,
       count(*) FILTER (WHERE (to_tsvector('english', d.t) @@ phraseto_tsquery('english', q.t)) IS DISTINCT FROM
         (to_ftsdoc('english', d.t) @@@ to_ftsquery('english', '"' || q.t || '"'))) AS disagree
  FROM p d, p q;
SELECT q, to_ftsquery('english', q) AS english, to_ftsquery(q) AS plain
  FROM unnest(ARRAY['"covid -19"', '"covid -1*"', '"size +5"', '"size +5*"', '"a1 & (b1 | !c1), <d1"', '"x1 <2> y1" -z1',
                    $$"x1 & 'y-z' /^b/ c*"$$]) q;
SELECT to_ftsquery('english', '"&"');
-- p/N and NEAR reach across a word of several terms; '_' joins a word; a weight
-- must end it
SELECT q, to_ftsquery('english', q) AS parsed, to_ftsdoc('english', d) @@@ to_ftsquery('english', q) AS matches FROM (VALUES
  ('NEAR(alpha pkg-config, 1)', 'alpha pkg-config tool'), ('alpha p/1 pkg-config', 'alpha one pkg-config tool'),
  ('vacuum -pg_class', 'vacuum speed'), ('vacuum -pg_class', 'vacuum pg_class'), ('"pg_class size"', 'the pg_class size'),
  ('joe_smith@example.com', 'mail joe_smith@example.com now'), ('error:dead', 'an error:dead line'),
  ('dead:A', 'dead'), ('pg_cl*', 'pg_class')) v(q, d);
-- ... in every position: such a word reaches as far as a word of one term (alpha, beta
-- and gamma are single terms).  The arms of an OR all get the reach of the widest one, so
-- the last three, which have an OR or an address, can differ from the one-term answer
SELECT q, to_ftsdoc('english', d) @@@ to_ftsquery('english', q) AS matches,
       to_ftsdoc('english', regexp_replace(d, w, 'zeta', 'g')) @@@ to_ftsquery('english', regexp_replace(q, w, 'zeta', 'g')) AS as_one_term
  FROM (VALUES ('NEAR(alpha beta pkg-config, 2)', 'alpha beta pkg-config'), ('NEAR(alpha pkg-config beta, 2)', 'alpha pkg-config beta'),
  ('alpha p/2 "beta pkg-config"', 'alpha beta pkg-config'), ('alpha p/1 "beta pkg-config"', 'alpha beta pkg-config'),
  ('sign-up p/1 beta', 'sign-up beta'), ('sign-up w/1 beta', 'sign-up beta'), ('(alpha p/1 sign-up) <-> beta', 'alpha sign-up beta'),
  ('alpha p/1 (pkg-config | gamma)', 'alpha pkg-config'), ('alpha p/1 (pkg-config | gamma)', 'alpha x y gamma'),
  ('alpha p/1 joe@example.com', 'alpha x joe@example.com')) v(q, d),
  (VALUES ('pkg-config|sign-up|joe@example.com')) r(w);
-- no operand is written twice, because BM25 would count it twice
SELECT to_ftsquery('english', 'alpha p/1 (pkg-config | gamma)') AS once;
-- the parts of a prefix or fuzzy word stay together too, and any run of '_' joins
SELECT q, to_ftsquery('english', q) AS parsed, to_ftsdoc('english', d, 'A') @@@ to_ftsquery('english', q) AS matches FROM (VALUES
  ('pg_class:A*', 'pg_class'), ('pg_class:*A', 'pg_class'), ('vacuum -pg_cl*', 'vacuum speed'), ('vacuum -pg_cl*', 'vacuum pg_class'),
  ('vacuum -pg_class~1', 'vacuum speed'), ('vacuum -pg_class~1', 'vacuum pg_clasz'), ('"pg_cl* size"', 'pg_class size'),
  ('"pg_cl* size"', 'pg x class size'), ('vacuum -foo__bar', 'vacuum speed'), ('vacuum -foo__bar', 'vacuum foo__bar'),
  ('status:bad-request', 'status of my request'), ('status:bad_request', 'status request'), ('cc:bad@example.com', 'cc example.com')) v(q, d);
SELECT to_ftsquery('vacuum -foo_ba*') AS plain_prefix, to_ftsquery('vacuum -foo_bar~1') AS plain_fuzzy;
-- a very long query is rewritten without recursion
SELECT length(to_ftsquery('english', repeat('quick ', 60000) || 'the x-ray')::text) AS long_query;

-- index and operator agree, with positions and without
CREATE TABLE qw_t AS SELECT row_number() OVER () AS id, 'see ' || t || ' now' AS body FROM qw;
INSERT INTO qw_t SELECT g, 'filler' || g FROM generate_series(100, 2000) g;
CREATE INDEX qw_on ON qw_t USING fts (to_ftsdoc('english', body)) WITH (positions = on);
CREATE INDEX qw_off ON qw_t USING fts (to_ftsdoc('english', body));
SELECT q, fts_count('qw_on', to_ftsquery('english', q)) AS pos_on, fts_count('qw_off', to_ftsquery('english', q)) AS pos_off,
       (SELECT count(*) FROM qw_t WHERE fts_match(to_ftsdoc('english', body), to_ftsquery('english', q))) AS rows
  FROM unnest(ARRAY['"see pkg-config now"', 'pkg-config', '!see | x-ray', '"x-ray tube"', 'x-ray w/2 now', 'joe@example.com']) q;
DROP TABLE qw, qw_t;

-- tsquery casts: AND inside a phrase means the same position
SELECT q::ftsquery AS converted, q::ftsquery::text::ftsquery::text = q::ftsquery::text AS reloads
  FROM unnest(ARRAY['a <-> b', 'a <-> (b | c)', 'a <-> (b & c)', '!(a <-> b)', '!a & b']::tsquery[]) q;
SELECT v @@ q AS core, to_ftsdoc(v) @@@ q::ftsquery AS converted
  FROM (VALUES ('a:1 b:2 c:2'::tsvector, 'a <-> (b & c)'::tsquery), ('a:1 b:2 c:3', 'a <-> (b & c)')) x(v, q);
SELECT 'a <-> !b'::tsquery::ftsquery;
SELECT '!a <-> b'::tsquery::ftsquery;
SELECT 'a <-> (b & (c <-> d))'::tsquery::ftsquery;

-- In a UTF-8 database with the C locale the dictionaries fold ASCII letters only.
-- The query must fold as the documents did.
SELECT current_database() AS db \gset
SET client_min_messages = warning;
DROP DATABASE IF EXISTS regress_fts_clocale;
RESET client_min_messages;
CREATE DATABASE regress_fts_clocale TEMPLATE template0 ENCODING 'UTF8' LOCALE_PROVIDER libc LOCALE 'C';
\c regress_fts_clocale
SET client_encoding = 'UTF8';
CREATE EXTENSION pg_fts;
SELECT to_ftsdoc('simple', w) @@@ to_ftsquery('simple', w) AS configured,
       to_ftsdoc('simple', w) @@@ to_ftsquery('simple', left(w, 3) || '*') AS prefix,
       to_ftsdoc(w) @@@ to_ftsquery(w) AS plain,
       fts_highlight('l' || w || ' ' || w, to_ftsquery('simple', w)) = 'l' || w || ' <b>' || w || '</b>' AS highlighted
  FROM (SELECT U&'\00C9COLE' AS w) s;
\c :db
DROP DATABASE regress_fts_clocale;
