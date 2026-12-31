# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part later: a program that never ends by itself leaves its hints SAVE_AFTER seconds after its second thread began (2 in this build, soon/), once, in a thread that then goes.
# A program with one thread never gets another from us: XNU then refuses task_restartable_ranges_register, and launchd stops.
r=0 S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; ulimit -c 0; mkdir /o/b; mkdir -m 755 $S; mkdir $H /o/aside; chmod 1733 $H
LL=/opt/unixnu-linux/llvm/bin/clang
$LL -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -I/gd -fPIC -c /n/stays.c -o /o/b/stays.o &&
	/usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -adhoc_codesign -o /o/b/stays /o/b/stays.o /gd/arm.tbd || exit 1
of() { grep -la '/o/b/stays' $H/* 2> /dev/null | wc -l; }
threads() { sed -n 's/^Threads:[[:space:]]*//p' /proc/$p/status 2> /dev/null; }
own() { awk '/^Private_(Clean|Dirty):/ { n += $2 } END { print n + 0 }' /proc/$p/smaps_rollup; }
aside() { [ -z "$(ls -A $H)" ] || mv $H/* /o/aside/; }
begin() { local n=$1 w=$2; shift 2; /e/soon/a64run -N -c -s "$@" -d /g/gonel /o/b/stays $w > /o/$n 2> /o/${n}e & p=$!; for i in $(seq 50); do grep -q here /o/$n && break; sleep 0.02; done; grep -q here /o/$n || bad "$n: did not start"; }
end() { kill -9 $p; wait $p 2> /dev/null; }
# nobody collects hints: no further thread
begin nofolder "" -A $S; base=$(threads); sleep 3; [ "$(threads)" = "$base" ] || bad "nofolder: the threads change"; end; echo "without a folder for hints: $base threads"
begin gone "" -A $S -H /o/not/there; [ "$(threads)" = "$base" ] || bad "gone: $(threads) threads, not $base"; end
# one thread only: none of ours, no hint while it runs
begin single single -A $S -H $H; t1=$(threads); sleep 4; t=$(threads) n=$(of); echo "single: $t1 threads at its start, $t after 4 s, $n hints"; [ "$t1$t$n" = 110 ] || bad "single: another thread or a hint"; end
[ "$base" = 2 ] || bad "the program with two threads has $base"
# killed before its time: no hint. After it: one, and the thread is gone
begin early "" -A $S -H $H; t=$(threads); [ "$t" = $((base + 1)) ] || bad "early: $t threads, not one more than $base"; end; [ "$(of)" = 0 ] || bad "early: a hint before the time"
begin service "" -A $S -H $H; sleep 1; m1=$(own); sleep 3; m2=$(own); echo "service: own memory $m1 KiB before its hints, $m2 KiB after; $(grep -h "hints while it runs" /o/servicee || echo "time with the lock: not printed by this build")"; n=$(of) t=$(threads); echo "service: $n hints after 4 s, $t threads"; [ "$n" = 1 ] || bad "service: not one hint"; [ "$t" = "$base" ] || bad "service: the thread stays"
sleep 3; [ "$(of)" = 1 ] || bad "service: more hints later"; end; [ "$(of)" = 1 ] || bad "service: not one hint after its end"
timeout -s KILL 100 /e/soon/a64run -N -c -A $S -H $H -F > /o/keep 2>&1 || bad "keeper"; n=$(ls $S | grep -c 'a64$'); echo "$n files"; [ $n -ge 2 ] || bad "fewer than two files"
begin again "" -A $S -H $H; sleep 4; [ "$(of)" = 0 ] || bad "again: a hint although all is in files"; end
n=$(grep -c '^a64run: check: saved translations: .* 1 files, .* blocks not in them' /o/againe); [ $n -ge 2 ] || bad "again: it did not have its files"; aside
# one that ends after its time leaves a second one with what is new; one that ends before leaves one and is not held up
mkdir -m 755 /o/s2; begin ends ends -A /o/s2 -H $H; wait $p; c=$?; n=$(of); echo "ends: rc $c, $n hints"; [ $c = 0 ] && grep -q 'STAYS ends' /o/ends && [ "$n" = 2 ] || bad "ends: not two hints"; aside
a=$(date +%s%N); begin short short -A /o/s2 -H $H; wait $p; c=$?; ms=$((($(date +%s%N) - a) / 1000000)); echo "short: rc $c, $(of) hints, $ms ms"; [ $c = 0 ] && [ "$(of)" = 1 ] && [ $ms -lt 1900 ] || bad "short"; aside
# a service that forks at its start and lives on in the child: the child leaves the hint
mkdir -m 755 /o/s4; begin child child -A /o/s4 -H $H; sleep 3; n=$(of); sleep 3; echo "child: $(tail -n 1 /o/child), $n hints while the child runs, $(of) after it"; grep -q 'STAYS child' /o/child && [ "$n" = 1 ] && [ "$(of)" = 1 ] || bad "child"; end; aside
# forks all the time while the hints are written: every child runs right, nothing hangs, one hint
mkdir -m 755 /o/s3
for k in 1 2 3 4 5; do begin fork$k fork -A /o/s3 -H $H; for i in $(seq 100); do grep -qE 'forked|BAD' /o/fork$k && break; sleep 0.1; done; sleep 0.5; n=$(of) t=$(threads)
	echo "fork$k: $(tail -n 1 /o/fork$k), $n hints, $t threads; $(grep -h 'hints while it runs' /o/fork${k}e | sort | uniq | tail -n 1)"
	grep -q 'STAYS forked' /o/fork$k && [ "$n" = 1 ] && [ "$t" = "$base" ] || bad "fork$k"; end; aside; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "LATER PASS" || echo "LATER FAIL"
exit $r
