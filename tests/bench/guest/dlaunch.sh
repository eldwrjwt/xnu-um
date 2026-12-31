#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# dlaunch.sh [SETTLE 120 [HOLD 5]]: what a desktop app launch waits for (coordinator 12-26 09:1x). GUI + AUTOLOGIN boot,
# run as root by mkcmd's runner, under a continuous perf recording with stubs (perfrec PERFREC_CONT=1 PERFREC_STUBS=1:
# shares only). After the Dock and SETTLE s: Calculator cold, w1, w2, then TextEdit cold. EVERY launch is traced:
#   perfrec window "@@PERF loopstart dl-APP-K 25" (host CPU per thread over the launch, for sb/deskbusy.py with
#   DESKBUSY_CPU=cpu-dl-APP-K.json), kdrec (sched, syscalls, traps, faults, IPC, dyld, appwin's markers) from 3 s before
#   appwin's t0 to HOLD s after the window into /private/var/tmp/xnu-um-perf/kd-dl-APP-K (bench.sh copies it to
#   RUN/guest/), and memmarks "l-APP-K-0" / "l-APP-K-1" (cgroup CPU and memory per launch from mem.jsonl).
# Analysis: tools/bench/kdtl.py RUN/guest/kd-dl-APP-K (critical path from t0 to the window, then window-wide totals);
# the after-window part is the trace past marker 4. Apps that login relaunched are quit first. Read-only apart from
# launching / quitting apps.
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf
SETTLE=${1:-120}; HOLD=${2:-5}
mkdir -p $T
echo "@@PERF profstart"
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/;
    printf qq(\@\@PERF dl dock_up %.2f\n), time - ($1 + $2 / 1e6)'
echo "@@PERF memmark dock"
for a in Terminal Calculator TextEdit; do
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		echo "@@PERF dl prelaunched $a"
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		w=0
		while /usr/bin/pgrep -x "$a" > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
		/usr/bin/pkill -KILL -x "$a" 2>/dev/null
	fi
done
echo "@@PERF memmark settle"
sleep "$SETTLE"
echo "@@PERF memmark idle"
launch() {   # launch APP KIND
	c="$1-$2"
	[ -e "$T/kd-dl-$c.stop" ] && mv "$T/kd-dl-$c.stop" "$T/kd-dl-$c.stop.old.$$"
	/bin/ps -axo pid=,ppid=,utime=,time=,ucomm= | sed "s/^/@@PERF dl ps $c-0 /"
	echo "@@PERF loop""start dl-$c 25"
	echo "@@PERF memmark l-$c-0"
	$P/kdrec run "$T/kd-dl-$c" 40 1024 > "$T/kd-dl-$c.out" 2>&1 &
	k=$!
	sleep 3
	/bin/launchctl asuser 501 $P/appwin launch "$1" "$1" 60 "$HOLD" > "$T/aw-dl-$c.out" 2>&1
	grep -a "@@PERF app launch " "$T/aw-dl-$c.out" | sed "s/@@PERF app launch /@@PERF dl launch $2 /"
	: > "$T/kd-dl-$c.stop"
	wait $k
	grep -a "@@PERF" "$T/kd-dl-$c.out" | sed "s/^/@@PERF dl $c /"
	echo "@@PERF memmark l-$c-1"
	/bin/ps -axo pid=,ppid=,utime=,time=,ucomm= | sed "s/^/@@PERF dl ps $c-1 /"
	if /usr/bin/pgrep -x "$1" > /dev/null; then
		/bin/launchctl asuser 501 $P/appwin wins "$1" 1 2>&1 | grep -a -q 'max=0' && echo "@@PERF dl hang $1 $2"
	fi
	/bin/launchctl asuser 501 $P/appwin quit "$1" > /dev/null 2>&1
	sleep 10
	/usr/bin/pgrep -x "$1" > /dev/null && { echo "@@PERF dl quit-late $c"; /usr/bin/pkill -KILL -x "$1"; sleep 2; }
}
launch Calculator cold
launch Calculator w1
launch Calculator w2
launch TextEdit cold
echo "@@PERF memmark end"
echo "@@PERF profstop"
echo "@@PERF dl done"
