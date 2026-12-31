#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/dasdw.sh [DUR_S [STEP_S [EXTRA,..]]]: post-login background CPU (perf agent, coordinator 2026-12-24: GPU boot
# 245 saw dasd at 497 ms/s and BackgroundShortcutRunner at 330 ms/s minutes after login). Does it decay, or is it a
# spin we cause (failing power-source / thermal / battery query, timer, missing XPC peer)?
# Waits for the Dock, then every STEP_S [30] s for DUR_S [1200] s: "@@PERF dw t=<uptime> load=.." and the cumulative
# CPU time of dasd, BackgroundShortcutRunner, siriactionsd, and the top 6 by CPU. At the end: power-source state
# (pmset, ioreg IOPMPowerSource), and the most frequent unified-log messages of dasd, BackgroundShortcutRunner and
# siriactionsd over the run (timestamps and pids stripped, counted). No ps -M or sample (host crash after ps -axM).
DUR=${1:-1200}; STEP=${2:-30}
# EXTRA: comma list of more process names to sample and to pull the unified log of (e.g. ContextStoreAgent,launchd)
EXTRA=$(echo "${3:-}" | tr , " "); EXRE=$(echo "${3:-}" | tr , "|")
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF dw no Dock after 600 s"; break; }
	sleep 2
done
up() { b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/'); echo $(( $(/bin/date +%s) - b )); }
echo "@@PERF dw dock t=$(up)"
s0=$(/bin/date +%s)
while [ $(( $(/bin/date +%s) - s0 )) -le "$DUR" ]; do
	echo "@@PERF dw t=$(up) load=$(/usr/sbin/sysctl -n vm.loadavg | tr -d '{}' | awk '{print $1, $2, $3}')"
	/bin/ps -axo pid=,time=,command= | grep -E "dasd|BackgroundShortcutRunner|siriactionsd|appintents|linkd${EXRE:+|$EXRE}" | grep -v grep |
	    awk '{c=$3; sub(".*/", "", c); print "@@PERF dw proc", $1, $2, c}'
	/bin/ps -axro pcpu=,time=,ucomm= | head -6 | tr -s ' ' | sed 's/^/@@PERF dw top /'
	sleep "$STEP"
done
echo "@@PERF dw power"
/usr/bin/pmset -g ps 2>&1 | sed 's/^/@@PERF dw pmset /'
/usr/bin/pmset -g therm 2>&1 | sed 's/^/@@PERF dw therm /'
/usr/sbin/ioreg -rc IOPMPowerSource 2>&1 | head -40 | sed 's/^/@@PERF dw ioreg /'
m=$(( DUR / 60 + 12 ))
for p in dasd BackgroundShortcutRunner siriactionsd $EXTRA; do
	echo "@@PERF dw log $p (last ${m}m)"
	/usr/bin/log show --last "${m}m" --style compact --predicate "process == \"$p\"" 2>&1 > /private/var/tmp/dw-$p.log
	echo "@@PERF dw loglines $p $(wc -l < /private/var/tmp/dw-$p.log)"
	sed -E 's/^[0-9-]+ [0-9:.]+ +[A-Za-z]+ +[^ ]+ +//; s/0x[0-9a-f]+/0x/g; s/[0-9]+/N/g' /private/var/tmp/dw-$p.log |
	    cut -c1-200 | sort | uniq -c | sort -rn | head -40 | sed "s/^/@@PERF dw top-$p /"
	head -3 /private/var/tmp/dw-$p.log | sed "s/^/@@PERF dw first-$p /"
	tail -3 /private/var/tmp/dw-$p.log | sed "s/^/@@PERF dw last-$p /"
done
echo "@@PERF dw done t=$(up)"
