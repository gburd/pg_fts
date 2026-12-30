-- term_too_long (1.18.8): a term whose dictionary entry does not fit an empty
-- page was written past the end of that page, into the next shared buffer: a
-- crash, or wrong counts and a CHECKPOINT that failed from then on.  It is now
-- an error, raised before any page is written, for every way a term gets in.
-- The ftsdocs are written out, so no analyzer limit can hide the case.
SET client_min_messages = warning;
SELECT current_setting('block_size')::int - 52 AS maxlen \gset

CREATE FUNCTION ltdoc(c text, len int) RETURNS ftsdoc LANGUAGE sql IMMUTABLE AS
  $$ SELECT format('''%s'':1', repeat(c, len))::ftsdoc $$;
-- how the statement failed, and whether the message quotes the term
CREATE FUNCTION lt_try(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE d text;
BEGIN
  EXECUTE stmt;
  RETURN 'accepted';
EXCEPTION WHEN program_limit_exceeded THEN
  GET STACKED DIAGNOSTICS d = PG_EXCEPTION_DETAIL;
  RETURN sqlerrm || ' / ' || d || CASE WHEN sqlerrm || d ~ 'zzz' THEN ' LEAK' ELSE '' END;
END $$;

CREATE TABLE lt (id int, d ftsdoc);
CREATE INDEX lt_fts ON lt USING fts (d);

-- insert: the longest term that fits is indexed, one byte more is refused
INSERT INTO lt VALUES (1, ltdoc('a', :maxlen)), (2, ltdoc('b', :maxlen));
SELECT lt_try(format('INSERT INTO lt VALUES (3, ltdoc(''z'', %s))', len))
  FROM (VALUES (:maxlen + 1), (:maxlen + 60), (:maxlen * 2), (60000)) v(len);
-- the pending list and its flush: the longest term a pending page holds, and
-- a refused document next to accepted ones
INSERT INTO lt VALUES (4, ltdoc('c', :maxlen - 32)), (5, 'short');
SELECT lt_try(format('INSERT INTO lt VALUES (6, ''other''), (7, ltdoc(''z'', %s))', :maxlen + 1));
-- merge
SELECT fts_merge('lt_fts');
SELECT ndocs, nterms FROM fts_index_segments('lt_fts');

-- everything accepted is found, and the pages on disk are sound
CHECKPOINT;
SET enable_seqscan = off;
SELECT (SELECT count(*) FROM lt WHERE d @@@ repeat('a', :maxlen)::ftsquery) AS a,
       (SELECT count(*) FROM lt WHERE d @@@ repeat('b', :maxlen)::ftsquery) AS b,
       (SELECT count(*) FROM lt WHERE d @@@ repeat('c', :maxlen - 32)::ftsquery) AS c,
       (SELECT count(*) FROM lt WHERE d @@@ 'short'::ftsquery) AS short,
       (SELECT count(*) FROM lt WHERE d @@@ 'other'::ftsquery) AS other;
RESET enable_seqscan;

-- build, with every kind of index
DROP INDEX lt_fts;
INSERT INTO lt VALUES (8, ltdoc('z', :maxlen + 1));
SELECT lt_try('CREATE INDEX lt_fts ON lt USING fts (d)' || opt)
  FROM (VALUES (''), (' WITH (positions = on)'), (' WITH (trigrams = on)'), (' WITH (doclen_sidecar = off)')) v(opt);
DELETE FROM lt WHERE id = 8;
VACUUM lt;
CREATE INDEX lt_fts ON lt USING fts (d);
SELECT fts_count('lt_fts', repeat('a', :maxlen)::ftsquery) AS a, fts_count('lt_fts', 'short'::ftsquery) AS short;

DROP TABLE lt;
DROP FUNCTION lt_try(text);
DROP FUNCTION ltdoc(text, int);
