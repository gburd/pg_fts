#!/bin/bash
# mkarm.sh <name> <srcdir>: build 3 code layouts of a tree into $R/so/<name>{16,32,64}.so
set -uo pipefail
R=/nvme/bench; P=$R/pg18; mkdir -p $R/so; rm -f $R/so/$1{16,32,64}.so
for a in 16 32 64; do d=$R/b_$1$a; mkdir -p $d; rsync -a --delete --exclude '*.o' --exclude '*.bc' --exclude '*.so' $2/ $d/
 (cd $d && make -s clean PG_CONFIG=$P/bin/pg_config; make -s -j16 with_llvm=no PG_CONFIG=$P/bin/pg_config COPT="-falign-functions=$a -falign-loops=$a") > $d.log 2>&1 || { echo "BUILD $1$a FAILED"; grep -m3 error $d.log; exit 1; }
 cp $d/pg_fts.so $R/so/$1$a.so & done; wait; for a in 16 32 64; do [ -s $R/so/$1$a.so ] || { echo "MKARM FAILED: $1$a"; exit 1; }; done; md5sum $R/so/$1{16,32,64}.so
