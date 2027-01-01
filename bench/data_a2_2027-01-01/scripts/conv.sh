#!/bin/bash
# conv.sh: an index built by 1.19.0, opened by the new library: which operation rewrites its blocks with pairs?
set -uo pipefail
R=/nvme/bench/compat; P=$R/pg17; D=$R/conv_$RANDOM; L=$($P/bin/pg_config --pkglibdir)/pg_fts.so; export PGPORT=6917 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres
OLD=$R/v1.19.0/pg_fts/pg_fts.so; NEW=$R/new/pg_fts.so; ls -la $OLD $NEW || exit 1; cmp $R/new/pg_fts_for.h /nvme/a/src/pg_fts/pg_fts_for.h || exit 1
(cd $R/v1.19.0/pg_fts && make -s install with_llvm=no PG_CONFIG=$P/bin/pg_config) >/dev/null 2>&1
ctl(){ $P/bin/pg_ctl -D $D -l $D.log -m fast -w $1 >/dev/null; }; Q="$P/bin/psql -XAtq -v ON_ERROR_STOP=1"
lib(){ ctl stop 2>/dev/null; cp $1 $L; cmp -s $1 $L || exit 1; ctl start; $Q -c "load 'pg_fts'" >/dev/null || exit 1; }
$P/bin/initdb -D $D -A trust >/dev/null 2>&1; printf "port=6917\nunix_socket_directories='/tmp'\nlisten_addresses=''\nautovacuum=off\n" >> $D/postgresql.conf
lib $OLD; $Q -c "create extension pg_fts"
for t in m v f r; do $Q -c "select setseed(0.3)" -c "create table $t(id int, d ftsdoc)" -c "insert into $t select g, to_ftsdoc('simple', (select string_agg('w'||(1+floor(power(random(),2.2)*60))::int,' ') from generate_series(1,2+(random()*60)::int + 0*g))) from generate_series(1,30000) g" -c "create index ${t}_i on $t using fts(d)" >/dev/null; done
lib $NEW; see(){ $Q -c checkpoint; echo "$2: segments $($Q -c "select fts_index_nsegments('$1_i')") $(python3 ~/a/blk.py $D/$($Q -c "select pg_relation_filepath('$1_i')") | sed 's/.*extra/full blocks by extra bytes/')"; }
see m "as built by 1.19.0"; $Q -c "select fts_merge('m_i')" >/dev/null; see m "fts_merge"; $Q -c "vacuum v" >/dev/null; see v "VACUUM, nothing deleted"
$Q -c "select fts_vacuum('f_i')" >/dev/null; see f "fts_vacuum, nothing deleted"; $Q -c "delete from v where id%4=0" -c "vacuum v" >/dev/null; see v "VACUUM after deleting 25%"; $Q -c "reindex index r_i"; see r "REINDEX"
ctl stop; echo CONV_DONE
