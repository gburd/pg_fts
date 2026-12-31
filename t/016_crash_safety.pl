# 016_crash_safety.pl -- three states that only a crash, or an older release, leaves behind.
#
#  1. An unlogged index after a crash: its init fork was empty, so the reset left
#     an index with no blocks and every access failed.
#  2. Truncation after a crash: the free space map is not WAL-logged, so after a
#     crash it can list pages that inserts had reused since the last checkpoint as
#     free.  VACUUM truncated on its word and cut live pages off the index.
#  3. An index whose segment directory an older release filled with segments that
#     have no terms: it must recover through VACUUM, fts_merge or an insert.
#     (No release writes such entries any more, so this test writes them.)
#
# CHANGELOG 1.18.8.  All three fail on 1.18.7.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('primary');
# the third case edits a page on disk, which data checksums would reject
$node->init(no_data_checksums => 1);
$node->append_conf('postgresql.conf',
	"autovacuum = off\nfsync = off\ncheckpoint_timeout = 1h\nmax_wal_size = 4GB\n");
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pg_fts');

# rows found through the index, by a bitmap scan
sub by_index
{
	my ($table, $query) = @_;
	my ($rc, $out, $err) = $node->psql('postgres', qq{
		SET enable_seqscan = off; SET pg_fts.enable_count_pushdown = off;
		SELECT count(*) FROM (SELECT 1 FROM $table
			WHERE to_ftsdoc('simple', body) \@\@\@ '$query'::ftsquery OFFSET 0) s});
	return $rc == 0 ? $out : "ERROR: $err";
}

# --- 1. unlogged index ---
for my $checkpoint (0, 1)
{
	$node->safe_psql('postgres', q{
		DROP TABLE IF EXISTS ul;
		CREATE UNLOGGED TABLE ul (id int, body text);
		INSERT INTO ul SELECT g, 'alpha' FROM generate_series(1, 100) g;
		CREATE INDEX ul_fts ON ul USING fts (to_ftsdoc('simple', body))});
	$node->safe_psql('postgres', 'CHECKPOINT') if $checkpoint;
	$node->stop('immediate');
	$node->start;
	my ($rc, $out, $err) = $node->psql('postgres', "INSERT INTO ul VALUES (1, 'alpha')");
	is($rc, 0, "unlogged index takes inserts after a crash (checkpoint=$checkpoint)") or diag $err;
	is(by_index('ul', 'alpha'), 1, "unlogged index is searchable after a crash (checkpoint=$checkpoint)");
	($rc, $out, $err) = $node->psql('postgres', 'VACUUM ul');
	is($rc, 0, "unlogged index can be vacuumed after a crash (checkpoint=$checkpoint)") or diag $err;
}

# --- 2. truncation with a stale free space map ---
my $words = q{(SELECT string_agg(md5((g * 100 + s + %d)::text), ' ') FROM generate_series(1, 40) s)};
$node->safe_psql('postgres', q{
	CREATE TABLE t (body text);
	CREATE INDEX t_fts ON t USING fts (to_ftsdoc('simple', body))});
$node->safe_psql('postgres',
	sprintf("INSERT INTO t SELECT 'gamma ' || $words FROM generate_series(1, 500) g", $_ * 1000000)
	  . "; VACUUM t")
  for 1 .. 6;

# a transaction that has read the index holds a lock on it, so no truncation
my $reader = $node->background_psql('postgres');
$reader->query_safe(q{BEGIN; SET LOCAL enable_seqscan = off;
	SELECT count(*) FROM t WHERE to_ftsdoc('simple', body) @@@ 'gamma'::ftsquery});

# leave a free tail, recorded in the free space map and on disk
$node->safe_psql('postgres', "SELECT fts_merge('t_fts')");
for (1 .. 2)
{
	$node->safe_psql('postgres', 'SELECT pg_current_xact_id()');
	$node->safe_psql('postgres', 'VACUUM t');
}
$node->safe_psql('postgres', 'SELECT pg_current_xact_id()');
$node->safe_psql('postgres', 'CHECKPOINT');
my $before = $node->safe_psql('postgres', "SELECT pg_relation_size('t_fts')");

# reuse the start of it (an insert flushes its own 100 rows into a segment)
$node->safe_psql('postgres', 'SET pg_fts.pending_flush_threshold = 100; '
	  . sprintf("INSERT INTO t SELECT 'delta ' || $words FROM generate_series(1, 100) g", 77));
