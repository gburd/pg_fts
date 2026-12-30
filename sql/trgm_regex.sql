-- WITH (trigrams = on) must not change what a regex matches (1.18.8).  Compares
-- every pattern below through the index with the operator applied to the rows.
CREATE TABLE trx (id int, body text);
INSERT INTO trx SELECT row_number() OVER (), w FROM unnest(ARRAY[
  'apple', 'zebra', 'xy', 'foobarxy', 'a1b2cd', '1ab2cd', 'abcdefg', 'abxdefg', 'abdefg', 'abcccdefg',
  'colour', 'color', 'needle', 'a{2}bcdef', 'caf' || U&'\00E9', 'caf', 'cafx',
  U&'na\00EFve\00E9t\00E9', U&'na\00EFve\00E9']) w;
-- Terms of 60 to 75 bytes that end in the searched text, in ASCII and with
-- two-byte characters.  A term of 66 bytes has 64 trigrams, all stored; one of 67
-- bytes can lack its last.  A regex needs three trigrams to use the directory, so
-- /eedle/ lost terms from 69 bytes on.
INSERT INTO trx
SELECT 100 + n, substr((SELECT string_agg(chr(97 + i % 26) || (i * 7 % 90 + 10), '')
                          FROM generate_series(1, 60) i), 1, n - 6) || 'needle'
  FROM generate_series(60, 75) n;
INSERT INTO trx
SELECT 200 + n, substr((SELECT string_agg(chr(97 + i % 26) || (i * 7 % 90 + 10), '')
                          FROM generate_series(1, 60) i), 1, n - 58) ||
       (SELECT string_agg(chr(224 + i), '') FROM generate_series(1, 26) i WHERE i NOT IN (23, 24)) ||
       repeat(chr(228), 2) || 'needle'
  FROM generate_series(60, 75) n;
SELECT id, octet_length(body) AS bytes FROM trx WHERE id IN (166, 167, 266, 267) ORDER BY id;
INSERT INTO trx SELECT g, 'filler' || g FROM generate_series(1000, 3000) g;
CREATE INDEX trx_i ON trx USING fts (to_ftsdoc(body)) WITH (trigrams = on);

CREATE FUNCTION trx_cmp(p text, OUT heap bigint, OUT idx bigint, OUT same boolean)
LANGUAGE plpgsql AS $$
DECLARE q ftsquery := ('/' || p || '/')::ftsquery; a int[]; b int[];
BEGIN
  SELECT array_agg(id ORDER BY id) INTO a FROM trx WHERE fts_match(to_ftsdoc(body), q);
  SELECT array_agg(id ORDER BY id) INTO b FROM trx WHERE to_ftsdoc(body) @@@ q;
  heap := cardinality(a); idx := cardinality(b); same := a IS NOT DISTINCT FROM b;
END $$;
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM trx WHERE to_ftsdoc(body) @@@ '/needle/'::ftsquery;
SELECT p AS pattern, c.* FROM unnest(ARRAY[
  'needle', 'eedle', 'apple|zebra', '(foobar)?xy', '\dab\dcd', 'a\db\dcd', 'abc?defg', 'abc*defg', 'abc+defg',
  'ab.defg', 'ab[cx]defg', 'ab[]c]defg', 'ab[^x]defg', 'ab[[:alpha:]]defg', 'abc{0,1}defg', '^abcdefg$',
  'colou?r', '***=a{2}bcdef', '***:abcdefg', '(?i)ABCDEFG', '(?x)abc defg', U&'caf\00E9?', U&'na\00EFve\00E9(t\00E9)?',
  U&'na\00EFve\00E9t\00E9', 'le$', 'nosuchterm']) p, trx_cmp(p) c;
DROP TABLE trx;
DROP FUNCTION trx_cmp(text);
