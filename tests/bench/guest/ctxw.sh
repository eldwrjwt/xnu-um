#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/ctxw.sh [DUR_S [STEP_S]]: name the post-login ContextStoreAgent + launchd CPU loop (perf agent, dw1
# 20261224-180740: from about t=500 s ContextStoreAgent 0.80 CPU and launchd 0.59 CPU, not decaying). After the Dock:
#  - every STEP_S [15] s for DUR_S [1080] s: uptime, load, pid / start time / cumulative CPU of every ContextStoreAgent
#    and of launchd (pid 1), and the top 6 by CPU ("@@PERF cx t=..", "@@PERF cx proc ..", "@@PERF cx top ..");
#  - at dock+700 s and dock+1000 s: `sample PID 10` of ContextStoreAgent and of launchd (call tree, first 150 lines);
#  - after the first samples: sc_usage of ContextStoreAgent for 30 s, then of launchd for 30 s (syscall / Mach trap mix);
#  - at dock+760 s: `launchctl print gui/501` and `launchctl print system`: ContextStore entries in full, plus every
#    service line with a non-zero last exit status, and `launchctl print` of the ContextStoreAgent service itself
#    (runs, last exit, spawn type, event triggers);
#  - at the end: unified log of ContextStoreAgent and launchd over the run (counted, top 40) and the first / last lines.
# No ps -M. Lines go to the console with "@@PERF cx".
DUR=${1:-1080}; STEP=${2:-15}
U() { launchctl asuser 501 sudo -u user env LANG=en_US.UTF-8 "$@"; }
up() { b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/'); echo $(( $(/bin/date +%s) - b )); }
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF cx no Dock after 600 s"; break; }
	sleep 2
done
echo "@@PERF cx dock t=$(up)"
s0=$(/bin/date +%s)
el() { echo $(( $(/bin/date +%s) - s0 )); }
csa() { /bin/ps -axo pid=,ucomm= | awk '$2 ~ /^ContextStoreAgen/ {print $1}' | head -1; }
samp() {
	for p in "$(csa)" 1; do
		[ -n "$p" ] || continue
		echo "@@PERF cx sample $1 pid $p ($(/bin/ps -o ucomm= -p "$p")) t=$(up)"
		/usr/bin/sample "$p" 10 -file "/private/var/tmp/cx-sample-$1-$p.txt" >/dev/null 2>&1
		head -150 "/private/var/tmp/cx-sample-$1-$p.txt" | sed "s/^/@@PERF cx samp-$1-$p /"
	done
}
scu() {
	p=$1; [ -n "$p" ] || return
	echo "@@PERF cx sc_usage pid $p ($(/bin/ps -o ucomm= -p "$p")) start t=$(up)"
	TERM=vt100 sc_usage -l -e -s 5 "$p" </dev/null >"/private/var/tmp/cx-scu-$p.txt" 2>&1 &
	sp=$!
	sleep 30
	kill -INT $sp 2>/dev/null; sleep 1; kill -KILL $sp 2>/dev/null
	echo "@@PERF cx sc_usage pid $p end t=$(up) lines $(wc -l < "/private/var/tmp/cx-scu-$p.txt")"
	tail -100 "/private/var/tmp/cx-scu-$p.txt" | sed "s/^/@@PERF cx scu-$p /"
}
lc() {
	echo "@@PERF cx launchctl t=$(up)"
	launchctl print gui/501 > /private/var/tmp/cx-gui501.txt 2>&1
	launchctl print system > /private/var/tmp/cx-system.txt 2>&1
	for f in gui501 system; do
		grep -i -n 'contextstore' "/private/var/tmp/cx-$f.txt" | head -20 | sed "s/^/@@PERF cx lc-$f ctx /"
		# service table rows: "pid status label"; a non-zero status is the last exit (or a signal) of a job
		awk '/services = {/ {s=1; next} s && /^\t}/ {s=0} s {print}' "/private/var/tmp/cx-$f.txt" |
		    awk '$2 != "0" && $2 != "-" {print}' | head -60 | sed "s/^/@@PERF cx lc-$f exit /"
	done
	for l in $(grep -i -o 'com\.apple\.[A-Za-z.]*[Cc]ontext[Ss]tore[A-Za-z.]*' /private/var/tmp/cx-gui501.txt /private/var/tmp/cx-system.txt |
	    sed 's/^[^:]*://' | sort -u); do
		for d in gui/501 system; do
			launchctl print "$d/$l" 2>/dev/null | head -80 | sed "s|^|@@PERF cx lcs $d/$l |"
		done
	done
}
did7=0; did10=0; didl=0
while [ "$(el)" -le "$DUR" ]; do
	echo "@@PERF cx t=$(up) el=$(el) load=$(/usr/sbin/sysctl -n vm.loadavg | tr -d '{}' | awk '{print $1, $2, $3}')"
	/bin/ps -axo pid=,ppid=,uid=,time=,lstart=,ucomm= | awk '$1 == "1" || $NF ~ /^ContextStoreAgen/' |
	    sed 's/^/@@PERF cx proc /'
	/bin/ps -axro pcpu=,time=,pid=,ucomm= | head -6 | tr -s ' ' | sed 's/^/@@PERF cx top /'
	if [ $did7 = 0 ] && [ "$(el)" -ge 700 ]; then did7=1; samp 700; scu "$(csa)"; scu 1; fi
	if [ $didl = 0 ] && [ "$(el)" -ge 760 ]; then didl=1; lc; fi
	if [ $did10 = 0 ] && [ "$(el)" -ge 1000 ]; then did10=1; samp 1000; fi
	sleep "$STEP"
done
m=$(( DUR / 60 + 14 ))
for p in ContextStoreAgent launchd; do
	echo "@@PERF cx log $p (last ${m}m)"
	/usr/bin/log show --last "${m}m" --style compact --predicate "process == \"$p\"" 2>&1 > "/private/var/tmp/cx-$p.log"
	echo "@@PERF cx loglines $p $(wc -l < "/private/var/tmp/cx-$p.log")"
	sed -E 's/^[0-9-]+ [0-9:.]+ +[A-Za-z]+ +[^ ]+ +//; s/0x[0-9a-f]+/0x/g; s/[0-9]+/N/g' "/private/var/tmp/cx-$p.log" |
	    cut -c1-220 | sort | uniq -c | sort -rn | head -40 | sed "s/^/@@PERF cx top-$p /"
	head -4 "/private/var/tmp/cx-$p.log" | sed "s/^/@@PERF cx first-$p /"
	tail -4 "/private/var/tmp/cx-$p.log" | sed "s/^/@@PERF cx last-$p /"
done
# per-minute message counts of ContextStoreAgent, to see when it starts and whether it has a period
cut -c1-16 /private/var/tmp/cx-ContextStoreAgent.log | uniq -c | sed 's/^/@@PERF cx permin-ContextStoreAgent /' | head -60
echo "@@PERF cx done t=$(up)"
