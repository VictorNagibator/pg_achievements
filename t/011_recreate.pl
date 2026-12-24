# DROP EXTENSION and CREATE EXTENSION between two cycles of the worker: the
# progress starts over, and every achievement can be earned again.
use strict;
use warnings;
use FindBin;
use lib $FindBin::RealBin;
use Test::More;
use PgaTest;

my $node = pga_node('recreate');
my $has_award = q{SELECT count(*) FROM achievements.my WHERE code = 'first_table'};

$node->safe_psql('postgres', 'CREATE TABLE r1 (id int)');
pga_sync($node);
is($node->safe_psql('postgres', $has_award), '1', 'earned before');

# in one transaction the worker never sees the extension missing
$node->safe_psql('postgres',
	'BEGIN; DROP EXTENSION pg_achievements; CREATE EXTENSION pg_achievements; COMMIT');
pga_sync($node);
is($node->safe_psql('postgres', $has_award), '0', 'progress starts over');
is($node->safe_psql('postgres', q{SELECT achievements.counter('create_table')}),
	'0', 'counters in shared memory start over too');

my (undef, $err) = pga_psql($node, 'CREATE TABLE r2 (id int)');
like($err, qr/Achievement unlocked: First Table/, 'earned again, with a notice');
pga_sync($node);
is($node->safe_psql('postgres', $has_award), '1', 'and written to the new table');

$node->stop;
done_testing();
