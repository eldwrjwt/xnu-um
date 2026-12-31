#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tools/bench/bench.sh: the standard xnu-um benchmark (performance agent). Repeatable: N boots, one JSON line per boot
# appended to scratch/perf/results.jsonl; tools/bench/trends.py turns that file into scratch/perf/TRENDS.md.
#
#   tools/bench/bench.sh [N]                      N boots [3] of the full profile in the default SKAS mode
#   MODE=ptrace tools/bench/bench.sh 3            the ptrace SKAS engine (MODE=ring is run-macos' default)
#   PROFILE=net tools/bench/bench.sh 3            NET=1 boot to en0-up only (no memory phase, no microbenchmarks)
#
# Each boot goes through tools/bootslot.sh (one guest at a time from this script, MEM=1G default, TMO set) with
# RUN=perf (overlay run root $M/ovl/perf) and the shared kernel/host unless KERNEL=/HOSTBIN= are set. The CMD job runs
#   1. /Library/xnu-um/perf/idle.sh NET 30 120   registry-quiet / en0 polls; host+guest memory at shell+30 s, +120 s
#   2. /Library/xnu-um/perf/perfbench all        microbenchmarks + throughput (tests/bench/perfbench.c)
# while tools/bench/monitor.py follows the console (boot markers, host memory samples, results). Per-boot files go to
# a fresh scratch/perf/runs/<id>/ (console.log, stamped.log, driver.log, record.json); nothing is ever deleted.
#   PROFILE=prof BENCH_CMD='...' PERFREC=1 HOSTBIN=...   profiling boot: tools/bench/perfrec.py samples the host
#     (perf cpu-clock + per-thread CPU) during each `perfbench loop OP SECS` in BENCH_CMD
# Env: N, MODE [ring|ptrace], PROFILE [full|net|prof], MEM [1G], CPUS [2], T1/T2 [30 120], KERNEL, HOSTBIN, EXTRA_ENV
#   MEMMON=1 [MEMMON_EVERY 15] [MEMMON_KDETAIL=1: + kernel-process anon by mapping class]: tools/bench/memmon.py samples the container's host memory (cgroup anon/shmem, per
#   process kind: kernel / stubs / metald, threads, fds, maps) periodically and on guest "@@PERF memmark L" lines
# ("K=V ..." passed to run-macos), BOOTARGS (extra boot-args), BENCH_CNAME_PREFIX [xnu-um-perf] (boot container name prefix; other agents set their own).
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); K=$(dirname "$R"); S=$K/scratch/perf; M=${M:-$K/macos26}
N=${1:-${N:-3}}
MODE=${MODE:-ring}; PROFILE=${PROFILE:-full}; MEMSZ=${MEM:-1G}; NCPU=${CPUS:-2}
# P-PERF27 (2026-12-25): bench passes MEM explicitly, so a GUI=1 bench boot without MEM= runs at 1G, not at
# run-macos's GUI default 2G; at 1G a desktop session is short of memory (warm launches 10-21% slower than 2G).
# Behaviour unchanged for now (callers' running series); this only says so.
if [ -z "${MEM:-}" ]; then
	case " ${EXTRA_ENV:-} " in *" GUI=1 "*) echo "bench: note: GUI=1 with MEM unset runs at MEM=1G (bench default), not run-macos's GUI default 2G (PROPOSALS P-PERF27); set MEM= explicitly" >&2 ;; esac