is($node->safe_psql('postgres', "SELECT pg_relation_size('t_fts')"),
	$before, 'the new segment went into the free tail');

$node->stop('immediate');
$reader->{run}->finish;
$node->start;
is(by_index('t', 'gamma | delta'), 3100, 'every row is indexed after the crash');
$node->safe_psql('postgres', 'VACUUM (PARALLEL 0) t');
cmp_ok($node->safe_psql('postgres', "SELECT pg_relation_size('t_fts')"),
	'<', $before, 'VACUUM still truncates the free tail');
is(by_index('t', 'gamma | delta'), 3100, 'and cuts off no live page');
my ($rc, $out, $err) = $node->psql('postgres', "SELECT fts_vacuum('t_fts')");
is($rc, 0, 'fts_vacuum reads the whole index') or diag $err;
is(by_index('t', 'gamma | delta'), 3100, 'every row is still indexed');

# --- 3. a directory full of segments that have no terms ---
use constant {
	NSEGMENTS_OFF => 24 + 24,           # see t/003
	SEGS_OFF      => 24 + 40,           # offsetof(BM25MetaPageData, segs)
	SEGMETA_SIZE  => 56,
	MAX_SEGMENTS  => 128,
};
my %fix = (
	st_vacuum => 'VACUUM st_vacuum',
	st_merge  => "SELECT fts_merge('st_merge_fts')",
	st_fvac   => "SELECT fts_vacuum('st_fvac_fts')",
	# too large for the pending list: becomes a segment of its own
	st_insert => q{INSERT INTO st_insert SELECT string_agg('w' || g, ' ') FROM generate_series(1, 3000) g},);
my %path;
for my $t (sort keys %fix)
{
	$node->safe_psql('postgres', qq{
		CREATE TABLE $t (body text);
		INSERT INTO $t SELECT 'alpha' FROM generate_series(1, 50);
		CREATE INDEX ${t}_fts ON $t USING fts (to_ftsdoc('simple', body));
		INSERT INTO $t VALUES ('beta')});
	$path{$t} = $node->data_dir . '/'
	  . $node->safe_psql('postgres', "SELECT pg_relation_filepath('${t}_fts')");
}
$node->stop;
for my $t (sort keys %fix)
{
	# dictstart, trgmstart, livedocs = Invalid; ndocs, sumdoclen, nterms,
	# ndeleted, livedocslen = 0; dictindexstart, doclenstart = Invalid
	my $empty = pack('V3x4d2V3V2x4', (0xFFFFFFFF) x 3, 0, 0, 0, 0, 0, (0xFFFFFFFF) x 2);
	die 'segment descriptor size' unless length($empty) == SEGMETA_SIZE;
	open(my $fh, '+<:raw', $path{$t}) or die "open $path{$t}: $!";
	sysseek($fh, NSEGMENTS_OFF, 0);
	sysread($fh, my $buf, 4) == 4 or die 'read';
	die 'expected one segment' unless unpack('V', $buf) == 1;
	sysseek($fh, SEGS_OFF + SEGMETA_SIZE, 0);
	syswrite($fh, $empty x (MAX_SEGMENTS - 1)) or die "write: $!";
	sysseek($fh, NSEGMENTS_OFF, 0);
	syswrite($fh, pack('V', MAX_SEGMENTS)) or die "write: $!";
	close($fh) or die "close: $!";
}
$node->start;
for my $t (sort keys %fix)
{
	is($node->safe_psql('postgres', "SELECT fts_index_nsegments('${t}_fts')"), MAX_SEGMENTS,
		"$t: the directory is full");
	($rc, $out, $err) = $node->psql('postgres', $fix{$t});
	is($rc, 0, "$t: statement succeeds") or diag $err;
	cmp_ok($node->safe_psql('postgres', "SELECT fts_index_nsegments('${t}_fts')"),
		'<=', 2, "$t: the directory is usable again");
	is(by_index($t, 'alpha | beta'), 51, "$t: every row is indexed");
}
$node->stop('immediate');
$node->start;
is(by_index($_, 'alpha | beta'), 51, "$_: and after a crash") for sort keys %fix;

$node->stop;
done_testing();
