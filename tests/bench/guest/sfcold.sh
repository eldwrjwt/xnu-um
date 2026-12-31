#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/sfcold.sh [SETTLE_S [STUCK_S [APP]]] (perf agent, 2026-12-25; coordinator + machine spec): one cold
# launch of APP [Safari] per boot, SETTLE_S [60] s after the Dock, with a watchdog. Prints "@@PERF sfcold ..." lines.
# - Launch: appwin launch APP APP 60 3 in the background ("@@PERF sfcold launch ..." = appwin's line).
# - Exit trigger (no timeout): APP's pid disappears before appwin reports a window -> log show (last 2 min: APP,
#   launchd, kernel, ReportCrash), the xnu-um kernel lines (dmesg tail), listings of the DiagnosticReports folders
#   (again 60 s later, so a late report is not lost). The parent is launchd, so no wait status is available.
# - Stuck trigger: STUCK_S [20] s after the launch with APP alive and no window -> machdep.um.taskdump for the pid twice,
#   2 s apart; machdep.um.hltidle; vm_stat; then spindump -noProcessingWhileSampling last.
# - Always: vm_stat and machdep.um.hltidle before and after. Read-only apart from the spindump/log output files.
P=/Library/xnu-um/perf
SET=${1:-60}; STK=${2:-20}; APP=${3:-Safari}
O=/private/var/tmp/sfcold.$(/bin/date +%Y%m%d-%H%M%S)
mkdir -p "$O" || exit 1
echo "@@PERF sfcold dir $O app $APP settle $SET stuck $STK"
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
echo "@@PERF sfcold dock_up"
sleep "$SET"
st() { echo "@@PERF sfcold hltidle $1 $(/usr/sbin/sysctl machdep.um.hltidle 2>&1 | tr '\n' ' ')"
	/usr/bin/vm_stat > "$O/vm-$1.txt" 2>&1; }
