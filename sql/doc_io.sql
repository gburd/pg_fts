-- ftsdoc construction, concatenation and input/output (1.18.8).
\set VERBOSITY terse

-- a NULL argument gives NULL; it crashed the server
SELECT to_ftsdoc('simple', NULL::text, 'A') IS NULL AS null_text,
       to_ftsdoc('simple', 'a', NULL) IS NULL AS null_weight,
       to_ftsdoc(NULL::regconfig, 'a', 'A') IS NULL AS null_config;
SELECT proisstrict FROM pg_proc
 WHERE oid = 'to_ftsdoc(regconfig, text, "char")'::regprocedure;
-- and from C, for a server that has the new library but not yet the new SQL
ALTER FUNCTION to_ftsdoc(regconfig, text, "char") CALLED ON NULL INPUT;
CREATE TABLE dio_null (a text, b text);
INSERT INTO dio_null VALUES ('x', NULL), (NULL, 'y'), ('x', 'y');
SELECT count(*) AS rows_with_a_document FROM dio_null
 WHERE (to_ftsdoc('simple', a, 'A') || to_ftsdoc('simple', b, 'B')) IS NOT NULL;
CREATE INDEX dio_null_i ON dio_null
  USING fts ((to_ftsdoc('simple', a, 'A') || to_ftsdoc('simple', b, 'B')));
ALTER FUNCTION to_ftsdoc(regconfig, text, "char") STRICT;
DROP TABLE dio_null;

-- positions on a later term only: an error, not a read past the array
SELECT $$'a':1 'b':1@1$$::ftsdoc;
SELECT $$'a':1@1 'b':1$$::ftsdoc;

-- a word longer than 2047 bytes is dropped but keeps its position and length
SET client_min_messages = warning;
SELECT n, to_ftsdoc('x ' || repeat('a', n) || ' y') @@@ (repeat('a', n))::ftsquery AS found,
       to_ftsdoc('x ' || repeat('a', n) || ' y') @@@ 'x <2> y'::ftsquery AS gap_kept,
       ftsdoc_length(to_ftsdoc('x ' || repeat('a', n) || ' y')) AS len
  FROM (VALUES (2047), (2048), (60000)) v(n);
SELECT to_ftsdoc(repeat('a', 2048))::text = '' AS only_long_word,
       ftsdoc_length(to_ftsdoc(repeat('a', 2048))) AS len;
CREATE TABLE dio_long (id int, body text);
CREATE INDEX dio_long_i ON dio_long USING fts (to_ftsdoc(body));
INSERT INTO dio_long VALUES (1, repeat('a', 60000)), (2, 'short ' || repeat('b', 9000));
SELECT fts_count('dio_long_i', 'short') AS short, fts_count('dio_long_i', 'b*') AS long_word;
DROP TABLE dio_long;
RESET client_min_messages;
SELECT to_ftsdoc('x ' || repeat('a', 2048));

-- three fields: stopwords in the first two must not make positions overlap
SELECT to_ftsdoc('english', 'the state of the union', 'A') ||
       to_ftsdoc('english', 'the tgl', 'B') ||
       to_ftsdoc('english', 'union rules', 'C') AS doc;
SELECT ftsdoc_length(a) AS a, ftsdoc_length(b) AS b, ftsdoc_length(a || b) AS ab
  FROM (SELECT to_ftsdoc('english', 'the state of the union') AS a,
               to_ftsdoc('english', 'the tgl') AS b) s;
-- no phrase match across fields that are not adjacent
SELECT (to_ftsdoc('english', 'plan of the', 'A') || to_ftsdoc('english', 'query', 'B') ||
        to_ftsdoc('english', 'cache', 'C')) @@@ to_ftsquery('english', '"plan query"') AS over_stopwords,
       (to_ftsdoc('english', 'plan', 'A') || to_ftsdoc('english', 'of the query', 'B') ||
        to_ftsdoc('english', 'cache', 'C')) @@@ to_ftsquery('english', '"query cache"') AS adjacent;
-- an empty or all-stopword field does not drop the other fields' positions
SELECT f, (to_ftsdoc('english', f, 'A') || to_ftsdoc('english', 'vacuum full', 'C'))
            @@@ to_ftsquery('english', '"vacuum full" & vacuum:C') AS left_empty,
       (to_ftsdoc('english', 'vacuum full', 'C') || to_ftsdoc('english', f, 'A'))
            @@@ to_ftsquery('english', '"vacuum full" & vacuum:C') AS right_empty
  FROM (VALUES (''), ('the of')) v(f);
