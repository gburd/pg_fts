#!/bin/bash
# cold.sh: index buffers per ranked trace query (warm, EXPLAIN BUFFERS) and cold latency (server restarted + OS cache dropped before EACH query), base vs final2
set -uo pipefail
until grep -q "LAST_DONE\|LAST FAILED" ~/a/last.out; do sleep 10; done
R=/nvme/bench; P=$R/pg18; export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH; L=$(pg_config --pkglibdir)/pg_fts.so; O=$R/cold; mkdir -p $O; rm -f $O/*.txt
cat > /tmp/buf.sql <<'X'
SET client_min_messages=warning; SET enable_seqscan=off; SET enable_bitmapscan=off; SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE tq(i int, band text, q text);
\copy tq from '/nvme/bench/trq.tsv'
CREATE FUNCTION pg_temp.b(q text) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE j json; f ftsquery := to_ftsquery('english', q);
BEGIN IF f::text = '' THEN RETURN NULL; END IF;
 EXECUTE format('EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) SELECT id FROM hn WHERE d @@@ %1$L::ftsquery ORDER BY d <=> %1$L::ftsquery LIMIT 10', f) INTO j;
 RETURN (j->0->'Plan'->>'Shared Hit Blocks')::bigint + (j->0->'Plan'->>'Shared Read Blocks')::bigint; END $$;
SELECT 1 FROM (SELECT pg_temp.b('people')) z \g /dev/null
SELECT i, band, pg_temp.b(q) FROM tq ORDER BY i;
X
python3 - <<'PY'
# 24 cold queries: every 18th of the trace's ranked ones that are ORs or ANDs
q=[l.rstrip('\n').split('\t') for l in open('/nvme/bench/trq.tsv')]; q=[x for x in q if x[1]!='phrase_2'][::16][:24]
open('/nvme/bench/coldq.tsv','w').write(''.join('\t'.join(x)+'\n' for x in q))
PY
for x in base16:arm0 final216:arm1; do so=${x%%:*}; D=$R/${x#*:}; cp $R/so/$so.so $L; cmp $R/so/$so.so $L || exit 1
 pg_ctl -D $D -l $D.log -w start >/dev/null; psql -XAtq -f /tmp/buf.sql > $O/buf.$so.txt; pg_ctl -D $D -m fast -w stop >/dev/null; done
for r in 1 2; do for x in base16:arm0 final216:arm1; do so=${x%%:*}; D=$R/${x#*:}; cp $R/so/$so.so $L; cmp $R/so/$so.so $L || exit 1
 while IFS=$'\t' read -r i b q; do pg_ctl -D $D -m fast -w stop >/dev/null 2>&1; sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null; pg_ctl -D $D -l $D.log -w start >/dev/null
  psql -XAtq -c "set enable_seqscan=off" -c "set enable_bitmapscan=off" -c "set max_parallel_workers_per_gather=0" -c "\\timing on" -c "select id from hn where d @@@ to_ftsquery('english', \$q\$$q\$q\$) order by d <=> to_ftsquery('english', \$q\$$q\$q\$) limit 10" < /dev/null | sed -n "s/^Time: \([0-9.]*\) ms.*/$i $b \1/p" >> $O/cold.$so.$r.txt; done < $R/coldq.tsv; pg_ctl -D $D -m fast -w stop >/dev/null 2>&1; done; done
echo COLD_DONE
