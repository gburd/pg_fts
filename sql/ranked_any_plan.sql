-- ranked_any_plan: ORDER BY d <=> q ranks with the index's statistics whatever
-- plan runs it, and no plan shape crashes.  The reference is the forced ordering
-- scan.  'beta' is rarer than 'alpha', so a score without corpus statistics
-- gives a visibly different order.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
SET max_parallel_workers_per_gather = 0;
CREATE TABLE ap (id int PRIMARY KEY, tenant int, body text, qcol ftsquery);
INSERT INTO ap
SELECT g, g % 50,
       (SELECT string_agg('w' || (1 + (g * 7919 + i * 104729) % 199), ' ')
          FROM generate_series(1, 5 + (g * 37) % 60) i)
       || CASE WHEN g % 16 = 1 THEN repeat(' alpha', 1 + g % 3) ELSE '' END
       || CASE WHEN g % 80 IN (3, 51) THEN repeat(' beta', 1 + g % 2) ELSE '' END,
       to_ftsquery('simple', CASE WHEN g % 2 = 0 THEN 'alpha' ELSE 'beta' END)
FROM generate_series(1, 20000) g;
CREATE INDEX ap_fts ON ap USING fts (to_ftsdoc('simple', body));
CREATE INDEX ap_tenant ON ap (tenant);
VACUUM ANALYZE ap;
CREATE VIEW ranked AS
  SELECT id, tenant, to_ftsdoc('simple', body) AS d FROM ap;

