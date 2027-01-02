#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# boots.sh OUT [SUITE...]: starts what needs nothing of macOS, after build.sh. Run by tools/ci/kernel.sh in the image of
# Dockerfile, without network. One line per suite as in tools/ci/unit.sh; OUT gets log/SUITE.log and the guests' roots.
#   smoke           tests/kernel-smoke: small kernels of our own (loader, traps, faults)
#   userland-build  our launchd, dyld and test programs of tests/userland as a root folder
#   userland        the real kernel starts that root: launchd runs its tests and turns the machine off
#   userland-fast   the same in the fast mode
#   swap            a guest of 512 MiB writes 768 MiB and compares what comes back from its swap file; takes minutes and
#                   1 GB of disk. So small because each page that XNU compresses is a mapping of the host program. Not in the
#                   fast mode: there Linux owns the memory of programs, and XNU does not swap it
# No network boot: UMNet.kext is linked at load against Apple's binary IONetworkingFamily from macOS's boot collection.
set -uo pipefail
export LC_ALL=C
R=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=$(realpath -m "$1"); shift
only=" $* "
J=${JOBS:-4} LIMIT=${LIMIT:-600} L=$OUT/log
mkdir -p "$L" || exit 2
: > "$OUT/summary.txt"
cd "$R" || exit 2
. tools/ci/suites.sh

roots() { tests/userland/build.sh "$OUT/root-normal" && tests/userland/build.sh "$OUT/root-fast"; }

# guest NAME HOST-PROGRAM [BOOT-ARG...]: 0 when launchd ended its tests without a failure and turned the machine off.
# The engine and the first boot-args are those of tools/run-macos.sh, without the ones for macOS's own programs
guest() {
	local out=$OUT/guest-$1.txt root=$OUT/root-$1 host=$2 r; shift 2
	step "$host" -v --kernel xnu/out/xnu-um.kernel --skas run=ring,spin=5000,sspin=5000 --mem "${mem:-2G}" --cpus 2 \
		--hostfs "root=$root" --boot-args "-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1${*:+ $*}" > "$out" 2>&1
	r=$?
	tr -d '\000\r' < "$out"
	echo "boots.sh: the host program ended with $r"
	grep -aqE 'xnu-um-(userland|swap): DONE pass=[1-9][0-9]* fail=0 ' "$out" ||
		{ echo "boots.sh: FAIL: launchd did not end its tests without a failure"; return 1; }
	return $r
}
# what FAST=1 of tools/run-macos.sh sets
fast() {
	XNU_UM_SHAPE_B=1 XNU_UM_INPROC=1 XNU_UM_INPROC_SYSRW=1 XNU_UM_GSBASE_INSN=1 XNU_UM_SLOT_WAKE1=1 \
		guest fast host/build/x86_64/fast/xnu-um um_shape_b=2 um_inproc=1 'um_kb_user=*' um_heapf=3 um_sysrw=1 \
		um_pvlock=0 um_ip_prewait=1 um_kb_keep=1 um_kb_light=1 um_spin_yield=1 um_hosted=1 um_lock_one=1 \
		um_lock_sleep=50 um_enter_share=1
}
swapped() {
	local root=$OUT/root-swap f n r
	n=$(cat /proc/sys/vm/max_map_count)
	[ "$n" -ge 65000 ] || { echo "boots.sh: swap skipped: needs vm.max_map_count of 65000 or more, it is $n"; return 77; }
	tests/userland/build.sh "$root" > /dev/null && install -m 0755 tests/userland/build/swap "$root/sbin/launchd" &&
		mkdir -p "$root/System/Volumes/VM" || return 1
	LIMIT=1200 mem=512M XNU_UM_MEMLOG_S=1 XNU_UM_MEMLOG_MAPS=1 guest swap host/build/x86_64/xnu-um; r=$?
	echo "boots.sh: at most $(grep -aoE 'maps [0-9]+$' "$OUT/guest-swap.txt" | cut -c6- | sort -n | tail -n 1) mappings of the host program"
	[ $r = 0 ] || return $r
	for f in "$root"/System/Volumes/VM/swapfile*; do
		[ -s "$f" ] || { echo "boots.sh: FAIL: no swap file in the guest's root"; return 1; }
		n=$(tr -d '\000' < "$f" | grep -ac xnu-um-swap-mark)
		echo "boots.sh: ${f##*/}: $(stat -c '%s bytes, %b blocks of %B' "$f"), $n lines with the test's plain text"
		[ "$n" = 0 ] || { echo "boots.sh: FAIL: the swap file is not encrypted"; return 1; }
	done
}
story='xnu-um-(userland|swap): DONE|^Darwin Kernel Version|\[FAIL\]|panic|[Ff]atal signal|AVX|^boots\.sh:'

say "# $(uname -sr), $(nproc) CPUs, $(sed -n 's/^model name[^:]*: //p' /proc/cpuinfo | head -n 1)"
commit=$(git -c safe.directory='*' log -1 --format=%h 2> /dev/null || echo 'no commit')
bytes=$(stat -c %s xnu/out/xnu-um.kernel 2> /dev/null || echo no)
say "# $commit, kernel of $bytes bytes, without corecrypto"
suite smoke          step make -C tests/kernel-smoke run
suite userland-build roots
suite userland       guest normal host/build/x86_64/xnu-um
tell userland "$story"
suite userland-fast  fast
tell userland-fast "$story"
suite swap           swapped
tell swap "${story/|AVX/}"
say "boots: $nok ok, $nfail failed, $nskip skipped"
[ -z "${GITHUB_ACTIONS:-}" ] || notes "kernel boots"
[ $nfail = 0 ] && [ $nok != 0 ]
