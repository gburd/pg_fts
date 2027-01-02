-- insert_merges: an insert merges small segments only.
--
-- With more than eight segments in the index, every insert that flushed or
-- stored a large document used to merge the lowest level that had two of them,
-- whatever their size: on an index built in several large segments one UPDATE
-- rewrote 47 million documents, and the others waited for it.
SET client_min_messages = warning;
CREATE TABLE im (id serial, d ftsdoc) WITH (autovacuum_enabled = off);
CREATE INDEX im_ix ON im USING fts (d);
-- one segment of n documents: collect them as pending, and flush with the last
CREATE FUNCTION im_add(n int) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  PERFORM set_config('pg_fts.pending_flush_threshold', '0', true);
  INSERT INTO im (d) SELECT '''a'':1'::ftsdoc FROM generate_series(2, n) g;
  PERFORM set_config('pg_fts.pending_flush_threshold', '1', true);
  INSERT INTO im (d) VALUES ('''a'':1');
END $$;
CREATE FUNCTION im_sizes() RETURNS text LANGUAGE sql AS
$$ SELECT string_agg(ndocs::text, ' ' ORDER BY ndocs DESC) FROM fts_index_segments('im_ix') $$;
DO $$ BEGIN
  PERFORM im_add(n) FROM unnest('{262144,262144,262144,32768,4096,512,64,8}'::int[]) n;
END $$;
SELECT im_sizes();
-- small ones are still merged, and everything is found
DO $$ BEGIN FOR i IN 1..9 LOOP PERFORM im_add(1); END LOOP; END $$;
SELECT im_sizes();
SELECT count(*) FROM im WHERE d @@@ 'a'::ftsquery;
-- VACUUM merges the large ones
VACUUM im;
SELECT count(*) < 8 AS merged, sum(ndocs) FROM fts_index_segments('im_ix');
SELECT count(*) FROM im WHERE d @@@ 'a'::ftsquery;
DROP TABLE im;
DROP FUNCTION im_add(int), im_sizes();
