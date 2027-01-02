#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# unit.sh [OUT] [SUITE...]: the unit tests that need only a plain Linux host: no macOS file, no kernel image, no Apple
# toolchain, no guest, no key, no GPU and no network. The same script runs on a developer's machine and in
# .github/workflows/unit.yml. OUT [$WORK/scratch/unit] gets the build output and log/SUITE.log; nothing is deleted.
# SUITE: run only these (names as printed). JOBS [4]: compiler jobs. LIMIT [900]: seconds for one step of a suite.
#
# Goes on after a failure. One line per suite: ok, FAILED or skipped; what a suite itself left out (a test says SKIP or
# "skipped", or exits with 77) is listed under its line. Exit status 1 if anything failed.
#
# A suite, or a part of one, that needs what this machine does not have is skipped and says what it needs. On GitHub
# XNU_UM_TEST_ALL=1 is set: there net, skas, hostfs-copyup and display-share fail instead, as its machines have it all.
#
# Packages on Ubuntu 24.04: gcc make python3 zlib1g-dev libslirp-dev tcpdump liblzfse1 libvulkan-dev
# mesa-vulkan-drivers libsdl2-2.0-0. In a container: --cap-add SYS_PTRACE --security-opt seccomp=unconfined.
#
# Not here: tests/kernel-smoke, tests/userland, tests/tty and xnu/machine/um/tests/*/ (Apple-target toolchain, most also
# a guest), translator/tests (the same, and the engine's sources), contrib/reims/device (the library's header),
# tests/*/guest (a guest), tests/bench and the skas programs that are built on request (not tests with a verdict).
set -uo pipefail
export LC_ALL=C
[ -z "${GITHUB_ACTIONS:-}" ] || export XNU_UM_TEST_ALL=1
R=$(cd "$(dirname "$0")/../.." && pwd)
if [[ ${1:-} =~ ^[a-z0-9-]+$ ]] && grep -qE "^[[:space:]]*(suite|skip|lacks) $1 " "$0"; then
	echo "unit.sh: $1 is a suite, but the first argument is the folder OUT: unit.sh OUT $1 (a folder of that name: ./$1)" >&2; exit 2
