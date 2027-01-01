#!/bin/bash
# rnd.sh <pg> <from> <to> <out> [big]: rounds in parallel, 12 databases on the dev.sh server of <pg>
set -uo pipefail
V=$1; A=$2; B=$3; O=/nvme/a/rnd/$4; BIG=${5:-}; mkdir -p $O; P=/nvme/a/pg$V/bin
case $V in 17) o=17;; 18) o=18;; 19) o=19;; 17c) o=27;; 18c) o=28;; esac; export PGPORT=$((6200+o)) PGHOST=/tmp PGUSER=admin PGDATABASE=postgres
N=${N:-12}; for i in $(seq 0 $((N-1))); do ( $P/psql -XAtqc "drop database if exists rnd$i" -c "create database rnd$i" 2>/dev/null; $P/psql -XAtqc "create extension pg_fts" -d rnd$i
 for s in $(seq $((A+i)) $N $B); do python3 ~/a/rnd.py $s $BIG | $P/psql -XAtq -d rnd$i >> $O/$i.out 2>> $O/$i.err; done; $P/psql -XAtqc "drop database rnd$i" ) & done; wait
echo "rounds $(cat $O/*.out | grep -c '^R|') of $((B-A+1)); $(cat $O/*.out | awk -F'|' '/^R/{c+=$3;n+=$4;m+=$5;if($6!~/seg=1 /)s++;if($6!~/tomb=0/)t++}END{print "comparisons " c ", with rows " n ", mismatches " m ", rounds with several segments " s ", with tombstones " t}')"
cat $O/*.err | sort | uniq -c | sort -rn | head -${ERR:-6}; echo RND_DONE