logs() {   # exit trigger evidence
	/usr/bin/log show --style compact --info --last 2m --predicate "process == \"$APP\" OR process == \"launchd\" OR sender == \"kernel\" OR process == \"ReportCrash\" OR process == \"runningboardd\"" > "$O/exit-log.txt" 2>&1
	grep -a -i -E "$APP|exit|terminat|signal|exception|crash|jetsam|namespace|reason" "$O/exit-log.txt" | head -80 | sed "s/^/@@PERF sfcold exitlog /"
	/sbin/dmesg 2>/dev/null | tail -60 > "$O/dmesg.txt"; grep -a -i "$APP\|exit\|signal\|corpse" "$O/dmesg.txt" | head -20 | sed "s/^/@@PERF sfcold dmesg /"
	for d in /Library/Logs/DiagnosticReports /Users/*/Library/Logs/DiagnosticReports; do
		[ -d "$d" ] && /bin/ls -la "$d" 2>&1 | tail -8 | sed "s|^|@@PERF sfcold reports$1 $d |"
	done
}
# login relaunch (2026-12-25 boots 1 and 5: APP was already running, relaunched at login near Dock-up, so the "cold
# launch" only activated it): record it, quit it (appwin quit, then KILL after 15 s), so the launch below is cold.
pp=$(/usr/bin/pgrep -x "$APP" | tr '\n' ' ')
if [ -n "$pp" ]; then
	echo "@@PERF sfcold prelaunched $APP pids $pp etime $(/bin/ps -o etime= -p $(echo $pp | cut -d' ' -f1) | tr -d ' ')"
	"$P/appwin" quit "$APP" > /dev/null 2>&1
	n=0; while /usr/bin/pgrep -x "$APP" > /dev/null && [ $n -lt 60 ]; do n=$((n + 1)); sleep 0.25; done
	/usr/bin/pgrep -x "$APP" > /dev/null && { /usr/bin/pkill -KILL -x "$APP"; sleep 3; }
	echo "@@PERF sfcold prelaunched gone=$(/usr/bin/pgrep -x "$APP" > /dev/null && echo no || echo yes) after $((n / 4)) s; settle 10 s"
	sleep 10
fi
st pre
ts0=$(/bin/date '+%Y-%m-%d %H:%M:%S')
"$P/appwin" launch "$APP" "$APP" 60 3 > "$O/appwin.txt" 2>&1 &
aw=$!
t0=$(/bin/date +%s); pid=; fired=
while kill -0 $aw 2>/dev/null; do
	[ -z "$pid" ] && pid=$(/usr/bin/pgrep -n -x "$APP")
	now=$(/bin/date +%s)
	if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null && [ -z "$fired" ]; then
		fired=exit; echo "@@PERF sfcold EXIT pid $pid gone at +$((now - t0)) s with no window yet"
		/bin/ps -axo pid=,ppid=,time=,etime=,comm= > "$O/ps-exit.txt" 2>&1
		logs ""
	fi
	if [ -n "$pid" ] && [ -z "$fired" ] && [ $((now - t0)) -ge "$STK" ]; then
		fired=stuck; echo "@@PERF sfcold STUCK pid $pid alive, no window at +$((now - t0)) s"
		for k in 1 2; do
			/usr/sbin/sysctl -w machdep.um.taskdump_pid="$pid" > /dev/null 2>&1
			/usr/sbin/sysctl machdep.um.taskdump > "$O/taskdump-$k.txt" 2>&1
			echo "@@PERF sfcold taskdump $k lines=$(wc -l < "$O/taskdump-$k.txt" | tr -d ' ')"
			[ $k = 1 ] && sleep 2
		done
		st stuck
		/bin/ps -axo pid=,ppid=,time=,etime=,comm= > "$O/ps-stuck.txt" 2>&1
		/usr/sbin/spindump "$pid" 5 -noProcessingWhileSampling -o "$O/spindump.txt" > /dev/null 2>&1
		echo "@@PERF sfcold spindump rc=$?"
	fi
	sleep 0.25
done
grep -a "@@PERF app launch " "$O/appwin.txt" | sed "s/@@PERF app launch /@@PERF sfcold launch /"
# every boot (coordinator 19:05): the whole unified log of the launch window, so a normal launch shows the same events
# as a crashed one: launchd exits of APP/WebContent, and who/what precedes spindump's on-demand spawn (in Db it was
# spawned by ipc 1.6 s before Safari's SIGSEGV; in the other D boots it first appeared during the Terminal cold launch)
/usr/bin/log show --style compact --info --debug --start "$ts0" > "$O/launch-log.txt" 2>&1
echo "@@PERF sfcold launchlog start $ts0 lines=$(wc -l < "$O/launch-log.txt" | tr -d ' ')"
grep -a -E "launchd\[1.*(exited due to|termination)" "$O/launch-log.txt" | grep -a -E "$APP|WebKit|spindump|ReportCrash" | head -20 | cut -c1-240 | sed "s/^/@@PERF sfcold lexit /"
sl=$(grep -a -n "Successfully spawned spindump" "$O/launch-log.txt" | head -1 | cut -d: -f1)
if [ -n "$sl" ]; then
	sed -n "$((sl > 25 ? sl - 25 : 1)),${sl}p" "$O/launch-log.txt" | cut -c1-240 | sed "s/^/@@PERF sfcold prespin /"
else
	echo "@@PERF sfcold prespin none (no spindump spawn in the launch window)"
fi
st post
[ "$fired" = exit ] && { sleep 60; for d in /Library/Logs/DiagnosticReports /Users/*/Library/Logs/DiagnosticReports; do
	[ -d "$d" ] && /bin/ls -la "$d" 2>&1 | tail -8 | sed "s|^|@@PERF sfcold reports+60 $d |"; done; }
echo "@@PERF sfcold done fired=${fired:-none}"
"$P/appwin" quit "$APP" > /dev/null 2>&1
