#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build-kext.sh: builds reims-vgpu's ReimsGraphics.kext, x86_64, INSIDE the image xnu-um-xnubuild (build.sh starts
# it, no network), as upstream's guest/kext/Makefile does with LINK=plain AGDC=0 PAT=0 DOORBELL_PAGES=0 (patches/kext),
# with this repository's toolchain in place of Xcode's and these headers in place of the macOS SDK's:
#   XNU's exported Kernel.framework (xnu/out/x86_64/fakeroot, from the kernel build), the Apple open-source headers
#   of headers.sha256 (IOPCIFamily, IOHIDFamily's IOHIDSystem), and drivers/UMDisplay/third_party's IOHIDFamily and
#   IOGraphics headers.
# Mounts: /w/src the patched upstream source and /h the headers (read-only), /r this repository (read-only), /o the
# output folder; /fake (read-only, optional) another kernel build's fakeroot, taken instead of /r's. Optional link
# check: /kc (BootKernelExtensions.kc and SystemKernelExtensions.kc of the macOS root) and /kern/xnu-um.kernel,
# read-only, with host/build/x86_64/umld-kextlink built.
# Output: /o/kext/ReimsGraphics.kext. The checks: a KEXTBUNDLE with _kmod_info, no ___cxa_atexit import, no import of
# AppleGraphicsDeviceControl, IOAcceleratorFamily2, RgfxGate or Graft, no privileged instruction.
# AGDC=1 [0]: as the Makefile's AGDC=1, the device control (RgfxDeviceControl) goes in, an AppleGraphicsDeviceControl,
# whose base class the loader binds in the System collection's com.apple.AppleGraphicsDeviceControl, as it binds
# IOGraphicsFamily's: its personality and that library stay in the Info.plist, and its imports are allowed. Still a
# plain link, without Graft and RgfxGate. It gives WindowServer a display pipe only where WindowServer loads the bundle.
set -u
AGDC=${AGDC:-0}
case $AGDC in 0 | 1) ;; *) echo "build-kext.sh: AGDC is 0 or 1"; exit 2 ;; esac
P=/w/src/guest/kext
O=/o/kext
R=/r
CC=/opt/xnu-um-llvm/bin/clang-24
CLT=/opt/unixnu-linux/CommandLineTools/usr/bin
FAKE=$R/xnu/out/x86_64/fakeroot
[ ! -d /fake ] || FAKE=/fake
KF=$FAKE/System/Library/Frameworks/Kernel.framework/Versions/A/Headers
TP=$R/drivers/UMDisplay/third_party
KEXT=$O/ReimsGraphics.kext
BIN=$KEXT/Contents/MacOS/ReimsGraphics
[ -d "$KF" ] || { echo "build-kext.sh: no $KF: build the kernel first (QUICKSTART.md, section 3)"; exit 2; }
[ -f /h/IOKit/pci/IOPCIDevice.h ] || { echo "build-kext.sh: no headers in /h"; exit 2; }
[ ! -e "$KEXT" ] || { echo "build-kext.sh: $KEXT exists: use a new OUT"; exit 2; }
mkdir -p "$O/obj" "$KEXT/Contents/MacOS"
echo "== tools"
$CC --version | head -n 1
$CLT/ld -v 2>&1 | head -n 2
# The Makefile's flags for LINK=plain PAT=0 DOORBELL_PAGES=0, and what this clang needs for a kext: no
# __cxa_atexit, no red zone, no stack protector.
FLAGS="--target=x86_64-apple-macos11.0 -mkernel -nostdlib -fno-builtin -fno-stack-protector -mno-red-zone
 -nostdinc -I$P/src/shim -isystem $KF -isystem /h -isystem $TP/IOHIDFamily/include -isystem $TP/IOGraphics/include
 -idirafter $FAKE/usr/include -I/w/src/crates/reims-vgpu-graphics/include
 -DKERNEL -DBUNDLE_VERSION=\"1.0.0\" -DRGFX_PLAIN_LINK=1 -DRGFX_NO_GATE=1 -DRGFX_NO_PAT=1 -DRGFX_NO_DOORBELL_PAGES=1
 -Os -Wall -Wextra -Wshadow-all -Werror -Wno-unused-parameter -Wno-deprecated-declarations"
CXXFLAGS="$FLAGS --driver-mode=g++ -std=c++17 -fapple-kext -fno-rtti -fno-exceptions
 -fno-register-global-dtors-with-atexit -fno-use-cxa-atexit -mllvm -disable-atexit-based-global-dtor-lowering"
