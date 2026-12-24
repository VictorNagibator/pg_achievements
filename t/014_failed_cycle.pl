# A cycle of the worker that fails after taking awards from the queue: once
# writing works again, the awards are saved with the time they were earned.
use strict;
use warnings;
use FindBin;
use lib $FindBin::RealBin;
use Test::More;
use PgaTest;

my $node = pga_node('failed_cycle');

# awards are written before counters, so this fails with the queue drained
$node->safe_psql('postgres',
	'ALTER TABLE achievements.counters ADD CONSTRAINT broken CHECK (value < 0) NOT VALID');
$node->safe_psql('postgres', 'CREATE TABLE f1 (id int)');
my $earned = $node->safe_psql('postgres', 'SELECT clock_timestamp()');
is($node->safe_psql('postgres', 'SELECT achievements.sync(2500)'), 'f',
	'cycles fail');
ok($node->log_contains('violates check constraint "broken"'), 'as intended');

$node->safe_psql('postgres', 'ALTER TABLE achievements.counters DROP CONSTRAINT broken');
pga_sync($node);
is($node->safe_psql('postgres',
	"SELECT awarded_at <= '$earned' FROM achievements.awarded WHERE code = 'first_table'"),
	't', 'the award keeps its time');

$node->stop;
done_testing();
