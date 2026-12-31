#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/sfloop.sh [N 13 [SETTLE_S 60 [HOLD_S 15 [APP Safari [NEXT none]]]]] (perf agent, 2026-12-25;
# coordinator's softwareupdated A/B). Two groups per boot, never added together:
#  row 0, the login-relaunch state (main measurement): the previous boot left APP open with a window and shut down the
#   stock way, so login reopens it. After the Dock + SETTLE_S, `appwin wins APP 30` (on-screen windows of the running
#   APP, old or new pid; at least 60 s of APP life in all before the quit); if APP is alive with no window, a spindump
#   (main-thread state: hang or idle). Then the unified log from the script start: launchd spawns / "exited due to" of
#   APP, failed lookups of com.apple.softwareupdated by APP, SoftwareUpdate "Connection invalidated" / "Releasing
#   connection" lines. Row: relaunched yes/no, window yes/no, crash, hang. Then APP is quit.
#  rows 1..N, cold cycles: appwin launch (window wait up to 60 s), HOLD_S more, quit (KILL after 15 s), 3 s, then the
#   same log checks for the cycle (crash = exc handler / SIGSEGV / SIGBUS / SIGILL / SIGABRT / SIGTRAP; the quit's
#   SIGTERM is not a crash).
#  final: one more cold launch that is LEFT OPEN (window), so the next boot of this root starts relaunched; not counted.
# NEXT = enable | disable: at the end, `launchctl enable|disable system/com.apple.softwareupdated` (stock disabled.plist;
# LEAN merges leave an existing key alone) so the next boot is arm B | A. This boot's arm is what the previous boot
# set; the start line prints it (print-disabled and print). Read-only apart from its output dir and NEXT.
P=/Library/xnu-um/perf
N=${1:-13}; SET=${2:-60}; HOLD=${3:-15}; APP=${4:-Safari}; NEXT=${5:-none}
O=/private/var/tmp/sfloop.$(/bin/date +%Y%m%d-%H%M%S)
mkdir -p "$O" || exit 1
tstart=$(/bin/date '+%Y-%m-%d %H:%M:%S')
su=$(/bin/launchctl print system/com.apple.softwareupdated 2>&1 | grep -a -m1 -E "state =|Could not find" | tr -s ' \t' ' ')
pd=$(/bin/launchctl print-disabled system 2>&1 | grep -a "com.apple.softwareupdated\"" | tr -s ' \t' ' ')
echo "@@PERF sfloop start dir $O app $APP n $N settle $SET hold $HOLD next $NEXT print-disabled:${pd:- none} print:${su:- ?}"
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
echo "@@PERF sfloop dock_up"
quitapp() {
	"$P/appwin" quit "$APP" > /dev/null 2>&1
	k=0; while /usr/bin/pgrep -x "$APP" > /dev/null && [ $k -lt 60 ]; do k=$((k + 1)); sleep 0.25; done
	/usr/bin/pgrep -x "$APP" > /dev/null && { /usr/bin/pkill -KILL -x "$APP"; sleep 2; }
}
# logck I START: the log checks of one row; sets sig sf si rel sp ns
logck() {
	/usr/bin/log show --style compact --info --debug --start "$2" > "$O/log-$1.txt" 2>&1
	grep -a -E "launchd\[1.*application\.com\.apple\.$APP.*exited due to" "$O/log-$1.txt" | cut -c1-240 > "$O/ex-$1.txt"
	sig=$(grep -a -o -E "exited due to SIG[A-Z]+( \| sent by exc handler)?" "$O/ex-$1.txt" | grep -v "SIGTERM\|SIGKILL" | head -1 | awk '{print $4}')
	ns=$(grep -a -c -E "launchd\[1.*application\.com\.apple\.$APP.*Successfully spawned" "$O/log-$1.txt")
	sf=$(grep -a -c -E "failed lookup: name = com.apple.softwareupdated.*requestor = $APP\[" "$O/log-$1.txt")
	si=$(grep -a -c -E "$APP\[[0-9]+:.*SUAppStoreUpdateController: Connection invalidated" "$O/log-$1.txt")
	rel=$(grep -a -E "$APP\[[0-9]+:.*SoftwareUpdate.*Releasing connection" "$O/log-$1.txt" | head -1 | grep -o "0x[0-9a-f]*" | head -1)
	sp=$(grep -a -c "system/com.apple.softwareupdated \[[0-9]*\]:\] Successfully spawned" "$O/log-$1.txt")
	sed "s/^/@@PERF sfloop ev $1 /" "$O/ex-$1.txt"
	grep -a -E "failed lookup: name = com.apple.softwareupdated|SUAppStoreUpdateController|SUPreferenceManager" "$O/log-$1.txt" | grep -a "$APP\[" | head -4 | cut -c1-220 | sed "s/^/@@PERF sfloop ev $1 /"
}
sleep "$SET"
# ---- row 0: login relaunch
pp=$(/usr/bin/pgrep -x "$APP" | tr '\n' ' ')
et=; [ -n "$pp" ] && et=$(/bin/ps -o etime= -p $(echo $pp | cut -d' ' -f1) | tr -d ' ')
"$P/appwin" wins "$APP" 30 > "$O/wins-0.txt" 2>&1
w=$(grep -a "@@PERF app wins" "$O/wins-0.txt" | head -1)
echo "$w" | sed "s/@@PERF app wins /@@PERF sfloop wins 0 /"
mx=$(echo "$w" | sed -n 's/.* max=\([0-9]*\).*/\1/p'); al=$(echo "$w" | sed -n 's/.* alive=\([0-9]*\).*/\1/p')
win=no; [ "${mx:-0}" -gt 0 ] && win=yes
hang=no
if [ "${al:-0}" -gt 0 ] && [ "$win" = no ]; then
	p1=$(/usr/bin/pgrep -x "$APP" | head -1)
	/usr/sbin/spindump "$p1" 5 -noProcessingWhileSampling -o "$O/spindump-0.txt" > /dev/null 2>&1
	# main thread (first thread of the APP process): idle in the run loop's mach_msg wait vs. busy / blocked elsewhere
	mt=$(awk -v a="$APP" '$1 == "Process:" && $2 == a {f=1} f && /Thread 0x/ {n++} f && n == 1' "$O/spindump-0.txt" | grep -a -c "mach_msg")
	hang="unknown(main-thread mach_msg frames $mt; spindump-0.txt)"
