#!/bin/bash
# compat.sh <old tag>: two equal tables; index a built by the OLD library, index b by the NEW one.  Then the OLD library queries, deletes, vacuums,
# flushes and merges both, and the NEW one queries both.  Every pair of outputs must be equal and not empty.
set -uo pipefail
T=$1; CTL=${2:-}; R=/nvme/bench/compat; P=$R/pg17; D=$R/data_$T$CTL$RANDOM; mkdir -p $R; [ -d $P ] || cp -a /nvme/pg17 $P; L=$($P/bin/pg_config --pkglibdir)/pg_fts.so
export PGPORT=6917 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres
mkdir -p $R/$T; tar xzf ~/a/old_$T.tgz -C $R/$T; rsync -a --delete ${NEWSRC:-/nvme/a/src/pg_fts}/ $R/new/
(cd $R/new && make -s clean PG_CONFIG=$P/bin/pg_config >/dev/null 2>&1; make -s -j16 with_llvm=no PG_CONFIG=$P/bin/pg_config) >$R/new.log 2>&1 || { echo "new build failed"; exit 1; }
(cd $R/$T/pg_fts && make -s -j16 with_llvm=no PG_CONFIG=$P/bin/pg_config && make -s install with_llvm=no PG_CONFIG=$P/bin/pg_config) >$R/$T.log 2>&1 || { echo "$T build failed"; tail -3 $R/$T.log; exit 1; }
ctl(){ $P/bin/pg_ctl -D $D -l $D.log -m fast -w $1 >/dev/null; }
lib(){ ctl stop 2>/dev/null; cp $1 $L; cmp -s $1 $L || exit 1; ctl start; $P/bin/psql -XAtqc "load 'pg_fts'" >/dev/null || { echo 'COMPAT FAILED: library does not load'; ctl stop; exit 1; }; }
Q="$P/bin/psql -XAtq -v ON_ERROR_STOP=1"
[ -d $D ] && trash $D 2>/dev/null; $P/bin/initdb -D $D -A trust >/dev/null 2>&1 || true; printf "port=6917\nunix_socket_directories='/tmp'\nlisten_addresses=''\nautovacuum=off\n" >> $D/postgresql.conf
OLD=$R/$T/pg_fts/pg_fts.so; NEW=$R/new/pg_fts.so; lib $OLD
$Q -c "create extension pg_fts" -c "select 'extension', extversion from pg_extension where extname='pg_fts'"
mk(){ for o in s0 s1 i0 i1; do w="positions=$([ ${o:1} = 1 ] && echo on || echo off), doclen_sidecar=$([ ${o:0:1} = s ] && echo on || echo off)"
 $Q -c "select setseed(0.3)" -c "create table $1$o(id int, d ftsdoc)" -c "insert into $1$o select g, to_ftsdoc('simple', (select string_agg('w'||(1+floor(power(random(),2.2)*60))::int,' ') from generate_series(1,2+(random()*(case when (g/500)%3=0 then 8 else 90 end))::int + 0*g)) || repeat(' w'||(g%7), (power(random(),4)*25)::int)) from generate_series(1,30000) g" -c "create index $1${o}_i on $1$o using fts(d) with ($w)"; done >/dev/null; }
mk a; [ -n "$CTL" ] || lib $NEW; mk b; [ -z "$CTL" ] || lib $NEW; $Q -c checkpoint
ext(){ for o in s0 i1; do echo "$1$o full blocks by extra bytes: $(python3 ~/a/blk.py $D/$($Q -c "select pg_relation_filepath('$1${o}_i')") | sed 's/.*extra//')"; done; }
echo "built by $T:"; ext a; echo "built by the new library:"; ext b
probe(){ for o in s0 s1 i0 i1; do for q in 'w1' 'w40' 'w1 & w2' 'w3 & w9 & w20' 'w1 | w2 | w3' 'w5 | w9 | w30 | w41 | w50' 'w1 <-> w2' 'w4 & !w1' 'w2 & (w30 | w31)'; do
 echo "$o $q $($Q -c "set enable_seqscan=off" -c "set enable_bitmapscan=off" -c "select count(*), md5(string_agg(id||' '||x,',' order by n)) from (select row_number() over () n, id, x from (select id, round((d <=> '$q'::ftsquery)::numeric,12) x from $1$o where d @@@ '$q'::ftsquery order by d <=> '$q'::ftsquery limit 50) z) y" -c "select count(*) from $1$o where d @@@ '$q'::ftsquery" -c "set enable_indexscan=off" -c "select ndocs, round(avgdl::numeric,6) from fts_index_stats('$1${o}_i')" 2>&1 | tr '\n' ' ')"; done; done; }
cmpab(){ probe a > $R/$T.a; probe b > $R/$T.b
 grep -qiE 'error|fatal' $R/$T.a $R/$T.b && { echo "COMPAT FAILED at '$1': $(grep -hiE -m1 'error|fatal' $R/$T.a $R/$T.b | cut -c1-160)"; ctl stop; exit 1; }
 cmp -s $R/$T.a $R/$T.b && echo "$1: equal, $(wc -l < $R/$T.a) probes, $(awk '{s+=$(NF-1)} END {print s+0}' $R/$T.a) in the sum of a column, $(grep -ciE 'error|warning' $R/$T.b) errors" || { echo "$1: DIFFERENT"; diff $R/$T.a $R/$T.b > $R/$T$CTL.diff; grep -c "^<" $R/$T$CTL.diff; grep -E "^[<>] i0 (w1|w40|w1 . w2) " $R/$T$CTL.diff; }; }
cmpab "new library"; lib $OLD; cmpab "$T queries"; cp $R/$T.a $R/$T.${TAG:-x}.qa; cp $R/$T.b $R/$T.${TAG:-x}.qb; [ -n "${QONLY:-}" ] && { ctl stop; exit 0; }
both(){ for o in s0 s1 i0 i1; do for t in a b; do $Q -c "${1//@/$t$o}" 2>&1 | grep -iE "error|warning"; done; done; }
both "delete from @ where id % 5 = 0"; both "vacuum @"; cmpab "$T after delete and vacuum"
both "insert into @ select id + 100000, d from @ where id % 6 = 1"; both "vacuum @"; cmpab "$T after insert and flush"
both "select fts_merge('@_i')"; $Q -c checkpoint; cmpab "$T after merge"; echo "after the merge by $T:"; ext b
lib $NEW; cmpab "new library after that"; both "select fts_vacuum('@_i')"; $Q -c checkpoint; cmpab "new library after fts_vacuum"; ext a
ctl stop; grep -cE "TRAP|signal" $D.log
