#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Global admission control for heavy xnu-um jobs on this host (coordinator-owned).
#
#   tools/bootslot.sh <command...>                 guest boot (default estimate 1536 MiB, MEM=1G)
#   XNU_UM_JOB_MB=4000 tools/bootslot.sh <cmd>     any heavy job (kernel link, big build, ...)
#
# Rule from the user: keep host memory use below 80%; otherwise queue.
# A job starts only when (used + estimate) <= 80% of MemTotal, where used = MemTotal - MemAvailable,
# plus what running guests are still expected to grow by and jobs admitted in the last 30 s (see fits),
# and at most $SLOTS jobs hold a slot at once. flock-based, so a crashed holder frees its slot.
# Docker containers you start inside must also carry a hard cap: --memory=${XNU_UM_JOB_MB}m (AGENTS.md "Host resources").
set -u
SLOTS=${XNU_UM_BOOT_SLOTS:-3}
# Default estimate = the container cap run-macos.sh will apply: MEM + 1024; GUI=1 AUTOLOGIN=1: MEM + 2048, or
# MEM + 2560 when CPUS is unset (GUI default 3) or >= 3 (rootfs, 2026-12-24). MEM/GUI/AUTOLOGIN/CPUS are taken from
# the environment or from `env K=V` args.
est_mb() {
	local mem=${MEM:-1G} gui=${GUI:-0} al=${AUTOLOGIN:-0} cpus=${CPUS:-} a
	for a in "$@"; do
		case $a in MEM=*) mem=${a#MEM=} ;; GUI=*) gui=${a#GUI=} ;; AUTOLOGIN=*) al=${a#AUTOLOGIN=} ;;
			CPUS=*) cpus=${a#CPUS=} ;; esac
	done
	case $mem in *[Gg]) mem=$(( ${mem%[Gg]} * 1024 )) ;; *[Mm]) mem=${mem%[Mm]} ;; *[!0-9]*|'') mem=1024 ;; esac
	case $cpus in ''|*[!0-9]*) cpus=3 ;; esac
	if [ "$gui" = 1 ] && [ "$al" = 1 ]; then
		if [ "$cpus" -ge 3 ]; then echo $((mem + 2560)); else echo $((mem + 2048)); fi
	else echo $((mem + 1024)); fi
}
JOB_MB=${XNU_UM_JOB_MB:-$(est_mb "$@")}
LIMIT_PCT=${XNU_UM_MEM_LIMIT_PCT:-80}
# One lock folder for the whole host, beside this repo. A copy of the repo elsewhere has no such folder and must not
# make its own (two lock folders = no admission control), so it stops here; XNU_UM_LOCKDIR names it then.
LOCKDIR=${XNU_UM_LOCKDIR:-$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)/scratch/locks}
[ -d "$LOCKDIR" ] || { echo "bootslot: no lock folder $LOCKDIR (create it once, or set XNU_UM_LOCKDIR)" >&2; exit 2; }