fi
T1=${T1:-30}; T2=${T2:-120}
RUNNAME=${RUNNAME:-perf}
# timing runs go on a timing lane (AGENTS.md): bootslot.sh runs each boot alone on one lane's pinned cores (lane 0 =
# cpus 0,1,8,9, lane 1 = 2,3,10,11; same shape) and run-macos.sh passes XNU_UM_CPUSET to docker ("timing lane N
# acquired" in the run's driver.log). XNU_UM_BOOT_TIMED=0 for a boot whose times are not used. Lane numbers are not comparable with
# the unpinned ones from before 2026-12-23 ~17:00 (TRENDS.md keeps them in separate "lane" rows).
export XNU_UM_BOOT_TIMED=${XNU_UM_BOOT_TIMED:-${XNU_UM_BOOT_EXCLUSIVE:-1}}
# XNU_UM_BOOT_TIMED=wide: bootslot's wide lane (both timing lanes, cpus 0-3,8-11) for CPUS=3/4 runs; lane=wide in the meta
LANEV=; case $XNU_UM_BOOT_TIMED in 1) LANEV=timed ;; wide) LANEV=wide ;; esac   # which lane: driver.log
# this script's own containers and host helpers (build, install, monitor, perfrec) stay off the lane
GENC=${XNU_UM_GEN_CPUS:-6,7,14,15}   # bootslot's general cpus (cores 6-7; lane 2 is cores 4-5 since 2026-12-24)
mkdir -p "$S/runs"
case "$PROFILE" in
full) NETV=0; CMD="/Library/xnu-um/perf/idle.sh 0 $T1 $T2; /Library/xnu-um/perf/perfbench all"; TMOV=1500 ;;
net) NETV=1; CMD="/Library/xnu-um/perf/idle.sh 1 0 0"; TMOV=600 ;;
prof) NETV=${NET:-0}; CMD=${BENCH_CMD:?PROFILE=prof needs BENCH_CMD}; TMOV=${TMO:-1200} ;;
*) echo "bench: PROFILE must be full, net or prof"; exit 1 ;;
esac
log() { echo "bench: $*" >&2; }
# monitor.py/stubmem.py find the VM's processes by comm "xnu-um": a host binary under another name is invisible
case "${HOSTBIN:-xnu-um}" in */xnu-um|xnu-um|*/xnu-um-stats) ;; *) log "HOSTBIN must be named xnu-um (or the xnu-um-stats wrapper)"; exit 1 ;; esac
# one bench.sh per run root at a time: two guests on the same overlay upper (and a reinstall under a running guest) are
# unsafe, and a second guest skews the first one's numbers. Later invocations wait here.
mkdir -p "$S/locks"
exec {RLK}>"$S/locks/run-$RUNNAME.lock"
if ! flock -n "$RLK"; then log "run root $RUNNAME busy (another bench.sh): waiting"; flock "$RLK"; fi

# 1. build perfbench (Darwin + Linux) in the dev image
# (under a build lock: bench.sh copies with other RUNNAMEs build into the same scratch/perf/build)
(
	flock 9
	mkdir -p "$S/build"
	"$R/tools/drun.sh" --memory=1024m --memory-swap=1024m --cpuset-cpus="$GENC" --name "xnu-um-perf-build-$$" -u "$(id -u):$(id -g)" \
	    --network=none -v "$R":/k/xnu-um:ro -v "$S/build":/k/scratch/perf/build -w /k/xnu-um xnu-um-dev:latest bash tests/bench/build.sh /k/scratch/perf/build >&2
) 9>"$S/locks/build.lock"


