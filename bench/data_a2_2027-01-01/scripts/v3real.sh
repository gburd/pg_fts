#!/bin/bash
# v3real.sh: an index built by 1.4.1 (format 3), read, updated, merged by the new library.  Reference = every posting scored (k above the match count,
# docid-order walk), compared with the window/best-first walk at k = 1, 10, 200; counts against the heap
set -uo pipefail
until grep -q "COLD_DONE" ~/a/cold.out; do sleep 10; done
R=/nvme/bench/compat; P=$R/pg17; D=$R/v3_$RANDOM; L=$($P/bin/pg_config --pkglibdir)/pg_fts.so; export PGPORT=6917 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres
mkdir -p $R/x141 $R/x_new; tar xzf ~/a/old_v1.4.1.tgz -C $R/x141; rsync -a --delete /nvme/a/src/pg_fts/ $R/x_new/
for d in $R/x_new $R/x141/pg_fts; do (cd $d; make -s clean PG_CONFIG=$P/bin/pg_config; make -s -j16 with_llvm=no PG_CONFIG=$P/bin/pg_config && make -s install with_llvm=no PG_CONFIG=$P/bin/pg_config) >/tmp/v3.log 2>&1 || { echo "V3 FAILED: build $d"; tail -3 /tmp/v3.log; exit 1; }; done
ctl(){ $P/bin/pg_ctl -D $D -l $D.log -m fast -w $1 >/dev/null; }; Q="$P/bin/psql -XAtq -v ON_ERROR_STOP=1"
lib(){ ctl stop 2>/dev/null; cp $1 $L; cmp -s $1 $L || exit 1; ctl start; $Q -c "load 'pg_fts'" >/dev/null || exit 1; }
$P/bin/initdb -D $D -A trust >/dev/null 2>&1; printf "port=6917\nunix_socket_directories='/tmp'\nlisten_addresses=''\nautovacuum=off\n" >> $D/postgresql.conf
lib $R/x141/pg_fts/pg_fts.so; $Q -c "create extension pg_fts version '1.4.1'" || $Q -c "create extension pg_fts"; $Q -c "select extversion from pg_extension where extname='pg_fts'"
$Q -c "select setseed(0.3)" -c "create table t(id int, d ftsdoc)" -c "insert into t select g, to_ftsdoc('simple', (select string_agg('w'||(1+floor(power(random(),2.2)*60))::int,' ') from generate_series(1,2+(random()*(case when (g/500)%3=0 then 8 else 90 end))::int + 0*g)) || repeat(' w'||(g%7), (power(random(),4)*25)::int)) from generate_series(1,30000) g" -c "create index t_i on t using fts(d) with (positions=on)" -c checkpoint >/dev/null
echo "metapage version written by 1.4.1: $(od -An -tu4 -j28 -N4 $D/$($Q -c "select pg_relation_filepath('t_i')"))"
lib $R/x_new/pg_fts.so; $Q -c "alter extension pg_fts update"; $Q -c "select 'extension now', extversion from pg_extension where extname='pg_fts'"
cat > /tmp/v3.sql <<'X'
set client_min_messages=warning;
create or replace function v3cmp() returns table(probes int, rows_ bigint, differ int, counts_differ int) language plpgsql as $$
declare q text; k int; w text[]; g text[]; a bigint; b bigint; begin probes := 0; rows_ := 0; differ := 0; counts_differ := 0;
 foreach q in array array['w1','w40','w7','w1 & w2','w3 & w9 & w20','w1 | w2','w1 | w2 | w3','w5 | w9 | w30 | w41 | w50','w40 | w41','w2 & (w30 | w31)','w4 & !w1','w1 <-> w2','w50 | w51 | w52 | w53'] loop
  set local pg_fts.bestfirst=off; select array_agg(ctid||' '||score order by score desc, ctid) into w from fts_search('t_i', q::ftsquery, 1000000); set local pg_fts.bestfirst=on;
  foreach k in array array[1,10,200] loop select array_agg(ctid||' '||score order by n) into g from (select row_number() over () n, * from fts_search('t_i', q::ftsquery, k)) z;
   probes := probes+1; rows_ := rows_+coalesce(cardinality(g),0); differ := differ + (g is distinct from w[1:k])::int; end loop;
  set local enable_seqscan=off; select count(*) into a from t where d @@@ q::ftsquery; set local enable_seqscan=on; set local enable_indexscan=off; set local enable_bitmapscan=off; select count(*) into b from t where fts_match(d, q::ftsquery); set local enable_indexscan=on; set local enable_bitmapscan=on;
  counts_differ := counts_differ + (a is distinct from b or a = 0)::int; end loop; return next; end $$;
X
$Q -f /tmp/v3.sql
see(){ $Q -c checkpoint; echo "$1: $($Q -c "select * from v3cmp()") (probes|rows|differ|counts differ), segments $($Q -c "select string_agg(ndocs||case when doclen_sidecar then ' sidecar' else ' inline' end, ', ') from fts_index_segments('t_i')"); $(python3 ~/a/blk.py $D/$($Q -c "select pg_relation_filepath('t_i')") | sed 's/.*extra/full blocks by extra bytes/')"; }
see "v3 index, new library"; $Q -c "delete from t where id%5=0" -c "vacuum t"; see "after delete and vacuum"
$Q -c "set pg_fts.pending_flush_threshold=3000" -c "insert into t select id+100000, d from t where id%8=1 limit 3000" -c "set pg_fts.pending_flush_threshold=0" -c "insert into t select id+200000, d from t where id%8=2 limit 500"; see "after a flush and with pending rows"
$Q -c "select fts_merge('t_i')" >/dev/null; $Q -c "select fts_vacuum('t_i')" >/dev/null; see "after merge and fts_vacuum"
ctl stop; echo "crashes: $(grep -cE 'TRAP|signal' $D.log)"; echo V3_DONE
