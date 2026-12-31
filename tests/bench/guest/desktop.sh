#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/desktop.sh [IDLE_S [SETTLE_S [WARM_N [PAUSE]]]]: logged-in desktop (GUI=1 AUTOLOGIN=1) measurements.
#   0. `caffeinate -dimsu` for the whole job: macOS idle-sleeps about 10 min after login otherwise, and the VM halts;
#   1. wait for the Dock (uid 501), then SETTLE_S [60] s;
#   2. idle: `appwin idle IDLE_S` [300] (per-process guest CPU, respawn churn), inside "@@PERF loopstart idle"
#      so tools/bench/perfrec.py (PERFREC=1 PERFREC_PERF=0) records the VM's host CPU per second; then the
#      window's launchd exits / crashes and ReportCrash reports, counted per name;
#   3. app launches: Calculator, TextEdit, Clock; for each a cold `open -a` and WARM_N [3] warm ones (after quit),
#      `appwin launch` timing the first layer-0 window, each inside a 20 s loopstart window; the cold launch's
#      log goes to /private/var/tmp/xnu-um-perf/log-<app>-cold.txt in the overlay upper;
#   4. PAUSE [iconservicesagent,ReportCrash,coresymbolicationd]: SIGSTOP those processes, WARM_N more warm launches per
#      app ("paused"), SIGCONT (what the launch costs without that background load). PAUSE=- skips it.
# Result lines for TRENDS: "@@PERF b app_<app>_cold|warm|paused MS ms", "@@PERF b idle_guest_cpu PCT pct",
# "@@PERF b idle_respawns N count", "@@PERF b desktop_dock S s".
IDLE=${1:-300}; SETTLE=${2:-60}; WARMN=${3:-3}; PAUSE=${4:-iconservicesagent,ReportCrash,coresymbolicationd}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
B=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/')
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF desktop error no Dock after 600 s"; break; }
	sleep 2
done
dk=$(( $(date +%s) - B ))
echo "@@PERF desktop dock uptime_s=$dk procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
echo "@@PERF b desktop_dock $dk s n=1 min=$dk max=$dk note=uptime_when_Dock_runs_2s_poll"
sleep "$SETTLE"
st=$(date '+%Y-%m-%d %H:%M:%S')
echo "@@PERF loopstart idle $((IDLE + 3))"
$P/appwin idle "$IDLE" > $T/idle.txt 2>&1
cat $T/idle.txt
awk -v s="$IDLE" '/@@PERF app idle cpu_total_ms=/ { split($4, a, "="); printf "@@PERF b idle_guest_cpu %.2f pct n=1 min=%.2f max=%.2f note=all_guest_processes_pct_of_one_cpu\n", a[2] / s / 10, a[2] / s / 10, a[2] / s / 10 }' $T/idle.txt
awk '/@@PERF app idle churn/ { for (i = 1; i <= NF; i++) if ($i ~ /^started=/) { split($i, a, "="); t += a[2] } } END { printf "@@PERF b idle_respawns %d count n=1 min=%d max=%d\n", t, t, t }' $T/idle.txt
/usr/bin/log show --style compact --start "$st" --end "$(date '+%Y-%m-%d %H:%M:%S')" \
    --predicate 'process == "launchd" OR process == "ReportCrash" OR process == "osanalyticshelper"' > $T/log-idle.txt 2>&1