mem() { awk '/^MemTotal:/ {t=$2} /^MemAvailable:/ {a=$2} END {print int(t/1024), int((t-a)/1024)}' /proc/meminfo; }
# Growth still to come (coordinator 2026-12-25: guests admitted while others were still booting pushed the host to 85%).
# grow_mb: for every running container, what it is expected to add: 55% of its cap (memory a guest cannot give back at
# its peak; measured on 1G and 2G GUI guests) minus what it holds now (anon + shmem). resv_mb: jobs admitted in the
# last 30 s, whose container may not exist yet. Both are added to "used"; the check and the note are one atomic step.
RSV="$LOCKDIR/resv"; mkdir -p "$RSV"
CGD=${XNU_UM_CGROUP_DIR:-/sys/fs/cgroup/system.slice}
grow_mb() {
	local d max now sum=0 g
	for d in "$CGD"/docker-*.scope; do
		max=; read -r max 2>/dev/null < "$d/memory.max" || continue
		case $max in ''|*[!0-9]*) continue ;; esac
		now=$(awk '$1 == "anon" || $1 == "shmem" {n += $2} END {printf "%d", n / 1048576}' "$d/memory.stat" 2>/dev/null) || continue
		g=$(( max / 1048576 * 55 / 100 - ${now:-0} ))
		[ "$g" -gt 0 ] && sum=$((sum + g))
	done
	echo "$sum"
}
resv_mb() {
	local f t mb pid sum=0 now; now=$(date +%s)
	for f in "$RSV"/r*; do
		t=; read -r t mb pid 2>/dev/null < "$f" || continue
		[ -n "$pid" ] && [ "$pid" != "$$" ] && [ $((now - t)) -lt 30 ] && kill -0 "$pid" 2>/dev/null && sum=$((sum + mb))
	done
	echo "$sum"
}
fits() {
	local a rc=1
	exec {a}>"$LOCKDIR/admit"; flock "$a"
	read -r total used < <(mem)
	used=$((used + $(grow_mb) + $(resv_mb)))
	if [ $(( (used + JOB_MB) * 100 )) -le $(( total * LIMIT_PCT )) ]; then
		echo "$(date +%s) $JOB_MB $$" > "$RSV/r$(($$ % 256))"; rc=0
	fi
	flock -u "$a"; exec {a}>&-
	return $rc
}
# waitfit: like `until fits; do sleep 5; done`, but says once that it holds its lock and waits for memory.
waitfit() {
	fits && return 0
	echo "bootslot: lock held, waiting for memory (used + expected growth ${used}/${total} MiB + job ${JOB_MB} MiB > ${LIMIT_PCT}%)" >&2
	until fits; do sleep 5; done
}

# Per-lane ticket FIFO (2026-12-24: flock wakes waiters in no particular order; pinned lane-1 waiters sat 12-25 min
# while newer jobs took the lane). lane_take <lane> draws a ticket; lane_turn <lane> blocks until it is served;
# lane_served <lane> (call once the lane flock is held) lets the next ticket in. A ticket whose owner died before its
# turn is skipped. Counters only ever grow; per-ticket pid files are reused mod 256, nothing is deleted.
LQ="$LOCKDIR/laneq"
mkdir -p "$LQ"
lq_read() { local v; v=$(cat "$1" 2>/dev/null); case $v in ''|*[!0-9]*) echo 0 ;; *) echo "$v" ;; esac; }
lane_take() {
	local m n
	exec {m}>"$LQ/$1.mutex"; flock "$m"
	n=$(lq_read "$LQ/$1.next")
	echo "$$" > "$LQ/$1.t$((n % 256))"
	echo $((n + 1)) > "$LQ/$1.next"
	flock -u "$m"; exec {m}>&-
	eval "TKT_$1=$n"
}
lane_turn() {
	local m s p t said=
	eval "t=\$TKT_$1"
	while :; do
		exec {m}>"$LQ/$1.mutex"; flock "$m"
		s=$(lq_read "$LQ/$1.serving")
		if [ "$s" -lt "$t" ]; then
			p=$(lq_read "$LQ/$1.t$((s % 256))")
			if [ "$p" = 0 ] || ! kill -0 "$p" 2>/dev/null; then
				echo $((s + 1)) > "$LQ/$1.serving"; flock -u "$m"; exec {m}>&-; continue
			fi
		fi
		flock -u "$m"; exec {m}>&-
		[ "$s" -ge "$t" ] && return 0
		[ -n "$said" ] || { echo "bootslot: lane $1 ticket $t, $((t - s)) ahead" >&2; said=1; }
		sleep 3
	done
}
lane_served() {
	local m s t
	eval "t=\$TKT_$1"
	exec {m}>"$LQ/$1.mutex"; flock "$m"
	s=$(lq_read "$LQ/$1.serving")
	[ "$s" -gt "$t" ] || echo $((t + 1)) > "$LQ/$1.serving"
	flock -u "$m"; exec {m}>&-
}
# lane_idle <lane>: no ticket is waiting for or holding the lane (the unpinned FIFO only takes idle lanes).
lane_idle() { [ "$(lq_read "$LQ/$1.next")" -le "$(lq_read "$LQ/$1.serving")" ]; }

