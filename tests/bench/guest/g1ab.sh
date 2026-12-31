#!/bin/sh
# g1ab.sh [SETTLE 120 [WARMN 3 [APPS "Calculator TextEdit Safari" [POST 0]]]]: desktop check for G1 native anonymous memory
# (boot-arg um_native_anon=1 against 0; coordinator 04:3x, P-PERF19 rank 1). Runs as root from mkcmd's runner in a
# GUI + AUTOLOGIN boot. Read-only apart from launching / quitting apps.
#   1. dock_up ("@@PERF g1 dock_up S") and "@@PERF memmark dock" (memmon: cgroup CPU so far = login CPU, memory).
#   2. Apps that login relaunched are quit first, so every timed launch is a real cold / warm start.
#   3. memmark settle; SETTLE s; snapshot "settle".
#   4. Per app: cold + WARMN warm launches (appwin launch, 60 s timeout, 5 s hold), each between memmarks
#      "l-APP-KIND-0" / "l-APP-KIND-1" (CPU and memory per launch window from mem.jsonl) and kernel snapshots
#      before / after (Translation faults, zero fills, machdep.um.native / fdefer / fa / fastfault).
#      "@@PERF g1 launch KIND APP ... window_ms=..."; "@@PERF g1 hang APP KIND" when alive without a window.
#   5. snapshot "end"; memmark end; "@@PERF g1 done". "@@PERF g1 ps dock|end PID PPID UTIME TIME COMM" lines at dock and end.
# Snapshot lines: "@@PERF g1 snap LABEL vm faults=F zerofill=Z cow=C" and "@@PERF g1 snap LABEL sysctl NAME: VALUE".
P=/Library/xnu-um/perf
echo "@@PERF profstart"   # perfrec PERFREC_CONT=1: one perf recording from here to the end of the boot
# machine: per-site pmap lock counters (s1 kernel) from here; dumped by snap
/usr/sbin/sysctl -w machdep.um.pmlock_reset=1 2>&1 | sed "s/^/@@PERF g1 pmlock_reset /"
SETTLE=${1:-120}; WARMN=${2:-3}; APPS=${3:-Calculator TextEdit Safari}
[ "$APPS" = "-" ] && APPS="Calculator TextEdit Safari"   # "-": the default list (no spaces in BENCH_CMD)
POST=${4:-0}   # s after memmark end, then memmark / snapshot "post" (0: none)
snap() {
	/usr/bin/vm_stat | /usr/bin/awk -v L="$1" '/Translation faults/ {f=$3} /Pages zero filled/ {z=$4}
	    /Pages copy-on-write/ {c=$3} END {gsub(/\./, "", f); gsub(/\./, "", z); gsub(/\./, "", c);
	    printf "@@PERF g1 snap %s vm faults=%s zerofill=%s cow=%s\n", L, f, z, c}'
	for s in machdep.um.native machdep.um.fdefer machdep.um.fa machdep.um.fastfault machdep.um.kfaults machdep.um.spin_yield machdep.um.cpustate; do
		echo "@@PERF g1 snap $1 sysctl $(/usr/sbin/sysctl $s 2>&1 | tr '\n' ' ')"
	done
	# u64[5]: as_batch calls, as_batch ops, ref/mod-emulation faults, vm_fault user faults, fault-around (machine)
	echo "@@PERF g1 snap $1 stats $(/usr/sbin/sysctl -x machdep.um.stats 2>&1 | tr '\n' ' ')"
	# machine's fault census (s1 kernel on): one line per region x access x outcome, cumulative
	/usr/sbin/sysctl -n machdep.um.fcensus 2>&1 | sed "s/^/@@PERF g1 snap $1 fcensus /"
	for s in pmlock uchunk; do /usr/sbin/sysctl -n machdep.um.$s 2>&1 | sed "s/^/@@PERF g1 snap $1 $s /"; done
}
# guest-accounted CPU per live process (user, user+system), for the busy-time breakdown; exited processes are not listed
ps_cpu() {
	/bin/ps -axo pid=,ppid=,utime=,time=,ucomm= | sed "s/^/@@PERF g1 ps $1 /"
}
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/;
    printf qq(\@\@PERF g1 dock_up %.2f\n), time - ($1 + $2 / 1e6)'
echo "@@PERF memmark dock"
snap dock
ps_cpu dock
for a in Terminal $APPS; do
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		echo "@@PERF g1 prelaunched $a pids $(/usr/bin/pgrep -x "$a" | tr '\n' ' ')"
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		w=0
		while /usr/bin/pgrep -x "$a" > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
		/usr/bin/pkill -KILL -x "$a" 2>/dev/null
	fi
done
echo "@@PERF memmark settle"
sleep "$SETTLE"
snap settle
for a in $APPS; do
	i=0
	while [ $i -le "$WARMN" ]; do
		k=cold; [ $i -gt 0 ] && k=w$i
		snap "l-$a-$k-0"
		echo "@@PERF memmark l-$a-$k-0"
		/bin/launchctl asuser 501 $P/appwin launch "$a" "$a" 60 5 2>&1 | grep -a "@@PERF app launch " |
		    sed "s/@@PERF app launch /@@PERF g1 launch $k /"
		echo "@@PERF memmark l-$a-$k-1"
		snap "l-$a-$k-1"
		if /usr/bin/pgrep -x "$a" > /dev/null; then
			/bin/launchctl asuser 501 $P/appwin wins "$a" 1 2>&1 | grep -a -q 'max=0' && echo "@@PERF g1 hang $a $k"
		fi
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		sleep 8
		/usr/bin/pgrep -x "$a" > /dev/null && { echo "@@PERF g1 quit-late $a $k"; /usr/bin/pkill -KILL -x "$a"; sleep 2; }
		i=$((i + 1))
	done
done
snap end
ps_cpu end
echo "@@PERF memmark end"
if [ "$POST" -gt 0 ]; then sleep "$POST"; echo "@@PERF memmark post"; snap post; fi
echo "@@PERF profstop"   # perfrec: closes cpu-all.json (host CPU of the pass)
echo "@@PERF g1 done"
