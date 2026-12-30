-- maintenance_edges (1.18.8): builds, merges and VACUUMs at the edges.
SET client_min_messages = warning;

-- An unlogged index writes its empty image to the init fork.  It went to the
-- main fork, so the index was unusable after a crash (t/016 crashes a server).
CREATE UNLOGGED TABLE me_ul (id int, body text);
CREATE INDEX me_ul_fts ON me_ul USING fts (to_ftsdoc('simple', body));
SELECT pg_relation_size('me_ul_fts', 'init') / current_setting('block_size')::int AS init_blocks,
       pg_relation_size('me_ul_fts') / current_setting('block_size')::int AS main_blocks;
DROP TABLE me_ul;
