#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# tests/hostfs/guest/run.sh: boot the xnu-um kernel on a scratch hostfs root whose /sbin/launchd is rofs.c and check
# from the host that read-only workloads (read, mmap PROT_READ private/shared, copy-on-write, code-signature
# registration, exec) leave their files untouched (content, mtime, ctime), while write() and a MAP_SHARED
# store do reach the host.
#
#   tests/hostfs/guest/run.sh [--log FILE] [EXTRA BOOT-ARGS...]
#
# Env: KERNEL (absolute, default $R/xnu/out/xnu-um.kernel), HOSTBIN (absolute, default $R/host/build/x86_64/xnu-um),
#      NODSL=1 (no host export 2: the default macOS boot's case for the dslocal mount),
#      ROFS_XLIST=0 (skip step_xlist, a > 16 KiB listxattr; on by default),
#      MOUNT_HOSTFS (absolute: a prebuilt mount_hostfs instead of the tree's),
#      SKAS_RUN=ptrace (the other engine; default ring, as tools/run-macos.sh),
#      FAST=1 [0] (the fast mode with the launcher's settings; HOSTBIN then names the fast host program),
#      TMO (seconds, default 120), W (scratch dir; default: a new mktemp -d under $K/scratch/hostfs, kept for inspection).
# Builds rofs inside xnu-um-dev and runs the guest there too (docker -u). Writes nothing in the repo.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$H/../../.." && pwd)
K=$(dirname "$R")
case "${R##*/}" in ''|.*|*[!A-Za-z0-9._+-]*) echo "run.sh: the tree's folder name ${R##*/} must be a plain name (A-Z a-z 0-9 . _ + -)"; exit 1 ;; esac
KERNEL=${KERNEL:-$R/xnu/out/xnu-um.kernel}
HOSTBIN=${HOSTBIN:-$R/host/build/x86_64/xnu-um}
TMO=${TMO:-120}
SKAS_RUN=${SKAS_RUN:-ring}
case $SKAS_RUN in ring|ptrace) ;; *) echo "run.sh: SKAS_RUN must be ring or ptrace"; exit 1 ;; esac
LOG=
if [ "${1:-}" = "--log" ]; then LOG=$2; shift 2; fi
mkdir -p "$K/scratch/hostfs"
W=${W:-$(mktemp -d "$K/scratch/hostfs/guest.XXXXXX")}   # not /tmp: it is RAM (AGENTS.md)
mkdir -p "$W/build" "$W/root/sbin" "$W/root/dev" "$W/root/t" "$W/root/private/tmp"
# mount_hostfs mounts export 1 (the root again, as on macOS boots) at /System/Volumes/Data and export 2 ($W/dsl) at
# /private/var/db/dslocal
mkdir -p "$W/root/System/Volumes/Data" "$W/root/private/var/db/dslocal" "$W/dsl"
# and the root's export again at /System/Volumes/Preboot (rooted at that directory)
mkdir -p "$W/root/System/Volumes/Preboot"; printf 'preboot\n' > "$W/root/System/Volumes/Preboot/probe.txt"
printf 'preboot2\n' > "$W/root/System/Volumes/Preboot/probe2.txt"
printf 'ds1\n' > "$W/root/t/ds1.txt"; printf 'ds2\n' > "$W/root/t/ds2.txt"   # datashare step
LOG=${LOG:-$W/boot.log}
DK=("$R/tools/drun.sh" --memory=1024m --memory-swap=1024m --name "xnu-um-hostfs-guest-cc-$$" -u "$(id -u):$(id -g)" -e HOME=/tmp
    -e "KR=/k/${R##*/}" -v "$K":/k:ro -v "$W":/w)   # KR: this tree in the container, under its own folder name

# 1. guest binary (static x86_64 Mach-O, ad-hoc signed: the sig step needs an LC_CODE_SIGNATURE)
"${DK[@]}" xnu-um-dev:latest sh -c '
	set -e; U=$KR/tests/userland; TC=/opt/unixnu-linux/CommandLineTools/usr/bin
	CC="clang-19 -target x86_64-apple-macos26.0"
	CF="-O2 -g -ffreestanding -fno-builtin -nostdlib -static -fno-stack-protector -fno-stack-check -fno-pic -mno-red-zone"
	CF="$CF -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -I$U"
	$CC $CF -c $U/lib/sys.c -o /w/build/sys.o
	$CC -c $U/lib/start.S -o /w/build/start.o
	$CC $CF -c $KR/tests/hostfs/guest/rofs.c -o /w/build/rofs.o
	$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start -adhoc_codesign \
	    -o /w/build/rofs /w/build/rofs.o /w/build/sys.o /w/build/start.o 2>&1 | grep -v "directory not found" || true
	test -f /w/build/rofs
	sh $KR/drivers/UMHostFS/tools/mount_hostfs/build.sh /w/build/mh >/dev/null; test -f /w/build/mh/mount_hostfs'

