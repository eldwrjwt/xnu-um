#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/leakgui.sh [ROUNDS 10 [SETTLE_S 300 [APPS "Terminal Preview Safari"]]] (perf agent, 2026-12-25,
# memory gate, GUI leak test): after the Dock and SETTLE_S, ROUNDS rounds; each round launches every app in APPS
# through appwin (window_ms, as the console user), quits it, waits 5 s; then guest counters + host memmon marker
# (memctr.sh rN). Prints "@@PERF leakgui launch rN APP ..." (appwin's line). Read-only; deletes nothing.
P=/Library/xnu-um/perf
N=${1:-10}; SET=${2:-300}; APPS=${3:-"Terminal Preview Safari"}
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
echo "@@PERF leakgui start rounds=$N settle=$SET apps=$APPS"
sleep "$SET"
sh "$P/memctr.sh" base0
sleep 30
sh "$P/memctr.sh" base1
i=1
while [ $i -le "$N" ]; do
	for a in $APPS; do
		/bin/launchctl asuser 501 "$P/appwin" launch "$a" "$a" 60 5 2>&1 | grep -a "@@PERF app launch " | sed "s/@@PERF app launch /@@PERF leakgui launch r$i /"
		sleep 2
		"$P/appwin" quit "$a" > /dev/null 2>&1
		sleep 5
	done
	sh "$P/memctr.sh" r$i
	i=$((i + 1))
done
sleep 30
sh "$P/memctr.sh" end
echo "@@PERF leakgui done"