CFLAGS="$FLAGS -std=c11"
echo "== compile"
# The Makefile's objects for x86_64, in its order: RgfxDeviceControl with AGDC=1 only
agdc_obj=
[ "$AGDC" = 0 ] || agdc_obj=RgfxDeviceControl
objs=() cfail=0
# shellcheck disable=SC2086
for s in ReimsGraphics RgfxVtService RgfxAccelerator $agdc_obj ReimsGraphicsPointer RgfxPat RgfxPointerDevice \
	RgfxPointerReporting RgfxPointerScroll RgfxTrackpadDevice RgfxAcceleratorUserClient RgfxDisplayPipeUserClient \
	kmod_info RgfxAcceleratorContexts RgfxAcceleratorUserClientContexts RgfxAcceleratorUserClientWindow \
	RgfxAcceleratorLocks RgfxSharedTextures RgfxGLUserClients; do
	o=$O/obj/$s.o
	if [ "$s" = kmod_info ]; then
		# shellcheck disable=SC2086
		timeout 300 $CC $CFLAGS -c "$P/src/$s.c" -o "$o" > "$O/obj/$s.log" 2>&1; r=$?
	else
		extra=""
		[ "$s" = RgfxPointerReporting ] && extra=-fno-access-control   # as the Makefile
		# shellcheck disable=SC2086
		timeout 900 $CC $CXXFLAGS $extra -c "$P/src/$s.cpp" -o "$o" > "$O/obj/$s.log" 2>&1; r=$?
	fi
	if [ $r != 0 ]; then
		echo "FAIL compile $s (rc $r)"; grep -E "(error|warning):" "$O/obj/$s.log" | head -n 25; cfail=1; continue
	fi
	echo "ok   $s"
	objs+=("$o")
done
[ "$cfail" = 0 ] || exit 10
echo "== link"
python3 -I "$P/tools/plain-plist.py" "$P/src/Info.plist" "$KEXT/Contents/Info.plist" 1.0.0 "$AGDC" || exit 11
"$CLT/ld" -kext -arch x86_64 -platform_version macos 11.0 26.0 -o "$BIN" "${objs[@]}" > "$O/obj/ld.log" 2>&1 ||
	{ echo "FAIL link"; grep -v 'directory not found' "$O/obj/ld.log" | head -n 20; exit 12; }
rc=0
ft=$("$CLT/otool" -hv "$BIN" | awk 'NR==4 {print $5}')
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL filetype $ft"; exit 13; }
"$CLT/nm" "$BIN" | grep -q ' _kmod_info$' || { echo "FAIL no _kmod_info"; exit 14; }
"$CLT/nm" -u "$BIN" | sort -u > "$O/obj/undefined.txt"
grep -q '^___cxa_atexit$' "$O/obj/undefined.txt" && { echo "FAIL imports ___cxa_atexit"; rc=15; }
forbidden='IOAccelerator2|IOGraphicsAccelerator2|IOAccelShared2|RgfxGate|Graft'
[ "$AGDC" = 1 ] || forbidden="AppleGraphicsDeviceControl|$forbidden"
grep -E "$forbidden" "$O/obj/undefined.txt" > "$O/obj/forbidden.txt"
[ -s "$O/obj/forbidden.txt" ] && { echo "FAIL imports of $forbidden:"; head "$O/obj/forbidden.txt"; rc=16; }
if [ "$AGDC" = 1 ]; then
	# The device control's base class, bound in the System collection: its metaclass is imported.
	grep -qE '^__ZN26AppleGraphicsDeviceControl10gMetaClassE$' "$O/obj/undefined.txt" ||
		{ echo "FAIL AGDC=1: no import of AppleGraphicsDeviceControl's metaclass"; rc=19; }
	grep -q '<key>RgfxDeviceControl</key>' "$KEXT/Contents/Info.plist" ||
		{ echo "FAIL AGDC=1: no RgfxDeviceControl personality"; rc=19; }
fi
echo "AGDC=$AGDC"
llvm-objdump -d --no-show-raw-insn "$BIN" > "$O/obj/dis.txt" 2>&1 || { echo "FAIL disassembly"; rc=17; }
grep -E "[[:space:]](rdmsr|wrmsr|wbinvd|invd)([[:space:]]|$)|[[:space:]]mov[lq]?[[:space:]].*%cr[0-9]" "$O/obj/dis.txt" \
	> "$O/obj/priv.txt"
[ -s "$O/obj/priv.txt" ] && { echo "FAIL privileged instructions:"; head "$O/obj/priv.txt"; rc=18; }
echo "filetype $ft, $(stat -c %s "$BIN") bytes, $(wc -l < "$O/obj/undefined.txt") imports, 0 privileged instructions"
sha256sum "$BIN" "$KEXT/Contents/Info.plist"
if [ -d /kc ]; then
	echo "== link check against /kern/xnu-um.kernel and /kc"
	"$R/host/build/x86_64/umld-kextlink" -v --kernel /kern/xnu-um.kernel --kc-boot /kc/BootKernelExtensions.kc \
		--kc /kc/SystemKernelExtensions.kc --kext-dir "$O" ai.aneesiqbal.ReimsGraphics > "$O/kextlink.txt" 2>&1
	echo "umld-kextlink rc $?"
	grep -E "^kext ai.aneesiqbal" "$O/kextlink.txt"
	grep -qE "ai.aneesiqbal.ReimsGraphics 1.0.0: linked .*errors 0\), unresolved 0" "$O/kextlink.txt" ||
		{ echo "FAIL: not linked with 0 vtable errors and 0 unresolved (kextlink.txt)"; rc=20; }
fi
echo "== done rc $rc"
exit $rc
