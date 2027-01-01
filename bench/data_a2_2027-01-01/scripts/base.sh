#!/bin/bash
# base.sh: one cluster with both corpora loaded (no index), frozen; arms copy it
set -uo pipefail
R=/nvme/bench; P=$R/pg18; mkdir -p $R; [ -d $P ] || cp -a /nvme/pg18 $P
export PGPORT=6818 PGHOST=/tmp PGUSER=admin PGDATABASE=postgres PATH=$P/bin:$PATH
rsync -a --delete /nvme/a/src/pg_fts/ $R/src0/ && (cd $R/src0 && make -s -j16 PG_CONFIG=$P/bin/pg_config && make -s install PG_CONFIG=$P/bin/pg_config) >$R/b0.log 2>&1 || { echo BUILD_FAIL; exit 1; }
[ -d $R/base ] || { initdb -D $R/base -A trust --no-locale -E UTF8 >/dev/null; cat >> $R/base/postgresql.conf <<C
port=6818
unix_socket_directories='/tmp'
listen_addresses=''
shared_buffers=12GB
work_mem=256MB
maintenance_work_mem=4GB
max_parallel_maintenance_workers=8
max_worker_processes=40
max_parallel_workers=32
max_wal_size=20GB
jit=off
autovacuum=off
fsync=off
default_text_search_config='english'
C
}
pg_ctl -D $R/base -l $R/base.log -w start >/dev/null
q() { psql -X -q -At -v ON_ERROR_STOP=1 "$@"; }
q -c "CREATE EXTENSION IF NOT EXISTS pg_fts" -c "CREATE EXTENSION IF NOT EXISTS pg_prewarm" -c "CREATE EXTENSION IF NOT EXISTS pageinspect"
ld(){ # table file
 q -c "DROP TABLE IF EXISTS $1" -c "DROP TABLE IF EXISTS raw" -c "CREATE UNLOGGED TABLE raw(id bigint, content text)" \
  -c "\\copy raw FROM '$2' WITH ($3)" -c "ALTER TABLE raw SET (parallel_workers=24)" -c "SET max_parallel_workers_per_gather=24" -c "SET parallel_tuple_cost=0" -c "SET parallel_setup_cost=0" \
  -c "CREATE TABLE $1 AS SELECT id, content, to_ftsdoc('english', content) AS d FROM raw" -c "DROP TABLE raw" -c "VACUUM (FREEZE, ANALYZE) $1"
 echo "$1 $(q -c "select count(*), pg_size_pretty(pg_table_size('$1')) from $1") $(date +%T)"; }
ld hn /nvme/hn/hn_10m.tsv "FORMAT text"
until grep -q 'CORPUS_' ~/a/corpus.out; do sleep 5; done; tail -1 ~/a/corpus.out
ld docs /nvme/c.tsv "FORMAT csv, DELIMITER E'\\t', QUOTE E'\\b'"
q -c CHECKPOINT; pg_ctl -D $R/base -m fast -w stop >/dev/null; echo BASE_DONE
