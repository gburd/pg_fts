-- rescan_mem: an index scan that is started again for every outer row must not
-- keep the previous scan's matches.  Each kind of scan runs 1,000 times here
-- and may add at most 5 MB in total; keeping them took 30 MB and more.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
LOAD 'pg_fts';
SET max_parallel_workers_per_gather = 0;
CREATE TABLE rm (id int PRIMARY KEY, body text) WITH (autovacuum_enabled = off);
INSERT INTO rm SELECT g, 'w' || g % 2 || ' v' || g % 3 || ' x' || g FROM generate_series(1, 5000) g;
CREATE INDEX rm_fts ON rm USING fts (to_ftsdoc('simple', body));
VACUUM ANALYZE rm;
SET enable_seqscan = off;
CREATE FUNCTION rm_try(q text, OUT total bigint, OUT grew_mb int) LANGUAGE plpgsql AS $$
DECLARE r record; m0 bigint; m bigint;
BEGIN
  total := 0;
  FOR r IN EXECUTE 'SELECT o.n, (' || q || ') AS c FROM generate_series(1, 1001) o(n)' LOOP
    total := total + r.c;
    IF r.n IN (1, 1000) THEN
      SELECT sum(total_bytes) INTO m FROM pg_backend_memory_contexts;
      IF r.n = 1 THEN m0 := m; ELSE grew_mb := (m - m0) / 1048576; END IF;
    END IF;
  END LOOP;
END $$;
\set flt 'to_ftsdoc(''simple'', body) @@@ to_ftsquery(''simple'', ''w'' || o.n % 2 || '' | v1'')'
\set ord 'to_ftsdoc(''simple'', body) <=> to_ftsquery(''simple'', ''w'' || o.n % 2 || '' | v1'')'
SELECT total, grew_mb <= 5 AS bitmap_ok FROM rm_try('SELECT count(rm.id) FROM rm WHERE ' || :'flt');
SET enable_bitmapscan = off;
SELECT total, grew_mb <= 5 AS plain_ok FROM rm_try('SELECT count(rm.id) FROM rm WHERE ' || :'flt');
SET enable_sort = off;
SELECT total, grew_mb <= 5 AS ranked_ok FROM rm_try('SELECT count(s.id) FROM (SELECT id FROM rm WHERE ' || :'flt' || ' ORDER BY ' || :'ord' || ' LIMIT 500) s');
DROP TABLE rm;
DROP FUNCTION rm_try;
