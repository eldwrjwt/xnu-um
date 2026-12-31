#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh: build UMIOMFB.kext (x86_64 MH_KEXT_BUNDLE) and run its host tests. Compile only: no load.
# Run inside xnu-um-xnubuild (as drivers/UMDisplay/build-kexts.sh), with OUT= the output folder. The tree
# (um-cc.py, the XNU objdir, host/dev/display/png.c, tests/gpu, umld-kextlink) is only read; everything is
# written under OUT.
#   1. um-cc.py (UM-COMPONENT: kext) on the nine sources; a warning in our sources fails (header warnings do not)
#   2. cctools ld -kext, Info.plist as __TEXT,__info_plist; otool -hv must say KEXTBUNDLE
#   3. nm -u: every import must be a kernel KPI name (no family kext: UMIOMFB subclasses IOService/IOUserClient only)
#   4. umld-kextlink --kernel KERNEL --kext-dir OUT org.xnu-um.UMIOMFB (KERNEL: env UMIOMFB_KERNEL)
#   5. host tests: umiomfb_calls_test; umiomfb_scanout_test + check_png.py on its PNG; umiomfb_mode_test;
#      umiomfb_kind_test; umiomfb_half_test (the RGhA table and conversion)
#   6. llvm-objdump -d: no xmm/ymm/zmm register in umiomfb_half.o (counts for every object are printed)
# Exit 0 only if every step passed.
set -u
R=$(cd "$(dirname "$0")/../../.." && pwd)
T=$R O=${OUT:?OUT= the output folder}
KERNEL=${UMIOMFB_KERNEL:-$R/xnu/out/xnu-um.kernel}
OBJDIR=$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64
LD=/opt/unixnu-linux/CommandLineTools/usr/bin/ld
NM=/opt/unixnu-linux/CommandLineTools/usr/bin/nm
OTOOL=/opt/unixnu-linux/CommandLineTools/usr/bin/otool
D=$T/drivers/UMDisplay/iomfb
B=$O/UMIOMFB.kext
rc=0
mkdir -p "$O/obj" "$B/Contents/MacOS" "$O/host"
echo "== kext compile"
objs=() cfail=0
for s in UMMobileFramebuffer.cpp umiomfb_surface.cpp umiomfb_calls.c umiomfb_mode.c umiomfb_swap.c umiomfb_kind.c \
	umiomfb_scanout.c umiomfb_half.c umiomfb_notice.c umiomfb_kext.c; do
	o=$O/obj/${s%.*}.o
	if ! UM_CC_FORCE=1 timeout 600 python3 -I "$R/xnu/build/um-cc.py" "$OBJDIR" "$D/$s" "$o" > "${o%.o}.log" 2>&1 ||
	   grep -qE "^$D/[^:]+:[0-9]+:[0-9]+: (warning|error)" "${o%.o}.log"; then
		echo "FAIL compile $s"; grep -E "^$D/[^:]+:[0-9]+:[0-9]+: (warning|error)" "${o%.o}.log" | head -40
		grep -qE "^$D/[^:]+:[0-9]+:[0-9]+: (warning|error)" "${o%.o}.log" || tail -n 5 "${o%.o}.log"
		cfail=1; continue
	fi
	echo "ok   $s ($(stat -c %s "$o") bytes)"
	objs+=("$o")
done
[ "$cfail" = 0 ] || exit 10   # every source is compiled first, so one run shows all of our warnings
echo "== kext link"
cp "$D/kext/Info.plist" "$B/Contents/Info.plist"
if ! timeout 300 "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 \
	-sectcreate __TEXT __info_plist "$B/Contents/Info.plist" \
	-o "$B/Contents/MacOS/UMIOMFB" "${objs[@]}" > "$O/obj/ld.log" 2>&1; then
	echo "FAIL link"; grep -v 'directory not found' "$O/obj/ld.log" | head -20; exit 20
fi
ft=$("$OTOOL" -hv "$B/Contents/MacOS/UMIOMFB" | awk 'NR==4 {print $5}')
echo "filetype $ft, $(stat -c %s "$B/Contents/MacOS/UMIOMFB") bytes"
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL filetype $ft, want KEXTBUNDLE"; exit 21; }
"$NM" "$B/Contents/MacOS/UMIOMFB" | grep -q ' _kmod_info$' || { echo "FAIL no _kmod_info"; exit 22; }
"$NM" -u "$B/Contents/MacOS/UMIOMFB" | sort -u > "$O/obj/undefined.txt"
if grep -q '^___cxa_atexit$' "$O/obj/undefined.txt"; then echo "FAIL imports ___cxa_atexit"; exit 23; fi
# classes UMIOMFB may import from: IOService/IOUserClient/OS* (kernel), C runtime and KPI names; nothing of a family
grep -vE '^(__Z|_IO|_OS|_kern_|_kmod|_ml_|_bzero|___bzero|_bcopy|_memcpy|_memmove|_memset|_mem|_str|_snprintf|_printf|_panic|_lck_|_thread_|_proc_|_clock_|_absolutetime|_nanoseconds|_assert|_os_|_kalloc|_kfree|_gIO|_kOSBoolean|___cxa_pure_virtual|___stack_chk|_PE_parse_boot_argn|_vm_|_copy|_current_task|_task_|_atomic|_mach_absolute_time$|_mach_continuous_time$)' \
	"$O/obj/undefined.txt" > "$O/obj/unclassified.txt"