echo "@@PERF desktop idle log lines=$(wc -l < $T/log-idle.txt | tr -d ' ')"
# launchd exits / crashes and ReportCrash corpses in log-idle.txt are summarised on the host (tools/bench/applaunch.py)
echo "@@PERF desktop crash reports since boot:"
for d in /Library/Logs/DiagnosticReports /Users/user/Library/Logs/DiagnosticReports /private/var/db/DiagnosticReports; do
	for f in "$d"/*.ips "$d"/*.crash "$d"/*.diag; do
		[ -e "$f" ] && [ "$(stat -f %m "$f")" -ge "$B" ] && basename "$f"
	done
done | sed -E 's/[-_]20[0-9]{2}-[0-9]{2}-[0-9]{2}-[0-9]+.*//' | sort | uniq -c | sed 's/^/@@PERF desktop reports /'
launch() {   # launch APP EXE KIND I
	echo "@@PERF loopstart launch_$1_$3$4 23"
	lst=$(date '+%Y-%m-%d %H:%M:%S')
	/bin/launchctl asuser 501 $P/appwin launch "$1" "$2" 20 20 > $T/l.txt 2>&1
	cat $T/l.txt
	sed -n 's/.*@@PERF app launch .* window_ms=\([0-9.-]*\) .*/\1/p' $T/l.txt >> $T/w-$1-$3
	if [ "$3" = cold ]; then
		/usr/bin/log show --style compact --start "$lst" --end "$(date '+%Y-%m-%d %H:%M:%S')" > $T/log-$1-cold.txt 2>&1
		echo "@@PERF desktop log $1 cold lines=$(wc -l < $T/log-$1-cold.txt | tr -d ' ')"
	fi
	$P/appwin quit "$2"
	sleep 5
}
res() {   # res APP KIND: median line
	# launches with no window within the timeout (-1) are left out of the median and counted as fails=
	sort -n $T/w-$1-$2 | awk -v a="$(echo $1 | tr 'A-Z' 'a-z')" -v k="$2" '$1 < 0 { f++; next } { v[++n] = $1 } END { if (n) printf "@@PERF b app_%s_%s %.1f ms n=%d min=%.1f max=%.1f note=fails=%d\n", a, k, v[int((n + 1) / 2)], n, v[1], v[n], f; else if (f) printf "@@PERF desktop nowindow app_%s_%s fails=%d\n", a, k, f }'
}
APPS="Calculator:Calculator TextEdit:TextEdit Clock:Clock"
for spec in $APPS; do
	a=${spec%%:*}; e=${spec#*:}; : > $T/w-$a-cold; : > $T/w-$a-warm; : > $T/w-$a-paused
	launch "$a" "$e" cold ""
	i=1; while [ $i -le "$WARMN" ]; do launch "$a" "$e" warm $i; i=$((i + 1)); done
	res "$a" cold; res "$a" warm
done
if [ "$PAUSE" != - ]; then
	echo "@@PERF desktop pause $PAUSE"
	$P/appwin signal 17 $(echo "$PAUSE" | tr ',' ' ')   # SIGSTOP (ps ucomm is cut at 16 chars, so not ps)
	sleep 5
	for spec in $APPS; do
		a=${spec%%:*}; e=${spec#*:}
		i=1; while [ $i -le "$WARMN" ]; do launch "$a" "$e" paused $i; i=$((i + 1)); done
		res "$a" paused
	done
	$P/appwin signal 19 $(echo "$PAUSE" | tr ',' ' ')   # SIGCONT
	echo "@@PERF desktop resumed"
fi
# loginwindow KeyMilestones of this boot (InitialStartup ... LoginwindowUIShown / session states), as guest uptime s.
# At the end so the log query does not disturb the idle window or the launches.
BU=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*usec = \([0-9]*\).*/\1/')
/usr/bin/log show --style compact --start "$(date -r "$B" '+%Y-%m-%d %H:%M:%S')" \
    --predicate 'process == "loginwindow" AND category == "KeyMilestone"' 2> /dev/null | grep 'login state' > $T/lw.txt
: > $T/lw.seen
while read -r d t rest; do
	s=$(date -j -f '%Y-%m-%d %H:%M:%S' "$d ${t%.*}" +%s 2> /dev/null) || continue
	f=${t##*.}; st=${rest##*login state: }; st=$(echo "$st" | tr -cd 'A-Za-z0-9')
	[ -n "$st" ] || continue
	u=$(echo "$s $f $B ${BU:-0}" | awk '{ printf "%.3f", $1 + ("0." $2) - $3 - $4 / 1e6 }')
	echo "@@PERF desktop lw $st uptime_s=$u"
	grep -qx "$st" $T/lw.seen && continue    # first occurrence only
	echo "$st" >> $T/lw.seen
	echo "@@PERF b lw_$st $u s n=1 min=$u max=$u note=loginwindow_KeyMilestone_guest_uptime"
done < $T/lw.txt
kill $CAF 2> /dev/null
echo "@@PERF desktop done uptime_s=$(( $(date +%s) - B ))"
