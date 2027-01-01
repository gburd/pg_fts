#!/bin/bash
# fin2.sh: after the faster pack/find: 4 alternating build rounds (base, final2), then single words: header bound (h) vs pairs (final2), 3 layouts
set -euo pipefail
R=/nvme/bench; rsync -a --delete /nvme/a/src/pg_fts/ $R/src_final2/; rsync -a --delete /nvme/a/src/pg_fts/ $R/src_h/
python3 - <<'PY'
p='/nvme/bench/src_h/pg_fts_am_scan.c'; s=open(p).read(); a="			v[n].bound = wand_frontier_bound(c, bh, v[n].bound);\n"; assert s.count(a)==1; open(p,'w').write(s.replace(a,""))
PY
bash ~/a/mkarm.sh final2 $R/src_final2; bash ~/a/mkarm.sh h $R/src_h
for r in 1 2 3 4; do o="bb0:base16 bb1:final216"; [ $((r%2)) = 0 ] && o="bb1:final216 bb0:base16"; for x in $o; do bash ~/a/mkidx.sh ${x%%:*} ${x#*:} | grep "build_s\|FAILED"; done; done
HQ=$R/sq_hn.tsv DQ=$R/sq_docs.tsv RH=11 bash ~/a/ab.sh 2 osingle2 h16=arm1 final216=arm1 h32=arm1 final232=arm1 h64=arm1 final264=arm1 | tail -1
echo FIN2_DONE
