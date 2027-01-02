# Security Policy

## Reporting a vulnerability

**Do not open a public issue for a security vulnerability.**

Report privately to the maintainer via Codeberg: open a confidential/private
report on <https://codeberg.org/gregburd/pg_fts>, or contact the maintainer
directly.

<!-- TODO(maintainer): add a dedicated security contact address here (e.g. a
     PGP-encrypted email). Until then, private reports go through Codeberg. -->

Please include:

- the pg_fts version (`SELECT extversion FROM pg_extension WHERE extname = 'pg_fts';`)
  and the PostgreSQL major version,
- a description of the issue and its impact,
- a reproduction (SQL and/or a minimal C repro) if you have one.

You will get an acknowledgement, a fix or mitigation plan, and credit in the
release notes if you want it.

## Supported versions

Security fixes are made in a new release of the current **1.20.x** line only.
Every release from 0.2.0 on upgrades to it in place (`ALTER EXTENSION pg_fts UPDATE`).

| Version          | Supported |
|------------------|-----------|
| latest 1.20.x    | Yes       |
| anything earlier | No        |

## Security surface: `trusted = true`

pg_fts is a **trusted** extension (`trusted = true` in `pg_fts.control`). This
means a database user who is **not** a superuser but holds `CREATE` privilege on
the current database can run `CREATE EXTENSION pg_fts` — the same trust level
PostgreSQL grants to contrib modules like `pg_trgm` and `btree_gin`.

Implications a reviewer should keep in mind:

- Every C function installed by the extension runs with the privileges of the
  role that *invokes* it, but the extension objects are created by a superuser-
  equivalent bootstrap during `CREATE EXTENSION`. A trusted extension must
  therefore not expose a way for an unprivileged installer/caller to escalate
  privileges or read/write outside their own authorization.
- The extension's SQL functions operate only on `ftsdoc`/`ftsquery` values, the
  `fts` index, and the caller's own tables (via `regclass` arguments that are
  permission-checked by the normal catalog/ACL path). It adds no
  filesystem, network, or `SECURITY DEFINER` surface.
- All input at trust boundaries (`ftsdoc_in`, `ftsdoc_recv`, `ftsquery_in`,
  `ftsquery_recv`) is validated before use, so a hostile `COPY`/`pg_dump`
  restore of a stored `ftsdoc`/`ftsquery` column cannot corrupt memory.
- `fts_count`, `fts_index_df`, `fts_search` and `fts_anomalous_docs` read an index
  directly. They require `SELECT` on the table, or on every column the index uses, and
  refuse when row-level security applies to the caller; the table's owner needs no
  grant. `fts_search` and `fts_anomalous_docs` are also revoked from `PUBLIC`; a
  superuser grants them.
- Ranking uses statistics of the whole table, including on a table with row-level
  security. A user who can select `doc <=> query` sees distances that depend on how
  many hidden rows contain a word, so they can estimate how common a word is in rows
  the policy hides. If that matters, do not expose `<=>` or `fts_bm25` scores on such a table, or give
  each security domain its own table or partition.

If you believe the trusted marking enables an escalation that a trusted contrib
extension should not, that is exactly the kind of report we want — see above.
