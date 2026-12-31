-- ranked_visibility: which rows a ranked scan returns when some of them were
-- HOT-updated, are not visible, or arrive while a cursor is open.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
LOAD 'pg_fts';
SET max_parallel_workers_per_gather = 0;

-- A HOT update leaves the index pointing at the root of the row's chain.  The
-- scan must hand the executor that root (a ranked prefix, fuzzy or regex query,
-- and any query that ranks by something other than its filter, handed over the
-- new member, which the executor cannot fetch), and fts_search must return the
-- member, which is the row's ctid.
CREATE TABLE rh (id int PRIMARY KEY, cat int, body text) WITH (fillfactor = 50, autovacuum_enabled = off);
INSERT INTO rh SELECT g, 0, 'common term' || g || CASE WHEN g % 10 = 0 THEN ' beta' ELSE '' END
  FROM generate_series(1, 2000) g;
CREATE INDEX rh_fts ON rh USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE rh;
UPDATE rh SET cat = 1 WHERE id % 10 = 0;
SELECT ndocs AS no_new_index_entries FROM fts_index_stats('rh_fts');	-- 2000: the updates were HOT
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SET enable_sort = off;
SELECT count(*) AS prefix, count(*) FILTER (WHERE cat = 1) AS updated FROM (SELECT cat FROM rh
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'bet*')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'bet*') LIMIT 1000) s;
SELECT count(*) AS other_order, count(*) FILTER (WHERE cat = 1) AS updated FROM (SELECT cat FROM rh
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'beta')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'common') LIMIT 1000) s;
SELECT count(*) AS srf, count(*) FILTER (WHERE rh.cat = 1) AS updated
  FROM fts_search('rh_fts', to_ftsquery('simple', 'beta'), 1000) f JOIN rh ON rh.ctid = f.ctid;
SELECT count(*) AS srf_prefix, count(*) FILTER (WHERE rh.cat = 1) AS updated
  FROM fts_search('rh_fts', to_ftsquery('simple', 'bet*'), 1000) f JOIN rh ON rh.ctid = f.ctid;
SELECT count(*) AS anomalous, count(*) FILTER (WHERE rh.cat = 1) AS updated
  FROM fts_anomalous_docs('rh_fts', 5000, 1) f JOIN rh ON rh.ctid = f.ctid;
DELETE FROM rh WHERE id > 5;
SELECT count(*) AS anomalous_deleted FROM fts_anomalous_docs('rh_fts', 10, 1) f;	-- 5: the visible ones
DROP TABLE rh;

-- Every better-ranked row can be invisible: here 5,000 rows deleted but not yet
-- vacuumed all outrank the 5,000 that are left.  A scan that gave up after a
-- fixed number of candidates returned nothing.
CREATE TABLE ri (id int PRIMARY KEY, body text) WITH (autovacuum_enabled = off);
INSERT INTO ri SELECT g, CASE WHEN g <= 5000 THEN 'alpha alpha alpha' ELSE 'alpha ' || repeat('x ', 30) END
  FROM generate_series(1, 10000) g;
CREATE INDEX ri_fts ON ri USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE ri;
DELETE FROM ri WHERE id <= 5000;
SELECT array_agg(id) AS limit_10 FROM (SELECT id FROM ri
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha') LIMIT 10) s;
SELECT array_agg(ri.id ORDER BY f.score DESC, f.ctid) AS srf_10
  FROM fts_search('ri_fts', to_ftsquery('simple', 'alpha'), 10) f JOIN ri ON ri.ctid = f.ctid;
SELECT count(*) AS no_limit FROM (SELECT id FROM ri
  WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | x')
  ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | x')) s;
DROP TABLE ri;

-- A cursor reads the ranking in batches and ranks again for each.  Documents
-- added in between shift the scores, so the next batch has to leave out the
-- rows already returned, not as many rows as were returned.
CREATE TABLE rc (id int PRIMARY KEY, body text) WITH (autovacuum_enabled = off);
INSERT INTO rc SELECT g, CASE WHEN g % 4 = 0 THEN 'alpha x y' ELSE 'beta x y' END FROM generate_series(1, 2000) g;
CREATE INDEX rc_fts ON rc USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE rc;
CREATE TEMP TABLE got (n int, id int);
DO $$
DECLARE
  c CURSOR FOR SELECT id FROM rc WHERE to_ftsdoc('simple', body) @@@ to_ftsquery('simple', 'alpha | beta')
    ORDER BY to_ftsdoc('simple', body) <=> to_ftsquery('simple', 'alpha | beta');
  v int; n int := 0;
BEGIN
  OPEN c;
  LOOP
    FETCH c INTO v; EXIT WHEN NOT FOUND;
    n := n + 1;
    INSERT INTO got VALUES (n, v);
    IF n = 100 THEN
      INSERT INTO rc SELECT 100000 + g, 'alpha x y' FROM generate_series(1, 3000) g;
    END IF;
  END LOOP;
END $$;
SELECT count(*) AS fetched, count(DISTINCT id) AS different_rows, max(id) FROM got;
DROP TABLE rc, got;
