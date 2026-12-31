#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Guest-side microbenchmarks for the UMNet throughput profile (drivers/UMNet/STATUS.md "Where the time goes").
# Uses only perl 5.34 core modules (macOS ships /usr/bin/perl; the guest has no python3). Every network test is an
# outbound client (to the bench peer, tests/net/bench/peer.py); nothing here binds or listens.
#   ub.pl sys N                  getppid() and select(0) loops: cost of one guest syscall (SKAS round trip)
#   ub.pl pipe N                 fork + 1-byte pipe ping-pong: process wakeup / context switch round trip
#   ub.pl spin N                 pure user-mode loop (CPU baseline; compare with the same on the host)
#   ub.pl udp HOST PORT N SIZE   UDP request/response RTT percentiles (peer echo)
#   ub.pl dl HOST PORT BYTES BUF TCP download with sysread(BUF): MB/s, reads, bytes/read, time blocked in read
#   ub.pl ul HOST PORT BYTES BUF TCP upload with syswrite(BUF): MB/s, writes, time blocked in write
use strict;
use warnings;
use Socket;
use Time::HiRes qw(time);
use POSIX ();

sub pct {
	my ($r, @q) = @_;
	my @s = sort { $a <=> $b } @$r;
	return join(" ", map { sprintf("p%d=%.1fus", $_, 1e6 * $s[int($#s * $_ / 100)]) } @q);
}

sub conn {
	my ($h, $p, $type) = @_;
	socket(my $s, PF_INET, $type, $type == SOCK_STREAM ? getprotobyname("tcp") : getprotobyname("udp")) or die "socket: $!";
	connect($s, sockaddr_in($p, inet_aton($h))) or die "connect: $!";
	return $s;
}

# process CPU (user, sys) against wall time: tells "the work is slow" from "waiting for a CPU"
my ($W0, @C0) = (time, times);
END { my @c = times; my $w = time - $W0; printf "ub cpu: wall %.3f s, user %.3f s, sys %.3f s (%.0f%% on CPU)\n", $w, $c[0] - $C0[0], $c[1] - $C0[1], $w ? 100 * ($c[0] + $c[1] - $C0[0] - $C0[1]) / $w : 0 }
my $m = shift // "";
if ($m eq "sys") {
	my $n = shift // 100000;
	my ($t, $z) = (time, 0); $z += getppid() for 1 .. $n; my $a = (time - $t) / $n;
	$t = time; select(undef, undef, undef, 0) for 1 .. $n; my $b = (time - $t) / $n;
	printf "ub sys: getppid %.2f us/call, select(0) %.2f us/call (n=%d)\n", 1e6 * $a, 1e6 * $b, $n;
} elsif ($m eq "spin") {
	my $n = shift // 10000000;
	my ($t, $x) = (time, 0); $x += $_ for 1 .. $n;
	printf "ub spin: %.1f ns/iter (n=%d)\n", 1e9 * (time - $t) / $n, $n;
} elsif ($m eq "pipe") {
	my $n = shift // 10000;
	pipe(my $ar, my $aw) or die; pipe(my $br, my $bw) or die;
	my $pid = fork() // die "fork: $!";
	my $c = "x";
	if (!$pid) {
		close $aw; close $br;
		while (sysread($ar, $c, 1)) { syswrite($bw, $c, 1) }
		POSIX::_exit(0);
	}
	close $ar; close $bw;
	my @r;
	for (1 .. $n) {
		my $t = time; syswrite($aw, $c, 1); sysread($br, $c, 1); push @r, time - $t;
	}
	close $aw; waitpid($pid, 0);
	printf "ub pipe: round trip %s (n=%d)\n", pct(\@r, 50, 90, 99), $n;
} elsif ($m eq "udp") {
	my ($h, $p, $n, $sz) = (shift, shift, shift // 2000, shift // 64);
	my $s = conn($h, $p, SOCK_DGRAM);
	my ($msg, $buf, @r, $lost) = ("u" x $sz, "", (), 0);
	for (1 .. $n) {
		my $t = time;
		send($s, $msg, 0);
		my $rin = ""; vec($rin, fileno($s), 1) = 1;
		if (select(my $rout = $rin, undef, undef, 0.5) > 0) { recv($s, $buf, 65535, 0); push @r, time - $t } else { $lost++ }
	}
	printf "ub udp %dB: rtt %s lost=%d (n=%d)\n", $sz, pct(\@r, 50, 90, 99), $lost, $n;
} elsif ($m eq "dl") {
	my ($h, $p, $bytes, $bs) = (shift, shift, shift // 33554432, shift // 1048576);
	my $s = conn($h, $p, SOCK_STREAM);
	syswrite($s, "$bytes\n");
	my ($got, $reads, $inread, $buf, %sz) = (0, 0, 0, "");
	my $t0 = time;
	while (1) {
		my $t = time;
		my $k = sysread($s, $buf, $bs);
		$inread += time - $t;
		last unless $k;
		$got += $k; $reads++;
		my $b = 1; $b <<= 1 while $b < $k; $sz{$b}++;
	}
	my $dt = time - $t0;
	printf "ub dl buf=%d: %d bytes in %.3f s = %.2f MB/s, %d reads, %.0f B/read, %.0f%% of the time blocked in read\n",
	    $bs, $got, $dt, $got / $dt / 1e6, $reads, $reads ? $got / $reads : 0, 100 * $inread / $dt;
	print "ub dl read sizes (<=B:count): ", join(" ", map { "$_:$sz{$_}" } sort { $a <=> $b } keys %sz), "\n";
} elsif ($m eq "ul") {
	my ($h, $p, $bytes, $bs) = (shift, shift, shift // 33554432, shift // 1048576);
	my $s = conn($h, $p, SOCK_STREAM);
	my ($left, $writes, $inw, $buf) = ($bytes, 0, 0, "\0" x $bs);
	my $t0 = time;
	while ($left > 0) {
		my $t = time;
		my $k = syswrite($s, $buf, $left < $bs ? $left : $bs) // die "write: $!";
		$inw += time - $t; $left -= $k; $writes++;
	}
	shutdown($s, 1); my $x; sysread($s, $x, 1);
	my $dt = time - $t0;
	printf "ub ul buf=%d: %d bytes in %.3f s = %.2f MB/s, %d writes, %.0f%% of the time blocked in write\n",
	    $bs, $bytes, $dt, $bytes / $dt / 1e6, $writes, 100 * $inw / $dt;
} else {
	die "usage: ub.pl sys|spin|pipe|udp|dl|ul ...\n";
}
