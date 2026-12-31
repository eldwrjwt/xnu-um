#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# rlarm.sh [SETTLE 60 [SECS 8 [WSECS 40]]]: ring round-trip legs and stub-spin arms (coordinator 12-27 15:1x) with
# um_ws off: machdep.um.ws=0 (coordinator 15:5x hold; live kernel has no um_ws), warm-up, then untraced windows forkexec, fe4 (4 forkexec
# loops at once), getppid and wakeproc ("@@PERF loopstart tgs-OP WSECS", "@@PERF tg mark OP-0/1": host poller, and the
# host's skas stats blocks incl. the M2 "@@RL" leg lines on each side). The stub spin is the launcher's, one per boot.
# Ends with ws_st. Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; SECS=${2:-8}; WSECS=${3:-40}
echo "@@PERF tg begin rlarm settle=$SETTLE secs=$SECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SETTLE"
/usr/sbin/sysctl machdep.um.ws=0 > /dev/null 2>&1   # um_ws off in every arm (coordinator 15:5x hold)
echo "@@PERF tg ws=$(/usr/sbin/sysctl -n machdep.um.ws 2>/dev/null)"
$SB phase forkexec 3 | sed 's/^@@PERF sc /@@PERF tg warm /'
for op in getppid wakeproc forkexec; do
	$SB phase $op 1 | sed 's/^@@PERF sc /@@PERF tg prime /'
done
sleep 2
uwin() {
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
uwin forkexec $SB phase forkexec "$SECS"
uwin fe4 fe4
uwin getppid $SB phase getppid "$SECS"
uwin wakeproc $SB phase wakeproc "$SECS"
echo "@@PERF tg ws_st $(/usr/sbin/sysctl -n machdep.um.ws_st 2>/dev/null | tr ' ' ',')"
echo "@@PERF tg done"
