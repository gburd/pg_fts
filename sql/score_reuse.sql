-- score_reuse: an ordering scan hands over the distance it already computed
-- (fts_current_distance()), so a ranked query does not re-read and re-score every
-- returned document.  The value, projected or not, is the one the rows are
-- ordered by, and equals the one a plan that sorts computes.  Results and their
-- order must hold in every shape where the scan is re-driven: plain, nested-loop
-- inner side (rescan), two ordering scans, and a cursor fetched row by row.
SET client_min_messages = warning;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
CREATE TABLE sr (id int PRIMARY KEY, d ftsdoc);
INSERT INTO sr SELECT g, to_ftsdoc('simple', 'alpha ' || repeat('w' || (g % 9) || ' ', 1 + g % 41) ||
                                   CASE WHEN g % 4 = 0 THEN 'beta' ELSE '' END)
FROM generate_series(1, 2000) g;
CREATE INDEX sr_fts ON sr USING fts (d);
VACUUM ANALYZE sr;

-- the distance is handed over, whether or not it is also projected
EXPLAIN (VERBOSE, COSTS OFF)
SELECT id FROM sr WHERE d @@@ to_ftsquery('simple','alpha')
ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 3;
EXPLAIN (VERBOSE, COSTS OFF)
SELECT id, d <=> to_ftsquery('simple','alpha') AS dist FROM sr WHERE d @@@ to_ftsquery('simple','alpha')
ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 3;

-- the visible value is ascending and equals what a sorting plan computes
CREATE TEMP TABLE by_scan AS
SELECT row_number() OVER () AS n, id, dist FROM
  (SELECT id, d <=> to_ftsquery('simple','alpha') AS dist FROM sr WHERE d @@@ to_ftsquery('simple','alpha')
    ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 500) s;
SET enable_indexscan = off; SET enable_bitmapscan = on;
CREATE TEMP TABLE by_sort AS
SELECT id, d <=> to_ftsquery('simple','alpha') AS dist FROM sr WHERE d @@@ to_ftsquery('simple','alpha');
RESET enable_indexscan; SET enable_bitmapscan = off;
SELECT count(*) AS rows, count(*) FILTER (WHERE a.dist IS DISTINCT FROM b.dist) AS value_differs
FROM by_scan a JOIN by_sort b USING (id);
SELECT count(*) AS out_of_order FROM (SELECT dist, lag(dist) OVER (ORDER BY n) AS prev FROM by_scan) s WHERE dist < prev;

-- the substituted scan returns a correct top-k against an INDEPENDENT reference
-- (seqscan + fts_bm25 with the index's own N/avgdl/df) under parity_check.sh's
-- rule: no returned doc scores below the reference k-th score by more than the
-- 1% doclen-quantization tolerance.
CREATE FUNCTION sr_same(lim int, q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE n float8; a float8; kth float8; bad int; sc text;
BEGIN
  SELECT count(*), avg(ftsdoc_length(d))::float8 INTO n, a FROM sr;
  sc := format('fts_bm25(d, to_ftsquery(''simple'',%L), %s, %s, fts_index_df(''sr_fts'', to_ftsquery(''simple'',%L)))', q, n, a, q);
  EXECUTE format('SELECT min(s) FROM (SELECT %s s FROM sr WHERE d @@@ to_ftsquery(''simple'',%L) ORDER BY 1 DESC LIMIT %s) z',
                 sc, q, lim) INTO kth;
  EXECUTE format('SELECT count(*) FROM (SELECT %s s FROM sr WHERE d @@@ to_ftsquery(''simple'',%L)
                  ORDER BY d <=> to_ftsquery(''simple'',%L) LIMIT %s) z WHERE s < %s * 0.99 - 1e-9',
                 sc, q, q, lim, kth) INTO bad;
  RETURN bad = 0 AND kth > 0;
END $$;
SELECT sr_same(1, 'alpha') AND sr_same(10, 'alpha') AND sr_same(500, 'alpha')
   AND sr_same(10, 'beta') AND sr_same(10, 'w3 | beta') AS order_matches_reference;

-- nested loop: the inner ordering scan is rescanned per outer row
SET enable_hashjoin = off; SET enable_mergejoin = off; SET enable_material = off;
SELECT count(*) AS lateral_rows,
       count(*) FILTER (WHERE x.ids IS DISTINCT FROM y.ids) AS lateral_mismatches
FROM generate_series(1, 5) o(n),
LATERAL (SELECT array_agg(id) ids FROM (SELECT id FROM sr WHERE d @@@ to_ftsquery('simple','w' || (o.n % 9))
         ORDER BY d <=> to_ftsquery('simple','w' || (o.n % 9)) LIMIT 7) i) x,
LATERAL (SELECT array_agg(id) ids FROM (SELECT id FROM (SELECT id, row_number() OVER () r FROM
           (SELECT id FROM sr WHERE d @@@ to_ftsquery('simple','w' || (o.n % 9))
            ORDER BY d <=> to_ftsquery('simple','w' || (o.n % 9))) a) b WHERE r <= 7) i) y;
RESET enable_hashjoin; RESET enable_mergejoin; RESET enable_material;

-- cursor over a substituted plan, fetched row by row
BEGIN;
DECLARE c CURSOR FOR SELECT id FROM sr WHERE d @@@ to_ftsquery('simple','alpha')
  ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 50;
CREATE TEMP TABLE sr_c (r serial, id int);
DO $$ DECLARE v int; cur refcursor := 'c'; BEGIN
  LOOP FETCH NEXT FROM cur INTO v; EXIT WHEN NOT FOUND; INSERT INTO sr_c(id) VALUES (v); END LOOP; END $$;
COMMIT;
SELECT count(*) AS cursor_rows,
       (SELECT array_agg(id ORDER BY r) FROM sr_c) =
       (SELECT array_agg(id) FROM (SELECT id FROM sr WHERE d @@@ to_ftsquery('simple','alpha')
                                   ORDER BY d <=> to_ftsquery('simple','alpha') LIMIT 50) s) AS cursor_same
FROM sr_c;

DROP FUNCTION sr_same(int, text);
DROP TABLE sr;