fi
OUT=$(realpath -m "${1:-$R/../scratch/unit}"); [ $# -gt 0 ] && shift
only=" $* "
J=${JOBS:-4} LIMIT=${LIMIT:-900} ARCH=$(uname -m)
L=$OUT/log
mkdir -p "$L" || exit 2
: > "$OUT/summary.txt"
cd "$R" || exit 2
. tools/ci/suites.sh

# Linux reclaims memory by itself only near a limit: test-linuxmem again in a cgroup with one, as the same user. Needs
# root to make the cgroup, so only on GitHub's machines. memory.events: "max" counts how often the limit was met.
# OOMPolicy: by default systemd ends everything in the scope (SIGTERM) after an OOM kill in it; then nothing tells which.
limited() {   # limited NAME MAX SWAP COMMAND...
	sudo -n systemd-run --quiet --scope --collect --unit="unit-$$-$1" -p OOMPolicy=continue -p MemoryMax="$2" -p MemorySwapMax="$3" \
		--uid="$(id -u)" --gid="$(id -g)" "${@:4}"
}
cg='/sys/fs/cgroup$(cut -d: -f3- /proc/self/cgroup)'
# what the kernel says of the last OOM kill: who asked for memory, who was killed, what filled the cgroup (in MiB)
oomlines() {
	awk '/invoked oom-killer/ { who = $0 } /Killed process/ { kill = $0 } /^memory: usage/ { use = $0 }
		/^(anon|kernel|shmem|file|file_mapped|file_dirty|file_writeback|inactive_file|active_file|slab_reclaimable) [0-9]+$/ { v[$1] = $2 }
		END { if (who) print "journal: " substr(who, 1, 150); if (kill) print "journal: " substr(kill, 1, 150)
			if (use) print "journal: " use; for (k in v) s = s " " k " " int(v[k] / 1048576); if (s) print "journal: MiB:" s
			if (!who && !kill) print "journal: no OOM kill" }'
}
linuxmem() {
	local r
	limited test 512M 0 timeout -k 10 "$LIMIT" sh -c "\"\$1\" \"\$2\"; r=\$?; echo \"memory.events:\" \$(cat $cg/memory.events); exit \$r" sh \
		"$OUT/host/test-linuxmem" "$OUT/host"
	r=$?
	sudo -n journalctl --no-pager -q -o cat -n 400 _TRANSPORT=kernel + UNIT="unit-$$-test.scope" | oomlines
	return $r
}

# Pages of a memory file that Linux has swapped out: what mincore and SEEK_DATA say of them; um_nat_mincore must see them.
swapmib() { awk 'NR > 1 { s += $3 - $4 } END { print int(s / 1024) }' /proc/swaps 2> /dev/null; }
swapseek() {
	local r
	limited swap 192M 1G timeout -k 10 "$LIMIT" sh -c "\"\$1\" 320; r=\$?; echo \"memory.events:\" \$(cat $cg/memory.events); exit \$r" sh \
		"$OUT/host/test-swapseek"
	r=$?
	[ $r != 77 ] || echo "test-swapseek: no answer, exit $r"
	return $r
}

# the folder for run-time files of a suite
dir() { mkdir -p "$OUT/$1" && echo "$OUT/$1"; }
py() { local t=$1; shift; step python3 -I -B "tools/macos-root/test_$t.py" "$@"; }

{	echo "$ARCH, $(uname -sr), $(nproc) CPUs, $(${CC:-cc} --version | head -n 1)"
	for k in vm/unprivileged_userfaultfd kernel/apparmor_restrict_unprivileged_userns kernel/yama/ptrace_scope \
	    kernel/io_uring_disabled; do
		echo "$k: $(cat /proc/sys/$k 2> /dev/null || echo none)"
	done
	echo "cpu: $(grep -m1 -E '^(flags|Features)' /proc/cpuinfo | grep -owE 'pku|ospke|avx2|avx512f|amx_tile|erms|fsgsbase|paca|bti|sve|lse|atomics' | tr '\n' ' ')"
	echo "mounts in a user namespace: $(unshare -Urm sh -c 'mount -t tmpfs none /tmp' 2>&1 && echo yes)"
} | sed 's/^/# /'

suite host-build  mk host all - B="$OUT/host"
suite host        timed mk host all test B="$OUT/host"
! wanted host || say "    started after (s): $(sed -n 's/^# at \([0-9]*\) s: test-\(.*\)/\2 \1/p' "$L/host.log" | paste -sd, | sed 's/,/, /g')"
tell host '^test-linuxmem:'
if [ -z "${GITHUB_ACTIONS:-}" ]; then
	skip linuxmem-limit "needs root for a cgroup; only on GitHub's machines"
elif [ "$(limited probe 512M 0 sh -c "cat $cg/memory.max" 2> /dev/null < /dev/null)" != 536870912 ]; then
	skip linuxmem-limit "no cgroup with a memory limit here"
else
	suite linuxmem-limit linuxmem
	tell linuxmem-limit '^test-linuxmem:|under the cgroup limit|^memory.events:|^journal:'
fi
if [ "$(swapmib)" -lt 512 ]; then
	skip swapseek "needs 512 MiB of free swap, this machine has $(swapmib) MiB"
elif [ -z "${GITHUB_ACTIONS:-}" ]; then
	skip swapseek "needs root for a cgroup; only on GitHub's machines"
elif [ "$(limited swapprobe 192M 1G sh -c "cat $cg/memory.max $cg/memory.swap.max" 2> /dev/null < /dev/null | tr '\n' ' ')" != "201326592 1073741824 " ]; then
	skip swapseek "no cgroup with a memory and a swap limit here"
else
	suite swapseek swapseek
	tell swapseek '^test-swapseek:|^memory.events:'
fi
suite machine     mk xnu/machine/um/tests all-tests run
[ "$ARCH" != x86_64 ] || tell machine '^host: .*AVX-512 parts|^test_fpu_state:'
suite hostfs      mk tests/hostfs native run B="$OUT/hostfs" TESTDIR="$(dir hostfs-run)"
if unshare -Urm sh -c 'mount -t tmpfs none /tmp' 2> /dev/null; then
	suite hostfs-copyup step sh tests/hostfs/cpup.sh "$(mktemp -u -p "$(dir hostfs-run)" cpup.XXXXXX)" 8
else
	lacks hostfs-copyup "no mounts in a user namespace here"
fi
suite net         mk tests/net all test OUT="$OUT/net"
tell net '^DONE pass='
suite smc         mk host/dev/smc "$OUT/smc/test-smc" test B="$OUT/smc" TMPROOT="$OUT/smc/run"
for t in vnc iomfb pic framedone uhp window; do
	suite "display-$t" mk tests/gpu all "check-$t" OUT="$OUT/gpu"
done
icd=$(find /usr/share/vulkan/icd.d -name 'lvp_icd*.json' 2> /dev/null | head -n 1)
if [ -n "$icd" ]; then
	suite display-share mk tests/gpu all check-share OUT="$OUT/gpu" VK_ICD_FILENAMES="$icd"
else
	lacks display-share "needs mesa-vulkan-drivers (lavapipe)"
fi
if [ "$ARCH" = x86_64 ]; then
	suite skas mk tests/skas all check
else
	skip skas "the ptrace engine is x86_64 only"
fi
suite py-firstlayer py firstlayer "$(dir py)"
suite py-mkcmd      py mkcmd "$(dir py)"
suite py-layers     py run_macos_layers "$(dir py)"
if [[ $OUT/ == /k/* ]]; then
	need="needs OUT outside /k, which run-macos.sh takes for the folder in its container"
	lacks py-os27 "$need"
	lacks py-tree "$need"
else
	suite py-os27 py run_macos_os27 "$(dir py)"
	suite py-tree py run_macos_tree "$(dir py)"
fi
suite py-seeddeny   py seeddeny "$R/tools/macos-root" "$(dir py)"

say "unit: $ARCH: $nok ok, $nfail failed, $nskip skipped"
[ -z "${GITHUB_ACTIONS:-}" ] || notes "unit tests on $ARCH"
[ $nfail = 0 ] && [ $((nok + nskip)) != 0 ]
