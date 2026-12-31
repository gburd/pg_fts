# 017_merge_leftovers.pl -- what a merge must not leave behind.
#
#  1. A cancelled merge: the cancel must take effect while the merge writes, and
#     the pages written so far must not stay in the file for good.  The posting
#     writer kept a buffer locked, which holds interrupts off, until its last
#     page; the output was then unreachable, and only REINDEX got it back.
#  2. A crash during a merge leaves the same unreachable pages; fts_vacuum must
#     find them.
#  3. A session that ranks between merges: it must unmap the shared doclen copies
#     that merges have replaced.  It kept every one until it exited.
#
# CHANGELOG 1.18.8.  All three fail on 1.18.7.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my $node = PostgreSQL::Test::Cluster->new('primary');
$node->init;
# mmap: each dynamic shared memory segment is a file under pg_dynshmem
$node->append_conf('postgresql.conf',
	"autovacuum = off\nfsync = off\nmax_wal_size = 4GB\nmax_parallel_maintenance_workers = 0\n"
	  . "dynamic_shared_memory_type = mmap\n");
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pg_fts');

sub sql { return $node->safe_psql('postgres', $_[0]); }
sub blocks { return sql("SELECT pg_relation_size('$_[0]') / current_setting('block_size')::int"); }

# two segments of many distinct words, so that a merge takes a while
sub make_table
{
	my ($t) = @_;
	my $rows = "SELECT (SELECT string_agg(md5((g * 50 + s)::text), ' ') FROM generate_series(1, 40) s)";
	sql(qq{CREATE TABLE $t (body text);
		INSERT INTO $t $rows FROM generate_series(1, 8000) g;
		CREATE INDEX ${t}_fts ON $t USING fts (to_ftsdoc('simple', body)) WITH (trigrams = on);
		INSERT INTO $t $rows FROM generate_series(8001, 16000) g});
	sql("VACUUM $t");
	cmp_ok(sql("SELECT fts_index_nsegments('${t}_fts')"), '>', 1, "$t: more than one segment");
}

# after fts_vacuum the index must be as small as a new one, and complete
sub check_reclaimed
{
	my ($t, $what) = @_;
	sql("SELECT fts_vacuum('${t}_fts')");
	my $size = blocks("${t}_fts");
	is(sql(qq{SET enable_seqscan = off; SET pg_fts.enable_count_pushdown = off;
		SELECT count(*) FROM (SELECT 1 FROM $t
			WHERE to_ftsdoc('simple', body) \@\@\@ (md5('51') || ' | ' || md5('800040'))::ftsquery OFFSET 0) s}),
		2, "$what: the index is intact");
	sql("REINDEX INDEX ${t}_fts");
	cmp_ok($size, '<=', blocks("${t}_fts") * 1.05, "$what: fts_vacuum gives the output back");
}

# --- 1. cancel, at a later point each time, until a merge is left to finish ---
make_table('c');
my ($timeout, $cancelled, $start) = (0, 0, blocks('c_fts'));
while (sql("SELECT fts_index_nsegments('c_fts')") > 1)
{
	$timeout += 150;
	my ($rc, $out, $err) = $node->psql('postgres',
		"SET statement_timeout = '${timeout}ms'; SELECT fts_merge('c_fts')");
	last if $rc == 0;
	die $err unless $err =~ /canceling statement due to statement timeout/;
	$cancelled++;
	sql('SELECT pg_current_xact_id()');		# lets the freed pages be reused
}
cmp_ok($cancelled, '>=', 2, 'merges were cancelled');
note "$cancelled cancelled, $start blocks before, " . blocks('c_fts') . ' after';
# each of them would have left its output, about the size of its input, behind
cmp_ok(blocks('c_fts'), '<=', $start * 3, 'cancelled merges do not add up');
check_reclaimed('c', 'cancelled merges');

# --- 2. crash while a merge writes ---
make_table('k');
# VACUUM has no transaction id, so its commit does not flush the WAL, and the
# crash could undo it: the second segment would be back on the pending list
$node->safe_psql('postgres', 'CHECKPOINT');
my $before = blocks('k_fts');
my $merge = $node->background_psql('postgres', on_error_stop => 0);
$merge->query_until(qr/started/, "\\echo started\nSELECT fts_merge('k_fts');\n");
usleep(5000) while blocks('k_fts') < $before + 200;
$node->stop('immediate');
$merge->{run}->finish;
$node->start;
cmp_ok(sql("SELECT fts_index_nsegments('k_fts')"), '>', 1, 'the crash hit an unpublished merge');
check_reclaimed('k', 'crash');

# --- 3. mappings of replaced copies ---
sql(q{CREATE TABLE m (body text);
	INSERT INTO m SELECT 'alpha w' || g FROM generate_series(1, 3000) g;
	CREATE INDEX m_fts ON m USING fts (to_ftsdoc('simple', body))});
my $pooled = $node->background_psql('postgres');
$pooled->query_safe('SET enable_seqscan = off; SET enable_sort = off');
my $shared = 0;
for my $i (1 .. 25)
{
	$pooled->query_safe("INSERT INTO m VALUES ('alpha x$i'); SELECT fts_merge('m_fts')");
	is($pooled->query_safe(q{SELECT count(*) FROM (SELECT 1 FROM m
			WHERE to_ftsdoc('simple', body) @@@ 'alpha'::ftsquery
			ORDER BY to_ftsdoc('simple', body) <=> 'alpha'::ftsquery LIMIT 10) s}),
		10, 'ranked scan') if $i == 1 || $i == 25;
	$pooled->query_safe(q{SELECT count(*) FROM (SELECT 1 FROM m
			WHERE to_ftsdoc('simple', body) @@@ 'alpha'::ftsquery
			ORDER BY to_ftsdoc('simple', body) <=> 'alpha'::ftsquery LIMIT 10) s});
	$shared++ if sql('SELECT count(*) FROM fts_shared_doclen_stats()') > 0;
}
is($shared, 25, 'every scan used a shared copy');
my $files = sql(q{SELECT count(*) FROM pg_ls_dir('pg_dynshmem')});
cmp_ok($files, '<=', 8, 'the session unmapped the replaced copies');
$pooled->quit;

$node->stop;
done_testing();
