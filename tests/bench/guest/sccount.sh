#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# sccount.sh [SETTLE 90 [FESECS 10 [all|fe|full|u]]]: host syscall counts for fast mode's forkexec and find-warm (coordinator 12-27
# 10:4x). The host side (scratch/perf/gc/tgwatch.sh) starts tests/bench/tgcount on the VM's container cgroup at each
# "@@PERF loopstart tg-OP SECS" and stops it at "@@PERF tg mark OP-1". The guest waits ATTACH s after loopstart, so the
# tracer is attached before the command starts; at "@@PERF tg mark OP-0" tgcount snapshots its counts (the window is
# final minus snapshot). Between the two traced windows an untraced find ("loopstart tgs-find-u": per-thread schedstat
# only, gc/thrsched.py). Counts only (ptrace slows every thread). Same commands as gapprof.sh,
# both primed first. Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-90}; FE=${2:-10}; ONLY=${3:-all}; ATTACH=10   # fe: the forkexec window only (perf 11:1x); full: also an untraced forkexec window (11:4x)
echo "@@PERF tg begin settle=$SETTLE fesecs=$FE only=$ONLY attach=$ATTACH ncpu=$(/usr/sbin/sysctl -n hw.ncpu) logical=$(/usr/sbin/sysctl -n hw.logicalcpu) physical=$(/usr/sbin/sysctl -n hw.physicalcpu) active=$(/usr/sbin/sysctl -n hw.activecpu)"
sleep "$SETTLE"
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF tg prime /'
if [ "$ONLY" != fe ]; then
	t0=$(/bin/date +%s)
	find /System -xdev > /dev/null 2>&1
	echo "@@PERF tg prime find secs=$(( $(/bin/date +%s) - t0 ))"
fi
sleep 2
win() {   # win TAG CMD...
	tag=$1; shift
	echo "@@PERF loop""start tg-$tag 900"
	sleep "$ATTACH"
	echo "@@PERF tg mark $tag-0"
	"$@"
	echo "@@PERF tg mark $tag-1"
	sleep 5
}
[ "$ONLY" = u ] || win forkexec $SB phase forkexec "$FE"   # u: untraced windows only (perf 12:2x)
if [ "$ONLY" = fe ]; then
	echo "@@PERF tg done"
	exit 0
fi
if [ "$ONLY" = full ] || [ "$ONLY" = u ]; then   # untraced forkexec too (host: per-thread schedstat + context switches; SKAS stats dumps)
	echo "@@PERF loop""start tgs-forkexec-u 900"
	sleep 3
	echo "@@PERF tg mark forkexec-u-0"
	$SB phase forkexec "$FE"
	echo "@@PERF tg mark forkexec-u-1"
	sleep 5
fi
# untraced: per-thread schedstat only (gc/thrsched.py at "loopstart tgs-"), for the run-delay question
echo "@@PERF loop""start tgs-find-u 900"
sleep 3
echo "@@PERF tg mark find-u-0"
/bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF tg entries find-u /'"
echo "@@PERF tg mark find-u-1"
sleep 5
[ "$ONLY" = u ] || win find-warm /bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF tg entries find-warm /'"
echo "@@PERF tg done"
