#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/iconprof.sh [SETTLE_S [SECS [GAP_MS]]]: what iconservicesagent does while the logged-in desktop
# idles (GUI=1 AUTOLOGIN=1; coordinator, 2026-12-24: 868k faults in a 300 s idle window of machine's k120 boot).
#   1. wait for the Dock (uid 501), then SETTLE_S [60] s;
#   2. snapshots of iconservicesagent: vmmap -summary, footprint, heap summary, vm_stat, the icon stores
#      (/Library/Caches/com.apple.iconservices.store and the user's C/com.apple.iconservices: count, KiB, newest);
#   3. `faultsamp proc PID SECS [60] GAP_MS [20]`: its sampled vm faults by VM tag / region / page (repeat counts),
#      per-second task counters and the region churn every 5 s; 15 s in, `sample PID 10` for its user stacks;
#   4. the same snapshots again, and `log show` of iconservicesagent / iconservicesd over the window.
# Files in /private/var/tmp/xnu-um-perf (copied to runs/<id>/guest/ by bench.sh); summary "@@PERF ico ..." lines.
SETTLE=${1:-60}; SECS=${2:-60}; GAP=${3:-20}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF ico error no Dock after 600 s"; break; }
	sleep 2
done
sleep "$SETTLE"
PID=$(/usr/bin/pgrep -x iconservicesagent | head -1)
echo "@@PERF ico pid=$PID uptime=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\).*/\1/')"
[ -n "$PID" ] || { echo "@@PERF ico error no iconservicesagent"; kill $CAF; exit 1; }
stores() {
	for d in /Library/Caches/com.apple.iconservices.store /private/var/folders/*/*/C/com.apple.iconservices; do
		[ -d "$d" ] || continue
		c=$(/bin/ls -1 "$d" | wc -l | tr -d ' ')
		k=$(/usr/bin/du -sk "$d" | cut -f1)
		nw=$(/bin/ls -1t "$d" | head -1)
		echo "@@PERF ico store $1 $d files=$c kib=$k newest=$nw"
		/bin/ls -la "$d" > "$T/store-$1-$(echo "$d" | tr '/' '_').txt" 2>&1
	done
}
snap() {
	/usr/bin/vm_stat > $T/vmstat-$1.txt 2>&1
	/usr/bin/vmmap -summary $PID > $T/vmmap-$1.txt 2>&1
	/usr/bin/footprint $PID > $T/footprint-$1.txt 2>&1
	/usr/bin/heap -s $PID > $T/heap-$1.txt 2>&1
	stores $1
	/bin/ps -o pid=,time=,rss=,command= -p $PID | sed "s/^/@@PERF ico ps $1 /"
}
snap 0
$P/faultsamp proc $PID $SECS $GAP 40 > $T/fproc.txt 2>&1 &
FP=$!
sleep 15
/usr/bin/sample $PID 10 1 -mayDie -file $T/sample.txt > $T/sample-out.txt 2>&1
wait $FP
snap 1
/usr/bin/log show --style compact --info --debug --last "$((SECS + 120))s" \
    --predicate 'process == "iconservicesagent" OR process == "iconservicesd"' > $T/log-ico.txt 2>&1
echo "@@PERF ico log lines=$(wc -l < $T/log-ico.txt | tr -d ' ')"
grep '@@PERF fp' $T/fproc.txt | grep -v '@@PERF fp raw' | sed 's/^/ /'
grep '@@PERF fp raw' $T/fproc.txt | head -40
# top of stack (sample's "Sort by top of stack" section) and the heaviest call-graph lines
awk '/^Sort by top of stack/{s=1} s&&NF{print "@@PERF ico top " $0}' $T/sample.txt | head -45
awk '/^Call graph:/{s=1;next} /^Total number in stack/{s=0} s' $T/sample.txt | head -120 | sed 's/^/@@PERF ico cg /' | cut -c1-220
for f in vmmap-0 vmmap-1; do
	awk -v f=$f '/REGION TYPE/{s=1} s&&NF{print "@@PERF ico " f " " $0}' $T/$f.txt | head -60 | cut -c1-200
done
for f in footprint-0 footprint-1; do head -40 $T/$f.txt | sed "s/^/@@PERF ico $f /" | cut -c1-200; done
for f in heap-0 heap-1; do head -30 $T/$f.txt | sed "s/^/@@PERF ico $f /" | cut -c1-200; done
for f in vmstat-0 vmstat-1; do grep -E 'Pages (free|occupied by compressor|purgeable|purged)|Decompressions|Compressions|Pageins|Pageouts|Swapins|Swapouts' $T/$f.txt | sed "s/^/@@PERF ico $f /"; done
kill $CAF 2> /dev/null
