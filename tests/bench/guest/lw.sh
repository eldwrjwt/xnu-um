#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/lw.sh [SETTLE_S [NWARM [AXNEXT [APPS]]]]: untraced warm app-launch timing with a process census
# (perf agent, coordinator 2026-12-25: MEM, Reduce Motion / Transparency and background-helper A/Bs).
# - Waits for the Dock ("@@PERF lw dock_up S"), prints the accessibility state this boot started with
#   ("@@PERF lw ax ..." from defaults and from AppKit's NSWorkspace, as the GUI user), then SETTLE_S [540] s, then a
#   60 s idle census window (ps snapshots at both ends), so the first launch comes ~600 s after the Dock (as sk).
# - Per app in APPS ["Terminal Safari"]: cold + NWARM [5] warm launches (appwin, 60 s timeout, 5 s hold, quit, 8 s
#   gap). Each launch: ps snapshot, 3 s, "@@PERF loopstart lw-APP-LABEL SECS" (host perfrec: per-thread host CPU;
#   SECS 8 Terminal / 12 Safari), 1 s, launch, ps snapshot before the quit.
# - AXNEXT keep|on|off|default|probe [keep]: at the end, set Reduce Motion + Reduce Transparency for the NEXT boot of this root
#   (com.apple.universalaccess reduceMotion / reduceTransparency, as the GUI user, then read back); probe writes
#   reduceMotion true then false and reads each back (leaves it false); default = motion false, transparency true.
# Snapshots: /private/var/tmp/lw.STAMP/ps-*.txt (pid ppid cputime etime comm); "@@PERF mem 1/2/3" for the cgroup peak.
# Guest VM state (added 16:15 for the MEM size pair): "@@PERF lw vm pre|post ..." right before the first launch and
# after the last: vm_stat counters (pages; free, compressor-occupied, pageins/outs, compressions, swapins/outs) and
# sysctl vm.swapusage. Taken outside every launch window.
P=/Library/xnu-um/perf
SET=${1:-540}; NW=${2:-5}; AXN=${3:-keep}; APPS=${4:-"Terminal Safari"}
O=/private/var/tmp/lw.$(/bin/date +%Y%m%d-%H%M%S)
mkdir -p "$O" || exit 1
echo "@@PERF lw dir $O"
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/; printf qq(\@\@PERF lw dock_up %.2f\n), time - ($1 + $2 / 1e6)'
echo "@@PERF"" mem 1"
U=$(/usr/bin/id -un 501)
asu() { /bin/launchctl asuser 501 /usr/bin/sudo -u "$U" "$@"; }
axstate() {
	m=$(asu /usr/bin/defaults read com.apple.universalaccess reduceMotion 2>&1 | head -1)
	t=$(asu /usr/bin/defaults read com.apple.universalaccess reduceTransparency 2>&1 | head -1)
	echo "@@PERF lw ax $1 defaults reduceMotion=$m reduceTransparency=$t"
}
axstate start
asu /usr/bin/osascript -l JavaScript -e 'ObjC.import("AppKit"); var w = $.NSWorkspace.sharedWorkspace; "appkit reduceMotion=" + w.accessibilityDisplayShouldReduceMotion + " reduceTransparency=" + w.accessibilityDisplayShouldReduceTransparency' 2>&1 | head -2 | sed "s/^/@@PERF lw ax start /"
snap() { /bin/ps -axo pid=,ppid=,time=,etime=,comm= > "$O/ps-$1.txt" 2>&1; }
sleep "$SET"
echo "@@PERF"" mem 2"
snap idle0
echo "@@PERF lw idle start load=$(/usr/sbin/sysctl -n vm.loadavg)"
sleep 60
snap idle1
echo "@@PERF lw idle end load=$(/usr/sbin/sysctl -n vm.loadavg)"
vmst() {
	echo "@@PERF lw vm $1 $(/usr/bin/vm_stat 2>&1 | /usr/bin/awk -F: 'NR > 1 { v = $2; gsub(/[ .]/, "", v); k = $1; gsub(/[" ]+/, "_", k); printf "%s=%s ", k, v }')"
	echo "@@PERF lw vm $1 swapusage $(/usr/sbin/sysctl -n vm.swapusage 2>&1)"
}
vmst pre
sh "$P/memctr.sh" idle   # memory gate: guest counters + host memmon marker, outside the launch windows
for a in $APPS; do
	case $a in Terminal) secs=8 ;; *) secs=12 ;; esac
	i=0
	while [ $i -le "$NW" ]; do
		if [ $i = 0 ]; then l=cold; else l=w$i; fi
		snap "$a-$l-0"
		sleep 3
		echo "@@PERF loop""start lw-$a-$l $secs"
		sleep 1
		/bin/launchctl asuser 501 "$P/appwin" launch "$a" "$a" 60 5 2>&1 | grep -a "@@PERF app launch " | sed "s/@@PERF app launch /@@PERF lw launch $l /"
		snap "$a-$l-1"
		"$P/appwin" quit "$a" > /dev/null 2>&1
		sleep 8
		i=$((i + 1))
	done
	sh "$P/memctr.sh" after-$a
done
echo "@@PERF"" mem 3"
vmst post
case $AXN in
on | off | default)
	# default = the image's own state (2026-12-25 C1: reduceMotion unset, reduceTransparency 1)
	case $AXN in on) v=true; vt=true ;; off) v=false; vt=false ;; *) v=false; vt=true ;; esac
	asu /usr/bin/defaults write com.apple.universalaccess reduceMotion -bool $v 2>&1 | head -2 | sed "s/^/@@PERF lw ax write /"
	asu /usr/bin/defaults write com.apple.universalaccess reduceTransparency -bool $vt 2>&1 | head -2 | sed "s/^/@@PERF lw ax write /"
	sleep 5
	axstate next
	/bin/sync
	;;
probe)   # can these be written as the user? write true, read back, write false, read back
	asu /usr/bin/defaults write com.apple.universalaccess reduceMotion -bool true 2>&1 | head -2 | sed "s/^/@@PERF lw ax write /"
	sleep 2
	axstate probe-true
	asu /usr/bin/defaults write com.apple.universalaccess reduceMotion -bool false 2>&1 | head -2 | sed "s/^/@@PERF lw ax write /"
	sleep 2
	axstate probe-false
	/bin/sync
	;;
esac
echo "@@PERF lw"" done"
