#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# boots.sh OUT [SUITE...]: starts what needs nothing of macOS, after build.sh. Run by tools/ci/kernel.sh in the image of
# Dockerfile, without network. One line per suite as in tools/ci/unit.sh; OUT gets log/SUITE.log and the guests' roots.
#   smoke           tests/kernel-smoke: small kernels of our own (loader, traps, faults)
#   userland-build  our launchd, dyld and test programs of tests/userland as a root folder
#   userland        the real kernel starts that root: launchd runs its tests and turns the machine off
#   userland-fast   the same in the fast mode. Reported only, until it has passed once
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
	step "$host" -v --kernel xnu/out/xnu-um.kernel --skas run=ring,spin=5000,sspin=5000 --mem 2G --cpus 2 \
		--hostfs "root=$root" --boot-args "-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1${*:+ $*}" > "$out" 2>&1
	r=$?
	tr -d '\000\r' < "$out"
	echo "boots.sh: the host program ended with $r"
	grep -aqE 'xnu-um-userland: DONE pass=[1-9][0-9]* fail=0 ' "$out" ||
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
story='xnu-um-userland: DONE|^Darwin Kernel Version|\[FAIL\]|panic|[Ff]atal signal|AVX|^boots\.sh:'

say "# $(uname -sr), $(nproc) CPUs, $(sed -n 's/^model name[^:]*: //p' /proc/cpuinfo | head -n 1)"
commit=$(git -c safe.directory='*' log -1 --format=%h 2> /dev/null || echo 'no commit')
bytes=$(stat -c %s xnu/out/xnu-um.kernel 2> /dev/null || echo no)
say "# $commit, kernel of $bytes bytes, without corecrypto"
suite smoke          step make -C tests/kernel-smoke run
suite userland-build roots
suite userland       guest normal host/build/x86_64/xnu-um
tell userland "$story"
if wanted userland-fast; then
	r='did not pass, see log/userland-fast.log'
	fast < /dev/null > "$L/userland-fast.log" 2>&1 && r=passed
	say "$(printf '%-18s not judged: %s' userland-fast "$r")"
	tell userland-fast "$story"
fi
say "boots: $nok ok, $nfail failed, $nskip skipped"
[ -z "${GITHUB_ACTIONS:-}" ] || note notice "kernel boots" < "$OUT/summary.txt"
[ $nfail = 0 ] && [ $nok != 0 ]
