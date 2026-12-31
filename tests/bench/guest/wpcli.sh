#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/wpcli.sh [SECS 8 [SETTLE 30]] (perf agent, 2026-12-28, for the ring wait policy XNU_UM_SKAS_WPOL):
# a small CLI set, idle and with 4 busy loops. Read-only on the root; nothing is written outside the console, nothing
# is deleted. Each row prints "@@WP mark ROW start|end EPOCH" around it (host cgroup CPU per row from those marks).
#   getppid / wakethr / wakeproc / spawn: `scorebench phase OP SECS-1 - LOAD`, LOAD 0 then 4 spinning threads
#   find: `scorebench time` of find /usr -xdev -type f | wc -l (one unmeasured pass first), idle and beside 4
#         /bin/sh busy loops (stopped with kill after the row; they are this script's own children)
#   LOADS (3rd argument, default "0 4"): the loads to run; without 4 the find row beside the busy loops is skipped
SB=${SB:-/Library/xnu-um/perf/scorebench}; SECS=${1:-8}; SET=${2:-30}; LOADS=${3:-0 4}
mark() { echo "@@WP mark $1 $2 $(/bin/date +%s)"; }
echo "@@WP start secs=$SECS settle=$SET ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SET"
mark idle start; sleep 10; mark idle end
for L in $LOADS; do
	for op in getppid wakethr wakeproc spawn; do
		mark "$op-l$L" start
		"$SB" phase "$op" $((SECS - 1)) - "$L"
		mark "$op-l$L" end
		sleep 1
	done
done
"$SB" time find-prime /bin/sh -c '/usr/bin/find /usr -xdev -type f 2>/dev/null | /usr/bin/wc -l' > /dev/null
mark find-l0 start
"$SB" time find-l0 /bin/sh -c '/usr/bin/find /usr -xdev -type f 2>/dev/null | /usr/bin/wc -l'
mark find-l0 end
case " $LOADS " in
*" 4 "*)
	P=""
	for i in 1 2 3 4; do
		/bin/sh -c 'while :; do :; done' &
		P="$P $!"
	done
	sleep 1
	mark find-l4 start
	"$SB" time find-l4 /bin/sh -c '/usr/bin/find /usr -xdev -type f 2>/dev/null | /usr/bin/wc -l'
	mark find-l4 end
	kill $P
	wait 2> /dev/null ;;
esac
echo "@@WP counters"
/usr/bin/vm_stat 2>&1 | sed "s/^/@@VM /"
/usr/sbin/sysctl -a 2>/dev/null | grep -iE "fault|zero_fill|reactiv|pagein|cow|um_" | sed "s/^/@@SY /" | head -80
echo "@@WP done"
