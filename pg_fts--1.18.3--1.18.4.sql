/* pg_fts--1.18.3--1.18.4.sql
 *
 * 1.18.4 bounds the per-backend memory of a phrase/NEAR filter over a
 * common-term candidate set (the scan's heap-recheck and ranked-scoring loops
 * evaluated the indexed expression into the per-query context, accumulating one
 * ftsdoc per candidate).  C-only; it adds one GUC (pg_fts.phrase_pos_budget_mb)
 * and changes no SQL object and no on-disk format.  This upgrade is a no-op.
 */
