
# Copyright (c) 2026, PostgreSQL Global Development Group

# count(*) through the index against a concurrent VACUUM and against
# concurrent serializable transactions.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf', "autovacuum = off\nmax_parallel_workers_per_gather = 0");
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pg_fts');

# A VACUUM between collecting the matches and reading the visibility map.
#
# Row 5001 repeats its words so often that the index stores no positions for it,
# so a phrase count rechecks it against the heap after the matches have been
# collected.  The recheck evaluates the index expression, which waits for an
# advisory lock on that row: the count stops exactly there.
$node->safe_psql('postgres', q{
	CREATE FUNCTION doc_of(id int, body text) RETURNS ftsdoc LANGUAGE plpgsql IMMUTABLE AS $$
	BEGIN
		IF id = 5001 THEN
			PERFORM pg_advisory_lock_shared(1188);
			PERFORM pg_advisory_unlock_shared(1188);
		END IF;
		RETURN public.to_ftsdoc('simple'::regconfig, body);
	END $$;
	CREATE TABLE rc (id int PRIMARY KEY, body text);
	INSERT INTO rc SELECT g, 'alpha beta doc' FROM generate_series(1, 5000) g;
	INSERT INTO rc VALUES (5001, repeat('alpha beta ', 20000));
	CREATE INDEX rc_fts ON rc USING fts (doc_of(id, body)) WITH (positions = on);
	VACUUM ANALYZE rc;
	DELETE FROM rc WHERE id <= 1000;
});
my $count = q{SELECT fts_count('rc_fts', '"alpha beta"')};

my $blocker = $node->background_psql('postgres');
$blocker->query_safe('SELECT pg_advisory_lock(1188)');
my $counter = $node->background_psql('postgres');
$counter->query_until(qr/counting/, "\\echo counting\n$count;\n");
$node->poll_query_until('postgres',
	q{SELECT count(*) = 1 FROM pg_locks WHERE locktype = 'advisory' AND NOT granted})
  or die 'the count never reached the recheck';
$node->safe_psql('postgres', 'VACUUM rc');
is( $node->safe_psql('postgres',
		q{SELECT sum(ndeleted) FROM fts_index_segments('rc_fts')}),
	'1000', 'VACUUM removed the dead rows while the count waited');
$blocker->query_safe('SELECT pg_advisory_unlock(1188)');
$blocker->quit;
my $got = $counter->query_safe("SELECT 'done'");
like($got, qr/^4001$/m, 'rows removed by a concurrent VACUUM are not counted');
$counter->quit;
is($node->safe_psql('postgres', $count), '4001', 'the same count afterwards');

# Write skew: two serializable transactions count the same rows and each adds
# one.  One of them has to fail, whichever way it counts.
$node->safe_psql('postgres', q{
	CREATE TABLE ss (id serial PRIMARY KEY, body text);
	INSERT INTO ss (body) SELECT 'oncall doc' FROM generate_series(1, 200);
	INSERT INTO ss (body) SELECT 'zz doc' FROM generate_series(1, 5000);
	CREATE INDEX ss_fts ON ss USING fts (to_ftsdoc('simple', body));
	VACUUM ANALYZE ss;
});

sub skew
{
	my ($name, $read, $write) = @_;
	my @s = map { $node->background_psql('postgres', on_error_stop => 0) } 1 .. 2;

	$node->safe_psql('postgres', 'VACUUM ss');
	$_->query('BEGIN ISOLATION LEVEL SERIALIZABLE') foreach @s;
	$_->query($read) foreach @s;
	$s[$_]->query($write =~ s/%d/$_ + 1/er) foreach 0 .. 1;
	$_->query('COMMIT') foreach @s;
	my $failed = grep { $_->{stderr} =~ /could not serialize access/ } @s;
	is($failed, 1, "write skew is caught: $name");
	$_->quit foreach @s;
}
my $where = q{to_ftsdoc('simple', body) @@@ to_ftsquery('simple', '%s')};
my $insert = q{INSERT INTO ss (body) VALUES ('oncall new')};
my $plan = $node->safe_psql('postgres',
	'EXPLAIN SELECT count(*) FROM ss WHERE ' . sprintf($where, 'oncall'));
like($plan, qr/FtsCount/, 'count(*) uses the pushdown');
skew('count(*), one term', 'SELECT count(*) FROM ss WHERE ' . sprintf($where, 'oncall'), $insert);
skew('count(*), two terms', 'SELECT count(*) FROM ss WHERE ' . sprintf($where, 'oncall & doc'), $insert);
skew('fts_count', q{SELECT fts_count('ss_fts', 'oncall')}, $insert);
skew('fts_search', q{SELECT count(*) FROM fts_search('ss_fts', 'oncall', 5)}, $insert);

# The rows counted from the visibility map alone are locked too: here each
# transaction deletes a row the other one counted.
skew('delete after count(*)', 'SELECT count(*) FROM ss WHERE ' . sprintf($where, 'oncall'),
	'DELETE FROM ss WHERE id = %d');

$node->stop;
done_testing();
