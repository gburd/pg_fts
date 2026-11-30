# HackerNews scale run: pg_fts 1.18.1 at 1M, 10M and 150M (2026-11-30)

The HackerNews scale test (`bench/CORPUS_HN.md`, `bench/hn_scale.sh`) run on
EC2 for the first time, closing ROADMAP M5.  It confirms the 1.18.1 wide-filter
fix at the field's 150M-document scale and measures how the collect path's
memory grows with the corpus (ROADMAP I35).

## Host and corpus

| | |
|---|---|
| host | EC2 `r6id.16xlarge` (64 vCPU, 495 GiB, 1.7 TB local NVMe), us-east-2, `hound` account |
| OS, disk | Fedora 45, XFS `noatime` on the instance-store NVMe |
| PostgreSQL | 18.7 from source, `shared_buffers=64GB`, `maintenance_work_mem=24GB` (8GB for the build), autovacuum off |
| pg_fts | 1.18.1 (built from main, 4ef2a67) |
| corpus | `open-index/hacker-news` pinned at commit `c54ced59`, ODC-BY; 45,827,526 usable items.  The 150M tier is those items replicated 3.27x with offset ids (`bench/hn_corpus.py`). |

Tiers (each loaded into `hn(id bigint, content text)` plus a stored
`d ftsdoc` column, then indexed `USING fts (d)`):

| tier | rows | distinct items | corpus md5 | ftsdoc column fill | heap | index build | build peak RSS | index size |
|---|---|---|---|---|---|---|---|---|
| 1m | 1,000,000 | 1,000,000 | `ebbb43eb...` | 39 s | 1,177 MB | 7.7 s | 1,072 MiB | 96 MB |
| 10m | 10,000,000 | 10,000,000 | `56f1e848...` | 414 s | 12 GB | 69 s | 3,365 MiB | 2,126 MB |
| 150m | 150,000,000 | 45,827,526 | `f4c6de2c...` | 6,753 s | 187 GB | 877 s (14.6 min) | 21,010 MiB (20.5 GB) | 26 GB |

(The ftsdoc fill is a single `UPDATE hn SET d = to_ftsdoc(...)` over the whole
table; at 150M it dominates the load at 113 min.  It is a harness cost, not an
index cost: a real load would compute the column during COPY.  See Caveats.)

## Correctness

Every tier's index count equals a forced heap scan for three probe terms
(`hn_scale.sh` check phase; a mismatch or a zero fails the run):

| term | 1m | 10m | 150m |
|---|---|---|---|
| rust | 89 | 16,513 | 816,530 |
| postgres | 498 | 9,182 | 212,140 |
| people | 126,951 | 1,265,220 | 19,795,279 |

## The 1.18.1 fix holds at 150M

The field report was pg_fts 1.18.0 raising `invalid memory alloc request size`
on a wide boolean filter over 150M HackerNews documents (549 of 3,762
queries).  Here, on 1.18.1, the 4,000-statement trace (2,000 queries, each as a
bare `count(*)` filter and a ranked top-10) ran with **0 errors at every
tier, including 150M**.  The crash is gone.

## Single-client cost by band (filter form; the collect path)

Median ms and peak backend RSS (`VmHWM`), per band, filter (`count(*)`) form:

| band | 1m ms / peak | 10m ms / peak | 150m ms / peak |
|---|---|---|---|
| and_2 | 2 / 97 MiB | 9 / 495 MiB | 171 / 4,953 MiB |
| or_2 | 2 / 95 MiB | 10 / 423 MiB | 228 / 4,176 MiB |
| or_4 | 4 / 80 MiB | 29 / 464 MiB | 516 / 4,226 MiB |
| or_8 | 7 / 71 MiB | 74 / 325 MiB | 1,186 / 4,223 MiB |
| phrase_2 | 5 / 801 MiB | 54 / 9,742 MiB | 748 / 68,557 MiB |

The ranked top-10 form of the same queries is bounded by k and never
approached these numbers; the wide-OR ranked queries are slow at 150M (2.5 to
8 s, the WAND path over very common disjunction terms) but their memory is
bounded.

## Memory grows with the match set (ROADMAP I35), and phrase is the worst

- A bare wide-OR filter over 150M rows peaks at 3.4 to 5.0 GiB (it
  materialises a TID set proportional to the match, which for these terms is
  tens of millions of rows).  That is roughly linear in the corpus: ~0.4 GiB
  at 10M, ~4 GiB at 150M.
- **The phrase filter is far worse: 68.6 GiB peak at 150M**, against 0.8 GiB at
  1M and 9.7 GiB at 10M.  The phrase/proximity collect path carries
  position-bearing candidates, so its per-match footprint is much larger than
  a plain TID set.  This is a distinct, bigger memory issue than the wide-OR
  filter the field reported, and it is new as a measured number (ROADMAP I37).

## The field OOM reproduced under a memory cap (conc phase)

The concurrency phase runs the 2,000 filter statements from 8 clients at once,
with the server started inside a `systemd-run --scope -p MemoryMax=64G`
cgroup, so an OOM is contained rather than taking the host:

| tier | conc result |
|---|---|
| 1m | ok=16,000 failed=0 |
| 10m | ok=16,000 failed=0 |
| 150m | **ok=96 failed=15,904** |

At 150M the cgroup OOM-killer reaped the cluster (`dmesg`: "Memory cgroup out
of memory: Killed process ... postgres" in the `MemoryMax=64G` scope;
`oom_dmesg.txt`).  This is Zishuo's field report reproduced exactly: on
1.18.1 a single such filter completes, but 8 concurrent whole-corpus filters
still exceed 64 GiB.  The 1.18.1 CHANGELOG says so in its scope note; this
measures it.  The fix for the aggregate pressure is ROADMAP I35 (a streaming
or bitmap-only collect path); phrase is I37.

## Caveats

- One run per tier, one host; these are scale and memory figures, not a
  tuned latency benchmark.
- The ftsdoc column is filled by a whole-table UPDATE, which is why the 150M
  load took ~2 h.  It inflates the heap transiently (187 GB at 150M, roughly
  double the base) and is a harness artefact; an index build straight from a
  `to_ftsdoc` expression index, or computing the column during COPY, avoids
  it.  Noted for the next run.
- Zishuo's own 3,762-query trace is still not in hand (he offered it).  This
  trace reproduces the shape; his would let us match his 549/3,762 figure
  directly.

Data: `bench/data_hn_2026-11-30/` (per-tier `run.log`, `trace_results.tsv`,
`conc.txt`, `hn_corpus.lock.json`; `150m/oom_dmesg.txt`).
