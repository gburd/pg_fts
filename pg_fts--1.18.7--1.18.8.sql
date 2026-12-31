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