# CPU lanes (2026-12-23). 8 cores x 2 SMT threads (cpu n and n+8 are siblings). Timing runs
# (XNU_UM_BOOT_TIMED=1, or the older XNU_UM_BOOT_EXCLUSIVE=1) get a timing lane: two whole cores that nothing else
# may use, one timing job per lane, FIFO across lanes. Lane 0 = cores 0-1, lane 1 = cores 2-3. They don't wait for
# the general slots. Everything else runs pinned to the general cores 4-7. Pinning: taskset for direct children,
# and XNU_UM_CPUSET, which run-macos.sh passes to docker --cpuset-cpus. The memory rule applies to both.
# Lane 2 = cores 4-5 (coordinator 2026-12-24: timing runs queued for hours while the general cores sat mostly idle);
# general jobs now get cores 6-7. Wide still means lanes 0+1.
LANES=("${XNU_UM_LANE0_CPUS:-0,1,8,9}" "${XNU_UM_LANE1_CPUS:-2,3,10,11}" "${XNU_UM_LANE2_CPUS:-4,5,12,13}")
GEN_CPUS=${XNU_UM_GEN_CPUS:-6,7,14,15}
TIMED=${XNU_UM_BOOT_TIMED:-${XNU_UM_BOOT_EXCLUSIVE:-0}}
# XNU_UM_BOOT_TIMED=wide: both timing lanes at once (cores 0-3, cpus 0-3,8-11), for CPUS=3/4 timing runs.
if [ "$TIMED" = wide ]; then
	t0=$SECONDS
	echo "bootslot: wide timing lane: queued" >&2
	exec {tq}>"$LOCKDIR/timing-queue"
	flock "$tq"
	# The lane taken first idles until the second is ours, so take the one with the longer queue first (coordinator
	# 2026-12-25: a wide job held lane 0 idle for ~50 min behind lane 1's queue). One wide job at a time ($tq).
	q0=$(($(lq_read "$LQ/0.next") - $(lq_read "$LQ/0.serving"))); q1=$(($(lq_read "$LQ/1.next") - $(lq_read "$LQ/1.serving")))
	if [ "$q1" -ge "$q0" ]; then WORD="1 0"; else WORD="0 1"; fi
	for wl in $WORD; do
		lane_take "$wl"; lane_turn "$wl"
		if [ "$wl" = 0 ]; then exec {w0}>"$LOCKDIR/timing-lane"; flock "$w0"
		else exec {w1}>"$LOCKDIR/timing-lane-1"; flock "$w1"; fi
		lane_served "$wl"
	done
	waitfit
	flock -u "$tq"; exec {tq}>&-
	LANE_CPUS="${LANES[0]},${LANES[1]}"
	read -r total used < <(mem)
	echo "bootslot: wide timing lane acquired (cpus $LANE_CPUS, used ${used}/${total} MiB, waited $((SECONDS - t0))s)" >&2
	export XNU_UM_JOB_MB=$JOB_MB XNU_UM_CPUSET=$LANE_CPUS
	taskset -c "$LANE_CPUS" "$@"
	exit $?
