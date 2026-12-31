#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# spinarm.sh [SETTLE 60 [SECS 8 [WSECS 40]]]: spin arms (coordinator 12-27 13:5x, A): the short calls that may need the
# stub spin (getppid, wakethr, wakeproc, msgrpc), forkexec, and fe4 = 4 forkexec loops at once (CPU contended), each
# primed once and then measured in an untraced window that the host watches (scratch/perf/gc/tgwatch.py with
# gc/thrcsw4.py: "@@PERF loopstart tgs-OP WSECS" opens it, "@@PERF tg mark OP-0" / "OP-1" bound it: container CPU,
# PSI, memory). fe4 prints one "@@PERF tg fe4 ..." line per loop (rate = sum n / secs). The arm (stub spin) is set by
# the launcher, one per boot. Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; SECS=${2:-8}; WSECS=${3:-40}
echo "@@PERF tg begin spinarm settle=$SETTLE secs=$SECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SETTLE"
for op in getppid wakethr wakeproc msgrpc forkexec; do
	$SB phase $op 1 | sed 's/^@@PERF sc /@@PERF tg prime /'
done
sleep 2
uwin() {   # uwin TAG CMD...: untraced window (host: sched poller, cgroup CPU, PSI, memory)
	tag=$1; shift
	echo "@@PERF loop""start tgs-$tag $WSECS"
	sleep 3
	echo "@@PERF tg mark $tag-0"
	"$@"
	echo "@@PERF tg mark $tag-1"
	sleep 4
}
fe4() {
	for i in 1 2 3 4; do
		$SB phase forkexec "$SECS" | sed 's/^@@PERF sc /@@PERF tg fe4 /' &
	done
	wait
}
uwin getppid $SB phase getppid "$SECS"
uwin wakethr $SB phase wakethr "$SECS"
uwin wakeproc $SB phase wakeproc "$SECS"
uwin msgrpc $SB phase msgrpc "$SECS"
uwin forkexec $SB phase forkexec "$SECS"
uwin fe4 fe4
echo "@@PERF tg done"
