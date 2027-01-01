#!/usr/bin/env python3
"""rnd.py <seed>: one randomized round as psql input.  Top-k of the index scan vs a sequential scan that scores every
row with the same statistics (bm25_rank_doc) and sorts by (distance, ctid).  Prints R|seed|compared|nonempty|mismatches|config."""
import random, sys
seed = int(sys.argv[1]); r = random.Random(seed); big = len(sys.argv) > 2
ndoc = r.choice([300, 900, 2000, 4000]) if r.random() < .6 else r.choice([8000, 15000]) if r.random() < .8 or not big else 40000
if big: ndoc = max(ndoc, 15000)
voc = r.choice([6, 12, 30, 80]); zipf = r.choice([1.0, 1.6, 2.5, 4.0]); maxlen = r.choice([4, 15, 60, 200])
burst = r.choice([0, 3, 12, 60]); pos = r.random() < .5; side = r.choice(['on', 'on', 'on', 'off', 'mixed', 'mixed']); weights = r.random() < .25
nflush = r.choice([0, 0, 1, 3, 6]); pend = r.choice([0, 0, 1, 40]); dele = r.choice([0, 0, .02, .3, .9]); reuse = r.random() < .5
T = f"t{seed}"
def doc(g):   # a document: skewed words, one of them repeated, blocks of rows with their own length
    w = f"(1 + floor(power(random(), {zipf}) * {voc}))::int"
    body = f"(SELECT string_agg('w' || {w}, ' ') FROM generate_series(1, 1 + (random() * {maxlen} * (CASE WHEN ({g} / 200) % 3 = 0 THEN 0.1 ELSE 1 END))::int + 0 * {g}))"
    if burst: body += f" || CASE WHEN random() < 0.3 THEN repeat(' w' || {w}, 1 + (power(random(), 3) * {burst})::int) ELSE '' END"
    if r.random() < .3: body = f"CASE WHEN {g} % 50 = 7 THEN '' ELSE {body} END"
    d = f"to_ftsdoc('simple', {body})"
    return f"setftsweight({d}, (ARRAY['A','B','C','D'])[1 + {g} % 4]::\"char\")" if weights else d
o = []
p = o.append
p("SET client_min_messages = warning; SET max_parallel_workers_per_gather = 0; SET max_parallel_maintenance_workers = %d;" % r.choice([0, 0, 2]))
p(f"SELECT setseed({r.random():.6f}) IS NULL \\g /dev/null")
p(f"CREATE TABLE {T} (id int, d ftsdoc) WITH (autovacuum_enabled = off);")
p(f"INSERT INTO {T} SELECT g, {doc('g')} FROM generate_series(1, {ndoc}) g;")
p(f"CREATE INDEX {T}_i ON {T} USING fts (d) WITH (positions = {'on' if pos else 'off'}, doclen_sidecar = {'off' if side in ('off', 'mixed') else 'on'});")
if side == 'mixed': p(f"ALTER INDEX {T}_i SET (doclen_sidecar = on);")
if dele: p(f"DELETE FROM {T} WHERE random() < {dele};")
if dele and r.random() < .7: p(f"VACUUM {T};")
base = ndoc
for i in range(nflush):
    n = r.choice([1, 60, 130, 700])
    p(f"SET pg_fts.pending_flush_threshold = {max(n, 1)};")
    p(f"INSERT INTO {T} SELECT g, {doc('g')} FROM generate_series({base + 1}, {base + n}) g;"); base += n
    if dele and r.random() < .4: p(f"DELETE FROM {T} WHERE id % 7 = {i};")
    if reuse and r.random() < .3: p(f"VACUUM (INDEX_CLEANUP on) {T};")
p("SET pg_fts.pending_flush_threshold = 0;")
if pend: p(f"INSERT INTO {T} SELECT g, {doc('g')} FROM generate_series({base + 1}, {base + pend}) g;")
if r.random() < .2: p(f"SELECT fts_merge('{T}_i') \\g /dev/null")
if r.random() < .5: p(f"ANALYZE {T};")
def w(): return "w%d" % (1 + int(r.random() ** r.choice([1, 2]) * (voc + 1)))
def q():
    k = r.randrange(16)
    if k < 5: return " | ".join(w() for _ in range(r.choice([2, 2, 3, 3, 4, 5, 8, 15])))
    if k < 7: return " & ".join(w() for _ in range(r.choice([2, 2, 3, 4])))
    if k == 7: return f"{w()} <-> {w()}"
    if k == 8: return f"{w()} <{r.choice([2, 3])}> {w()} <-> {w()}"
    if k == 9: return f"{w()} & ({w()} | {w()})"
    if k == 10: return f"({w()} | {w()} | {w()}) & ({w()} | {w()})"
    if k == 11: return f"{w()} & !{w()}"
    if k == 12: return f"({w()} | {w()}) & !({w()} | {w()}) & {w()}"
    if k == 13: return r.choice([f"({w()} <-> {w()}) | {w()}", f"({w()} <-> {w()}) & {w()} & {w()}", f"{w()} | !{w()}", f"!({w()} & {w()}) & {w()}"])
    if k == 14: return r.choice([f"{w()}:A | {w()}", f"{w()}:AB & {w()}", f"w1* | {w()}", f"{w()} & w2*"])
    return w()
