#!/bin/bash
# held.sh: after final.sh: (1) trace queries 501..1000, never used while the walk was tuned; (2) peak memory of the widest ORs, old and new
set -euo pipefail
until grep -q "FINAL_DONE" ~/a/final.out; do sleep 10; pgrep -f "bash a/final.sh" >/dev/null || { grep -q FINAL_DONE ~/a/final.out || { echo "HELD FAILED: final.sh ended early"; exit 1; }; }; done
R=/nvme/bench; P=$R/pg18; export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH
python3 - <<'PY'
import re
q=[]
for l in open('/nvme/hn/trace.tsv'):
    b,f,s=l.rstrip('\n').split('\t')
    if f=='ranked': q.append((b,re.search(r"\$q\$(.*?)\$q\$",s).group(1)))
open('/nvme/bench/held.tsv','w').write(''.join("%d\t%s\t%s\n"%(1000+i,b,t) for i,(b,t) in enumerate(q[500:1000])))
PY
A=(); for a in 16 32 64; do A+=(base$a=arm0 pairs$a=arm1 walk$a=arm0 final$a=arm1); done
HQ=$R/held.tsv RD=1 bash ~/a/ab.sh 1 of3 "${A[@]}" | tail -1
L=$(pg_config --pkglibdir)/pg_fts.so
for x in base16:arm0 final16:arm1; do cp $R/so/${x%%:*}.so $L; cmp $R/so/${x%%:*}.so $L; pg_ctl -D $R/${x#*:} -l $R/${x#*:}.log -w start >/dev/null
 for q in "'the' | 'to' | 'a' | 'of' | 'and' | 'is' | 'in' | 'that'" "'people' | 'work' | 'time' | 'like' | 'use' | 'think' | 'make' | 'good' | 'get' | 'want' | 'way' | 'know' | 'thing' | 'need' | 'year'" "'people' & 'time'"; do
  echo "mem ${x%%:*} [$q] $(psql -XAtq -c "set enable_seqscan=off" -c "set enable_bitmapscan=off" -c "set max_parallel_workers_per_gather=0" -c "select count(*) from (select id from hn where d @@@ to_ftsquery('english', \$q\$'rust'\$q\$) order by d <=> to_ftsquery('english', \$q\$'rust'\$q\$) limit 10) z" -c "select 'anon kB before ' || (regexp_match(pg_read_file('/proc/' || pg_backend_pid() || '/status'), 'RssAnon:\s+(\d+)'))[1]" -c "select count(*), (select sum(x) from unnest(fts_index_df('hn_d', to_ftsquery('english', \$q\$$q\$q\$))) x) as postings from (select id from hn where d @@@ to_ftsquery('english', \$q\$$q\$q\$) order by d <=> to_ftsquery('english', \$q\$$q\$q\$) limit 10) z" -c "select 'anon kB after ' || (regexp_match(pg_read_file('/proc/' || pg_backend_pid() || '/status'), 'RssAnon:\s+(\d+)'))[1]" | tr '\n' ' ')"; done
 pg_ctl -D $R/${x#*:} -m fast -w stop >/dev/null; done
echo HELD_DONE
