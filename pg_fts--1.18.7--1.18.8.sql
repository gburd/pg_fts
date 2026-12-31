/* pg_fts--1.18.7--1.18.8.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_fts UPDATE TO '1.18.8'" to load this file. \quit

-- A NULL text, configuration or weight gives NULL (it crashed the server).
ALTER FUNCTION to_ftsdoc(regconfig, text, "char") STRICT;

-- Analyzing a document is expensive; at the default cost the planner re-analyzed
-- a whole table rather than use the index.  Same cost as to_tsvector().
ALTER FUNCTION to_ftsdoc(text) COST 100;
ALTER FUNCTION to_ftsdoc(regconfig, text) COST 100;
ALTER FUNCTION to_ftsdoc(regconfig, text, "char") COST 100;

-- d <=> q scores with the statistics of the fts index that covers d, in every
-- plan.  The second function is for a query that is not a constant; "internal"
-- keeps it out of reach of SQL.
CREATE FUNCTION fts_distance_support(internal)
RETURNS internal
AS 'MODULE_PATHNAME', 'fts_distance_support'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION fts_query_with_statistics(ftsquery, internal)
RETURNS ftsquery
AS 'MODULE_PATHNAME', 'fts_query_with_statistics'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
GRANT EXECUTE ON FUNCTION fts_query_with_statistics(ftsquery, internal) TO PUBLIC;
ALTER FUNCTION fts_distance(ftsdoc, ftsquery) SUPPORT fts_distance_support;
ALTER FUNCTION fts_distance_commutator(ftsquery, ftsdoc) SUPPORT fts_distance_support;
