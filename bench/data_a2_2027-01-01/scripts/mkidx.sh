#!/bin/bash
# mkidx.sh <arm data name> <so name>: copy base, build both indexes with that library (time, size, segments, checksum of block kinds)
set -uo pipefail
R=/nvme/bench; P=$R/pg18; export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH
for d in $R/arm*; do [ -d $d ] && pg_ctl -D $d -m fast -w stop >/dev/null 2>&1; done
[ -d $R/$1 ] || cp -a --reflink=always $R/base $R/$1
(cd $R/b_${2} && make -s install PG_CONFIG=$P/bin/pg_config with_llvm=no >/dev/null 2>&1); L=$($P/bin/pg_config --pkglibdir)/pg_fts.so; cp $R/so/$2.so $L && cmp -s $R/so/$2.so $L || { echo "MKIDX FAILED: $2 not installed"; exit 1; }
pg_ctl -D $R/$1 -l $R/$1.log -w start >/dev/null
q() { psql -X -q -At -v ON_ERROR_STOP=1 "$@"; }
for t in hn docs; do q -c "drop index if exists ${t}_d" 2>/dev/null; q -c "select pg_prewarm('$t')" >/dev/null; s=$(date +%s.%N); q -c "create index ${t}_d on $t using fts(d)"
 echo "$1 $2 $t build_s $(echo "$(date +%s.%N)-$s" | bc) size $(q -c "select pg_relation_size('${t}_d')") segs $(q -c "select fts_index_nsegments('${t}_d')")"; done
q -c "vacuum analyze hn" -c "vacuum analyze docs" -c checkpoint
for t in hn docs; do python3 ~/a/blk.py $R/$1/$(q -c "select pg_relation_filepath('${t}_d')"); done
pg_ctl -D $R/$1 -m fast -w stop >/dev/null
