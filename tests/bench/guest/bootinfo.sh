#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/bootinfo.sh [WAIT]: boot-phase data for tools/bench/bootprof.py.
#   WAIT > 0 (GUI boots): first sleep until WAIT s after kern.boottime, then also print loginwindow's KeyMilestone log
#   lines and WindowServer's first log lines (guest wall-clock times).
# Prints kern.boottime, the guest wall time now, and every process with its start time and CPU time so far.
W=${1:-0}
b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/')
if [ "$W" -gt 0 ] 2>/dev/null; then
	while [ $(( $(date +%s) - b )) -lt "$W" ]; do sleep 5; done
fi
st=$(date -r "$b" '+%Y-%m-%d %H:%M:%S')      # log show from this boot only
echo "@@PERF bootinfo boottime $(/usr/sbin/sysctl -n kern.boottime)"
echo "@@PERF bootinfo now $(date +%s)"
/bin/ps -axo pid=,ppid=,lstart=,time=,comm= | sed 's/^/@@PERF ps /'
if [ "$W" -gt 0 ] 2>/dev/null; then
	/usr/bin/log show --style compact --start "$st" --predicate 'process == "loginwindow" AND category == "KeyMilestone"' \
	    2>/dev/null | grep 'login state' | sed 's/^/@@PERF lw /'
	/usr/bin/log show --style compact --start "$st" --predicate 'process == "WindowServer"' 2>/dev/null | sed -n '2,6p' \
	    | sed 's/^/@@PERF ws /'
fi
echo "@@PERF bootinfo done"