fi
# XNU_UM_BOOT_LANE=N (with TIMED=1): wait for that lane only, outside the shared FIFO. Lanes are NOT identical
# (lane 1's cpu 11 takes the nvme interrupts; lanes 1 and 2 differed by ~20% on one workload), so run every arm of an
# A/B on one pinned lane.
if [ "$TIMED" = 1 ] && [ -n "${XNU_UM_BOOT_LANE:-}" ]; then
	lane=$XNU_UM_BOOT_LANE
	case $lane in 0|1|2) ;; *) echo "bootslot: XNU_UM_BOOT_LANE must be 0, 1 or 2" >&2; exit 2 ;; esac
	t0=$SECONDS
	echo "bootslot: pinned timing lane $lane: queued" >&2
	f="$LOCKDIR/timing-lane"; [ "$lane" = 0 ] || f="$LOCKDIR/timing-lane-$lane"
	lane_take "$lane"; lane_turn "$lane"
	exec {lfd}>"$f"
	flock "$lfd"
	lane_served "$lane"
	waitfit
	LANE_CPUS=${LANES[$lane]}
	read -r total used < <(mem)
	echo "bootslot: pinned timing lane $lane acquired (cpus $LANE_CPUS, used ${used}/${total} MiB, waited $((SECONDS - t0))s)" >&2
	export XNU_UM_JOB_MB=$JOB_MB XNU_UM_CPUSET=$LANE_CPUS
	taskset -c "$LANE_CPUS" "$@"
	exit $?
fi
if [ "$TIMED" = 1 ]; then
	t0=$SECONDS
	echo "bootslot: timing lane: queued" >&2
	exec {tq}>"$LOCKDIR/timing-queue"
	flock "$tq"
	lane=
	while [ -z "$lane" ]; do
		for i in "${!LANES[@]}"; do
			# lane 2 stays closed while a container started under the old general cpuset (4-7,12-15) still runs
			if [ "$i" = 2 ] && docker ps -q 2>/dev/null | xargs -r docker inspect --format '{{.HostConfig.CpusetCpus}}' 2>/dev/null | grep -q '^4-7,12-15$'; then
				continue
			fi
			# pinned waiters queued on this lane go first
			lane_idle "$i" || continue
			f="$LOCKDIR/timing-lane"; [ "$i" = 0 ] || f="$LOCKDIR/timing-lane-$i"
			exec {lfd}>"$f"
			if flock -n "$lfd"; then lane=$i; break; fi
			exec {lfd}>&-
		done
		[ -n "$lane" ] || sleep 5
	done
	waitfit
	flock -u "$tq"; exec {tq}>&-
	LANE_CPUS=${LANES[$lane]}
	read -r total used < <(mem)
	echo "bootslot: timing lane $lane acquired (cpus $LANE_CPUS, used ${used}/${total} MiB, waited $((SECONDS - t0))s)" >&2
	export XNU_UM_JOB_MB=$JOB_MB XNU_UM_CPUSET=$LANE_CPUS
	taskset -c "$LANE_CPUS" "$@"
	exit $?
