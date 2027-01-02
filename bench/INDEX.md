# bench/ -- what is current and what is record

`bench/` is a **dated lab notebook**, not documentation. It is kept because the project's
credibility rests on being able to show how every number was produced, which
optimisations were tried and rejected, and which published figures were later retracted.
But 78 files with no index is unreadable, so this file says which ones to trust today.

**Rule:** a new measurement file gets a date suffix and one line here. If it supersedes an
earlier file, say so on both lines. C comments cite the CHANGELOG entry, never a file here.

## Current truth (read these)

| file | what it is |
|---|---|
| `BENCHMARK_SUMMARY.md` | **Start here.** Current numbers vs all measured competitors, the 8-run protocol, the correctness gate, the list of optimisations rejected by measurement, and the record of numbers published wrong and corrected. |
| `CORPUS_HN.md` | **Current: the HackerNews corpus** (second standing corpus, added 2026-11-23 after the 1.18.1 field report): source pinned to an open-index/hacker-news commit, construction, tiers smoke/1m/10m/full/150m (150m by replication), the query trace, and the scale test (`hn_corpus.py`, `hn_queries.py`, `hn_scale.sh`).  Smoke tier checked; the 10m/150m runs are ROADMAP M5. |
| `RESULTS_1200_2027-01-02.md` | **Current: the 1.20.0 scale run**, HackerNews 150M against 1.19.0: ranked median 3,820 -> 30 ms, build 900 -> 969 s. |
| `RESULTS_I21_2027-01-01.md` | **Current: updates beside ranked readers** after I21 (1.20.0), HackerNews 10M and Stack Overflow 59.7M. |
| `RESULTS_HN_2026-11-30.md` | **Current: the HN scale run** -- pg_fts 1.18.1 at 1m/10m/150m on an r6id.16xlarge (Fedora 45, PG 18.7): build time/size/peak RSS, index-vs-heap counts, a 4,000-statement trace (0 errors; the 1.18.0 wide-filter crash fixed at 150M), and the field OOM reproduced under a 64 GiB cgroup.  Finding: the phrase filter peaks 68.6 GB at 150M (ROADMAP I37).  Data `data_hn_2026-11-30/`.  **Partly superseded by `RESULTS_I35_2026-12-01.md`:** the `conc` OOM here ran shared_buffers=64GB under a 64 GiB cap (the buffer pool filled the cgroup), so it did not isolate the collect path. |
| `RESULTS_I22_2027-01-01.md` | **Current: memory and time of parallel builds** after I22 (1.20.0), HackerNews 10M. |
| `RESULTS_A2_2027-01-01.md` | **Current: ranked ANDs and ORs of common words** after A2 (1.20.0): the stored score pairs and the window walk, each alone and together, HackerNews 10M and Wikipedia 2.19M.  Supersedes section 3 of `RESULTS_1144_2026-10-28.md`. |
| `RESULTS_I44_2027-01-01.md` | **Current: first statement of a session, shared document lengths** after I44 (1.20.0), HackerNews 10M. |
| `RESULTS_1190_2026-12-31.md` | **Current: 1.19.0 against 1.18.8** -- small-table timings and HackerNews 10M; no slowdown, and why the first 10M comparison seemed to show one. |
| `RESULTS_1188_2026-12-31.md` | **The 1.18.8 scale run** -- 1.18.7 against the 1.18.8 candidate on HackerNews at 10M and 150M rows: 0 errors, index counts equal the heap, 8 clients under a 64 GiB cap, ranked and filter times alike, private memory unchanged.  Says which commit each part ran. |
| `RESULTS_I37_2026-12-02.md` | **Current: the phrase-filter OOM fix (1.18.4)** -- root cause (per-query context accumulating one analyzed doc per candidate in `bm25_recheck_exact`/`bm25_order_split`; the "26 GB" was VmHWM counting shared buffers), the per-tuple-context + malloc_trim fix, and the 150M A/B: worst phrase filter private peak 1488 -> 157 MiB, 8 clients 16000/16000 ok 0 OOM (stock 96/16000). Data `data_i37_2026-12-02/`. |
| `RESULTS_I35_2026-12-01.md` | **Current: collect-path memory A/B at 150M** -- stock 1.18.3 vs an abandoned per-segment streaming-getbitmap attempt (`wip/collect-streaming`).  Clean same-query VmHWM A/B: the BOOLEAN/OR collect is ~1 GB (not the hog); the PHRASE filter is ~26 GB (the hog, ROADMAP I37).  The streaming attempt changed OR by noise and only dented phrase ~20-25%, so it was NOT shipped.  Records the shared_buffers-vs-cgroup measurement flaw.  Data `data_i35_2026-12-01/`. |
| `../doc/COMPARISON_MATRIX.md` | Feature/perf matrix. Untested competitor capabilities are marked untested, never "No". TIN has a "not in this matrix" note, not a column. |
| `RESULTS_FIELD_METAL_2026-11-19.md` | **Current: the cross-engine run** -- pg_fts 1.18.0 vs pg_textsearch (1.5.1, main 8923a5ba), pg_search 0.27.0 (as shipped and `pnorms=true`), VectorChord-bm25 0.3.0 and GIN on EC2 metal (2x c6id.metal, 2x c7gd.metal, Fedora 45, XFS local NVMe), PG 18.7 and 19.0: latency with A/A and bootstrap verdicts, settled tps 1-256 clients, cold, build, size, counts, agreement.  Supersedes the 1.11.0 four-engine run for every engine and the 2026-10-15 run for pg_textsearch. Data `data_field_metal_2026-11-19/` (incl. the 50k smoke run's harness fixes as amendments). |
| `PROTOCOL_FIELD_METAL_2026-11-19.md` | Protocol for the above, written before any host launched, with 5 amendments from the smoke test. |
| `RESULTS_PGTS_METAL_2026-10-15.md` | **Superseded by `RESULTS_FIELD_METAL_2026-11-19.md` except for its concurrent-write band** -- pg_fts 1.13.0 vs pg_textsearch (HEAD a5fdfeb1, 1.5.1) on EC2 metal** (2x c6id.metal, 2x c7gd.metal, Fedora 44, XFS local NVMe): latency, settled tps 1-256 clients, cold, build, size, concurrent writes, ranking agreement. Data `data_pgts_metal_2026-10-15/` (incl. the 50k smoke run). |
| `PROTOCOL_PGTS_METAL_2026-10-15.md` | Protocol for the above, with 7 amendments (written before the run): pg_fts 1.13.0 vs pg_textsearch (HEAD a5fdfeb1 and v1.5.1) on EC2 metal (c6id.metal, c7gd.metal; two hosts each), Fedora 44, XFS on local NVMe; written before the run. |
| `RESULTS_P7_2026-11-03.md` | **Current: ROADMAP I27** -- jimdawdy-hub 7d347ff's four still-applicable scan-path ideas measured one at a time on c6id.metal against an A/A pair: none ported (p1 +5.0% on a collect-path count; p2-p4 inside noise). Data + patches `data_p7_2026-11-03/`. |
| `RESULTS_152_2026-11-03.md` | **Current: the 1.15.2 release record**: the 2026-11-02 report's repro.sql run unchanged on 1.15.1 and the fix (7.7 s -> 23 ms at the production step, 333x), and the gate on ebf966a (x86_64 + aarch64, PG 17/18, nix, ASan, upgrade from the 1.15.1 zip, per-commit). Data `data_152_2026-11-03/`. |
| `RESULTS_180_2026-11-19.md` | **Current: the 1.18.0 release record**: sparsemap 5.9.0 against what pg_fts stores (2,000-map 5.8.5->5.9.0 differential, CBMC cursor proofs, fuzz); c6id.metal A/B (ranked top-10 -31%, top-200 -17 to -21%, count -13%, identical results, VACUUM unchanged); the assert-build autovacuum abort (I33); the gate on 1b36fb8 (x86_64 + aarch64, PG 17.12/18.7/19.0 incl. an assert-enabled 19.0 TAP pass, upgrade from the v1.17.0 zip on 17/18/19). Data `data_180_2026-11-19/`. |
| `RESULTS_170_2026-11-09.md` | **Current: the 1.17.0 release record**: the avgdl report (2026-11-04) and its siblings (recently-dead build N -800, empty documents) reproduced on 1.16.0 and fixed; ranking vs REINDEX; two independent reviews; the gate on a80630a (x86_64 + aarch64, PG 17/18/19rc1, upgrade from the v1.16.0 PGXN zip incl. inflated-avgdl and recently-dead states, ASan, per-commit, nix with `--rebuild` reruns, coverage); c6id.metal A/B (VACUUM +3.2-3.9%, ranked +0.6-0.9%, identical ids); the churn report's script on both releases. Data, scripts and the three reports `data_170_2026-11-09/`. |
| `RESULTS_SM585_2026-11-05.md` | **Current: ROADMAP I29 closed** -- the sparsemap maintainers' 5.8.5 cursor fix checked claim by claim (ABI, reproducer, reachability, sm_next_member, speed, CBMC C1-C4) and its cost in pg_fts at the scattered-tombstone state (identical results; top-10 +1.2%, top-200 unchanged, A/A pair). Data + their reply `data_sm585_2026-11-05/`. |
| `RESULTS_160_2026-11-04.md` | **Current: the 1.16.0 release record**: the gate on 627ab4a (x86_64 + aarch64, PG 17/18: installcheck, TAP, hooks, ASan, upgrade from the v1.15.2 PGXN zip incl. the fts_vacuum expunge, per-commit 16/16, nix 6 checks, coverage). Scripts + logs `data_160_2026-11-04/gate160/`. |
| `RESULTS_CBMC_2026-11-03.md` | **Current: ROADMAP I28/I29** -- what `test/cbmc` proves and the shipped bugs it found (a corrupt FOR width byte made a ranked query read past the block, reproduced end to end; the same class in the doclen sidecar and decode_term; a 1-ulp-low BMW bound), the 35.7M-layout equivalence of the new column check, the sparsemap stale-hint finding, and the A/B cost of the fixes (none measurable, A/A pair). Data `data_cbmc_2026-11-03/`. |
| `RESULTS_CHURN_2026-11-02.md` | **Current: ROADMAP I25 + I26** -- ranked top-k after scattered deletes (sparsemap cursor head-walks; 3,640 -> 64 ms on 1.9M rows, reproduced on c6id.metal) and the BMW pivot clamp from jimdawdy-hub e4bba08 (wrong top-1 on 1.11.0-1.15.1, fixed; +0.3-2.4% NOISY). Data + scripts `data_churn_2026-11-02/`. |
| `RESULTS_M4_2026-10-29.md` | **Current: M4 + M1** -- pg_fts 1.15.1 vs pg_search 0.25.2, pg_textsearch 1.4.0, GIN on TIN's rig (i7i.8xlarge, 8 CPU / 32 GB cgroups, PG 18.6, 59.7M Stack Overflow posts, synthetic 2-15-word trace); one run per engine. Data + scripts `data_m4_2026-10-29/`. |
| `RESULTS_I23_2026-11-01.md` | **Current: ROADMAP I23 + the I19b readings skip** -- Codeberg #6's pure-OR 5-8% regression not reproduced (within 0.5% of 1.14.3, A/A up to 0.21%, two corpora, PG 17 + 18, c6id.metal pinned); 1b3ca35's readings skip 3.79 -> 0.077 ms (400k) and 618 -> 0.076 ms (640k), results identical. Data + scripts `data_i23_2026-11-01/`. |
| `RESULTS_151_2026-10-29.md` | **Current: the 1.15.1 release record**: I9a (1.15.0's chunked re-parse split HTML markup) fixed and checked byte-for-byte against an unchunked wide parser (32 of 32 probes), reviews 3-4, gate on 803f09a (x86_64 + aarch64, nix, ASan, upgrade from the 1.15.0 zip). |
| `RESULTS_150_2026-10-29.md` | **Current: the 1.15.0 release record** (EC2, Debian 13, x86_64 + aarch64): full gate on e50ff1a, two independent reviews (I4; the first found a UTF-8 split in I9, fixed), I3 on Neon (compute/storage separated) + `wal_consistency_checking`, the Codeberg #6 shape `build & (10 terms)` 15.3 -> 0.75 ms, the flush/dup race. Data + scripts `data_150_2026-10-29/`. |
| `RESULTS_1144_2026-10-28.md` | **Current: roadmap pass** (EC2 c6id.8xlarge, PG 17.10 / 18.6): I20, I8, I10, I19a, I19b, I17a, I9 fixed with failing-on-1.14.3 tests; I19 timings on the 400k corpus; A2 bound study on 2.19M Wikipedia (pairwise bound refuted, Pareto-frontier bound 643 -> 55 blocks); A1 build split; M2 NDCG on SciFact / NFCorpus vs pg_search 0.26.1 and ts_rank. Data + scripts `data_1144_2026-10-28/`. |
| `RESULTS_1143_2026-10-28.md` | **Current: 1.14.3** (EC2 c6id.8xlarge, PG 17.10 / 18.6): robinlahtinen's Codeberg #6-#10 reproduced on 1.14.2 and fixed (short `dfs` OOB read, `fts_index_df` pending df, partial-index estimate, ranked `absent & (a \| b)` walk; MSVC patch applied as sent) plus the pending-idf sibling; #6 timings with a cluster x `.so` swap control; the `vacuum_parallel` flake traced to other snapshots; review findings: ranked-scan SIGSEGV under frequent flushes (fixed, t/013) and the flush-window duplicate row (known issue I20). Final gate `data_1143_2026-10-28/gate_final.md`. Data + scripts `data_1143_2026-10-28/`. |
| `RESULTS_1142_2026-10-25.md` | **Current: 1.14.2** (EC2 c6id.8xlarge, PG 17.10 / 18.6): the pg.ddx.io 2026-10-24 report (index scan returns rows whose own `@@@` is false, one slot after a true match) reproduced on 1.10.0, kept through an in-place upgrade, cleared by REINDEX; 1.14.1 clean in every arm (commit-history corpus 3.7M rows, aborts, failed COPY, races with inline flushes). The documented check validated on both. Data + scripts `data_1142_2026-10-25/`. |
| `RESULTS_1141_2026-10-16.md` | **Current: 1.14.1 validation** (EC2 c6id.8xlarge, PG 17.10 / 18.6): the three pg.ddx.io-reported bugs reproduced on released 1.13.0/1.14.0 and fixed -- fts_matchsel with pending docs, VACUUM growth when the truncation is declined (parallel / reader), bulkdelete batch cap (RSS, cancel latency, cap sizes); tests vs mutants. Round 2 (review): wrong `count(*)` from partial / too-new / invalid indexes, small-sample estimate, plan-time cost, medians. Data + scripts `data_1141_2026-10-16/` (`r2/`). |
| `RESULTS_130_2026-10-15.md` | **Current: 1.13.0 vs 1.12.1** (GitHub PR #12 ported): EC2 gate x86_64 + aarch64 on PG 17/18, upgrade 1.12.1 -> 1.13.0 113/0, A/B of 10 ranked and bitmap queries on 2M rows. Data `data_130_2026-10-15/`. |
| `PLAN_1121_2026-10-14.md` | 1.12.1 plan (scan keys, NOT over phrase/fuzzy, NULL ORDER BY crash; GitHub #8 #9 #10), written before the code. Release qualification in `data_1121_2026-10-14/` (nix gate, CI run, normal-form ranked results identical to 1.12.0, 1.12.0 -> 1.12.1 upgrade 113/0). No timing claims. |
| `RESULTS_112_2026-10-09.md` | **Current: 1.12.0 vs 1.11.0** (I7, six hosts fast and slow): correctness gate, buffers per query, latency and throughput, and the release qualification (nix and aarch64 gates, churn, race, 1.11.0 -> 1.12.0 upgrade). Plan `PLAN_I7_2026-10-09.md`; data `data_i7_2026-10-09/` (first A/B) and `data_112_2026-10-09/` (release tree, `release/`). |
| `RESULTS_TPS_VARIANCE_2026-10-09.md` | Current: why throughput differs between runs on one EC2 instance type (host state, 4 KiB-page walk cost; ~27k vs ~17-20k rare tps, same binary), where the loss sits in pg_fts (buffer pin/lock atomics, shared doclen copy), shared vs private doclen on six hosts, and what is ruled out. Plan `PLAN_TPS_VARIANCE_2026-10-09.md`, data `data_tpsvar_2026-10-09/`. |
| `RESULTS_111_2026-10-09.md` | **Superseded by `RESULTS_FIELD_METAL_2026-11-19.md` (its concurrent-write band is not)**: the 1.11.0 release binary (PGXN zip) vs pg_textsearch 1.5.1, pg_search 0.26.1, VectorChord-bm25 0.3.0, aarch64, one host per engine, same night.** Latency (12 bands), settled throughput for every engine, cold, build, size; release vs 39b6a42 A/B (no change beyond +-5%); a concurrent-write correctness band. Data in `data_111_2026-10-09/`. Supersedes the scoreboard of `RESULTS_A_2026-10-07.md`, which stays the record of 1.11.0 vs 1.10.0. |
| `PROTOCOL_111_2026-10-09.md` | Current: the 1.11.0 release benchmark protocol (fixed before the run): release vs 39b6a42 A/B, competitors re-measured, settled throughput for every engine, a concurrent-write band. |
| `RESULTS_A_2026-10-07.md` | **Record of 1.11.0 at 39b6a42 (Approach A) vs 1.10.0 on the same host and index, and vs pg_textsearch 1.5.1, pg_search 0.26.0, VectorChord-bm25 0.3.0 on fresh hosts, aarch64.** Latency (12 bands), settled throughput, cold cache, build as an expression index. Protocol written first: `PROTOCOL_A_2026-10-07.md`. Run data in `data_A_2026-10-07/run/`; the development measurements behind each change (skippability, oracle checks, merge identity, mutants, prefetch, buffer ring) in `data_A_2026-10-07/` (`*_notes.txt`). Supersedes the scoreboard of the line below; that line stays the record of the 1.10.0 release run. |
| `data_A_2026-10-07/release/` | Current: the 1.11.0 release qualification. `gate_fixed_ada32aa.txt` and `upgrade_qual_ada32aa.txt` are the final gate and upgrade check; `concurrency/FIXED.txt` is the verification record of the four concurrency fixes (`concurrency/FINDINGS.txt` is the pre-fix finding); `size_results_39b6a42_vs_release.txt` compares the benchmarked binary with the release. `gate_aarch64_release.txt` and `gate_x86_nix_release.txt` are superseded (tree before the fixes). |
| `PROTOCOL_A_2026-10-07.md` | Current: the Approach A benchmark protocol (fixed before the run). |
| `PLAN_A_2026-10-07.md` | Record: the Approach A design (effective-length block bound, best-first, conjunctive walk, build, prefetch) and the alternatives rejected by measurement. |
| `RESULTS_110_2026-10-07.md` | **Record of the 1.10.0 release run: 1.10.0 vs pg_textsearch 1.5.1, pg_search 0.26.0, VectorChord-bm25 0.3.0, aarch64 (Graviton3), one host per engine.** Latency, 16/32/64-client throughput, size, build, match counts; the I6 shared-doclen A/B. Protocol written first: `PROTOCOL_110_2026-10-07.md`. Data in `data_110_2026-10-07/`. Supersedes the scoreboard of the line below. |
| `PROTOCOL_110_2026-10-07.md` | Current: the 1.10.0 benchmark protocol (fixed before the run). |
| `PLAN_I6_SHARED_DOCLEN_IMPL_2026-10-07.md` | Current: design of the shared doclen copies (shipped 1.10.0), including the visibility argument. |
| `RESULTS_191_2026-10-06.md` | Superseded by `RESULTS_110_2026-10-07.md` (scoreboard; x86, different rig). Record of the lazy phrase gate and the layout regression. 1.9.1 vs pg_textsearch 1.4.0 (same-day control). Leads every latency and throughput band, phrase included (34.8 vs 43.0 ms, lazy phrase gate); rare-term tps falls with client count (I6, cause measured, fix planned). Also the record of a 5% code-layout regression found and removed before release. Data in `data_191_2026-10-06/`. Supersedes the scoreboard of the line below. |
| `PLAN_PHRASE_GATE_2026-10-06.md` | Current: design of the lazy phrase gate (shipped 1.9.1). |
| `PLAN_I6_SHARED_DOCLEN_2026-10-06.md` | Current for the I6 diagnosis (evidence in `data_i6_2026-10-06/`); its design section is superseded by `PLAN_I6_SHARED_DOCLEN_IMPL_2026-10-07.md`. |
| `RESULTS_190_2026-10-01.md` | Superseded by `RESULTS_191_2026-10-06.md` (scoreboard). 1.9.0 vs pg_textsearch 1.4.0. Leads every latency and throughput band except phrase (3.2x behind); rare-term tps falls with oversubscription (known issue). Correctness and in-place-upgrade qualification. Supersedes the scoreboard of the line below. |
| `PLAN_C2_2026-10-01.md` | The C2 (dense high-df scoring) plan; shipped in 1.9.0. |
| `RESULTS_AC_PGTS_2026-10-01.md` | Superseded by `RESULTS_190_2026-10-01.md` (scoreboard); still the record of plans A + C1 and the WAND last-block bug. Plans A + C1 + follow-ups (branch `perf-a-limit-hint`, unreleased) and the head-to-head re-run on Debian 13: pg_fts now wins rare/mid/count/AND/OR/prefix and rare-term concurrency, ties common k10, loses common k100 (1.06x), common-term tps (0.85x) and phrase (3.4x). Also the WAND last-block recall bug found and fixed. Supersedes the scoreboard of the line below. Data in `data_perfA_2026-10-01/`, `data_perfC_2026-10-01/`, `data_h2h_2026-10-01/`. |
| `RESULTS_PGTS_2026-09-30.md` | **Current vs pg_textsearch.** pg_fts 1.8.6 vs pg_textsearch v1.4.0, single-client latency (3 passes) and concurrency at 16/32/64 clients, four parallel hosts. Also the query-form check that retracts September's rare-term claim. Data in `data_pgts_2026-09-30/`. Supersedes the pg_textsearch columns of the two files below. |
| `RESULTS_5WAY_159b_2026-09-06.md` | The latest 4-engine single-client latency run (pg_fts / pg_textsearch / pg_search / vchord; no GIN column despite the "5-way" name). **Its pg_fts column used `fts_search()` and the competitors `ORDER BY`** -- see CHANGELOG 1.8.6 Retracted. pg_search/vchord columns still current; pg_textsearch column superseded by `RESULTS_PGTS_2026-09-30.md`. |
| `RESULTS_C1X_CROSSENGINE_2026-09-11.md` | Concurrent throughput, 1/8/16/32 clients, cross-engine. Includes the correction of the "vchord collapses" claim. pg_textsearch rows superseded by `RESULTS_PGTS_2026-09-30.md` (16/32/64 clients). |
| `RESULTS_C2_INGEST_2026-09-11.md` | Ingest throughput and pending-list latency curve (pg_fts arm only). |
| `RESULTS_SPARSEMAP58_2026-09-30.md` | **Current.** sparsemap 5.8.0 (1.8.6) qualified at scale on EC2: 5M rows, delete+VACUUM x3, counts correct on both arms; VACUUM ~30% faster on the later rounds, build unchanged. Data in `data_sm58_2026-09-30/`. |
| `RESULTS_I1_2026-09-18.md` | **Bulk-ingest bloat: root cause found and fixed** (the merge was extend-only and never reused pages), plus two pre-existing deadlocks found and fixed on the way. Zero net growth over 30k and 100k row-per-txn docs; `fts_vacuum` finds nothing to reclaim. M3 (long ingest: no decay, only cycle noise) is appended. Supersedes the mechanism section of `RESULTS_KNOWN_ISSUES_2026-09-14.md`. |
| `RESULTS_KNOWN_ISSUES_2026-09-14.md` | The bulk-ingest bloat investigation as of 1.7.2: mechanism half-right (the XID gate binds only inside a single multi-row statement), 31% mitigation, and the retraction of the "one WAL record per page" claim. **Mechanism superseded by `RESULTS_I1_2026-09-18.md`.** |
| `RESULTS_FIELDSHAPE_2026-09-13.md` | The ~2.87M-doc / 1660-terms-per-doc field shape: the P0 that made an index permanently unvacuumable, its gdb isolation, and the fix. |
| *(vendored sparsemap)* | `vendor/sm.h` byte-identical to upstream; `vendor/sm.c` = upstream + the 9-line `SPARSEMAP_PREFIX` block. Re-vendored 5.4.0 -> 5.5.0 -> 5.5.1 -> 5.6.0 -> 5.7.0 -> 5.8.0; each time upstream's own suite is run against the vendored copy with the prefix defined empty (21/21 at 5.8.0, ASan+UBSan), and `test/fuzz/fuzz_smblob.c` round-trips our exact write/open path under ASan+UBSan. See CHANGELOG 1.6.1, 1.8.4, 1.8.5, 1.8.6. |
| `RESULTS_ABC_2026-09-17.md` | Count-path work: df fast-count tests, block-run VM checking measured at ~1% (kept as cleanup), verbatim-merge-copy withdrawn. |
| `NOTE_VS_TIN_2026-09-14.md`, `NOTE_TIN_FEASIBILITY_2026-09-14.md`, `NOTE_SIMD_VENUE_2026-09-14.md` | Competitive/architectural analysis of PlanetScale's TIN, what of it is reachable, and why SIMD does not belong in the vendored sparsemap. |
| `PLAN_ABC_2026-09-14.md` | The plan behind `RESULTS_ABC`; shows how reading the code moved all three items before implementation. |

## Design notes (still describe the shipped design)

| file | describes |
|---|---|
| `DESIGN_DOCLEN_SIDECAR.md` | The v4 per-segment doclen sidecar and the dual-read upgrade -- the precedent for every future format change. |
| `DESIGN_FIELD_ZONES_v4.md` | Field zones (`term:D` weighting). |
| `NOTE_WAND_PRUNING_2026-09-04.md` | Why WAND is exact here and what it does not prune. |
| `NOTE_RANKED_EXACTNESS_LATENT.md`, `NOTE_RANKED_RECALL.md`, `RANKED_SCAN_CORRECTNESS_INVESTIGATION.md` | The exact-top-k guarantee and its history. |
| `NOTE_PHRASE_POSITIONS.md`, `NOTE_PHRASE_POSITIONS_FIX.md`, `REVIEW_PHRASE_NOPOS.md` | Phrase semantics on positionless documents (1.6.0). |
| `NOTE_STRATEGY_TSVECTOR_HARDENING_UPSTREAM.md` | Relationship to upstream tsvector work. |

## Dated record (superseded or closed; keep for provenance)

**Investigations that are closed.** `P0_VACUUM_HANG_2026-09-10.md` (fixed 1.6.1),
`P1_VACUUM_NO_RECLAIM_2026-09-11.md` and `RESULTS_SELF_LIMITING_2026-09-12.md` (the
cleanup-growth chain, fixed across 1.6.1-1.7.1; four wrong hypotheses recorded honestly),
`RESULTS_P1_SCALE_AB_2026-09-13.md` (showed the P1 did not reproduce at 1M docs),
`DIAG_WORKER_FRAGMENTATION.md` + `REVIEW_WORKER_FRAGMENTATION.md`,
`NOTE_BUILD_FLUSH_QSORT_SPIN.md`, `RESULTS_MERGE_OOM.md`, `RESULTS_MERGE_MEMORY.md`,
`RESULTS_MERGE_VACUUM_DECODE.md`, `RESULTS_VACUUM_SCALE.md`, `RESULTS_SPARSEMAP_2026-09-08.md`,
`RESULTS_PARALLEL_MERGE_2026-09-08.md`, `RESULTS_GATING_2026-09-09.md`,
`RESULTS_ENCODING.md` + `NOTE_ENCODING_REVIEW_2026-09-06.md` (fixed 1.5.9).

**Profiles that motivated shipped changes.** `PROFILE_STEP0.md`, `NOTE_FORMAT_V3_PROFILE.md`,
`NOTE_PROFILE_COMMON_TERM_2026-09-06.md` (the 45%/37% breakdown still quoted),
`NOTE_PHRASE_PROFILE_2026-09-06.md` (the "90.70 ms phrase was not a phrase" correction),
`NOTE_RARE_MID_LATENCY_OPTIONS_2026-09-05.md`.

**Options considered and declined, with the reason.** `NOTE_IMPACT_ORDERING.md` (breaks
docid-ordered count/AND/phrase), `NOTE_META_WAH_ASSESSMENT.md`, `NOTE_PARALLEL_RANKED.md`
(built and reverted), `PLAN_HEAP_POSITIONS_OFF.md` (no-go: ~16% of a compressed column),
`PLAN_PARALLEL_SCAN.md`, `NOTE_ANOMALY_DETECTION.md`, `NOTE_SIZE_AND_SPEED.md`,
`NOTE_SIZE_SPEED_REPLAN.md`, `RESULTS_ANDOPT.md`.

**Superseded benchmark runs** (each replaced by the next; kept so the trend is auditable):
`RESULTS_V022.md`, `RESULTS_130_vs_122.md`, `RESULTS_4WAY.md`, `RESULTS_4WAY_2026-07-29.md`,
`RESULTS_VS_PGSEARCH.md`, `RESULTS_VS_PGSEARCH_WIKI.md`, `RESULTS_VS_VCHORD_PGTEXTSEARCH.md`,
`RESULTS_VS_CURRENT.md`, `RESULTS_WIKIPEDIA_2M.md`, `RESULTS_20M.md`, `RESULTS_BENCH_20M_100M.md`,
`NOTE_CORPUS_20M.md`, `RESULTS_SEGMENTED.md`, `RESULTS_P1_P4.md`, `RESULTS_HARDENING_2026-08.md`,
`RESULTS_5WAY_150_2026-08-28.md`, `RESULTS_5WAY_157_2026-09-01.md`, `RESULTS_5WAY_158_2026-09-04.md`,
`RESULTS_5WAY_159_2026-09-05.md`, `RESULTS_C1_UNDERLOAD_2026-09-11.md` (pg_fts-only precursor
to C1X), `COVERAGE_AUDIT_2026-09-10.md`.

**Historical plans.** `PLAN_4WAY_BENCHMARK.md`, `PLAN_5WAY_LOADED_2026-08.md`,
`PLAN_HARDENING_2026-08.md`, `PLAN_STORAGE_PERF_2026-08.md`, `NOTE_1_0_0_READINESS.md`,
`NOTE_COMPETITIVE_LANDSCAPE.md`.

## Data directories

`data_*` directories hold the raw logs/JSON behind a `RESULTS_*` file of the same date.
They are the evidence and are intentionally tracked. Harness scripts are `*.sh` here
(`underload.sh`, `ingest.sh`, `parity_check.sh`, `soak.sh`, `latency.sh`, `ndcg.py`).
