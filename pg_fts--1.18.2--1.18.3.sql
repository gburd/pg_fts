/* pg_fts--1.18.2--1.18.3.sql
 *
 * 1.18.3 fixes one scan-side defect in C: the commuted spelling of the ranked
 * ORDER BY (ftsquery <=> ftsdoc, the operator's declared commutator) returned
 * rows out of BM25 order for the same reason the canonical spelling did before
 * 1.18.2.  No SQL object changes, no on-disk format change.  This upgrade is a
 * no-op: the new shared library is all that changes.
 */
