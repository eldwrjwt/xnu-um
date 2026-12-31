#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/lt.sh [SETTLE_S [APPS]]: warm app-launch timelines (perf agent, coordinator 2026-12-25: critical
# path of one warm Terminal and one warm Safari launch, from open(1) to the first on-screen window).
# After the Dock and SETTLE_S [600] s (the sk A/B launches came about 600 s after the Dock), per app in APPS ["Terminal Safari"]:
#   cold (untraced), w1 (untraced), w2 (traced), w3 (untraced: tracing overhead check), w4 (traced)
# with appwin launch (60 s timeout, 3 s hold, then quit + 8 s gap). A traced launch is bracketed by a perfrec window
# ("@@PERF loopstart lt-APP-wN 20": host CPU, schedstat run-queue delay per host thread, perf if on) and by kdrec
# (kdebug: sched, syscalls, traps, faults, IPC, dyld, appwin's markers) writing
# /private/var/tmp/lt.STAMP/kd-APP-wN.{raw,thr,cthr,hdr} (a fresh dir per boot; the host reads it from the overlay upper).
# Output lines: "@@PERF lt dock_up S", "@@PERF lt launch LABEL APP ..." (appwin's launch line), "@@PERF lt new ..."
# (appwin's per-new-process lines of traced launches), "@@PERF kd done ..." and "@@PERF lt done".
# Analysis: python3 -I tools/bench/kdtl.py UPPER/private/var/tmp/lt.STAMP/kd-APP-wN.
P=/Library/xnu-um/perf
SET=${1:-600}; APPS=${2:-"Terminal Safari"}
O=/private/var/tmp/lt.$(/bin/date +%Y%m%d-%H%M%S)
mkdir -p "$O" || exit 1
echo "@@PERF lt dir $O"
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/; printf qq(\@\@PERF lt dock_up %.2f\n), time - ($1 + $2 / 1e6)'
sleep "$SET"
launch() {   # launch APP LABEL TRACED
	if [ "$3" = 1 ]; then
		echo "@@PERF loop""start lt-$1-$2 20"
		sleep 1
		/usr/bin/nice -n 5 "$P/kdrec" run "$O/kd-$1-$2" 30 1024 > "$O/kd-$1-$2.out" 2>&1 &
		k=$!
		sleep 3
	fi
	/bin/launchctl asuser 501 "$P/appwin" launch "$1" "$1" 60 3 > "$O/aw-$1-$2.out" 2>&1
	grep -a "@@PERF app launch " "$O/aw-$1-$2.out" | sed "s/@@PERF app launch /@@PERF lt launch $2 /"
	if [ "$3" = 1 ]; then
		: > "$O/kd-$1-$2.stop"
		wait "$k"
		cat "$O/kd-$1-$2.out"
		grep -a "@@PERF app launch-$1 new " "$O/aw-$1-$2.out" | sed "s/@@PERF app launch-$1 new /@@PERF lt new $1-$2 /"
	fi
	"$P/appwin" quit "$1" > /dev/null 2>&1
	sleep 8
}
for a in $APPS; do
	/bin/ps -axo pid,time,ucomm -r | head -12 | sed "s/^/@@PERF lt ps $a /"
	launch "$a" cold 0
	launch "$a" w1 0
	launch "$a" w2 1
	launch "$a" w3 0
	launch "$a" w4 1
done
echo "@@PERF lt"" done"
