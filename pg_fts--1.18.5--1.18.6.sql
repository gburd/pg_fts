/* pg_fts--1.18.5--1.18.6.sql
 *
 * 1.18.6 re-vendors the sparsemap C source with the post-5.9.0 fixes
 * (sm_split ENOSPC atomicity, sm_rank NONE-slot count, fused-cardinality
 * perf).  No SQL object changes and no on-disk format change.  This upgrade
 * is a no-op.
 */
