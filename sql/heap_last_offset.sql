-- heap_last_offset (1.18.8): a row at the last line pointer a heap page can hold
-- (offset MaxHeapTuplesPerPage: 291 with 8 kB blocks).  Its docid decoded to
-- offset 0 of the next block, so the index paths missed the row or failed with
-- "tuple offset out of range: 0", and VACUUM asked about the wrong TID and never
-- tombstoned the row when it died.
SET client_min_messages = warning;

-- NULL rows are as narrow as a heap tuple gets, so they fill page 0
CREATE TABLE lo (body text) WITH (autovacuum_enabled = off);
INSERT INTO lo SELECT NULL FROM generate_series(1, 5000);
SELECT max((ctid::text::point)[1])::int AS lastoff FROM lo
 WHERE (ctid::text::point)[0] = 0 \gset
TRUNCATE lo;
INSERT INTO lo SELECT NULL FROM generate_series(1, :lastoff - 1);
INSERT INTO lo VALUES ('gone');		-- the last offset of page 0
INSERT INTO lo SELECT CASE WHEN g = 1 THEN 'gone' ELSE 'keep' END
  FROM generate_series(1, 400) g;
CREATE VIEW lov AS SELECT ctid, ctid = format('(0,%s)', :lastoff)::tid AS at_last_offset,
  body, to_ftsdoc('simple', body) AS doc FROM lo;
SELECT at_last_offset, count(*) FROM lov WHERE body = 'gone' GROUP BY 1 ORDER BY 1;
CREATE INDEX lo_fts ON lo USING fts (to_ftsdoc('simple', body));

SET enable_seqscan = off;
-- both 'gone' rows, by every path: bitmap, count(*), fts_count and ranked
SELECT at_last_offset, body FROM lov WHERE doc @@@ 'gone'::ftsquery ORDER BY 1;
SELECT count(*) FROM lo WHERE to_ftsdoc('simple', body) @@@ 'gone'::ftsquery;
SELECT fts_count('lo_fts', 'gone'::ftsquery);
SELECT at_last_offset, body FROM (SELECT * FROM lov WHERE doc @@@ 'gone'::ftsquery
                                   ORDER BY doc <=> 'gone'::ftsquery LIMIT 5) s ORDER BY 1;
-- equal documents: equal lengths, hence equal scores
SELECT count(*) AS n, count(DISTINCT score) AS scores FROM fts_search('lo_fts', 'gone'::ftsquery, 5);

-- VACUUM tombstones the dead row, and a merge drops it
DELETE FROM lo WHERE ctid = format('(0,%s)', :lastoff)::tid;
VACUUM lo;
SELECT ndocs, ndeleted FROM fts_index_segments('lo_fts');
SELECT fts_vacuum('lo_fts');
SELECT ndocs, ndeleted FROM fts_index_segments('lo_fts');

-- new rows, one of which takes the freed slot (first on the pending list, then
-- in a segment): the old word does not find it, the new word does
INSERT INTO lo SELECT 'fresh' FROM generate_series(1, 300);
SELECT body FROM lov WHERE at_last_offset;
SELECT at_last_offset, body, count(*) FROM lov WHERE doc @@@ 'gone | fresh'::ftsquery GROUP BY 1, 2 ORDER BY 1, 2;
SELECT fts_merge('lo_fts');
SELECT at_last_offset, body, count(*) FROM lov WHERE doc @@@ 'gone | fresh'::ftsquery GROUP BY 1, 2 ORDER BY 1, 2;
SELECT fts_count('lo_fts', 'gone'::ftsquery) AS gone, fts_count('lo_fts', 'fresh'::ftsquery) AS fresh;
SELECT count(*), count(*) FILTER (WHERE at_last_offset) AS at_last_offset
  FROM (SELECT * FROM lov WHERE doc @@@ 'fresh'::ftsquery ORDER BY doc <=> 'fresh'::ftsquery LIMIT 400) s;

RESET enable_seqscan;
DROP TABLE lo CASCADE;