boot() {   # boot ID CMD TMO NET -> run-macos through bootslot, monitor alongside
	local id=$1 cmd=$2 tmo=$3 net=$4 d cname
	d=$S/runs/$id
	mkdir -p "$d"
	cname=${BENCH_CNAME_PREFIX:-xnu-um-perf}-$id
	# isolation comes from bootslot: a timed boot (the default) gets a pinned timing lane to itself, so bench.sh takes
	# no global lock for it (2026-12-23: the old global guest.lock serialised every caller on one lane of two).
	# Untimed boots (warm-up, XNU_UM_BOOT_TIMED=0) don't need one either. The run-root lock above is kept.
	local envs=(RUN="$RUNNAME" CNAME="$cname" SKAS_RUN="$MODE" NET="$net" MEM="$MEMSZ" CPUS="$NCPU" CMD="$cmd"
	    CMD_TIMEOUT=$((tmo > 1260 ? tmo - 60 : 1200)) TMO="$tmo")
	[ -n "${KERNEL:-}" ] && envs+=(KERNEL="$KERNEL")
	[ -n "${HOSTBIN:-}" ] && envs+=(HOSTBIN="$HOSTBIN")
	# shellcheck disable=SC2206
	[ -n "${EXTRA_ENV:-}" ] && envs+=($EXTRA_ENV)
	local cmdline="tools/bootslot.sh env ${envs[*]} tools/run-macos.sh --log $d/console.log ${BOOTARGS:-}"
	taskset -c "$GENC" python3 -I "$R/tools/bench/monitor.py" guest --log "$d/console.log" --container "$cname" --run-dir "$d" \
	    --results "$S/results.jsonl" --max-seconds $((tmo + 3600)) \
	    --meta "id=$id" --meta "mode=$MODE" --meta "profile=$PROFILE" --meta "net=$net" --meta "mem=$MEMSZ" \
	    --meta "cpus=$NCPU" --meta "cmd=$cmd" --meta "command=$cmdline" \
	    --meta "kernel_arg=${KERNEL:-xnu/out/xnu-um.kernel}" --meta "hostbin_arg=${HOSTBIN:-host/build/x86_64/xnu-um}" \
	    --meta "extra_env=${EXTRA_ENV:-}" --meta "bootargs_extra=${BOOTARGS:-}" --meta "exclusive=$XNU_UM_BOOT_TIMED" --meta "lane=$LANEV" \
	    --meta "job_mb=${XNU_UM_JOB_MB:-}" \
	    --meta "recorder=${PERFREC:-0}/perf${PERFREC_PERF:-1}/cont${PERFREC_CONT:-0}/stubs${PERFREC_STUBS:-0}/hz${PERFREC_HZ:-999}" \
	    --meta "perfbench_sha256=$(sha256sum "$S/build/darwin/perfbench" | cut -c1-64)" \
	    --meta "lowers=$(cat "$M/ovl/$RUNNAME/lowers" 2>/dev/null || echo new)" > "$d/monitor.out" 2>&1 &
	local mpid=$! ppid=
	if [ "${PERFREC:-0}" != 0 ]; then
		log "$id: RECORDER ON (perfrec perf=${PERFREC_PERF:-1} cont=${PERFREC_CONT:-0} stubs=${PERFREC_STUBS:-0} hz=${PERFREC_HZ:-999}): use this boot for shares only, not timings"
	else
		log "$id: recorder off"
	fi
	if [ "${PERFREC:-0}" != 0 ]; then
		taskset -c "$GENC" python3 -I "$R/tools/bench/perfrec.py" --log "$d/console.log" --container "$cname" --run-dir "$d" \
		    --perf "${PERFREC_PERF:-1}" > "$d/perfrec.out" 2>&1 &
		ppid=$!
	fi
	local mmpid=
	if [ "${MEMMON:-0}" != 0 ]; then   # memory gate: host memory per sample and per "@@PERF memmark" -> $d/mem.jsonl
		taskset -c "$GENC" python3 -I "$R/tools/bench/memmon.py" --log "$d/console.log" --container "$cname" --run-dir "$d" \
		    --every "${MEMMON_EVERY:-15}" ${MEMMON_KDETAIL:+--kdetail} > "$d/memmon.out" 2>&1 &
		mmpid=$!
	fi
	# shellcheck disable=SC2086
	(cd "$R" && tools/bootslot.sh env "${envs[@]}" tools/run-macos.sh --log "$d/console.log" ${BOOTARGS:-}) \
	    > "$d/driver.log" 2>&1 || log "$id: run-macos rc=$?"
	touch "$d/driver.done"
	grep -h -e 'bootslot: exclusive acquired' -e 'bootslot: \(wide \)\{0,1\}timing lane [0-9]* *acquired' "$d/driver.log" >&2 || true
	wait "$mpid" || log "$id: monitor rc=$?"
	[ -n "$ppid" ] && { wait "$ppid" || log "$id: perfrec rc=$?"; }
	[ -n "$mmpid" ] && { wait "$mmpid" || log "$id: memmon rc=$?"; }
	cat "$d/monitor.out" >&2
	# dead-vCPU checks for every boot. host/tests/vcpuexit.py (irq-batch ratio) is kept as a printed hint only: it
	# flags a vCPU that merely sleeps (faster arm, 1-2 thread workload). Validity is tools/bench/vcpucheck.py (since
	# 2026-12-26 14:3x, coordinator): kicks taken = sent on every vCPU, scorecard coverage >= 0.9, busy >= N-0.5 with
	# >= N runnable threads; "UNKNOWN" (no guest CPU-time lines) is not a pass.
	if python3 -I "$R/host/tests/vcpuexit.py" "$d/console.log" > "$d/vcpuexit.out" 2>&1; then
		log "$id: vcpuexit $(cut -d' ' -f2 "$d/vcpuexit.out" | head -1) (ratio hint)"
	else
		log "$id: DEAD-VCPU ratio hint (host/tests/vcpuexit.py): $(head -c 300 "$d/vcpuexit.out")"
	fi
	python3 -I "$R/tools/bench/vcpucheck.py" "$d" > "$d/vcpucheck.out" 2>&1 || :   # verdict is in the file; rc 1/2 must not stop bench.sh (set -e)
	log "$id: $(head -n 1 "$d/vcpucheck.out" | cut -d';' -f1)"
}

# 2. the overlay run root exists (first boot: a warm-up that does macOS's first-boot work, recorded as profile=warmup)
if [ ! -s "$M/ovl/$RUNNAME/lowers" ]; then
	log "no $M/ovl/$RUNNAME yet: warm-up boot"
	XNU_UM_BOOT_TIMED=0 LANEV= PROFILE=warmup boot "$(date +%Y%m%d-%H%M%S)-warmup" "sw_vers" 600 0   # not timed
