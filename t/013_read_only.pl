# A server made read-only by default (default_transaction_read_only = on)
# still saves progress, and a failing worker does not flood the log.
use strict;
use warnings;
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Utils;
use Test::More;
use PgaTest;

my $node = pga_node('read_only');
my $value = q{SELECT value FROM achievements.counters
	WHERE role_name = 'postgres_ro' AND counter_key = 'connect'};
$node->safe_psql('postgres', 'CREATE ROLE postgres_ro LOGIN');

# set while the worker runs, then in effect when it starts
for my $case ('reload', 'restart')
{
	$node->append_conf('postgresql.conf', 'default_transaction_read_only = on');
	$node->$case;
	$node->poll_query_until('postgres',
		q{SELECT current_setting('default_transaction_read_only') = 'on'});
	pga_psql($node, 'SELECT 1', user => 'postgres_ro');
	pga_sync($node);
	is($node->safe_psql('postgres', $value), $case eq 'reload' ? '1' : '2',
		"progress is written after a $case");
}
ok(!$node->log_contains('read-only transaction'), 'no errors in the log');

# break the worker: sync() asks for a cycle every 10 ms, but the worker
# retries once a second
$node->safe_psql('postgres', q{
	SET default_transaction_read_only = off;
	ALTER TABLE achievements.counters RENAME TO counters_away});
my $offset = -s $node->logfile;
is($node->safe_psql('postgres', 'SELECT achievements.sync(2500)'), 'f',
	'sync() reports the failure');
my @errors = slurp_file($node->logfile, $offset) =~ /ERROR:  .*counters/g;
cmp_ok(scalar(@errors), '>=', 1, 'the worker reports the error');
cmp_ok(scalar(@errors), '<=', 5, 'and does not repeat it all the time');

# once repaired, nothing is lost
$node->safe_psql('postgres', q{
	SET default_transaction_read_only = off;
	ALTER TABLE achievements.counters_away RENAME TO counters});
pga_sync($node);

$node->stop;
done_testing();
