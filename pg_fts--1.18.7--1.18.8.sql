/* pg_fts--1.18.7--1.18.8.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_fts UPDATE TO '1.18.8'" to load this file. \quit

-- A NULL text, configuration or weight gives NULL (it crashed the server).
ALTER FUNCTION to_ftsdoc(regconfig, text, "char") STRICT;
