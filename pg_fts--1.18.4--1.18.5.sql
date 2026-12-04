/* pg_fts--1.18.4--1.18.5.sql
 *
 * 1.18.5 removes the input text from an ftsquery parse-error message (so a
 * failed search is not written verbatim to the server log).  C-only; no SQL
 * object changes and no on-disk format change.  This upgrade is a no-op.
 */