fi
logck 0 "$tstart"
rl=no; [ -n "$pp" ] || [ "${ns:-0}" -gt 0 ] && rl=yes
c0=0; [ -n "$sig" ] && c0=1
echo "@@PERF sfloop r 0 relaunched=$rl pids=${pp:-none} etime=${et:-none} window=$win alive=${al:-0} crash=${sig:-none} hang=$hang su_fail=$sf su_spawned=$sp su_inval=$si release=${rel:-none} spawns=$ns"
[ -n "$pp" ] && { quitapp; sleep 5; }
# ---- rows 1..N: cold cycles
c=0
i=1
while [ $i -le "$N" ]; do
	ts=$(/bin/date '+%Y-%m-%d %H:%M:%S')
	"$P/appwin" launch "$APP" "$APP" 60 3 > "$O/aw-$i.txt" 2>&1
	grep -a "@@PERF app launch " "$O/aw-$i.txt" | sed "s/@@PERF app launch /@@PERF sfloop launch $i /"
	pid=$(/usr/bin/pgrep -n -x "$APP")
	sleep "$HOLD"
	alive=no; [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && alive=yes
	quitapp
	sleep 3
	logck "$i" "$ts"
	[ -n "$sig" ] && c=$((c + 1))
	echo "@@PERF sfloop r $i pid=${pid:-none} alive_at_hold=$alive crash=${sig:-none} su_fail=$sf su_spawned=$sp su_inval=$si release=${rel:-none}"
	i=$((i + 1))
done
ps1=$(/bin/ps -axo pid=,rss=,time=,comm= | grep -a "softwareupdated$" | grep -v mobile | tr -s ' ' | head -2 | tr '\n' ';')
echo "@@PERF sfloop done cold_crashes=$c of $N row0_relaunched=$rl row0_window=$win row0_crash=$c0 softwareupdated-procs:${ps1:- none}"
# ---- final: leave APP open with a window for the next boot's login relaunch (not counted)
"$P/appwin" launch "$APP" "$APP" 60 3 > "$O/aw-final.txt" 2>&1
grep -a "@@PERF app launch " "$O/aw-final.txt" | sed "s/@@PERF app launch /@@PERF sfloop final /"
sleep 10
"$P/appwin" wins "$APP" 0 | sed "s/@@PERF app wins /@@PERF sfloop final-wins /"
case $NEXT in
enable|disable)
	/bin/launchctl "$NEXT" system/com.apple.softwareupdated; r=$?
	echo "@@PERF sfloop next $NEXT rc=$r now:$(/bin/launchctl print-disabled system 2>&1 | grep -a "com.apple.softwareupdated\"" | tr -s ' \t' ' ')"
	/bin/sync ;;
esac
