/* pg_fts--1.18.1--1.18.2.sql
 *
 * 1.18.2 fixes two scan-side defects in C (a ranked query returning rows out
 * of BM25 order when the planner chose a bitmap heap scan plus Sort, and a
 * ranked query containing a phrase overrunning MaxAllocSize); neither changes
 * any SQL object or the on-disk format.  This upgrade is a no-op: the new
 * shared library is all that changes.
 */