p(f"""CREATE FUNCTION pg_temp.full(qs text, OUT t text[], OUT x text[]) LANGUAGE sql SET pg_fts.bestfirst = off AS $f$
  -- k above every match count: no threshold ever, so nothing is skipped and ties are sorted by (score, tid)
  SELECT array_agg(ctid::text ORDER BY score DESC, ctid), array_agg(score::text ORDER BY score DESC, ctid) FROM fts_search('{T}_i', qs::ftsquery, 10000000) $f$;
CREATE FUNCTION pg_temp.cmp(qs text, k int) RETURNS int[] LANGUAGE plpgsql AS $f$
DECLARE a text[]; ax text[]; b text[]; bx text[]; f record; g record; why text;
 s text := format('SELECT array_agg(c ORDER BY n), array_agg(x::text ORDER BY n) FROM (SELECT row_number() OVER () n, c, x FROM (SELECT ctid::text c, (d <=> %L::ftsquery) x FROM {T} WHERE d @@@ %L::ftsquery ORDER BY d <=> %L::ftsquery %s LIMIT %s) z) y', qs, qs, qs, '%s', '%s');
BEGIN
  SET LOCAL enable_seqscan = off; SET LOCAL enable_bitmapscan = off; SET LOCAL enable_sort = off; SET LOCAL enable_indexscan = on;
  EXECUTE format(s, '', k) INTO a, ax;
  SET LOCAL enable_seqscan = on; SET LOCAL enable_indexscan = off; SET LOCAL enable_sort = on;
  EXECUTE format(s, ', ctid', 'ALL') INTO b, bx;
  SELECT * INTO f FROM pg_temp.full(qs);
  SELECT array_agg(ctid::text) t, array_agg(score::text) x INTO g FROM fts_search('{T}_i', qs::ftsquery, k);
  -- 1 the distances, in order, against the sequential scan; 2 the same documents in all; 3, 4 documents, order and raw scores against the full walk
  IF ax IS DISTINCT FROM bx[1:k] THEN why := 'distances';
  ELSIF (SELECT array_agg(u ORDER BY u) FROM unnest(f.t) u) IS DISTINCT FROM (SELECT array_agg(u ORDER BY u) FROM unnest(b) u) THEN why := 'documents';
  ELSIF a IS DISTINCT FROM f.t[1:k] THEN why := 'scan order';
  ELSIF g.t IS DISTINCT FROM f.t[1:k] OR g.x IS DISTINCT FROM f.x[1:k] THEN why := 'search scores';
  END IF;
  IF why IS NOT NULL THEN
    RAISE WARNING 'MISMATCH seed {seed} k % q % in %: % % % %', k, qs, why, cardinality(a), cardinality(b), cardinality(f.t), cardinality(g.t);
    RETURN ARRAY[1, 1, 1];
  END IF;
  RETURN ARRAY[1, (cardinality(a) > 0)::int, 0];
END $f$;""")
vals = ", ".join(f"($q${q()}$q$, {r.choice([1, 3, 10, 10, 10, 50, 300, 100000])})" for _ in range(40))
p(f"SELECT 'R', {seed}, sum(c[1]), coalesce(sum(c[2]), 0), sum(c[3]), 'n={ndoc} voc={voc} pos={int(pos)} side={side} w={int(weights)} flush={nflush} pend={pend} del={dele} seg=' || (SELECT count(*) FROM fts_index_segments('{T}_i')) || ' tomb=' || (SELECT count(*) FILTER (WHERE ndeleted > 0) FROM fts_index_segments('{T}_i')) FROM (SELECT pg_temp.cmp(q, k) c FROM (VALUES {vals}) v(q, k)) z;")
p(f"DROP TABLE {T};")
print("\n".join(o))