fi
export XNU_UM_CPUSET=$GEN_CPUS
# FIFO: only the head of the queue polls for a slot and memory; everyone else blocks here in arrival order,
# so a big job (kernel link) is not starved by a stream of small boots.
# Small jobs (kernel links, unit tests, small CLI boots: estimate <= 1600 MiB) have their own FIFO (coordinator
# 2026-12-27: a 4.6 GB desktop boot at the head waited 18 min for memory while 3 slots and 14 small jobs sat idle).
# They overflow onto idle lane 1 only (since 04:46 UTC), and take slot 2 only while no big job waits in `queue`.
# XNU_UM_URGENT=1 (coordinator's go only): own FIFO, slot 2 first, then 1 and 0.
# XNU_UM_SOAK=1: untimed runs longer than 20 min that are mostly idle (leak soaks). Own FIFO and own two slots, so
# they don't hold the general ones (coordinator 2026-12-27: a 67 min pair starved the small queue). Memory rule applies.
# Kernel links (container name contains klink or flink, or XNU_UM_LINK=1) have their own FIFO and one own slot
# (coordinator 2026-12-27: links sat 40 min behind small boots while every later test waited for them).
LINK=${XNU_UM_LINK:-0}
for a in "$@"; do case $a in xnu-um-*klink*|xnu-um-*flink*) LINK=1 ;; esac; done
Q=queue; GSLOTS=$(seq 0 $((SLOTS - 1))); OVF_LANES="1 0"
if [ "${XNU_UM_URGENT:-0}" = 1 ]; then Q=queue-urgent; GSLOTS="2 1 0"
elif [ "${XNU_UM_SOAK:-0}" = 1 ]; then Q=queue-soak; GSLOTS="soak0 soak1"; XNU_UM_NO_OVERFLOW=1
elif [ "$LINK" = 1 ]; then Q=queue-link; GSLOTS=link0; OVF_LANES=1
elif [ "$JOB_MB" -le 1600 ]; then Q=queue-small; GSLOTS="0 1 2"; OVF_LANES=1; fi
# big_waits: some job is waiting in the big-job queue (its head holds the queue lock while it polls).
big_waits() {
	local b rc=0
	exec {b}>"$LOCKDIR/queue"; if flock -n "$b"; then rc=1; flock -u "$b"; fi; exec {b}>&-
	return $rc
}
# Real arrival order (coordinator 2026-12-27: flock does not wake waiters in order, a 05:42 job was overtaken by newer
# ones for 35 min). Same tickets as the lanes, under names that are not lane numbers.
QT=gq_${Q//-/_}
lane_take "$QT"; lane_turn "$QT"
exec {qfd}>"$LOCKDIR/$Q"
flock "$qfd"
lane_served "$QT"
waited=0
while :; do
	for i in $GSLOTS; do
		[ "$Q" = queue-small ] && [ "$i" = 2 ] && big_waits && continue
		exec {fd}>"$LOCKDIR/boot-slot-$i"
		if flock -n "$fd"; then
			if fits; then
				read -r total used < <(mem)
				echo "bootslot: slot $i acquired (used ${used}/${total} MiB + job ${JOB_MB} MiB <= ${LIMIT_PCT}%, waited ${waited}s)" >&2
				export XNU_UM_JOB_MB=$JOB_MB
				flock -u "$qfd"; exec {qfd}>&-
				taskset -c "$GEN_CPUS" "$@"
				rc=$?
				flock -u "$fd"
				exit $rc
			fi
			flock -u "$fd"
		fi
		exec {fd}>&-
	done
	# Overflow (coordinator 2026-12-26, "build fast, small tests"): with all general slots taken, the head of the queue
	# may use timing lane 1 or 0 while no timing job holds or waits for it. Lane 2 is never used this way. A timing job
	# that arrives later waits for this one job only. XNU_UM_NO_OVERFLOW=1 opts out.
	for i in $OVF_LANES; do
		[ "${XNU_UM_NO_OVERFLOW:-0}" = 1 ] && break
		lane_idle "$i" || continue
		f="$LOCKDIR/timing-lane"; [ "$i" = 0 ] || f="$LOCKDIR/timing-lane-$i"
		exec {fd}>"$f"
		if flock -n "$fd"; then
			if fits; then
				read -r total used < <(mem)
				LANE_CPUS=${LANES[$i]}
				echo "bootslot: overflow onto idle lane $i, untimed (cpus $LANE_CPUS, used ${used}/${total} MiB + job ${JOB_MB} MiB, waited ${waited}s)" >&2
				export XNU_UM_JOB_MB=$JOB_MB XNU_UM_CPUSET=$LANE_CPUS
				flock -u "$qfd"; exec {qfd}>&-
				taskset -c "$LANE_CPUS" "$@"
				rc=$?
				flock -u "$fd"
				exit $rc
			fi
			flock -u "$fd"
		fi
		exec {fd}>&-
	done
	if [ $((waited % 60)) -eq 0 ]; then
		read -r total used < <(mem)
		echo "bootslot: queued (used ${used}/${total} MiB, job ${JOB_MB} MiB, limit ${LIMIT_PCT}%, ${SLOTS} slots, $Q)" >&2
	fi
	sleep 5
	waited=$((waited + 5))
done
