
# Copyright (c) 2026, PostgreSQL Global Development Group

# A distance reads the statistics of partitions that the query does not touch,
# without locking them.  DDL there must not make the query fail: a catalog lookup
# raises an error for what is dropped at that moment.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf', "autovacuum = off\nfsync = off");
$node->start;
$node->safe_psql('postgres', q{
	CREATE EXTENSION pg_fts;
	CREATE TABLE p (id int, d ftsdoc) PARTITION BY RANGE (id);
	CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (100);
	CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200);
	INSERT INTO p SELECT g, to_ftsdoc('simple', 'alpha w' || g) FROM generate_series(1, 199) g;
	CREATE INDEX ON p1 USING fts (d);
	CREATE INDEX p2_d ON p2 USING fts (d);
});

my $dir = $node->basedir;
append_to_file("$dir/query.sql", "SELECT d <=> 'alpha'::ftsquery FROM p WHERE id = 17;\n");
append_to_file("$dir/index.sql", "DROP INDEX p2_d;\nCREATE INDEX p2_d ON p2 USING fts (d);\n");
append_to_file("$dir/table.sql",
	"CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (900) TO (999);\n"
	  . "CREATE INDEX ON p3 USING fts (d);\nDROP TABLE p3;\n");

for my $ddl ('index', 'table')
{
	my ($out, $err) = ('', '');
	my $h = IPC::Run::start(
		[ 'pgbench', '-n', '-c', '1', '-T', '4', '-f', "$dir/$ddl.sql",
			$node->connstr('postgres') ], '>', \$out, '2>', \$err);
	my ($qout, $qerr) =
	  run_command([ 'pgbench', '-n', '-c', '4', '-j', '2', '-T', '3', '-f', "$dir/query.sql",
			$node->connstr('postgres') ]);
	$h->finish;
	unlike($qerr, qr/ERROR/, "queries do not fail while an $ddl comes and goes");
	my ($queries) = $qout =~ /actually processed: (\d+)/;
	my ($runs) = $out =~ /actually processed: (\d+)/;
	cmp_ok($queries // 0, '>', 100, "queries ran ($ddl)");
	cmp_ok($runs // 0, '>', 10, "DDL ran ($ddl)");
}

$node->stop;
done_testing();
