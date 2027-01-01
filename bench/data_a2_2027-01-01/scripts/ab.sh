#!/bin/bash
# ab.sh <rounds> <out> <arm=data ...>: e.g. stock16=arm0 now16=arm1; order rotated each round; lat.sql on trace (hn) and wq (docs)
set -uo pipefail
R=/nvme/bench; P=$R/pg18; export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH
N=$1; O=$R/$2; shift 2; mkdir -p $O; arms=("$@"); n=${#arms[@]}; RH=${RH:-5}; RD=${RD:-21}; HQ=${HQ:-$R/trq.tsv}; DQ=${DQ:-$HOME/a/wq.tsv}
for d in $R/arm*; do [ -d $d ] && pg_ctl -D $d -m fast -w stop >/dev/null 2>&1; done
for a in "${arms[@]}"; do [ -s $R/so/${a%%=*}.so ] && [ -d $R/${a#*=} ] || { echo "AB FAILED: no library or data for $a"; exit 1; }; done
for r in $(seq 1 $N); do for i in $(seq 0 $((n-1))); do a=${arms[$(( (r % 2 ? i : n-1-i) ))]}; so=${a%%=*}; D=$R/${a#*=}
  L=$($P/bin/pg_config --pkglibdir)/pg_fts.so; cp $R/so/$so.so $L && cmp -s $R/so/$so.so $L || { echo "AB FAILED: $so not installed"; exit 1; }; pg_ctl -D $D -l $D.log -w start >/dev/null
  psql -XAtqc "select pg_prewarm('hn_d'), pg_prewarm('docs_d')" >/dev/null
  cp $HQ $R/curq.tsv; psql -XAtq -v tab=hn -v reps=$RH -f ~/a/lat.sql > $O/$so.$r.hn 2>$O/$so.$r.err
  cp $DQ $R/curq.tsv; psql -XAtq -v tab=docs -v reps=$RD -f ~/a/lat.sql > $O/$so.$r.docs 2>>$O/$so.$r.err
  pg_ctl -D $D -m fast -w stop >/dev/null; done; done; echo AB_DONE $O
