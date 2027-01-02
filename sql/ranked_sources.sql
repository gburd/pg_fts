-- ranked_sources: d <=> q has the same value wherever the document comes from: several
-- tables, several indexes, or the body of an SQL function.  The reference is one table
-- with one index; the other tables hold the same rows, so the totals of their indexes
-- are its statistics.  'beta' is rarer than 'alpha', so a score without statistics
-- differs from every one of these values.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
SET max_parallel_workers_per_gather = 0;
CREATE TABLE src (id int PRIMARY KEY, tenant int, body text, d ftsdoc);
INSERT INTO src SELECT id, id % 50, body, to_ftsdoc('simple', body) FROM (SELECT g AS id,
    (SELECT string_agg('w' || (1 + (g * 7919 + i * 104729) % 199), ' ') FROM generate_series(1, 5 + (g * 37) % 60) i)
    || CASE WHEN g % 16 = 1 THEN repeat(' alpha', 1 + g % 3) ELSE '' END
    || CASE WHEN g % 80 IN (3, 51) THEN repeat(' beta', 1 + g % 2) ELSE '' END AS body
  FROM generate_series(1, 8000) g) s;
CREATE INDEX src_d ON src USING fts (d);
CREATE TABLE lo AS SELECT * FROM src WHERE id <= 4000;
CREATE TABLE hi AS SELECT * FROM src WHERE id > 4000;
CREATE INDEX ON lo USING fts (d);
CREATE INDEX ON hi USING fts (d);
-- the document has another column number in one of the children
CREATE TABLE kin (id int, tenant int, d ftsdoc);
CREATE TABLE kin1 () INHERITS (kin);
CREATE TABLE kin2 (extra int, d ftsdoc, tenant int, id int);
ALTER TABLE kin2 INHERIT kin;
INSERT INTO kin1 SELECT id, tenant, d FROM lo;
INSERT INTO kin2 (id, tenant, d) SELECT id, tenant, d FROM hi;
CREATE INDEX ON kin1 USING fts (d);
CREATE INDEX ON kin2 USING fts (d);
CREATE TABLE halves AS SELECT id, tenant, d FROM src;
CREATE INDEX ON halves USING fts (d) WHERE tenant < 25;
CREATE INDEX ON halves USING fts (d) WHERE tenant >= 25;
CREATE TABLE txt AS SELECT id, tenant, body FROM src;
CREATE INDEX ON txt USING fts (to_ftsdoc('simple', body));
CREATE VIEW txt_docs AS SELECT id, tenant, to_ftsdoc('simple', body) AS d FROM txt;
VACUUM ANALYZE src, lo, hi, kin1, kin2, halves, txt;

