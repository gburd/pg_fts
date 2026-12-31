-- index_privileges: the functions that take an index read it directly, so they
-- have to check the caller's rights to the table themselves.  fts_count and
-- fts_index_df let any user spell out a table they could not read.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS pg_fts;
CREATE ROLE regress_fts_owner;
CREATE ROLE regress_fts_other;
CREATE ROLE regress_fts_bypass BYPASSRLS;
CREATE SCHEMA ip;
GRANT USAGE, CREATE ON SCHEMA ip TO regress_fts_owner;
GRANT USAGE ON SCHEMA ip TO regress_fts_other, regress_fts_bypass;
GRANT EXECUTE ON FUNCTION fts_search(regclass, ftsquery, int), fts_anomalous_docs(regclass, int, int)
  TO regress_fts_owner, regress_fts_other, regress_fts_bypass;
SET search_path = ip, public;

SET ROLE regress_fts_owner;
CREATE TABLE secret (id int, owner text, body text, note text);
INSERT INTO secret VALUES (1, 'alice', 'the passphrase is xylophone42', 'n'), (2, 'bob', 'lunch menu', 'n');
CREATE INDEX secret_fts ON secret USING fts (to_ftsdoc('simple', body)) WHERE owner <> 'carol';
-- all four functions, one result or error each
CREATE FUNCTION try_all(idx regclass) RETURNS TABLE (fn text, result text) LANGUAGE plpgsql AS $$
DECLARE f text;
BEGIN
  FOREACH f IN ARRAY ARRAY['fts_count(%L, ''xylo*'')', 'fts_index_df(%L, ''xylophone42'')',
      '(SELECT count(*) FROM fts_search(%L, ''xylophone42''))', '(SELECT count(*) FROM fts_anomalous_docs(%L))'] LOOP
    fn := substring(f from 'fts_[a-z_]+');
    BEGIN
      EXECUTE format('SELECT ' || f, idx) INTO result;
    EXCEPTION WHEN OTHERS THEN result := sqlstate || ' ' || sqlerrm;
    END;
    RETURN NEXT;
  END LOOP;
END $$;
SELECT * FROM try_all('secret_fts');
-- the owner passes without a SELECT grant too
REVOKE ALL ON secret FROM regress_fts_owner;
SELECT * FROM try_all('secret_fts');
GRANT ALL ON secret TO regress_fts_owner;

SET ROLE regress_fts_other;
SELECT * FROM try_all('secret_fts');
-- column privileges: the indexed column alone is not enough, the predicate's counts
SET ROLE regress_fts_owner;
GRANT SELECT (body) ON secret TO regress_fts_other;
SET ROLE regress_fts_other;
SELECT * FROM try_all('secret_fts');
SET ROLE regress_fts_owner;
GRANT SELECT (owner) ON secret TO regress_fts_other;
SET ROLE regress_fts_other;
SELECT * FROM try_all('secret_fts');
-- an index on a plain ftsdoc column, and one on the whole row
SET ROLE regress_fts_owner;
CREATE TABLE plain (id int, d ftsdoc);
INSERT INTO plain VALUES (1, to_ftsdoc('simple', 'xylophone42'));
CREATE INDEX plain_fts ON plain USING fts (d);
-- (plpgsql: an SQL function would be inlined down to the one column it reads)
CREATE FUNCTION whole_doc(r secret) RETURNS ftsdoc LANGUAGE plpgsql IMMUTABLE AS $$ BEGIN RETURN public.to_ftsdoc('simple'::regconfig, r.body); END $$;
CREATE INDEX whole_fts ON secret USING fts (whole_doc(secret));
GRANT SELECT (id) ON plain TO regress_fts_other;
SET ROLE regress_fts_other;
SELECT fts_count('plain_fts', 'xylo*');
SELECT fts_count('whole_fts', 'xylo*');
SET ROLE regress_fts_owner;
GRANT SELECT (d) ON plain TO regress_fts_other;
GRANT SELECT (id, note) ON secret TO regress_fts_other;
SET ROLE regress_fts_other;
SELECT fts_count('plain_fts', 'xylo*');
SELECT fts_count('whole_fts', 'xylo*');

-- row-level security: refused when it applies to the caller
SET ROLE regress_fts_owner;
GRANT SELECT ON secret TO regress_fts_other, regress_fts_bypass;
ALTER TABLE secret ENABLE ROW LEVEL SECURITY;
CREATE POLICY p ON secret USING (owner = 'bob');
SELECT fts_count('secret_fts', 'xylo*') AS owner_count;
SET ROLE regress_fts_bypass;
SELECT fts_count('secret_fts', 'xylo*') AS bypassrls_count;
SET ROLE regress_fts_other;
SELECT * FROM try_all('secret_fts');
SELECT fts_count('secret_fts', 'lunch');
SELECT count(*) AS through_the_table FROM secret WHERE owner <> 'carol' AND to_ftsdoc('simple', body) @@@ 'xylo* | lunch'::ftsquery;
SET ROLE regress_fts_owner;
ALTER TABLE secret FORCE ROW LEVEL SECURITY;
SELECT fts_count('secret_fts', 'xylo*') AS owner_under_force_rls;
RESET ROLE;

-- every function rejects what is not an fts index with storage
CREATE TABLE part (id int, body text) PARTITION BY RANGE (id);
CREATE TABLE part1 PARTITION OF part FOR VALUES FROM (0) TO (100);
CREATE INDEX part_fts ON part USING fts (to_ftsdoc('simple', body));
CREATE INDEX plain_btree ON plain (id);
CREATE FUNCTION try_kind(idx regclass) RETURNS TABLE (fn text, result text) LANGUAGE plpgsql AS $$
DECLARE f text;
BEGIN
  FOREACH f IN ARRAY ARRAY['fts_count(%L, ''a'')', 'fts_index_df(%L, ''a'')', '(SELECT count(*) FROM fts_search(%L, ''a''))',
      '(SELECT count(*) FROM fts_anomalous_docs(%L))', '(SELECT s FROM fts_index_stats(%L) s)',
      '(SELECT count(*) FROM fts_index_segments(%L))', 'fts_index_nsegments(%L)'] LOOP
    fn := substring(f from 'fts_[a-z_]+');
    BEGIN
      EXECUTE format('SELECT ' || f, idx) INTO result;
    EXCEPTION WHEN OTHERS THEN result := sqlstate || ' ' || sqlerrm;
    END;
    RETURN NEXT;
  END LOOP;
END $$;
SELECT * FROM try_kind('part_fts');
SELECT * FROM try_kind('plain_btree');
SELECT * FROM try_kind('plain');

DROP SCHEMA ip CASCADE;
REVOKE EXECUTE ON FUNCTION fts_search(regclass, ftsquery, int), fts_anomalous_docs(regclass, int, int)
  FROM regress_fts_owner, regress_fts_other, regress_fts_bypass;
DROP ROLE regress_fts_owner, regress_fts_other, regress_fts_bypass;
