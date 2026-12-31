#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/mmb.sh [ITER [THREADS [SETTLE_LOAD [MAXWAIT_S]]]]: offscreen-surface churn (perf agent, coordinator
# 2026-12-24: CoreAnimation's software renderer maps, fills and unmaps an N MB surface per render). Waits until the
# 1-minute load is below SETTLE_LOAD [0.5] (at most MAXWAIT_S [300] s), then runs `mmapb ITER THREADS` twice
# (N = 0.25 1 4 8 MB; single-threaded, then with THREADS [4] idle sibling threads).
P=/Library/xnu-um/perf
IT=${1:-21}; TH=${2:-4}; SETTLE=${3:-0.5}; MAXW=${4:-300}
s0=$(/bin/date +%s)
while :; do
	l=$(/usr/sbin/sysctl -n vm.loadavg | /usr/bin/awk '{print $2}')
	w=$(( $(/bin/date +%s) - s0 ))
	if /usr/bin/awk -v l="$l" -v s="$SETTLE" 'BEGIN { exit !(l < s) }'; then break; fi
	[ "$w" -ge "$MAXW" ] && break
	sleep 10
done
echo "@@PERF mm settle waited=${w}s load1=$l ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
for pass in 1 2; do
	echo "@@PERF mm pass $pass"
	$P/mmapb "$IT" "$TH"
done
echo "@@PERF mm done load=$(/usr/sbin/sysctl -n vm.loadavg)"