CREATE TABLE ref AS SELECT id, tenant, d <=> 'alpha | beta'::ftsquery AS x FROM src;
SELECT count(DISTINCT x) > 20 AS many_values FROM ref;
CREATE FUNCTION same(what text, q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE n bigint; bad bigint; BEGIN
  EXECUTE format('SELECT count(*), count(*) FILTER (WHERE abs(s.x - ref.x) > 1e-12 OR s.x IS NULL) FROM (%s) s(id, x) JOIN ref USING (id)', q) INTO n, bad;
  RETURN format('%s: %s rows, %s differ', what, n, bad);
END $$;

-- several tables or indexes
SELECT same('union all', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM (SELECT id, d FROM lo UNION ALL SELECT id, d FROM hi) u');
SELECT same('union all in a CTE', 'WITH u AS MATERIALIZED (SELECT id, d FROM lo UNION ALL SELECT id, d FROM hi) SELECT id, d <=> ''alpha | beta''::ftsquery FROM u');
SELECT same('inheritance', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM kin');
SELECT same('two partial indexes', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM halves');
SELECT same('recursive', 'WITH RECURSIVE r(id, d, n) AS (SELECT id, d, 0 FROM src WHERE id < 200 UNION ALL SELECT id, d, n + 1 FROM r WHERE n < 1) SELECT id, d <=> ''alpha | beta''::ftsquery FROM r');
-- the document is computed, or part of a row or a subquery
SELECT same('view that computes it', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM txt_docs');
SELECT same('whole row', 'SELECT (r).id, (r).d <=> ''alpha | beta''::ftsquery FROM (SELECT src AS r FROM src OFFSET 0) s');
SELECT same('scalar subquery', 'SELECT id, (SELECT o.d FROM src o WHERE o.id = src.id) <=> ''alpha | beta''::ftsquery FROM src WHERE id < 200');
CREATE TYPE pair AS (n int, d ftsdoc);
CREATE TABLE comp AS SELECT id, ROW(id, d)::pair AS r FROM src;
CREATE INDEX ON comp USING fts (((r).d));
SELECT same('field of a composite column', 'SELECT id, (r).d <=> ''alpha | beta''::ftsquery FROM comp');
CREATE TABLE vc AS SELECT id, body::varchar AS v FROM src;
CREATE INDEX ON vc USING fts (to_ftsdoc('simple', v));
CREATE VIEW vct AS SELECT id, v::text AS t FROM vc;
SELECT same('varchar through a view', 'SELECT id, to_ftsdoc(''simple'', t) <=> ''alpha | beta''::ftsquery FROM vct');
-- lengths are rounded if any index that a scan can use rounds them, in either order
CREATE TABLE lens AS SELECT id, d FROM src;
CREATE INDEX lens_off ON lens USING fts (d) WITH (doclen_sidecar = off);
CREATE INDEX lens_on ON lens USING fts (d);
SELECT same('exact and rounded lengths', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM lens');
SELECT same('function call syntax', 'SELECT id, fts_distance(d, ''alpha | beta''::ftsquery) FROM src');
-- SQL functions: around a distance, over the rows of one, and one in another
CREATE FUNCTION dist(ftsdoc) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT $1 <=> 'alpha | beta'::ftsquery $$;
CREATE FUNCTION dist2(ftsdoc) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT dist($1) $$;
CREATE FUNCTION rows_of() RETURNS SETOF src LANGUAGE sql STABLE AS $$ SELECT * FROM src $$;
CREATE FUNCTION ranked(q ftsquery) RETURNS TABLE (id int, x float8) LANGUAGE sql STABLE AS $$ SELECT s.id, s.d <=> q FROM rows_of() s $$;
SELECT same('scalar function', 'SELECT id, dist(d) FROM src');
SELECT same('nested function', 'SELECT id, dist2(d) FROM src');
SELECT same('over a function', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM rows_of()');
SELECT same('inside a function', 'SELECT * FROM ranked(''alpha | beta'')');
SELECT same('in a lateral subquery', 'SELECT lo.id, l.x FROM lo, LATERAL (SELECT x FROM ranked(''alpha | beta'') r WHERE r.id = lo.id) l WHERE lo.id < 100');
-- a function that calls itself, in an expression and in FROM
CREATE FUNCTION again(ftsdoc, int) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT 1::float8 $$;
CREATE OR REPLACE FUNCTION again(ftsdoc, int) RETURNS float8 LANGUAGE sql IMMUTABLE AS
  $$ SELECT CASE WHEN $2 <= 0 THEN $1 <=> 'alpha | beta'::ftsquery ELSE again($1, $2 - 1) + again($1, $2 - 1) - again($1, 0) END $$;
SELECT same('recursive function', 'SELECT id, again(d, 0) FROM src WHERE id < 100');
SELECT count(again(d, 2)) FROM src WHERE id < 20;
CREATE FUNCTION rows_again(int) RETURNS TABLE (id int, d ftsdoc) LANGUAGE sql STABLE AS $$ SELECT id, d FROM src $$;
CREATE OR REPLACE FUNCTION rows_again(int) RETURNS TABLE (id int, d ftsdoc) LANGUAGE sql STABLE AS
  $$ SELECT id, d FROM src WHERE id = 1 UNION ALL SELECT id, d FROM rows_again($1 - 1) WHERE $1 > 0 $$;
SELECT count(d <=> 'alpha'::ftsquery) AS recursive_rows FROM rows_again(3);
-- partitions with indexes of their own, and a cached plan for one of them
CREATE TABLE prt (id int, tenant int, d ftsdoc) PARTITION BY RANGE (id);
CREATE TABLE prt1 PARTITION OF prt FOR VALUES FROM (0) TO (4001);
CREATE TABLE prt2 PARTITION OF prt FOR VALUES FROM (4001) TO (9000);
CREATE TABLE prt3 PARTITION OF prt FOR VALUES FROM (9000) TO (9999);
INSERT INTO prt SELECT id, tenant, d FROM src;
CREATE INDEX ON prt1 USING fts (d);
CREATE INDEX prt2_i ON prt2 USING fts (d);
CREATE INDEX ON prt3 USING fts (d);
SELECT same('indexes on the partitions', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM prt');
PREPARE pp AS SELECT round((d <=> 'alpha | beta'::ftsquery)::numeric, 9) AS x FROM prt WHERE id = 17;
EXECUTE pp \gset all_
DROP INDEX prt2_i;
EXECUTE pp \gset without_
CREATE INDEX prt2_i ON prt2 USING fts (d);
EXECUTE pp \gset again_
SELECT :all_x = round(x::numeric, 9) AS all_partitions, :without_x <> :all_x AS without_one, :again_x = :all_x AS again FROM ref WHERE id = 17;
DEALLOCATE pp;
-- only the tables that the planner reads stay locked
BEGIN;
SELECT count(d <=> 'alpha'::ftsquery) FROM prt WHERE id = 17;
SELECT relation::regclass FROM pg_locks WHERE locktype = 'relation' AND pid = pg_backend_pid() AND relation::regclass::text LIKE 'prt%' ORDER BY relation::regclass::text COLLATE "C";
COMMIT;
-- replacing functions evaluates nothing that the planner would not: calls that CASE
-- guards, an unused CTE, and functions that have nothing to do with a distance
CREATE FUNCTION fails(int) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT ('x' <=> 'x'::ftsquery) + $1 $$;
CREATE FUNCTION plus1(int) RETURNS int LANGUAGE sql IMMUTABLE AS $$ SELECT $1 + 1 $$;
SELECT count(CASE WHEN true THEN 1 ELSE fails(1 / 0) END) FROM src WHERE id < 20;
SELECT CASE WHEN false THEN (SELECT fails(1 / 0)) ELSE 7 END AS dead_subquery, CASE WHEN false THEN (SELECT plus1(1 / 0)) ELSE 7 END AS unrelated;
WITH unused AS (SELECT fails(1 / 0), plus1(1 / 0)) SELECT 'ok' AS unused_cte;
-- a guard in the body of a function, whose argument decides
CREATE FUNCTION guarded(ftsdoc, int) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT CASE $2 WHEN 1 THEN $1 <=> 'alpha | beta'::ftsquery WHEN 2 THEN 1 / 0 END $$;
SELECT same('guarded function', 'SELECT id, guarded(d, 1) FROM src');
SELECT same('function in a simple CASE', 'SELECT id, CASE id % 2 WHEN 0 THEN dist(d) ELSE dist(d) + CASE id WHEN 0 THEN 1 ELSE 0 END END FROM src');
-- the same guard, but around the document
CREATE FUNCTION score(txt text, words text DEFAULT '') RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT CASE WHEN words = '' THEN to_ftsdoc('simple', txt) <=> 'alpha | beta'::ftsquery
  ELSE to_ftsdoc('simple', left(txt, words::int)) <=> 'alpha | beta'::ftsquery END $$;
SELECT same('guarded document', 'SELECT id, score(body) FROM txt');
PREPARE sc(text) AS SELECT count(score(body, $1)) AS guarded_by_parameter FROM txt;
EXECUTE sc('');
DEALLOCATE sc;
-- guards around parts of a document that come from elsewhere: a CTE, an argument, a
-- parameter, a column of a view that nobody reads
WITH p AS (SELECT 0 AS n) SELECT count(CASE WHEN p.n > 0 THEN to_ftsdoc('simple', left(body, 1000 / p.n)) <=> 'alpha'::ftsquery END) AS guarded_cte FROM txt, p;
CREATE FUNCTION hit(txt text, words text) RETURNS boolean LANGUAGE sql IMMUTABLE AS $$ SELECT words = '' OR (to_ftsdoc('simple', left(txt, words::int)) <=> 'alpha'::ftsquery) < 1 $$;
SELECT count(*) AS guarded_or FROM txt WHERE hit(body, '');
PREPARE gp(int) AS SELECT count(CASE WHEN $1 = 0 THEN d <=> 'alpha'::ftsquery WHEN 1 / 0 > 0 THEN 1 END) AS guarded_arm FROM src;
EXECUTE gp(0);
DEALLOCATE gp;
CREATE VIEW guarded_column AS SELECT id, CASE WHEN 1 / 0 > 0 THEN d <=> 'alpha'::ftsquery END AS r FROM src;
SELECT count(id) AS guarded_column FROM guarded_column;
-- a query that costs a lot to compute, but is a constant
CREATE FUNCTION mq(text) RETURNS ftsquery LANGUAGE plpgsql IMMUTABLE AS $$ BEGIN RETURN to_ftsquery('simple', $1); END $$;
CREATE FUNCTION safe(ftsdoc, ftsquery) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT CASE WHEN $2 IS NULL THEN 0 ELSE $1 <=> $2 END $$;
SELECT same('constant argument', 'SELECT id, safe(d, mq(''alpha | beta'')) FROM src');
CREATE DOMAIN dd AS ftsdoc;
SELECT same('domain', 'SELECT id, d::dd <=> ''alpha | beta''::ftsquery FROM src');
-- a function that is not valid any more, where the planner does not look
CREATE TABLE gone (d ftsdoc);
CREATE FUNCTION broken() RETURNS SETOF gone LANGUAGE sql STABLE AS $$ SELECT * FROM gone $$;
DROP TABLE gone CASCADE;
CREATE TABLE gone (d ftsdoc);
CREATE FUNCTION broken() RETURNS TABLE (d ftsdoc) LANGUAGE sql STABLE AS $$ SELECT d FROM gone $$;
DROP TABLE gone;
WITH unused AS (SELECT * FROM broken()) SELECT count(d <=> 'alpha'::ftsquery) AS broken_but_unused FROM src;
-- nor does it look at a column of a view that is not used
CREATE VIEW unused_column AS SELECT id, d, (SELECT count(*) FROM broken()) AS n FROM src;
SELECT count(d <=> 'alpha'::ftsquery) AS broken_but_unused FROM unused_column;
CREATE VIEW unused_distance AS SELECT id, (SELECT min(b.d <=> 'alpha'::ftsquery) FROM broken() b) AS r FROM src;
SELECT count(id) AS broken_but_unused FROM unused_distance;
DROP VIEW unused_distance;
\c -
WITH unused AS (SELECT * FROM broken()) SELECT count(d <=> to_ftsquery('simple', 'alpha')) AS broken_but_unused FROM src;
DROP VIEW unused_column;
DROP FUNCTION broken();
-- a function that is planned while a parallel query runs gives every process one value
CREATE FUNCTION dist_of(i int) RETURNS float8 LANGUAGE plpgsql STABLE PARALLEL SAFE AS $$ BEGIN RETURN (SELECT dist(d) FROM src WHERE id = i); END $$;
ALTER FUNCTION dist(ftsdoc) PARALLEL SAFE;
CREATE TABLE many AS SELECT g AS id FROM generate_series(1, 20000) g;
ALTER TABLE many SET (parallel_workers = 2);
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
CREATE TABLE parallel_values AS SELECT dist_of(17) AS x FROM many;
RESET min_parallel_table_scan_size;
RESET parallel_tuple_cost;
RESET parallel_setup_cost;
SET max_parallel_workers_per_gather = 0;
SELECT count(DISTINCT v.x) AS parallel_values, bool_and(abs(v.x - ref.x) < 1e-12) AS right_value FROM parallel_values v, ref WHERE ref.id = 17;
DROP TABLE many, parallel_values;
-- an argument that the body uses twice is not evaluated twice
CREATE SEQUENCE calls;
CREATE FUNCTION doc_twice(ftsdoc, int) RETURNS float8 LANGUAGE sql VOLATILE AS $$ SELECT ($1 <=> 'alpha'::ftsquery) + $2 - $2 $$;
SELECT count(doc_twice(d, nextval('calls')::int)) FROM src WHERE id <= 10;
SELECT last_value AS evaluated_once FROM calls;
DROP SEQUENCE calls;

-- the order that a plan with a sort gives, for one tenant
CREATE FUNCTION top(tab text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE got int[]; want int[]; BEGIN
  EXECUTE format('SELECT array_agg(id) FROM (SELECT id FROM %s t WHERE tenant = 33 AND d @@@ ''alpha | beta''::ftsquery ORDER BY d <=> ''alpha | beta''::ftsquery, id LIMIT 6) s', tab) INTO got;
  SELECT array_agg(id) INTO want FROM (SELECT src.id FROM src JOIN ref USING (id) WHERE src.tenant = 33 AND d @@@ 'alpha | beta'::ftsquery ORDER BY x, src.id LIMIT 6) s;
  RETURN got = want;
END $$;
SELECT top('src') AS one, top('(SELECT * FROM lo UNION ALL SELECT * FROM hi)') AS union_all, top('kin') AS inheritance,
       top('halves') AS partial, top('txt_docs') AS computed, top('rows_of()') AS function;

-- a cached plan follows a function that is replaced, and an index that comes or goes
PREPARE pf AS SELECT count(*) FROM src WHERE dist(d) < 0.3;
CREATE TEMP TABLE counts (n int, c bigint);
INSERT INTO counts SELECT 1, count(*) FROM ref WHERE x < 0.3;
EXECUTE pf \gset one_
CREATE OR REPLACE FUNCTION dist(ftsdoc) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT 1::float8 $$;
EXECUTE pf \gset two_
CREATE OR REPLACE FUNCTION dist(ftsdoc) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT $1 <=> 'alpha | beta'::ftsquery $$;
DROP INDEX src_d;
EXECUTE pf \gset three_
CREATE INDEX src_d ON src USING fts (d);
EXECUTE pf \gset four_
SELECT :one_count = c AS bound, :two_count = 0 AS replaced, :three_count = 0 AS without_index, :four_count = c AS bound_again FROM counts;

-- of two indexes the newer one: the older one still counts the deleted rows
CREATE TABLE twice WITH (autovacuum_enabled = off) AS SELECT id, d FROM src;
INSERT INTO twice SELECT 100000 + g, to_ftsdoc('simple', 'alpha ' || repeat('y ', 200)) FROM generate_series(1, 4000) g;
CREATE INDEX twice_old ON twice USING fts (d);
DELETE FROM twice WHERE id > 100000;
VACUUM (INDEX_CLEANUP OFF) twice;
CREATE INDEX twice_new ON twice USING fts (d);
SELECT same('two indexes', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM twice');
DROP TABLE twice;

-- a column that a query does not use is not looked at, but every arm of a set
-- operation is, and so is a column that another one of the query refers to
CREATE FUNCTION from_lo() RETURNS TABLE (id int, x float8) LANGUAGE sql STABLE AS $$ SELECT id, d <=> 'alpha | beta'::ftsquery FROM lo $$;
CREATE VIEW two AS SELECT id, d <=> 'alpha | beta'::ftsquery AS x, dist(d) AS y, (SELECT min(f.x) FROM from_lo() f WHERE f.id = src.id) AS z FROM src;
BEGIN;
SELECT count(id) FROM two;
SELECT count(id) FROM (SELECT id, z FROM (SELECT * FROM two) a) b;
SELECT count(*) AS locks_on_lo FROM pg_locks WHERE relation = 'lo'::regclass;
COMMIT;
SELECT count(*) FILTER (WHERE x < 0.3) = c AS x, count(*) FILTER (WHERE y < 0.3) = c AS y FROM two, counts GROUP BY c;
SELECT count(*) FILTER (WHERE x < 0.3) = 2 * c AS union_all FROM (SELECT x FROM two UNION ALL SELECT y FROM two) u, counts GROUP BY c;
SELECT count(*) FILTER (WHERE (t).x < 0.3) = c AS whole_row FROM (SELECT t FROM two t) s, counts GROUP BY c;
SELECT count(*) FILTER (WHERE j.y < 0.3) = count(*) FILTER (WHERE r.x < 0.3) AS through_join, count(*) FILTER (WHERE r.x < 0.3) > 0 AS not_empty
  FROM (two a JOIN hi b USING (id)) j JOIN ref r USING (id);
SELECT (SELECT count(*) FROM hi WHERE (SELECT min(x) FROM two WHERE two.id = hi.id) < 0.3) =
  (SELECT count(*) FROM hi JOIN ref USING (id) WHERE x < 0.3) AS inner_level;
DROP VIEW two;
DROP FUNCTION from_lo();

-- what is evaluated or parsed before planning leaves lock_timeout as it was
CREATE FUNCTION norm(text) RETURNS text LANGUAGE plpgsql IMMUTABLE SET lock_timeout = '5s' AS
  $$ BEGIN IF $1 = '' THEN RAISE EXCEPTION 'empty text'; END IF; RETURN lower($1); END $$;
SELECT to_ftsdoc('simple', 'Alpha' || norm('')) <=> 'alpha'::ftsquery FROM src WHERE id = 1;
SHOW lock_timeout;
DROP FUNCTION norm(text);

-- a function is replaced by its body only for a role that may call it, and the
-- body reads tables with the rights of that role
CREATE ROLE regress_fts_caller;
REVOKE EXECUTE ON FUNCTION dist(ftsdoc) FROM PUBLIC;
GRANT SELECT ON hi TO regress_fts_caller;
SET ROLE regress_fts_caller;
SELECT count(dist(d)) FROM hi;
SELECT count(*) FROM rows_of() WHERE (d <=> 'alpha'::ftsquery) < 0.5;
RESET ROLE;
REVOKE ALL ON hi FROM regress_fts_caller;
DROP ROLE regress_fts_caller;

-- the same values in a session's first query, whose planning loads the library
CREATE TABLE firsts (what text, n int, v text);
\c -
INSERT INTO firsts SELECT 'join', 1, (SELECT string_agg(round((a.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 9) || ' ' || round((b.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 9), ',' ORDER BY a.id)
  FROM src a JOIN lo b USING (id) WHERE a.id < 100 AND (a.d <=> to_ftsquery('simple', 'alpha | beta')) < 0.5);
INSERT INTO firsts SELECT 'join', 2, (SELECT string_agg(round((a.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 9) || ' ' || round((b.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 9), ',' ORDER BY a.id)
  FROM src a JOIN lo b USING (id) WHERE a.id < 100 AND (a.d <=> to_ftsquery('simple', 'alpha | beta')) < 0.5);
\c -
INSERT INTO firsts SELECT 'concatenation', 1, (SELECT count(*) FROM src WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 0.3) || ':' || (SELECT count(*) FROM lo WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 0.3);
INSERT INTO firsts SELECT 'concatenation', 2, (SELECT count(*) FROM src WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 0.3) || ':' || (SELECT count(*) FROM lo WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 0.3);
-- a parameter of the statement is not one of a function in it
CREATE FUNCTION lend(ftsdoc, float8) RETURNS float8 LANGUAGE sql IMMUTABLE AS $$ SELECT ($1 <=> to_ftsquery('simple', 'alpha | beta')) + $2 $$;
\c -
PREPARE pl(float8, float8) AS SELECT count(*) AS n, count(*) FILTER (WHERE s.x > 999) AS right_argument FROM lo o JOIN (SELECT id, lend(d, 1000) AS x FROM lo OFFSET 0) s USING (id)
  WHERE (o.d <=> to_ftsquery('simple', 'alpha | beta')) < 2 AND $1 < $2;
EXECUTE pl(1, 5);
DEALLOCATE pl;
-- a conflict target that is a function around the distance
CREATE TABLE target (id int, d ftsdoc);
CREATE FUNCTION dist3(ftsdoc) RETURNS float8 LANGUAGE sql IMMUTABLE RETURN $1 <=> 'alpha | beta'::ftsquery;
CREATE UNIQUE INDEX ON target (dist3(d));
CREATE INDEX ON target USING fts (d);
\c -
INSERT INTO target SELECT 1, d FROM src WHERE id = 17 ON CONFLICT (dist3(d)) DO NOTHING;
SELECT count(*) AS conflict_target FROM target;
DROP TABLE target;
\c -
BEGIN;
MERGE INTO lo USING ref ON lo.id = ref.id AND (lo.d <=> to_ftsquery('simple', 'alpha | beta')) < 0.3 WHEN MATCHED THEN DELETE;
CREATE TEMP TABLE left_over ON COMMIT DROP AS SELECT count(*) AS n FROM lo;
ROLLBACK;
-- a first statement that is a set operation: the planner is working on its arms
CREATE VIEW arm AS SELECT id, d <=> 'alpha | beta'::ftsquery AS x FROM src;
\c -
INSERT INTO firsts SELECT 'set operation', 1, (SELECT string_agg(id || ' ' || round(x::numeric, 9), ',' ORDER BY id, x) FROM (SELECT id, x FROM arm WHERE id < 20 UNION SELECT id, 0 FROM hi WHERE id < 4010) u);
INSERT INTO firsts SELECT 'set operation', 2, (SELECT string_agg(id || ' ' || round(x::numeric, 9), ',' ORDER BY id, x) FROM (SELECT id, x FROM arm WHERE id < 20 UNION SELECT id, 0 FROM hi WHERE id < 4010) u);
\c -
SELECT id, x < 1 AS ok FROM arm WHERE id = 17 UNION SELECT id, true FROM hi WHERE id = 4001 ORDER BY id;
\c -
SELECT count(*) FROM (SELECT id, x FROM (SELECT id, x FROM (SELECT id, x FROM arm OFFSET 0) a UNION ALL SELECT id, x FROM (SELECT id, x FROM arm OFFSET 0) b) q WHERE id < 50 EXCEPT SELECT id, d <=> 'alpha | beta'::ftsquery FROM hi) u;
DROP VIEW arm;
-- and keeps all conditions of an arm
\c -
SELECT count(*) AS first FROM (SELECT id FROM src WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 2 AND id < 120 UNION SELECT id FROM hi WHERE id < 4006) u;
SELECT count(*) AS second FROM (SELECT id FROM src WHERE (d <=> to_ftsquery('simple', 'alpha | beta')) < 2 AND id < 120 UNION SELECT id FROM hi WHERE id < 4006) u;
SELECT a.what, a.v = b.v AS first_is_like_second, a.v ~ '[1-9]' AS not_empty FROM firsts a JOIN firsts b USING (what) WHERE a.n = 1 AND b.n = 2 ORDER BY what;
DROP TABLE firsts, src, lo, hi, kin, halves, txt, ref, comp, vc, lens, prt CASCADE;
DROP TYPE pair;
DROP FUNCTION same(text, text), top(text), dist(ftsdoc), dist2(ftsdoc), again(ftsdoc, int), fails(int), plus1(int), doc_twice(ftsdoc, int), guarded(ftsdoc, int), lend(ftsdoc, float8), dist3(ftsdoc), score(text, text), mq(text), safe(ftsdoc, ftsquery), hit(text, text), rows_again(int), dist_of(int);
DROP DOMAIN dd;
