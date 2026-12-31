#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# runq.sh [SETTLE 60 [SECS 8 [WSECS 900]]]: run-delay arms (coordinator 12-27 12:3x): short calls, cross-process wake, forkexec and
# find-warm, each in an untraced window that the host watches (scratch/perf/gc/tgwatch.py starts its sched poller at
# "@@PERF loopstart tgs-OP SECS" and stops it at "@@PERF tg mark OP-1"; the poller also reads the container cgroup's
# cpu.stat and /proc/schedstat of its CPUs at both ends, so short-lived stubs' run delay is counted). Same commands
# as gapprof.sh / sccount.sh; each primed first. Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; SECS=${2:-8}; WSECS=${3:-900}   # WSECS: the loopstart length (perfrec holds a window thread that long)
echo "@@PERF tg begin runq settle=$SETTLE secs=$SECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SETTLE"
$SB phase getppid 1 | sed 's/^@@PERF sc /@@PERF tg prime /'
$SB phase wakeproc 1 | sed 's/^@@PERF sc /@@PERF tg prime /'
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF tg prime /'
t0=$(/bin/date +%s)
find /System -xdev > /dev/null 2>&1
echo "@@PERF tg prime find secs=$(( $(/bin/date +%s) - t0 ))"
sleep 2
uwin() {   # uwin TAG CMD...: untraced window (host: sched poller, cgroup CPU, per-CPU schedstat)
	tag=$1; shift
	echo "@@PERF loop""start tgs-$tag $WSECS"
	sleep 3
	echo "@@PERF tg mark $tag-0"
	"$@"
	echo "@@PERF tg mark $tag-1"
	sleep 4
}
uwin getppid $SB phase getppid "$SECS"
uwin wakeproc $SB phase wakeproc "$SECS"
uwin forkexec $SB phase forkexec "$SECS"
uwin find /bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF tg entries find /'"
echo "@@PERF profstop"   # perfrec PERFREC_CONT: stop perf while the VM (its pid namespace) is still up
sleep 10
echo "@@PERF tg done"
