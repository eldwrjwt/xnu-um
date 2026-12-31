#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/safarist.sh [ARMS [SECS [SETTLE_S]]]: Safari's own start (logged-in desktop, GUI=1 AUTOLOGIN=1).
#   1. wait for the Dock (uid 501), then SETTLE_S [30] s; window restore off for the user;
#   2. per word of ARMS [cold,warm] one `appwin launch Safari Safari SECS SECS` (open -a Safari as uid 501, first
#      layer-0 window, per-process CPU / faults; "@@PERF app launch Safari ... window_ms=") after the previous
#      Safari was quit. During each:
#        - `faultsamp watch Safari SECS 200`: per-sample faults, Mach messages, syscalls, CPU and thread states of
#          Safari from its start, then the top processes by CPU ("@@PERF loopstart safari_ARM_w1 ..." for perfrec);
#        - `sample Safari 15 5 -wait -mayDie`: stacks of the first 15 s (sf-sample-ARM.txt, main thread first);
#        - a ps poll every 0.5 s: ms from the launch to the first Safari / WebContent / GPU / Networking process;
#   3. per launch, Safari / WebKit milestones from `log show` (didFinishLaunching, load commit / finish).
# Result lines: "@@PERF b sf_<arm>_<proc|webcontent|gpu|networking>_ms" plus appwin's "@@PERF app launch" line.
ARMS=${1:-cold,warm}; SECS=${2:-60}; SETTLE=${3:-30}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF sf error no Dock after 600 s"; break; }
	sleep 2
done
echo "@@PERF sf dock procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
sleep "$SETTLE"
/bin/launchctl asuser 501 /usr/bin/sudo -u user /usr/bin/defaults write -g NSQuitAlwaysKeepsWindows -bool false
/bin/launchctl asuser 501 /usr/bin/sudo -u user /usr/bin/defaults write com.apple.Safari AlwaysRestoreSessionAtLaunch -bool false
ms() { /usr/bin/perl -MTime::HiRes=time -e 'printf "%.0f\n", time * 1000'; }
for arm in $(echo "$ARMS" | tr ',' ' '); do
	st=$(date '+%Y-%m-%d %H:%M:%S')
	$P/faultsamp watch Safari "$SECS" 200 1 120 safari_$arm 2>&1 > $T/sf-watch-$arm.txt &
	W=$!
	/usr/bin/sample Safari 15 5 -wait -mayDie -file $T/sf-sample-$arm.txt > $T/sf-sample-out-$arm.txt 2>&1 &
	SP=$!
	sleep 1
	o0=$(ms)
	(
		pr=; wc=; gp=; nw=; i=0
		while [ $i -lt $((SECS * 2)) ]; do
			L=$(/bin/ps -axo ucomm=)
			t=$(( $(ms) - o0 ))
			[ -z "$pr" ] && echo "$L" | grep -q '^Safari$' && pr=$t
			[ -z "$wc" ] && echo "$L" | grep -q 'WebKit.WebContent' && wc=$t
			[ -z "$gp" ] && echo "$L" | grep -q 'WebKit.GPU' && gp=$t
			[ -z "$nw" ] && echo "$L" | grep -q 'WebKit.Networking' && nw=$t
			[ -n "$pr" ] && [ -n "$wc" ] && [ -n "$gp" ] && [ -n "$nw" ] && break
			sleep 0.5; i=$((i + 1))
		done
		for k in proc:$pr webcontent:$wc gpu:$gp networking:$nw; do
			v=${k#*:}; [ -n "$v" ] && echo "@@PERF b sf_${arm}_${k%%:*}_ms $v ms n=1 min=$v max=$v note=launch_to_first_ps"
		done
	) > $T/sf-ps-$arm.txt 2>&1 &
	PP=$!
	/bin/launchctl asuser 501 $P/appwin launch Safari Safari "$SECS" "$SECS" > $T/sf-app-$arm.txt 2>&1
	echo "@@PERF sf $arm appwin rc=$?"
	cat $T/sf-app-$arm.txt
	wait $PP; cat $T/sf-ps-$arm.txt
	wait $W; cat $T/sf-watch-$arm.txt
	wait $SP; echo "@@PERF sf $arm sample $(head -c 200 $T/sf-sample-out-$arm.txt | tr '\n' ' ')"
	sleep 5
	/usr/bin/log show --style compact --start "$st" --end "$(date '+%Y-%m-%d %H:%M:%S')" \
	    --predicate 'process BEGINSWITH "com.apple.WebKit" OR process == "Safari"' > $T/sf-log-$arm.txt 2>&1
	echo "@@PERF sf $arm log lines=$(wc -l < $T/sf-log-$arm.txt | tr -d ' ')"
	grep -E 'didFinishLaunching|didCommitLoad|didFinishLoad|didFinishNavigation' $T/sf-log-$arm.txt | head -20 | cut -c1-220 |
	    sed "s/^/@@PERF sf $arm ms /"
	/bin/ps -axo pid=,time=,rss=,comm= | grep -E 'Safari|WebKit' | grep -v grep | sed "s/^/@@PERF sf $arm ps /"
	$P/appwin quit Safari
	sleep 10
done
kill $CAF 2>/dev/null
echo "@@PERF sf done"
