#!/bin/sh
# cpuab.sh [SETTLE 300 [IDLE 300]]: desktop check for the vCPU-count default (coordinator 00:0x: CPUS=3 vs CPUS=4).
# Runs as root from mkcmd's runner in a GUI + AUTOLOGIN boot. Read-only apart from launching / quitting apps.
#   1. dock_up: seconds from kern.boottime until user 501's Dock runs ("@@PERF cpuab dock_up S").
#   2. Apps that login relaunched (Terminal, Safari) are quit first, so every timed launch is a real cold / warm
#      start that appwin can see (appwin launch only counts windows of processes started after it began).
#   3. memmark settle; SETTLE s; memmark idle0; "@@PERF loopstart idle IDLE" (perfrec cpu-idle.json); IDLE s;
#      memmark idle1; top CPU processes.
#   4. Terminal cold + 3 warm, Safari cold + 3 warm: appwin launch (60 s timeout, 5 s hold), quit, 8 s gap.
#      "@@PERF cpuab launch KIND APP ... window_ms=..." (window_ms=-1.0 with app_pid>0 = windowless launch);
#      "@@PERF cpuab hang APP" if the app is still alive without a window after the timeout.
#   5. memmark end; "@@PERF cpuab done" (the runner's shutdown follows; the host side times it).
P=/Library/xnu-um/perf
SETTLE=${1:-300}; IDLE=${2:-300}
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/;
    printf qq(\@\@PERF cpuab dock_up %.2f\n), time - ($1 + $2 / 1e6)'
for a in Terminal Safari; do
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		echo "@@PERF cpuab prelaunched $a pids $(/usr/bin/pgrep -x "$a" | tr '\n' ' ')"
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		w=0
		while /usr/bin/pgrep -x "$a" > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
		/usr/bin/pkill -KILL -x "$a" 2>/dev/null
		echo "@@PERF cpuab prelaunched $a quit after $w s"
	fi
done
echo "@@PERF memmark settle"
sleep "$SETTLE"
echo "@@PERF memmark idle0"
echo "@@PERF cpuab idle start load=$(/usr/sbin/sysctl -n vm.loadavg)"
echo "@@PERF loopstart idle $IDLE"
sleep "$IDLE"
echo "@@PERF cpuab idle end load=$(/usr/sbin/sysctl -n vm.loadavg)"
echo "@@PERF memmark idle1"
/bin/ps -axo pid,time,ucomm -r | head -8 | sed "s/^/@@PERF cpuab ps /"
for x in Terminal:cold Terminal:w1 Terminal:w2 Terminal:w3 Safari:cold Safari:w1 Safari:w2 Safari:w3; do
	a=${x%:*}; k=${x#*:}
	/bin/launchctl asuser 501 $P/appwin launch "$a" "$a" 60 5 2>&1 | grep -a "@@PERF app launch " |
	    sed "s/@@PERF app launch /@@PERF cpuab launch $k /"
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		/bin/launchctl asuser 501 $P/appwin wins "$a" 1 2>&1 | grep -a -q 'max=0' && echo "@@PERF cpuab hang $a $k"
	fi
	/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
	sleep 8
	/usr/bin/pgrep -x "$a" > /dev/null && { echo "@@PERF cpuab quit-late $a $k"; /usr/bin/pkill -KILL -x "$a"; sleep 2; }
done
echo "@@PERF memmark end"
echo "@@PERF cpuab done"