-- ids in ranked order, for a condition, an extra sort key and a direction
CREATE FUNCTION ids(cond text, tail text) RETURNS int[] LANGUAGE plpgsql AS $$
DECLARE r int[]; BEGIN
  EXECUTE format($q$SELECT array_agg(id) FROM (SELECT id FROM ap
    WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta') AND %s
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') %s) s$q$, cond, tail) INTO r;
  RETURN r;
END $$;

-- reference: each row's distance as the ordering scan computes it.  Rows with
-- equal distances may come in any order, so orders are compared by distance.
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off;
CREATE TEMP TABLE ref AS SELECT id, tenant, dist, row_number() OVER () AS n FROM
  (SELECT id, tenant, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS dist FROM ap
    WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta')) s;
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort;
SELECT count(*) AS rows, count(DISTINCT dist) > 10 AS many_distances FROM ref;
-- are these ids the best rows of the reference (of one tenant), in order?
CREATE FUNCTION best(got int[], only_tenant int DEFAULT NULL) RETURNS boolean LANGUAGE sql AS $$
  SELECT (SELECT array_agg(r.dist ORDER BY g.n) FROM unnest(got) WITH ORDINALITY g(id, n) JOIN ref r USING (id))
       = (SELECT array_agg(dist ORDER BY dist) FROM (SELECT dist FROM ref
            WHERE only_tenant IS NULL OR tenant = only_tenant ORDER BY dist LIMIT cardinality(got)) s)
$$;

-- every other plan gives the same order
SET enable_indexscan = off;
SELECT best(ids('true', '')) AS bitmap_sort, best(ids('tenant = 33', 'LIMIT 10'), 33) AS bitmap_and;
SET enable_bitmapscan = off;
SELECT best(ids('true', '')) AS seqscan_sort;
RESET enable_indexscan; RESET enable_bitmapscan;
SELECT best(ids('true', ', id LIMIT 5000')) AS second_key, best(ids('tenant = 33', 'LIMIT 10'), 33) AS default_filtered;
SELECT dist = (SELECT max(dist) FROM ref) AS desc_starts_last FROM ref
 WHERE id = (SELECT (ids('true', 'DESC LIMIT 1'))[1]);

-- through a view and a CTE
SELECT best(array_agg(id)) AS via_view FROM
  (SELECT id FROM ranked WHERE d @@@ to_ftsquery('simple', 'alpha | beta')
    ORDER BY d <=> to_ftsquery('simple', 'alpha | beta'), id LIMIT 10) s;
WITH m AS MATERIALIZED (SELECT id, d FROM ranked WHERE d @@@ to_ftsquery('simple', 'alpha | beta'))
SELECT best(array_agg(id)) AS via_cte FROM
  (SELECT id FROM m ORDER BY d <=> to_ftsquery('simple', 'alpha | beta'), id LIMIT 10) s;

-- above a join, with row locks, and for a prefix query
CREATE TABLE names (tenant int, name text);
INSERT INTO names SELECT g, 'tenant ' || g FROM generate_series(1, 40) g;
SELECT best(array_agg(id)) AS above_join FROM
  (SELECT ap.id FROM ap LEFT JOIN names USING (tenant)
    WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'), id LIMIT 10) s;
SELECT best(array_agg(id)) AS row_locks FROM
  (SELECT id FROM ap WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') LIMIT 10 FOR UPDATE) s;

-- a prefix query is scored by another path in the scan: same distances
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off;
CREATE TEMP TABLE pre AS SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alph* | beta') AS dist FROM ap
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alph* | beta')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alph* | beta');
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort;
SET enable_indexscan = off;
SELECT count(*) AS rows, count(*) FILTER (WHERE abs(p.dist - s.dist) > 1e-12) AS prefix_differs FROM pre p JOIN
  (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alph* | beta') AS dist FROM ap
    WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alph* | beta')) s USING (id);
RESET enable_indexscan;

-- the ORDER BY query comes from a column or a subquery (both crashed the server)
SELECT count(*) AS by_column FROM (SELECT id FROM ap
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'beta')
  ORDER BY to_ftsdoc('simple', body) <=> qcol) s;
CREATE TABLE saved (id int, q ftsquery);
INSERT INTO saved VALUES (1, to_ftsquery('simple', 'alpha | beta'));
SELECT count(*) AS rows, best(array_agg(id)) AS by_subquery FROM (SELECT id FROM ap
  WHERE to_ftsdoc('simple', body) @@@ (SELECT q FROM saved WHERE id = 1)
  ORDER BY to_ftsdoc('simple', body) <=> (SELECT q FROM saved WHERE id = 1) OFFSET 0) s;

-- a scroll cursor goes back to the row it came from
SET cursor_tuple_fraction = 1;
BEGIN;
DECLARE c SCROLL CURSOR FOR SELECT (SELECT dist FROM ref WHERE ref.id = ap.id) = (SELECT dist FROM ref WHERE n = 2) AS second FROM ap
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta');
MOVE 3 FROM c;
FETCH BACKWARD 1 FROM c;
COMMIT;
RESET cursor_tuple_fraction;

-- two <=> keys: rows with 'w7' first among equal 'gamma' scores
CREATE TABLE two (id int PRIMARY KEY, body text);
INSERT INTO two SELECT g, 'gamma ' || CASE WHEN g % 7 = 0 THEN 'w7 x' ELSE 'x x' END FROM generate_series(1, 300) g;
INSERT INTO two SELECT 1000 + g, 'zz yy' FROM generate_series(1, 5000) g;
CREATE INDEX two_fts ON two USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE two;
SELECT bool_and(id % 7 = 0) AS second_distance_key FROM (SELECT id FROM two
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'gamma')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'gamma'),
           to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'w7') LIMIT 40) s;

-- the selected distance is the one the rows are ordered by
SELECT count(*) = count(DISTINCT dist) AS distinct_is_distinct, bool_and(dist >= prev) AS ascending FROM
  (SELECT dist, lag(dist, 1, 0::float8) OVER () AS prev FROM
    (SELECT DISTINCT to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha') AS dist FROM ap
      WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha') ORDER BY 1 LIMIT 20) s) t;

-- a function that runs its own ranked query does not disturb the outer order
CREATE FUNCTION other_rank(i int) RETURNS boolean LANGUAGE plpgsql STABLE AS $$
DECLARE r int; BEGIN
  SELECT id INTO r FROM two WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'gamma')
   ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'gamma') LIMIT 1;
  RETURN true;
END $$;
SELECT best(ids('other_rank(id)', ', id LIMIT 20')) AS nested_ranked_query;

-- count(*) must not skip what the executor would have done
SELECT count(*) AS tablesample_zero FROM ap TABLESAMPLE SYSTEM (0)
 WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha');

-- every place a statement can compute the distance gives the same value.  The
-- rows have different distances, and d is what an ordering scan would report.
CREATE TABLE ev (id int PRIMARY KEY, d ftsdoc, score float8) WITH (fillfactor = 40, autovacuum_enabled = off);
INSERT INTO ev SELECT id, to_ftsdoc('simple', body), 0 FROM ap WHERE id <= 4000;
CREATE INDEX ev_fts ON ev USING fts (d);
VACUUM ANALYZE ev;
CREATE TEMP TABLE pick AS SELECT DISTINCT ON (dist) id, dist FROM
  (SELECT id, d <=> 'alpha | beta'::ftsquery AS dist FROM ev WHERE d @@@ 'alpha | beta'::ftsquery) s ORDER BY dist, id;
SELECT count(*) > 10 AS enough FROM pick;
CREATE FUNCTION same(what text, q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text; BEGIN
  EXECUTE format('SELECT CASE WHEN count(*) = (SELECT count(*) FROM pick) AND bool_and(p.dist = x.v) THEN ''same'' ELSE ''DIFFERENT'' END FROM (%s) x(id, v) JOIN pick p USING (id)', q) INTO r;
  RETURN what || ': ' || r;
END $$;
SELECT same('correlated subquery', 'SELECT id, (SELECT ev.d <=> ''alpha | beta''::ftsquery) FROM ev WHERE id IN (SELECT id FROM pick)');
SELECT same('correlated aggregate', 'SELECT id, (SELECT min(ev.d <=> q) FROM unnest(ARRAY[''alpha | beta''::ftsquery]) q) FROM ev WHERE id IN (SELECT id FROM pick)');
SELECT same('lateral', 'SELECT ev.id, l.v FROM ev, LATERAL (SELECT ev.d <=> ''alpha | beta''::ftsquery AS v OFFSET 0) l WHERE ev.id IN (SELECT id FROM pick)');
-- joining on the distance, with each join method
SET enable_mergejoin = off; SET enable_nestloop = off;
SELECT same('hash join', 'SELECT ev.id, k.dist FROM ev JOIN pick k ON k.id = ev.id AND k.dist = (ev.d <=> ''alpha | beta''::ftsquery)');
RESET enable_mergejoin; SET enable_hashjoin = off;
SELECT same('merge join', 'SELECT ev.id, k.dist FROM ev JOIN pick k ON k.id = ev.id AND k.dist = (ev.d <=> ''alpha | beta''::ftsquery)');
RESET enable_nestloop; SET enable_mergejoin = off;
SELECT same('nested loop', 'SELECT ev.id, k.dist FROM ev JOIN pick k ON k.id = ev.id AND k.dist = (ev.d <=> ''alpha | beta''::ftsquery)');
RESET enable_hashjoin; RESET enable_mergejoin;
-- statements that write.  The table has room for HOT updates, which add nothing to
-- the index: a new entry would change the statistics while the statement runs.
BEGIN;
WITH u AS (UPDATE ev SET score = 1 WHERE id IN (SELECT id FROM pick) RETURNING id, d <=> 'alpha | beta'::ftsquery AS v)
SELECT CASE WHEN bool_and(p.dist = u.v) THEN 'same' ELSE 'DIFFERENT' END AS returning FROM u JOIN pick p USING (id);
ROLLBACK;
BEGIN;
MERGE INTO ev USING pick ON ev.id = pick.id WHEN MATCHED THEN UPDATE SET score = ev.d <=> 'alpha | beta'::ftsquery;
SELECT CASE WHEN bool_and(p.dist = ev.score) THEN 'same' ELSE 'DIFFERENT' END AS merge FROM ev JOIN pick p USING (id);
ROLLBACK;
BEGIN;
INSERT INTO ev SELECT id, 'x', 0 FROM pick ON CONFLICT (id) DO UPDATE SET score = ev.d <=> 'alpha | beta'::ftsquery;
SELECT CASE WHEN bool_and(p.dist = ev.score) THEN 'same' ELSE 'DIFFERENT' END AS on_conflict FROM ev JOIN pick p USING (id);
ROLLBACK;

-- a subquery in the filter runs its own ranked scan before the row's distance is read
SELECT best(ARRAY[id]) AS right_row, dist = (SELECT min(dist) FROM ref) AS right_distance FROM
  (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS dist FROM ap
    WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
      AND id <> (SELECT id FROM ap WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'w5')
                  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'w5') LIMIT 1)
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') LIMIT 1) s;

-- a covering index, a partial index the query stays within, a domain
CREATE INDEX ap_cover ON ap (tenant) INCLUDE (id, body);
VACUUM ap;
SELECT best(array_agg(id), 33) AS index_only FROM (SELECT id FROM ap WHERE tenant = 33
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'), id LIMIT 5) s;
DROP INDEX ap_cover, ap_fts;
CREATE INDEX ap_part ON ap USING fts (to_ftsdoc('simple', body)) WHERE tenant >= 0;
SELECT best(array_agg(id)) AS partial FROM (SELECT id FROM ap WHERE tenant >= 0 AND id IN (SELECT id FROM ref ORDER BY dist, id LIMIT 5)
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'), id) s;
DROP INDEX ap_part;
CREATE INDEX ap_fts ON ap USING fts (to_ftsdoc('simple', body));
CREATE DOMAIN dom_doc AS ftsdoc;
CREATE TABLE dom (id int, d dom_doc);
INSERT INTO dom SELECT id, to_ftsdoc('simple', body) FROM ap;
CREATE INDEX dom_fts ON dom USING fts (d);
SELECT (SELECT dist FROM ref WHERE ref.id = s.id) = (SELECT max(dist) FROM ref) AS domain_desc FROM
  (SELECT id FROM dom WHERE d @@@ 'alpha | beta'::ftsquery ORDER BY d <=> 'alpha | beta'::ftsquery DESC LIMIT 1) s;
-- the index disappears under an open cursor: a neutral distance, not an error
BEGIN;
DECLARE dc CURSOR FOR SELECT (d <=> 'alpha'::ftsquery) BETWEEN 0 AND 1 AS survives FROM dom WHERE id = 1;
DROP INDEX dom_fts;
FETCH 1 FROM dc;
ROLLBACK;

-- MERGE keeps the rows its join condition matches
CREATE TEMP TABLE kept AS SELECT count(*) AS n FROM ev WHERE (d <=> 'alpha | beta'::ftsquery) < 0.3;
BEGIN;
MERGE INTO ev USING (SELECT id FROM ev) o ON ev.id = o.id AND (ev.d <=> 'alpha | beta'::ftsquery) < 0.3
  WHEN MATCHED THEN UPDATE SET score = 1 WHEN NOT MATCHED BY SOURCE THEN DELETE;
SELECT count(*) = (SELECT n FROM kept) AND count(*) > 0 AS merge_keeps_matches FROM ev;
ROLLBACK;
-- a one-time filter, a check option, and a limit
SELECT count(*) AS differ FROM ev WHERE ((d <=> 'alpha | beta'::ftsquery) < 0.3) IS DISTINCT FROM
  coalesce((SELECT true WHERE (ev.d <=> 'alpha | beta'::ftsquery) < 0.3), false);
CREATE VIEW near_v AS SELECT id, d, score FROM ev WHERE (d <=> 'alpha | beta'::ftsquery) < 0.3 WITH CHECK OPTION;
BEGIN;
UPDATE near_v SET score = 2;
SELECT count(*) > 0 AS check_option_passes FROM ev WHERE score = 2;
ROLLBACK;
DROP VIEW near_v;
-- a full page: the updated row gets a new index entry, which changes the statistics
-- while the statement runs
CREATE TABLE fullp AS SELECT id, d, 0::float8 AS score FROM ev WHERE id <= 300;
CREATE INDEX ON fullp USING fts (d);
VACUUM ANALYZE fullp;
WITH u AS (UPDATE fullp SET score = d <=> 'alpha | beta'::ftsquery RETURNING score, d <=> 'alpha | beta'::ftsquery AS v)
SELECT count(*) AS rows, count(*) FILTER (WHERE score IS DISTINCT FROM v) AS set_returning_differ FROM u;
DROP TABLE fullp;

-- partitions: one set of statistics for all, in every plan, and the values run-time
-- pruning looks up
CREATE TABLE pt (id int, tenant int, d ftsdoc) PARTITION BY RANGE (id);
CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0) TO (10001);
CREATE TABLE pt2 PARTITION OF pt FOR VALUES FROM (10001) TO (100000);
INSERT INTO pt SELECT id, tenant, to_ftsdoc('simple', body) FROM ap;
CREATE INDEX ON pt USING fts (d);
VACUUM ANALYZE pt;
SELECT best(array_agg(id)) AS partitions_scan FROM (SELECT id FROM pt WHERE d @@@ 'alpha | beta'::ftsquery
  ORDER BY d <=> 'alpha | beta'::ftsquery LIMIT 10) s;
SELECT count(*) AS rows, count(*) FILTER (WHERE abs(p.v - ref.dist) > 1e-12) AS partitions_differ FROM
  (SELECT pt.id, d <=> 'alpha | beta'::ftsquery AS v FROM pt JOIN ap USING (id) WHERE d @@@ 'alpha | beta'::ftsquery) p JOIN ref USING (id);
-- a second index that no partition has yet is not used
CREATE INDEX pt_new ON ONLY pt USING fts (d);
SELECT best(array_agg(id)) AS incomplete_index_ignored FROM (SELECT id FROM pt WHERE d @@@ 'alpha | beta'::ftsquery
  ORDER BY d <=> 'alpha | beta'::ftsquery, id LIMIT 10) s;
DROP INDEX pt_new;
CREATE TABLE band (n int, label int) PARTITION BY RANGE (n);
CREATE TABLE band1 PARTITION OF band FOR VALUES FROM (0) TO (150);
CREATE TABLE band2 PARTITION OF band FOR VALUES FROM (150) TO (2000);
INSERT INTO band SELECT g, g FROM generate_series(0, 1000) g;
SELECT count(*) AS pruning_differs FROM ev WHERE id IN (SELECT id FROM pick) AND
  (SELECT label FROM band WHERE n = round((ev.d <=> 'alpha | beta'::ftsquery) * 1000)::int)
  IS DISTINCT FROM round((d <=> 'alpha | beta'::ftsquery) * 1000)::int;
DROP TABLE pt, band;

-- a domain whose check runs a ranked query does not disturb the outer order
CREATE DOMAIN ranked_id AS int CHECK (other_rank(VALUE));
SELECT best(array_agg(id::int)) AS domain_check FROM (SELECT id::ranked_id AS id FROM ap
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') LIMIT 10) s;
DROP DOMAIN ranked_id;

-- segments that store exact lengths beside one that stores them rounded
CREATE TABLE mixed AS SELECT id, to_ftsdoc('simple', body) AS d FROM ap WHERE id <= 2000;
CREATE INDEX mixed_fts ON mixed USING fts (d) WITH (doclen_sidecar = off);
ALTER INDEX mixed_fts SET (doclen_sidecar = on);
INSERT INTO mixed SELECT id, to_ftsdoc('simple', body) FROM ap WHERE id BETWEEN 2001 AND 4000;
VACUUM mixed;
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off;
CREATE TEMP TABLE mo AS SELECT id, d <=> 'alpha | beta'::ftsquery AS v FROM mixed
  WHERE d @@@ 'alpha | beta'::ftsquery ORDER BY d <=> 'alpha | beta'::ftsquery;
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort;
SET enable_indexscan = off;
SELECT count(*) AS rows, count(*) FILTER (WHERE mo.v IS DISTINCT FROM (mixed.d <=> 'alpha | beta'::ftsquery)) AS mixed_differ
  FROM mixed JOIN mo USING (id);
RESET enable_indexscan;
DROP TABLE mixed, mo;

-- what the planner moves or turns into another form keeps its value: an EXISTS that
-- it hashes, a filter that it pushes into the arms of a UNION ALL, and an outer join
-- that a filter reduces to an inner one, over a partial index
CREATE TABLE other AS SELECT id, d FROM ev WHERE id <= 2000 AND (d @@@ 'alpha | beta'::ftsquery OR id % 20 = 0);
CREATE INDEX ON other USING fts (d);
VACUUM ANALYZE other;
SELECT (SELECT count(*) FILTER (WHERE e) FROM (SELECT EXISTS (SELECT 1 FROM other
          WHERE other.id = ev.id AND (other.d <=> 'alpha | beta'::ftsquery) < 0.2) AS e FROM ev OFFSET 0) s)
     = (SELECT count(*) FROM other WHERE (d <=> 'alpha | beta'::ftsquery) < 0.2) AS hashed_exists;
SELECT count(*) AS rows, count(*) FILTER (WHERE x >= 0.8) AS filter_disagrees FROM
  (SELECT id, d <=> 'alpha | beta'::ftsquery AS x FROM
    (SELECT a.id, a.d FROM ev a JOIN pick USING (id) UNION ALL SELECT a.id, a.d FROM other a JOIN pick USING (id)) u
    WHERE (d <=> 'alpha | beta'::ftsquery) < 0.8) s;
CREATE TABLE part AS SELECT id, id % 10 = 0 AS deleted, d FROM ev;
CREATE INDEX ON part USING fts (d) WHERE NOT deleted;
VACUUM ANALYZE part;
SELECT (SELECT count(*) FROM ev LEFT JOIN part USING (id) WHERE NOT part.deleted AND (part.d <=> 'alpha | beta'::ftsquery) < 0.3)
     = (SELECT count(*) FROM ev JOIN part USING (id) WHERE NOT part.deleted AND (part.d <=> 'alpha | beta'::ftsquery) < 0.3) AS reduced_join;
DROP TABLE other, part;
-- the row proposed for insertion
WITH u AS (INSERT INTO ev SELECT id, d, 0 FROM ev WHERE id IN (SELECT id FROM pick)
  ON CONFLICT (id) DO UPDATE SET score = excluded.d <=> 'alpha | beta'::ftsquery RETURNING id, score)
SELECT bool_and(abs(u.score - pick.dist) < 0.001) AS excluded_row FROM u JOIN pick USING (id);
-- an index, a constraint or a conflict target that contains the distance is left alone
CREATE TABLE stored AS SELECT id, d FROM ap JOIN dom USING (id) WHERE id <= 4000;
CREATE INDEX ON stored USING fts (d);
SELECT count(*) AS n INTO TEMP near_n FROM (SELECT d <=> 'alpha'::ftsquery AS x FROM stored OFFSET 0) s WHERE x < 0.3;
CREATE INDEX stored_dist ON stored ((d <=> 'alpha'::ftsquery));
VACUUM ANALYZE stored;
SELECT count(*) = (SELECT n FROM near_n) AND count(*) > 0 AS distance_index FROM stored WHERE (d <=> 'alpha'::ftsquery) < 0.3;
DROP INDEX stored_dist;
ALTER TABLE stored ADD CHECK ((d <=> 'alpha'::ftsquery) > 0.5);
SET constraint_exclusion = on;
SELECT count(*) = (SELECT n FROM near_n) AS distance_check FROM stored WHERE (d <=> 'alpha'::ftsquery) < 0.3;
RESET constraint_exclusion;
CREATE UNIQUE INDEX ON stored (id, (d <=> 'alpha'::ftsquery));
INSERT INTO stored SELECT * FROM stored WHERE id = 17 ON CONFLICT (id, (d <=> 'alpha'::ftsquery)) DO NOTHING;
DROP TABLE stored, near_n;
-- children of an inheritance parent are merged by the distances their scans return,
-- also when the query is written first
CREATE TABLE kin (id int, d ftsdoc);
CREATE TABLE kin1 () INHERITS (kin);
CREATE TABLE kin2 () INHERITS (kin);
INSERT INTO kin1 SELECT id, d FROM ev WHERE id <= 2000;
INSERT INTO kin2 SELECT id, d FROM ev WHERE id > 2000;
CREATE INDEX ON kin USING fts (d); CREATE INDEX ON kin1 USING fts (d); CREATE INDEX ON kin2 USING fts (d);
VACUUM ANALYZE kin1; VACUUM ANALYZE kin2;
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off;
SELECT (SELECT array_agg(id) FROM (SELECT id FROM kin WHERE d @@@ 'alpha | beta'::ftsquery ORDER BY d <=> 'alpha | beta'::ftsquery LIMIT 8) a)
     = (SELECT array_agg(id) FROM (SELECT id FROM kin WHERE d @@@ 'alpha | beta'::ftsquery ORDER BY 'alpha | beta'::ftsquery <=> d LIMIT 8) b) AS commuted_merge;
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort;
DROP TABLE kin CASCADE;
-- where no index can be attached, an ordering scan's filter still agrees with the
-- distances it returns
CREATE TABLE halves AS SELECT id, id % 2 AS odd, d FROM ev;
CREATE INDEX ON halves USING fts (d) WHERE odd = 0;
CREATE INDEX ON halves USING fts (d) WHERE odd = 1;
VACUUM ANALYZE halves;
CREATE FUNCTION found(q ftsquery) RETURNS TABLE (id int, x float8) LANGUAGE sql STABLE AS
  $$ SELECT ev.id, ev.d <=> q FROM ev WHERE ev.d @@@ q $$;
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off;
SELECT count(*) AS rows, count(*) FILTER (WHERE x >= 0.3) AS contradict FROM (SELECT d <=> 'alpha | beta'::ftsquery AS x FROM halves
  WHERE odd = 1 AND d @@@ 'alpha | beta'::ftsquery AND (d <=> 'alpha | beta'::ftsquery) < 0.3 ORDER BY d <=> 'alpha | beta'::ftsquery LIMIT 20) s;
SELECT count(*) AS rows, count(*) FILTER (WHERE x >= 0.3) AS contradict FROM
  (SELECT * FROM found('alpha | beta') WHERE x < 0.3 ORDER BY x LIMIT 20) s;
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort;
-- also when a join above the ordering scan computes the distance that is returned
SET enable_seqscan = off; SET enable_bitmapscan = off; SET enable_sort = off; SET enable_hashjoin = off; SET enable_mergejoin = off;
SELECT count(*) FILTER (WHERE x >= 0.3) AS join_contradicts FROM (SELECT halves.id, halves.d <=> 'alpha | beta'::ftsquery AS x, ev.score
  FROM halves JOIN ev ON ev.id = halves.id
  WHERE halves.odd = 1 AND halves.d @@@ 'alpha | beta'::ftsquery AND (halves.d <=> 'alpha | beta'::ftsquery) < 0.3
  ORDER BY halves.d <=> 'alpha | beta'::ftsquery LIMIT 20) s;
RESET enable_seqscan; RESET enable_bitmapscan; RESET enable_sort; RESET enable_hashjoin; RESET enable_mergejoin;
DROP FUNCTION found(ftsquery);
DROP TABLE halves;
-- a row returned by UPDATE in a CTE, and a table whose last child is gone
BEGIN;
WITH u AS (UPDATE ev SET score = 1 WHERE id = 17 RETURNING d, d <=> 'alpha | beta'::ftsquery AS x)
SELECT x = (d <=> 'alpha | beta'::ftsquery) AS returned_row FROM u;
ROLLBACK;
-- The distances anew: if another session's snapshot kept the old row versions, the
-- updates above were not all HOT, and then they changed the statistics.
UPDATE pick SET dist = ev.d <=> 'alpha | beta'::ftsquery FROM ev WHERE ev.id = pick.id;
CREATE TABLE ev_child () INHERITS (ev);
DROP TABLE ev_child;
SELECT same('after the last child', 'SELECT id, d <=> ''alpha | beta''::ftsquery FROM ev WHERE id IN (SELECT id FROM pick) ORDER BY id');
DROP FUNCTION same(text, text);
DROP TABLE ev, dom;
DROP DOMAIN dom_doc;

-- under row-level security EXPLAIN gives no hint of what hidden rows contain
CREATE TABLE hid (id int PRIMARY KEY, owner text, body text);
INSERT INTO hid SELECT g, 'other', CASE WHEN g % 2 = 0 THEN 'common' ELSE 'zz' END || ' x' FROM generate_series(1, 4000) g;
CREATE INDEX hid_fts ON hid USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE hid;
CREATE ROLE regress_fts_reader;
GRANT SELECT ON hid TO regress_fts_reader;
ALTER TABLE hid ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON hid USING (owner = current_user);
CREATE FUNCTION est(word text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r json; BEGIN
  EXECUTE format('EXPLAIN (FORMAT JSON) SELECT id FROM hid WHERE to_ftsdoc(''simple'', body) @@@ to_ftsquery(''simple'', %L)', word) INTO r;
  RETURN r->0->'Plan'->>'Plan Rows';
END $$;
SET ROLE regress_fts_reader;
SELECT est('common') = est('absent') AS estimate_hides_words;
RESET ROLE;
SELECT est('common') <> est('absent') AS owner_gets_real_estimate;
DROP FUNCTION est(text);
DROP TABLE hid;
DROP ROLE regress_fts_reader;

-- the first statement of a new session, and one with an empty search_path
\c -
SET max_parallel_workers_per_gather = 0;
SET enable_indexscan = off;
SELECT id FROM ap
 WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta') AND tenant = 33
 ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'), id LIMIT 3;
EXPLAIN (COSTS OFF) SELECT id FROM ap
 WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta') AND tenant = 33
 ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') LIMIT 3;
-- the first statement gives the distances that the same one gives later, whatever it
-- is made of: each runs first in its own session
CREATE TABLE firsts (what text, n int, dists numeric[]);
\c -
INSERT INTO firsts SELECT 'subquery', 1, array_agg(round(x::numeric, 12) ORDER BY id) FROM (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS x
  FROM (SELECT id, body FROM ap WHERE id < 100 ORDER BY id LIMIT 90) s) t;
INSERT INTO firsts SELECT 'subquery', 2, array_agg(round(x::numeric, 12) ORDER BY id) FROM (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS x
  FROM (SELECT id, body FROM ap WHERE id < 100 ORDER BY id LIMIT 90) s) t;
\c -
INSERT INTO firsts SELECT 'inner level', 1, array_agg(x ORDER BY id) FROM (SELECT id, round((to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12) AS x
  FROM ap WHERE id < 100 ORDER BY id LIMIT 90) s;
INSERT INTO firsts SELECT 'inner level', 2, array_agg(x ORDER BY id) FROM (SELECT id, round((to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12) AS x
  FROM ap WHERE id < 100 ORDER BY id LIMIT 90) s;
\c -
WITH c AS MATERIALIZED (SELECT id, to_ftsdoc('simple', body) AS d FROM ap WHERE id < 100)
INSERT INTO firsts SELECT 'cte, sublink', 1, array_agg(round((d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12) ORDER BY id) ||
  (SELECT min(round((x.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12)) FROM c x WHERE x.id = 83) FROM c;
WITH c AS MATERIALIZED (SELECT id, to_ftsdoc('simple', body) AS d FROM ap WHERE id < 100)
INSERT INTO firsts SELECT 'cte, sublink', 2, array_agg(round((d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12) ORDER BY id) ||
  (SELECT min(round((x.d <=> to_ftsquery('simple', 'alpha | beta'))::numeric, 12)) FROM c x WHERE x.id = 83) FROM c;
\c -
INSERT INTO firsts SELECT 'union all', 1, array_agg(round(x::numeric, 12) ORDER BY id) FROM (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS x FROM ap WHERE id < 50
  UNION ALL SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') FROM ap WHERE id BETWEEN 50 AND 99) s;
INSERT INTO firsts SELECT 'union all', 2, array_agg(round(x::numeric, 12) ORDER BY id) FROM (SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') AS x FROM ap WHERE id < 50
  UNION ALL SELECT id, to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta') FROM ap WHERE id BETWEEN 50 AND 99) s;
-- a join as the first statement, and a plan kept from it
\c -
PREPARE pj AS SELECT count(*) FILTER (WHERE x < 0.5) AS near, count(*) FILTER (WHERE x IS DISTINCT FROM y) AS differ FROM
  (SELECT to_ftsdoc('simple', ap.body) <=> to_ftsquery('simple', 'alpha | beta') AS x, to_ftsdoc('simple', b.body) <=> to_ftsquery('simple', 'alpha | beta') AS y
     FROM ap JOIN ap b USING (id) WHERE id < 100) s;
EXECUTE pj;
EXECUTE pj;
DEALLOCATE pj;
-- a distance in an EXISTS as the first statement has no statistics (the planner works on
-- copies whose columns cannot be followed), but the plan is not kept
\c -
PREPARE pe AS SELECT count(*) > 0 AS near FROM names WHERE tenant < 0 OR EXISTS (SELECT 1 FROM ap WHERE ap.tenant = names.tenant
  AND to_ftsdoc('simple', ap.body) <=> to_ftsquery('simple', 'alpha | beta') < 0.3);
EXECUTE pe;
EXECUTE pe;
DEALLOCATE pe;
SELECT a.what, a.dists = b.dists AS first_is_like_second, a.dists[83] < 0.4 AS with_statistics
  FROM firsts a JOIN firsts b USING (what) WHERE a.n = 1 AND b.n = 2 ORDER BY what;
DROP TABLE firsts;
SET search_path = '';
EXPLAIN (COSTS OFF) SELECT count(*) FROM public.ap
 WHERE public.to_ftsdoc('simple', body) OPERATOR(public.@@@) public.to_ftsquery('simple', 'alpha');
RESET search_path;
DROP VIEW ranked;
DROP FUNCTION ids(text, text), best(int[], int), other_rank(int);
DROP TABLE ap, names, saved, two;
