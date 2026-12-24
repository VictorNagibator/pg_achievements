# Rows of a SELECT fetched in portions (Execute messages with a row limit, as
# JDBC sends with setFetchSize) all count, not just the last portion.  No
# client program of PostgreSQL does that, so the test speaks the protocol.
use strict;
use warnings;
use FindBin;
use lib $FindBin::RealBin;
use IO::Socket::UNIX;
use Test::More;
use PgaTest;

my $node = pga_node('fetch_size');
$node->safe_psql('postgres', 'CREATE ROLE jay LOGIN');

my $path = $node->host . '/.s.PGSQL.' . $node->port;
my $sock = IO::Socket::UNIX->new(Peer => $path);
plan skip_all => "no Unix socket at $path" unless $sock;

# one protocol message: type, length, body
sub msg { my ($type, $body) = @_; return $type . pack('N', length($body) + 4) . $body; }

sub read_exactly
{
	my ($len) = @_;
	my $buf = '';
	while (length($buf) < $len)
	{
		sysread($sock, $buf, $len - length($buf), length($buf))
		  or die 'connection lost';
	}
	return $buf;
}

# read up to ReadyForQuery, return how many messages of each type came
sub read_until_ready
{
	my %seen;
	while (1)
	{
		my ($type, $len) = unpack('a1 N', read_exactly(5));
		read_exactly($len - 4) if $len > 4;
		$seen{$type}++;
		return \%seen if $type eq 'Z';
	}
}

my $startup = pack('N', 196608) . "user\0jay\0database\0postgres\0\0";
syswrite($sock, pack('N', length($startup) + 4) . $startup);
read_until_ready();

# 1000 rows, 300 at a time: three suspended portals and the last 100 rows
syswrite($sock,
	msg('P', "\0SELECT generate_series(1, 1000)\0" . pack('n', 0))
	  . msg('B', "\0\0" . pack('n3', 0, 0, 0))
	  . msg('E', "\0" . pack('N', 300)) x 4
	  . msg('S', ''));
my $seen = read_until_ready();
is($seen->{D}, 1000, 'all rows received');
is($seen->{s}, 3, 'in portions');
syswrite($sock, msg('X', ''));
close($sock);

ok($node->poll_query_until('postgres',
	q{SELECT count(*) = 0 FROM pg_stat_activity WHERE usename = 'jay'}),
	'session is gone');
pga_sync($node);
is($node->safe_psql('postgres',
	q{SELECT value FROM achievements.counters
	  WHERE role_name = 'jay' AND counter_key = 'rows_processed'}),
	'1000', 'every portion counts');

$node->stop;
done_testing();