fi
# 3. install perfbench + tests/bench/guest/*.sh through the overlay (ovl-exec.sh), with hostfs metadata
GUEST_FILES=()
for f in "$R"/tests/bench/guest/*.sh; do
	GUEST_FILES+=("/k${f#"$K"}" "Library/xnu-um/perf/$(basename "$f")" 755)
done
# extra guest binaries (perf scratch/perf/build/darwin/extra/*, e.g. a copy of nthreads' dbench), same destination
for f in "$S"/build/darwin/extra/*; do
	[ -f "$f" ] && GUEST_FILES+=("/k${f#"$K"}" "Library/xnu-um/perf/$(basename "$f")" 755)
done
# never change the overlay upper under a running guest: the run-root lock (held by this invocation) already keeps
# every other bench.sh guest off this upper, and other agents never boot this run root
LOWERS=$(cat "$M/ovl/$RUNNAME/lowers")
"$R/tools/drun.sh" --memory=512m --memory-swap=512m --cpuset-cpus="$GENC" --name "xnu-um-perf-inst-$$" -u "$(id -u):$(id -g)" \
    --security-opt seccomp=unconfined -e PYTHONDONTWRITEBYTECODE=1 --network=none -v "$R":"/k${R#"$K"}":ro \
    -v "$M":"/k${M#"$K"}":ro -v "$M/ovl/$RUNNAME":"/k${M#"$K"}/ovl/$RUNNAME" -v "$S/build":/k/scratch/perf/build:ro \
    -w /k xnu-um-dev:latest \
    sh "/k${R#"$K"}/tools/macos-root/ovl-exec.sh" "$LOWERS" "/k${M#"$K"}/ovl/$RUNNAME/upper" "/k${M#"$K"}/ovl/$RUNNAME/work" \
    /tmp/xnu-um-ovl python3 -I -B "/k${R#"$K"}/tools/bench/install.py" /tmp/xnu-um-ovl \
    /k/scratch/perf/build/darwin/perfbench Library/xnu-um/perf/perfbench 755 \
    /k/scratch/perf/build/darwin/faultsamp Library/xnu-um/perf/faultsamp 755 \
    /k/scratch/perf/build/darwin/appwin Library/xnu-um/perf/appwin 755 \
    /k/scratch/perf/build/darwin/xpcdelay Library/xnu-um/perf/xpcdelay 755 \
    /k/scratch/perf/build/darwin/sbtime Library/xnu-um/perf/sbtime 755 \
    /k/scratch/perf/build/darwin/cpucap Library/xnu-um/perf/cpucap 755 \
    /k/scratch/perf/build/darwin/nulltrap Library/xnu-um/perf/nulltrap 755 \
    /k/scratch/perf/build/darwin/mmapb Library/xnu-um/perf/mmapb 755 \
    /k/scratch/perf/build/darwin/kdrec Library/xnu-um/perf/kdrec 755 \
    /k/scratch/perf/build/darwin/scorebench Library/xnu-um/perf/scorebench 755 \
    "${GUEST_FILES[@]}" >&2
# 4. N measured boots
for i in $(seq 1 "$N"); do
	id=$(date +%Y%m%d-%H%M%S)-$MODE-$PROFILE-$i
	log "boot $i/$N: $id mem=$MEMSZ cpus=$NCPU"
	GD="$M/ovl/$RUNNAME/upper/private/var/tmp/xnu-um-perf"
	# name, size, mtime of every guest result file before the boot: only new or changed files are copied after it
	# (the run root keeps /private/var/tmp between boots, so unchanged kdrec traces of earlier boots, ~330 MB, were
	# copied into every run dir)
	gpre=$(find "$GD" -type f -printf '%P\t%s\t%T@\n' 2>/dev/null | sort || true)
	boot "$id" "$CMD" "$TMOV" "$NETV"
	# the guest's tree_untar copies stay in the overlay upper (nothing is deleted in the guest): once the guest is down
	# (we still hold the run-root lock), move them into the shared trash with tools/trash.sh
	# guest-side result files (tests/bench/guest/desktop.sh logs) are rewritten by the next boot: keep a copy per run
	if [ -d "$GD" ]; then
		mkdir -p "$S/runs/$id/guest" &&
		    comm -13 <(printf '%s\n' "$gpre") <(find "$GD" -type f -printf '%P\t%s\t%T@\n' | sort) | cut -f1 |
		    (cd "$GD" && while IFS= read -r f; do [ -n "$f" ] && cp -p --parents -- "$f" "$S/runs/$id/guest/"; done) ||
		    log "$id: copying the guest result files failed"
		log "$id: copied $(find "$S/runs/$id/guest" -type f | wc -l) new or changed guest result files"
	fi
	set -- "$M/ovl/$RUNNAME/upper/private/var/tmp/perfbench"/tree.*
	if [ -e "$1" ]; then "$R/tools/trash.sh" "$@" >&2 || log "trash.sh failed for the guest trees"; fi
done
python3 -I "$R/tools/bench/trends.py" "$S/results.jsonl" "$S/TRENDS.md" >&2 || log "trends.py failed"
