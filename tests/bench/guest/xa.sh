#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/xa.sh [LOGIN_S [SETTLE_S [SETTLED_S [LAUNCH_S [DT]]]]]: per-phase XNU attribution of a GUI boot
# (perf agent, coordinator 2026-12-25: which syscalls, Mach traps and faults stay as XNU work once shape B removes the
# crossing). Three fixed windows, each bracketed by counter snapshots ("@@PERF xa snap PHASE.0/.1": faultsamp stats
# (machdep.um.stats), the machdep.um fault/DAX/slide/uchunk sysctls, vm_stat), each a perfrec.py window
# ("@@PERF loopstart PHASE SECS"), and with DT=1 [default] a DTrace aggregation over the window:
#   login    LOGIN_S [32] s from the script start (about 10 s after boot; the Dock comes at about 40 s)
#   settled  SETTLED_S [60] s, starting SETTLE_S [60] s after the Dock
#   launch   LAUNCH_S [80] s: Terminal, Safari, Calculator, TextEdit cold (appwin launch, 60 s timeout, 3 s hold)
# DTrace: syscall and mach_trap entry/return (systrace; no fbt/sdt, which would patch kernel text): per call name
# count, wall (timestamp) and on-CPU time (vtimestamp: time on a vCPU, so host ops done synchronously on the vCPU
# count as on-CPU; lock blocking and waiting for a vCPU in XNU's run queue do not), plus on-CPU syscall time per
# process. Output lines: "@@PERF xa dt PHASE u|m NAME n=N w=NS c=NS" and "@@PERF xa dt PHASE P PROC c=NS".
# Analysis: python3 -I tools/bench/xa.py RUN_DIR.
P=/Library/xnu-um/perf
LS=${1:-32}; SET=${2:-60}; SS=${3:-60}; LA=${4:-80}; DT=${5:-1}
D=/private/var/tmp/xa.$$
mkdir -p "$D" || exit 1
up() { /usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/; printf qq(%.2f), time - ($1 + $2 / 1e6)'; }
SC="machdep.um.uchunk machdep.um.slide_pages machdep.um.slide_runs machdep.um.dax_pages machdep.um.dax_maps
machdep.um.dax_validated machdep.um.klazy machdep.um.ciofast machdep.um.fastfault machdep.um.kfaults"
snap() {
	echo "@@PERF xa snap $1 t=$(up)"
	"$P/faultsamp" stats | sed "s/^@@PERF fs stats/@@PERF xa stats $1/"
	/usr/sbin/sysctl $SC 2>&1 | sed "s/^/@@PERF xa sysctl $1 /"
	/usr/bin/vm_stat | sed "s/^/@@PERF xa vmstat $1 /"
}
cat > "$D/xa.d" <<'EOF'
#pragma D option bufsize=1m
#pragma D option aggsize=8m
#pragma D option dynvarsize=32m
syscall:::entry { self->ts = timestamp; self->vt = vtimestamp; }
syscall:::return /self->ts/ {
	this->w = timestamp - self->ts; this->c = vtimestamp - self->vt;
	@n["u", probefunc] = count(); @w["u", probefunc] = sum(this->w); @c["u", probefunc] = sum(this->c);
	@pc[execname] = sum(this->c); self->ts = 0;
}
mach_trap:::entry { self->mts = timestamp; self->mvt = vtimestamp; }
mach_trap:::return /self->mts/ {
	this->w = timestamp - self->mts; this->c = vtimestamp - self->mvt;
	@n["m", probefunc] = count(); @w["m", probefunc] = sum(this->w); @c["m", probefunc] = sum(this->c);
	@pc[execname] = sum(this->c); self->mts = 0;
}
tick-1s { xa_s++; }
tick-1s /xa_s >= $1/ { exit(0); }
END {
	printf("\n");
	printa("XA %s %s n=%@u w=%@u c=%@u\n", @n, @w, @c);
	trunc(@pc, 40);
	printa("XA P %s c=%@u\n", @pc);
}
EOF
DTP=
dt_start() {
	DTP=
	[ "$DT" = 1 ] || return 0
	# -xnolibs: no /usr/lib/dtrace/*.d (darwin.d needs kernel CTF types, which this kernel does not give dtrace:
	# "syntax error near uthread_t", boot 20261225-115539); the script uses only built-in variables.
	# The script ends itself after SECS+2 s (tick-1s, $1): a background job of a non-interactive sh has SIGINT
	# ignored, and dtrace leaves an ignored SIGINT ignored (boot 20261225-120416 hung in dt_stop).
	for o in "-xnolibs" "-xnolibs -Z"; do
		/usr/sbin/dtrace $o -o "$D/dt-$1.txt" -s "$D/xa.d" $(( $2 + 2 )) > "$D/dt-$1.out" 2> "$D/dt-$1.err" &
		DTP=$!
		n=0
		while [ $n -lt 80 ] && ! grep -q 'matched' "$D/dt-$1.err" 2>/dev/null && kill -0 "$DTP" 2>/dev/null; do
			sleep 0.25; n=$((n + 1))
		done
		echo "@@PERF xa dtrace $1 pid=$DTP opts=$o ready_after=${n}x250ms t=$(up) $(head -3 "$D/dt-$1.err" | tr '\n' ' ')"
		kill -0 "$DTP" 2>/dev/null && break
		wait "$DTP"; DTP=
	done
}
dt_stop() {
	[ -n "$DTP" ] || return 0
	n=0
	while kill -0 "$DTP" 2>/dev/null && [ $n -lt 60 ]; do sleep 0.5; n=$((n + 1)); done
	kill -0 "$DTP" 2>/dev/null && { echo "@@PERF xa dtrace $1 still running after the window + 30 s: SIGTERM"; kill -TERM "$DTP"; }
	n=0
	while kill -0 "$DTP" 2>/dev/null && [ $n -lt 60 ]; do sleep 0.5; n=$((n + 1)); done
	kill -0 "$DTP" 2>/dev/null && { echo "@@PERF xa dtrace $1 ignored SIGTERM: SIGKILL"; kill -KILL "$DTP"; }
	wait "$DTP"
	echo "@@PERF xa dtrace $1 stopped rc=$? t=$(up) lines=$(wc -l < "$D/dt-$1.txt" 2>/dev/null) err: $(grep -v matched "$D/dt-$1.err" | head -5 | tr '\n' ' ')"
	grep '^XA ' "$D/dt-$1.txt" | sed "s/^XA /@@PERF xa dt $1 /"
}
window() {   # PHASE SECS CMD...: snapshot, DTrace, perf window of SECS, CMD, sleep to SECS, stop, snapshot
	ph=$1; secs=$2; shift 2
	snap "$ph.0"
	dt_start "$ph" "$secs"
	echo "@@PERF loop""start $ph $secs"
	s=$(date +%s)
	"$@"
	r=$(( secs - ($(date +%s) - s) ))
	[ $r -gt 0 ] && sleep $r
	echo "@@PERF xa window $ph end t=$(up) elapsed=$(( $(date +%s) - s ))"
	dt_stop "$ph"
	snap "$ph.1"
}
dockwait() {
	n=0
	while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
		n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
	done
	echo "@@PERF xa dock_up $(up)"
}
launches() {
	for a in Terminal Safari Calculator TextEdit; do
		/bin/launchctl asuser 501 "$P/appwin" launch "$a" "$a" 60 3 2>&1 | grep -a '@@PERF app launch ' | sed 's/@@PERF app launch /@@PERF xa launch /'
		"$P/appwin" quit "$a" > /dev/null 2>&1
		sleep 2
	done
}
echo "@@PERF xa begin t=$(up) login=$LS settle=$SET settled=$SS launch=$LA dt=$DT"
( dockwait ) &
window login "$LS" true
wait
sleep "$SET"
window settled "$SS" true
window launch "$LA" launches
echo "@@PERF xa done t=$(up)"
