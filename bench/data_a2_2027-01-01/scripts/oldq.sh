#!/bin/bash
# oldq.sh <tag>: three equal tables, indexes by OLD, by BASE (no new bytes), by NEW; all queried by OLD.  For each probe: is the top-50 score list
# equal to the exact one (every match's score from a k above the match count, sorted), and is the document list the exact one (ties by TID)?
set -uo pipefail
T=$1; R=/nvme/bench/compat; P=$R/pg17; D=$R/oq_$T$RANDOM; L=$($P/bin/pg_config --pkglibdir)/pg_fts.so; export PGPORT=6917 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres
Q="$P/bin/psql -XAtq -v ON_ERROR_STOP=1"; mkdir -p $R/x_$T; tar xzf ~/a/old_$T.tgz -C $R/x_$T
rsync -a --delete /nvme/a/src/pg_fts/ $R/x_new/; mkdir -p $R/x_base; tar xzf ~/a/old_base.tgz -C $R/x_base
for d in $R/x_$T/pg_fts $R/x_new $R/x_base/pg_fts; do (cd $d; make -s clean PG_CONFIG=$P/bin/pg_config; make -s -j16 with_llvm=no PG_CONFIG=$P/bin/pg_config) >/tmp/oq.log 2>&1 || { echo "OLDQ FAILED: build $d"; exit 1; }; done
(cd $R/x_$T/pg_fts && make -s install with_llvm=no PG_CONFIG=$P/bin/pg_config) >/dev/null 2>&1
ctl(){ $P/bin/pg_ctl -D $D -l $D.log -m fast -w $1 >/dev/null; }
lib(){ ctl stop 2>/dev/null; cp $1 $L; cmp -s $1 $L || exit 1; ctl start; $Q -c "load 'pg_fts'" >/dev/null || { echo "OLDQ FAILED: load"; exit 1; }; }
$P/bin/initdb -D $D -A trust >/dev/null 2>&1; printf "port=6917\nunix_socket_directories='/tmp'\nlisten_addresses=''\nautovacuum=off\n" >> $D/postgresql.conf
lib $R/x_$T/pg_fts/pg_fts.so; $Q -c "create extension pg_fts"
mk(){ for o in s i; do $Q -c "select setseed(0.3)" -c "create table $1$o(id int, d ftsdoc)" -c "insert into $1$o select g, to_ftsdoc('simple', (select string_agg('w'||(1+floor(power(random(),2.2)*60))::int,' ') from generate_series(1,2+(random()*(case when (g/500)%3=0 then 8 else 90 end))::int + 0*g)) || repeat(' w'||(g%7), (power(random(),4)*25)::int)) from generate_series(1,30000) g" -c "create index $1${o}_i on $1$o using fts(d) with (doclen_sidecar=$([ $o = s ] && echo on || echo off))"; done >/dev/null; }
mk o; lib $R/x_base/pg_fts/pg_fts.so; mk b; lib $R/x_new/pg_fts.so; mk n; lib $R/x_$T/pg_fts/pg_fts.so
echo "== $T reads indexes built by: o = itself, b = the base commit, n = the new library.  wrong_scores: top-50 score list is not the exact one; other_ties: same scores, other documents"
$Q <<'X'
create table r(ix text, q text, scores_ok bool, docs_ok bool, docs text[]);
do $$ declare t text; o text; q text; f record; g record; begin
 foreach o in array array['s','i'] loop foreach t in array array['o','b','n'] loop
  foreach q in array array['w1','w40','w7','w1 & w2','w3 & w9 & w20','w1 | w2','w1 | w2 | w3','w5 | w9 | w30 | w41 | w50','w40 | w41','w2 | w55','w1 & w50','w10 | w20 | w30'] loop
   select array_agg(ctid::text order by score desc, ctid) d, array_agg(round(score::numeric,12) order by score desc, ctid) s into f from fts_search((t||o||'_i')::regclass, q::ftsquery, 1000000);
   select array_agg(ctid::text order by n) d, array_agg(round(score::numeric,12) order by n) s into g from (select row_number() over () n, * from fts_search((t||o||'_i')::regclass, q::ftsquery, 50)) z;
   if cardinality(g.d) is distinct from 50 then raise 'short result'; end if;
   insert into r values (t||o, q, f.s[1:50] = g.s, f.d[1:50] = g.d, g.d);
  end loop; end loop; end loop; end $$;
select ix, count(*) probes, count(*) filter (where not scores_ok) wrong_scores, count(*) filter (where scores_ok and not docs_ok) other_ties, coalesce(string_agg(q, '; ' order by q) filter (where not scores_ok), '') from r group by ix order by right(ix,1), ix;
select 'n vs o documents differ', a.ix, a.q, a.scores_ok new_ok, b.scores_ok old_ok from r a join r b on b.q = a.q and b.ix = 'o'||right(a.ix,1) where a.ix like 'n%' and a.docs <> b.docs;
select 'b vs o documents differ', a.ix, a.q, a.scores_ok base_ok, b.scores_ok old_ok from r a join r b on b.q = a.q and b.ix = 'o'||right(a.ix,1) where a.ix like 'b%' and a.docs <> b.docs;
X
ctl stop
