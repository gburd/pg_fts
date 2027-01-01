#!/bin/bash
# last.sh: the committed code (final2) vs base, one and several segments, 3 layouts, 2 rounds; then fuzz; then the ondisk proofs on both trees
set -uo pipefail
R=/nvme/bench; for f in pg_fts_for.h pg_fts_am.c pg_fts_am_scan.c; do cmp /nvme/a/src/pg_fts/$f $R/src_final2/$f || { echo "LAST FAILED: final2 is not the synced tree"; exit 1; }; done
A=(); for a in 16 32 64; do A+=(base$a=arm0 final2$a=arm1); done; bash ~/a/ab.sh 2 of4 "${A[@]}" | tail -1
A=(); for a in 16 32 64; do A+=(segs$a=arm0m final2$a=arm1m); done; RD=1 bash ~/a/ab.sh 1 of5 "${A[@]}" | tail -1
(cd /nvme/a/src/pg_fts/test/fuzz && timeout 900 bash run.sh > ~/a/fuzz.out 2>&1; echo "fuzz rc $?")
for t in /nvme/a/src/pg_fts $R/src_base; do (cd $t/test/cbmc; s=$SECONDS; CBMC_TIMEOUT=2400 bash run.sh ondisk > /tmp/cb_$(basename $t).out 2>&1; echo "cbmc ondisk $t rc $? $((SECONDS-s)) s") & done; wait
echo LAST_DONE