# 2. fixtures: 64 KiB of 'A' each, host times pinned in the past so any guest-caused change is visible
install -m 0755 "$W/build/rofs" "$W/root/sbin/launchd"
install -m 0755 "${MOUNT_HOSTFS:-$W/build/mh/mount_hostfs}" "$W/root/sbin/mount_hostfs"
printf 'dslocal\n' > "$W/dsl/probe.txt"
HDSL="--hostfs root=/w/root,id=1 --hostfs root=/w/dsl,ci=1,id=2"
if [ "${NODSL:-0}" = 1 ]; then HDSL="--hostfs root=/w/root,id=1"; : > "$W/root/t/nodsl"; fi
if [ "${ROFS_XLIST:-1}" = 1 ]; then : > "$W/root/t/xlist.on"; fi   # step_xlist: > 16 KiB listxattr (panics kernels before the UMHostFS fix)
for f in read mmapp mmaps cow write mshared coh; do head -c 65536 /dev/zero | tr '\0' 'A' > "$W/root/t/$f.bin"; done
mkdir -p "$W/root/t/deep/a/b/c/d/e"; printf 'deep\n' > "$W/root/t/deep/a/b/c/d/e/f.txt"; ln -sfn t/deep "$W/root/link"
install -m 0755 "$W/build/rofs" "$W/root/t/sig.bin"
install -m 0755 "$W/build/rofs" "$W/root/t/exec.bin"
touch -d '2020-01-01 00:00:00' "$W"/root/t/*.bin
snap() {   # *.bin fixtures only; name atime_ns mtime_ns ctime_ns size sha256-prefix (nanoseconds: a guest setattr can land in the same second)
	python3 -I -B -c 'import hashlib, os, sys
for f in sorted(x for x in os.listdir(sys.argv[1]) if x.endswith(".bin")):
    p = os.path.join(sys.argv[1], f); st = os.stat(p)
    print(f, st.st_atime_ns, st.st_mtime_ns, st.st_ctime_ns, st.st_size, hashlib.sha256(open(p, "rb").read()).hexdigest()[:16])' "$W/root/t"
}
snap > "$W/before.txt"

# 3. boot
KM=(-v "$(dirname "$KERNEL")":/kimg:ro -v "$(dirname "$HOSTBIN")":/hbin:ro)
BA="-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1 um_dax_log=1 $*"
HE=()
if [ "${FAST:-0}" = 1 ]; then      # the same as FAST=1 in tools/run-macos.sh
	BA="$BA um_shape_b=2 um_inproc=1 um_kb_user=* um_heapf=3 um_sysrw=1 um_pvlock=0 um_ip_prewait=1 um_kb_keep=1"
	BA="$BA um_kb_light=1 um_spin_yield=1 um_hosted=1 um_lock_one=1 um_lock_sleep=50 um_enter_share=1"
	HE=(-e XNU_UM_SHAPE_B=1 -e XNU_UM_INPROC=1 -e XNU_UM_INPROC_SYSRW=1 -e XNU_UM_SYSRW=0
	    -e XNU_UM_GSBASE_INSN=1 -e XNU_UM_SLOT_WAKE1=1)
fi
"$R/tools/drun.sh" --memory=3072m --memory-swap=3072m --name "xnu-um-hostfs-guest-$$" -u "$(id -u):$(id -g)" -e HOME=/tmp "${HE[@]}" --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
    -v "$W":/w "${KM[@]}" xnu-um-dev:latest sh -c "timeout $TMO /hbin/$(basename "$HOSTBIN") -v \
    --kernel /kimg/$(basename "$KERNEL") --mem 2G --cpus 2 --skas run=$SKAS_RUN --hostfs root=/w/root $HDSL --boot-args \"$BA\"; echo EXIT=\$?" \
    > "$LOG" 2>&1 || true
snap > "$W/after.txt"

# 4. verdict
checks=0; fails=0
ck() { checks=$((checks + 1)); if [ "$1" = 1 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails + 1)); fi; }
if [ "${FAST:-0}" = 1 ]; then ck "$(grep -a -q "^xnu-um hosted: on for " "$LOG" && echo 1 || echo 0)" "the fast mode is on"; fi
g=$(grep -a -c '^rofs: .* FAIL ' "$LOG" || true)
ck "$(grep -a -q '^rofs: DONE fail=0' "$LOG" && echo 1 || echo 0)" "guest: rofs: DONE fail=0 (guest FAIL lines: $g)"
while read -r f at mt ct sz sum; do
	read -r f2 at2 mt2 ct2 sz2 sum2 < <(grep "^$f " "$W/after.txt")
	case $f in
	write.bin|mshared.bin|coh.bin)
		ck "$([ "$sum2" != "$sum" ] && [ "$mt2" != "$mt" ] && echo 1 || echo 0)" "$f changed on the host (content and mtime)" ;;
	*)
		ck "$([ "$sum2" = "$sum" ] && echo 1 || echo 0)" "$f content unchanged"
		ck "$([ "$mt2" = "$mt" ] && echo 1 || echo 0)" "$f mtime unchanged ($mt -> $mt2)"
		# ctime catches every host metadata write (utimensat, chmod, xattrs). atime is not checked: the host
		# itself updates it on reads unless the scratch fs is mounted noatime (tmpfs is relatime).
		ck "$([ "$ct2" = "$ct" ] && echo 1 || echo 0)" "$f ctime unchanged ($ct -> $ct2; atime $at -> $at2)" ;;
	esac
done < "$W/before.txt"
ck "$(cmp -s <(head -c 8196 "$W/root/t/write.bin" | tail -c 4) <(printf WXYZ) && echo 1 || echo 0)" "write.bin holds WXYZ at 8192"
ck "$(python3 -I -B -c 'import sys; d=open(sys.argv[1],"rb").read(); sys.exit(0 if all(d[o+1]==ord("A")^0x5a for o in range(0,len(d),4096)) else 1)' \
    "$W/root/t/mshared.bin" && echo 1 || echo 0)" "mshared.bin holds the MAP_SHARED stores"
ck "$(python3 -I -B -c 'import sys; d=open(sys.argv[1],"rb").read()
ok = len(d) == 70001 and d[:5] == b"BBBBA" and d[4096:4099] == b"CDA" and d[65536:70000] == bytes(4464) and d[70000:] == b"E"
sys.exit(0 if ok else 1)' "$W/root/t/coh.bin" && echo 1 || echo 0)" "coh.bin holds the write()s, the store and the hole"
if [ "${NODSL:-0}" = 1 ]; then
	ck "$([ ! -e "$W/dsl/w.txt" ] && echo 1 || echo 0)" "no export 2: nothing written to the dslocal dir"
else
	ck "$([ "$(cat "$W/dsl/w.txt" 2>/dev/null)" = od ] && echo 1 || echo 0)" "dslocal: w.txt written to host export 2"
	# the apfs-typed dslocal mount's files are DAX-eligible (the kext checks the VFS name, not f_fstypename)
	if grep -a -q "xnu-um dax: window" "$LOG"; then
		ck "$(sed -n '/rofs: dslocal info mmap begin/,/rofs: dslocal info mmap end/p' "$LOG" | grep -a -q 'xnu-um dax: vnode .* size 8 ' \
		    && echo 1 || echo 0)" "dslocal: an export-2 mmap is served by the DAX pager"
	fi
fi
# the guest's vnode sharing across / and Data matches what the kext said at the Data mount
dsx=0; grep -a -q "mounted export 1 .*host tree's other mounts" "$LOG" && dsx=1
ck "$(grep -a -q "^rofs: datashare info shared=$dsx " "$LOG" && echo 1 || echo 0)" \
    "datashare: one vnode across / and Data iff the kext shares the tree (expected shared=$dsx)"
ck "$([ "$(cat "$W/root/t/ds3.txt" 2>/dev/null)" = ds1 ] && [ ! -e "$W/root/t/ds1.txt" ] && [ ! -e "$W/root/t/ds2.txt" ] \
    && echo 1 || echo 0)" "datashare: ds1 renamed to ds3 and ds2 unlinked on the host"
echo "guest_rofs: $checks checks, $fails failures (log $LOG, scratch $W)"
[ "$fails" = 0 ]
