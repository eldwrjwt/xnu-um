#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# wsprof.sh [SETTLE 60 [SECS 8 [WSECS 40]]]: shares after um_ws (coordinator 12-27 14:3x): machdep.um.ws=3 (start-up
# working sets on exec + fork; shimstudy's ws7 kernel), warm-up, then one forkexec and one getppid window for the host's
# perf record (perfrec PERFREC_CONT, stubs included; "@@PERF tg mark OP-0/1" bound the cut) and gc/thrcsw4.py. Ends
# with "@@PERF profstop" while the VM is up, so perf finalizes its data. Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; SECS=${2:-8}; WSECS=${3:-40}
echo "@@PERF tg begin wsprof settle=$SETTLE secs=$SECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SETTLE"
/usr/sbin/sysctl machdep.um.ws=3 > /dev/null
echo "@@PERF tg ws=$(/usr/sbin/sysctl -n machdep.um.ws)"
$SB phase forkexec 3 | sed 's/^@@PERF sc /@@PERF tg warm /'
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF tg warm /'
$SB phase getppid 1 | sed 's/^@@PERF sc /@@PERF tg prime /'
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
uwin forkexec $SB phase forkexec "$SECS"
uwin getppid $SB phase getppid "$SECS"
echo "@@PERF tg ws_st $(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"
echo "@@PERF profstop"
sleep 10
echo "@@PERF tg done"
