# A distance over a partitioned table reads the statistics of partitions that the
# query does not touch.  It must not lock those tables: DDL that waits for one, or
# holds one and goes on to its indexes, would deadlock with the query.

setup
{
    CREATE EXTENSION IF NOT EXISTS pg_fts;
    CREATE TABLE sd (id int, d ftsdoc) PARTITION BY RANGE (id);
    CREATE TABLE sd1 PARTITION OF sd FOR VALUES FROM (0) TO (100);
    CREATE TABLE sd2 PARTITION OF sd FOR VALUES FROM (100) TO (200);
    CREATE TABLE sd3 PARTITION OF sd FOR VALUES FROM (200) TO (300);
    INSERT INTO sd SELECT g, to_ftsdoc('simple', 'alpha w' || g) FROM generate_series(1, 199) g;
    CREATE INDEX sd_d ON sd USING fts (d) WITH (doclen_sidecar = off);
    CREATE TABLE se (id int, d ftsdoc) PARTITION BY RANGE (id);
    CREATE TABLE se1 PARTITION OF se FOR VALUES FROM (0) TO (100);
    CREATE TABLE se2 PARTITION OF se FOR VALUES FROM (100) TO (200);
    INSERT INTO se SELECT id, d FROM sd;
    CREATE INDEX ON se1 USING fts (d);
    CREATE INDEX ON se2 USING fts (d);
    CREATE TABLE arch AS SELECT * FROM sd;
    CREATE INDEX ON arch USING fts (d);
    CREATE FUNCTION best() RETURNS TABLE (id int, x float8) LANGUAGE sql STABLE
      AS 'SELECT id, d <=> ''alpha''::ftsquery FROM arch';
    CREATE TABLE plain AS SELECT generate_series(1, 9) AS id;
    CREATE FUNCTION top_or_zero() RETURNS int LANGUAGE plpgsql STABLE AS $$
      DECLARE r int;
      BEGIN SELECT b.id INTO r FROM best() b ORDER BY x, id LIMIT 1; RETURN r;
      EXCEPTION WHEN lock_not_available THEN RETURN 0; END $$;
    CREATE VIEW sv AS SELECT id, (SELECT min(x) FROM best() b WHERE b.id = se.id) AS archived FROM se;
}

teardown
{
    DROP VIEW sv;
    DROP FUNCTION best(), top_or_zero();
    DROP TABLE sd, se, arch, plain;
}

session reader
step r_begin    { BEGIN; SELECT count(*) FROM sd3; SELECT count(*) FROM sd2; }
step r_commit   { COMMIT; }

session ddl
step d_begin    { BEGIN; }
step d_lock2    { LOCK TABLE sd2; }
step d_lock3    { LOCK TABLE sd3; }
step d_trunc2   { TRUNCATE sd2; }
step d_trunc3   { TRUNCATE sd3; }
step d_trunc1   { TRUNCATE sd1; }
step d_trunce2  { TRUNCATE se2; }
step d_trunce1  { TRUNCATE se1; }
step d_lockf    { LOCK TABLE arch; }
step d_sleep    { SELECT pg_sleep(0.5); }
step d_rollback { ROLLBACK; }
step d_commit   { COMMIT; }

session query
setup           { LOAD 'pg_fts'; }
step q          { SELECT (d <=> 'alpha'::ftsquery) < 2 AS ok FROM sd WHERE id = 17; }
step qv         { SELECT count(id) FROM sv WHERE id < 50; }
step qf         { SELECT id, x > 0.9 AS has_statistics FROM best() WHERE id = 17; }
step qn         { SET lock_timeout = '200ms'; SELECT count(*) FROM plain WHERE id = top_or_zero(); RESET lock_timeout; }
step qe         { SELECT (d <=> 'alpha'::ftsquery) < 2 AS ok FROM se WHERE id = 17; }

# the DDL waits for the reader; the query does not wait for the DDL
permutation r_begin d_trunc3 q r_commit
permutation r_begin d_trunc2 q r_commit
# the DDL has the table, but not yet its indexes
permutation d_begin d_lock3 q d_trunc3 d_commit
permutation d_begin d_lock2 q d_trunc2 d_commit
# the DDL has another partition with its indexes, and goes on to that of the query
permutation d_begin d_trunc2 q d_trunc1 d_rollback
# the same where only the partitions have indexes
permutation d_begin d_trunce2 qe d_trunce1 d_rollback
# the DDL has a table that only a function reads, in a column that nobody reads
permutation d_begin d_lockf qv d_rollback
# the DDL has the table of a function that is read: wait for it, and use its statistics
permutation d_begin d_lockf qf d_sleep d_rollback
# a statement without a distance, whose planning calls a function that catches the
# error of a ranked statement
permutation d_begin d_lockf qn d_sleep d_rollback qn