-- a side with terms but no positions still gives a position-free document
SELECT to_ftsdoc(strip(to_tsvector('simple', 'a'))) || to_ftsdoc('simple', 'b') AS no_positions;
-- a tsvector's length counts lexemes, so its highest position is the larger one
SELECT to_ftsdoc('x:9'::tsvector) || to_ftsdoc('simple', 'y') AS after_gap;
-- more positions than the lengths add up to (one word can give several lexemes)
SELECT length((d || d)::text) > 0 AS many_positions
  FROM (SELECT ('''a'':' || 5000 || '@' || string_agg('1', ',') || ' #1')::ftsdoc AS d
          FROM generate_series(1, 5000)) s;

-- text and binary round trips keep terms, positions and length
CREATE TABLE dio_src (id int, d ftsdoc);
INSERT INTO dio_src VALUES
  (1, to_ftsdoc('the quick brown fox')),
  (2, to_ftsdoc('english', 'the quick brown fox of the and of the')),
  (3, to_ftsdoc('english', '')),
  (4, to_ftsdoc('english', 'the state of the union', 'A') || to_ftsdoc('english', 'the tgl', 'B')),
  (5, to_ftsdoc(strip(to_tsvector('simple', 'a b c')))),
  (6, to_ftsdoc(to_tsvector('english', 'the quick brown fox'))),
  (7, $$'a':2@1,1 'b':1@1$$),
  (8, $$'a':3 #7$$);
SELECT id, d, ftsdoc_length(d) AS len FROM dio_src ORDER BY id;
COPY dio_src TO '/tmp/pg_fts_dio.bin' (FORMAT binary);
CREATE TABLE dio_bin (LIKE dio_src);
COPY dio_bin FROM '/tmp/pg_fts_dio.bin' (FORMAT binary);
SELECT count(*) AS rows, bool_and(s.d::text = b.d::text AND ftsdoc_length(s.d) = ftsdoc_length(b.d)) AS binary_ok,
       bool_and(s.d::text = s.d::text::ftsdoc::text AND ftsdoc_length(s.d) = ftsdoc_length(s.d::text::ftsdoc)) AS text_ok
  FROM dio_src s JOIN dio_bin b USING (id);
DROP TABLE dio_src, dio_bin;
-- text written by an older release has no length: the highest position stands in
SELECT ftsdoc_length($$'brown':1@3 'fox':1@4 'quick':1@2$$) AS with_positions,
       ftsdoc_length($$'a':3 'b':1$$) AS without;
SELECT $$'a':1 #$$::ftsdoc;
SELECT $$'a':1 #0$$::ftsdoc;
SELECT $$'a':1 #3 'b':1$$::ftsdoc;
SELECT $$'a':1 #99999999999999999999$$::ftsdoc;
SELECT $$'a':2@2,1$$::ftsdoc;
SELECT '#5 is raw text'::ftsdoc;
-- binary input: a term that is not valid text is refused, for both types
CREATE TABLE dio_recv (d ftsdoc);
CREATE TABLE dio_recvq (q ftsquery);
CREATE FUNCTION dio_file(msg bytea) RETURNS void LANGUAGE plpgsql AS $$
DECLARE o oid := lo_from_bytea(0, '\x5047434f50590aff0d0a00000000000000000000' ||
                                  '\x01'::bytea || int4send(octet_length(msg)) || msg || '\xffff');
BEGIN
  PERFORM lo_export(o, '/tmp/pg_fts_dio.bin');
  PERFORM lo_unlink(o);
END $$;
-- version 4, 1 term, length 9, no positions; term length 2, tf 1, 'ab'
SELECT dio_file('\x000400000001000000090000000002000000016162') AS written;
COPY dio_recv FROM '/tmp/pg_fts_dio.bin' (FORMAT binary);
SELECT d, ftsdoc_length(d) AS len FROM dio_recv;
SELECT dio_file('\x0004000000010000000900000000020000000161ff') AS written;
COPY dio_recv FROM '/tmp/pg_fts_dio.bin' (FORMAT binary);
-- version 2, 1 item: a plain term of length 2
SELECT dio_file('\x00020000000101000000000000000000000261ff') AS written;
COPY dio_recvq FROM '/tmp/pg_fts_dio.bin' (FORMAT binary);
DROP TABLE dio_recv, dio_recvq;
DROP FUNCTION dio_file(bytea);
