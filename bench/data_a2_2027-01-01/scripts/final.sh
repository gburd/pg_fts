#!/bin/bash
# final.sh: arms  base = f6367e6, index without pairs | pairs = base + b's commit + the pairs, also for single words, old walks, index with pairs
#                 walk = final code, index without pairs | final = final code, index with pairs.   3 layouts each, 2 rounds, order reversed.
# Then the same with 5 more segments of 20,000 documents in hn (arm "segs" = base + dd4d721 added there), then 3 alternating index builds per side.
set -euo pipefail
R=/nvme/bench; P=$R/pg18; export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH
for n in base segs final; do [ -d $R/src_$n ] && mv $R/src_$n $R/old_src_$n.$RANDOM; mkdir -p $R/src_$n; tar xf ~/a/t_$n.tar -C $R/src_$n; done
rsync -a --delete $R/src_segs/ $R/src_pairs/
python3 - <<'PY'
p='/nvme/bench/src_pairs/pg_fts_am_scan.c'; s=open(p).read(); a="bestfirst_collect(&cs[ci], false, &one)"; assert s.count(a)==1; open(p,'w').write(s.replace(a,"bestfirst_collect(&cs[ci], true, &one)"))
p='/nvme/bench/src_segs/pg_fts_am_scan.c'; s=open(p).read(); a="bestfirst_collect(&cursors[c], true, &hdr[c])"; assert s.count(a)==1; open(p,'w').write(s.replace(a,"bestfirst_collect(&cursors[c], false, &hdr[c])"))
PY
for n in base segs pairs final; do bash ~/a/mkarm.sh $n $R/src_$n; done
for a in 16 32 64; do cp $R/so/final$a.so $R/so/walk$a.so; done
A=(); for a in 16 32 64; do A+=(base$a=arm0 pairs$a=arm1 walk$a=arm0 final$a=arm1); done
bash ~/a/ab.sh 2 of1 "${A[@]}" | tail -1
# several segments
for x in 0:base16 1:final16; do d=$R/arm${x%%:*}; m=$R/arm${x%%:*}m; [ -d $m ] || cp -a --reflink=always $d $m
 L=$(pg_config --pkglibdir)/pg_fts.so; cp $R/so/${x#*:}.so $L; cmp $R/so/${x#*:}.so $L; pg_ctl -D $m -l $m.log -w start >/dev/null
 if [ "$(psql -XAtqc "select fts_index_nsegments('hn_d')")" = 1 ]; then for i in 1 2 3 4 5; do psql -XAtqc "set pg_fts.pending_flush_threshold=20000" -c "insert into hn select id + 100000000 * $i, content, d from hn where id in (select id from hn order by id offset $((i*1000000)) limit 20000)"; done; psql -XAtqc "vacuum analyze hn" -c checkpoint; fi
 echo "arm${x%%:*}m segments: $(psql -XAtqc "select string_agg(ndocs::text, ' ') from fts_index_segments('hn_d')") pending $(psql -XAtqc "select * from fts_index_stats('hn_d')")"; pg_ctl -D $m -m fast -w stop >/dev/null; done
A=(); for a in 16 32 64; do A+=(base$a=arm0m segs$a=arm0m walk$a=arm0m final$a=arm1m); done
RD=1 bash ~/a/ab.sh 2 of2 "${A[@]}" | tail -1
# builds
for r in 1 2 3; do for x in bb0:base16 bb1:final16; do [ -d $R/${x%%:*} ] || cp -a --reflink=always $R/base $R/${x%%:*}; bash ~/a/mkidx.sh ${x%%:*} ${x#*:} | grep build_s; done; done
echo FINAL_DONE