grep -E '^__Z.*(IOFramebuffer|IOAccel|IOHID|IOPCI)' "$O/obj/undefined.txt" > "$O/obj/family.txt"
grep -E '^__ZN?K?[0-9]+IOSurface' "$O/obj/undefined.txt" > "$O/obj/iosurface.txt"   # 26's IOSurface.kext, a library
echo "undefined $(wc -l < "$O/obj/undefined.txt"), unclassified $(wc -l < "$O/obj/unclassified.txt"), family $(wc -l < "$O/obj/family.txt"), IOSurface $(wc -l < "$O/obj/iosurface.txt")"
cat "$O/obj/iosurface.txt"
[ -s "$O/obj/unclassified.txt" ] && { cat "$O/obj/unclassified.txt"; rc=24; }
[ -s "$O/obj/family.txt" ] && { cat "$O/obj/family.txt"; rc=25; }
echo "== kextlink against $(basename "$KERNEL")"
ldd --version 2>&1 | head -1
# 26's collections give IOSurface.kext (UMIOMFB_KC: the folder of Boot- and SystemKernelExtensions.kc)
KCA=()
[ -n "${UMIOMFB_KC:-}" ] && KCA=(--kc-boot "$UMIOMFB_KC/BootKernelExtensions.kc" --kc "$UMIOMFB_KC/SystemKernelExtensions.kc")
if timeout 300 "$R/host/build/x86_64/umld-kextlink" --kernel "$KERNEL" "${KCA[@]}" --kext-dir "$O" org.xnu-um.UMIOMFB > "$O/kextlink.txt" 2>&1; then
	echo "kextlink rc 0"
else
	echo "kextlink rc $? (FAIL)"; rc=30
fi
grep -E "UMIOMFB|unresolved|error" "$O/kextlink.txt" | head -20
grep -q "org.xnu-um.UMIOMFB 1.0.0: linked .*unresolved 0" "$O/kextlink.txt" || { echo "FAIL: not linked with 0 unresolved"; rc=31; }
echo "== host tests"
HCC=$(command -v cc || command -v gcc || echo /opt/xnu-um-llvm/bin/clang-24)
echo "host cc $HCC"
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_calls_test.c" "$D/umiomfb_calls.c" \
	-o "$O/host/umiomfb_calls_test" || { echo "FAIL compile calls test"; exit 40; }
timeout 60 "$O/host/umiomfb_calls_test" || { echo "FAIL calls test"; rc=41; }
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_scanout_test.c" "$D/umiomfb_scanout.c" \
	"$R/host/dev/display/png.c" -o "$O/host/umiomfb_scanout_test" || { echo "FAIL compile scanout test"; exit 42; }
timeout 60 "$O/host/umiomfb_scanout_test" "$O/host/scanout.png" || { echo "FAIL scanout test"; rc=43; }
timeout 60 python3 -I "$R/tests/gpu/check_png.py" "$O/host/scanout.png" 40 30 || { echo "FAIL check_png"; rc=44; }
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_mode_test.c" "$D/umiomfb_mode.c" 	"$D/umiomfb_swap.c" -o "$O/host/umiomfb_mode_test" || { echo "FAIL compile mode test"; exit 45; }
timeout 60 "$O/host/umiomfb_mode_test" || { echo "FAIL mode test"; rc=46; }
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_kind_test.c" "$D/umiomfb_kind.c" \
	"$D/umiomfb_scanout.c" -o "$O/host/umiomfb_kind_test" || { echo "FAIL compile kind test"; exit 47; }
timeout 60 "$O/host/umiomfb_kind_test" || { echo "FAIL kind test"; rc=48; }
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_half_test.c" "$D/umiomfb_half.c" \
	-lm -o "$O/host/umiomfb_half_test" || { echo "FAIL compile half test"; exit 49; }
timeout 60 "$O/host/umiomfb_half_test" || { echo "FAIL half test"; rc=50; }
timeout 300 "$HCC" -std=c11 -Wall -Wextra -Werror -I"$D" "$T/tests/gpu/umiomfb_notice_test.c" "$D/umiomfb_notice.c" \
	-o "$O/host/umiomfb_notice_test" || { echo "FAIL compile notice test"; exit 52; }
timeout 60 "$O/host/umiomfb_notice_test" || { echo "FAIL notice test"; rc=53; }
echo "== vector registers in the kext's code (none in the conversion)"
# llvm-objdump -d: otool -tv prints no code for these objects (their __text has no segment name in the object)
OD=$(command -v llvm-objdump || echo /usr/bin/llvm-objdump)
for o in "$O"/obj/*.o; do
	d=$("$OD" -d --no-show-raw-insn "$o" 2> /dev/null)
	echo "$(basename "$o"): $(echo "$d" | grep -cE '^ +[0-9a-f]+:') instructions, $(echo "$d" | grep -cE '%[xyz]mm[0-9]') naming xmm/ymm/zmm"
done
d=$("$OD" -d --no-show-raw-insn "$O/obj/umiomfb_half.o" 2> /dev/null)
ni=$(echo "$d" | grep -cE '^ +[0-9a-f]+:')
n=$(echo "$d" | grep -cE '%[xyz]mm[0-9]')
[ "$ni" -gt 0 ] && [ "$n" = 0 ] || { echo "FAIL umiomfb_half.o: $ni instructions, $n naming vector registers"; rc=51; }
echo "== done rc $rc"
exit $rc
