#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile-check the xnu-um display/GPU kernel drivers for x86_64 with the flags of the xnu-build agent's XNU
# objects (xnu/build/um-cc.py, UM-COMPONENT: kext = built like an out-of-tree kext against Kernel.framework).
# Fails if any warning or error points into drivers/UMDisplay or drivers/UMGPU sources (vendored IOGraphics and
# XNU headers are exempt). Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k -w /k/xnu-um \
#       xnu-um-xnubuild:latest drivers/UMDisplay/build-check.sh
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:-$(dirname "$R")/scratch/gpu/kobj}   # on disk next to the repo (AGENTS.md: /tmp is RAM)
mkdir -p "$OUT"
SRCS="drivers/UMDisplay/UMFramebuffer.cpp drivers/UMDisplay/umdisplay_personalities.cpp drivers/UMDisplay/umdisplay_startup.c
      drivers/UMGPU/UMGPU.cpp drivers/UMGPU/umgpu_personalities.cpp drivers/UMGPU/umgpu_startup.c"
rc=0
for s in $SRCS; do
	o="$OUT/$(basename "${s%.*}").o"
	log="$OUT/$(basename "${s%.*}").log"
	UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$R/$s" "$o" \
		-isystem "$R/drivers/UMDisplay/third_party/IOGraphics/include" -isystem "$R/drivers/UMGPU/third_party/IOSurface" > "$log" 2>&1
	st=$?
	own=$(grep -E "^$R/drivers/(UMDisplay/[^/:]+|UMGPU/[^/:]+|UMGPU/user/[^/:]+):[0-9]+:[0-9]+: (warning|error)" "$log" | wc -l)
	if [ $st -ne 0 ] || [ "$own" -ne 0 ]; then
		echo "FAIL $s (exit $st, $own diagnostics in our code):"; grep -E "(warning|error)" "$log" | grep "$R/drivers" | head -20
		rc=1
	else
		echo "ok   $s -> $o ($(stat -c %s "$o") bytes, $(grep -c warning "$log") header warnings)"
	fi
done

# Second pass: Debian clang-19 (stock LLVM, not the xnu-build toolchain) with the kext flags, -target
# x86_64-apple-macos26.0, against the same exported Kernel.framework headers. Skip with SKIP_CLANG19=1.
# Stock clang lacks Apple's kalloc_type builtins that IOLib.h/kalloc.h use for typed operator new; they are
# stubbed below, so these objects are a portability/diagnostics check only -- link the um-cc (clang-24) objects.
CLANG19=${CLANG19:-clang-19}
if [ "${SKIP_CLANG19:-0}" != 1 ] && command -v "$CLANG19" > /dev/null; then
	KF="$R/xnu/out/x86_64/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A"
	for s in $SRCS; do
		case $s in *.cpp) ;; *) continue ;; esac   # the STARTUP hooks are osfmk-internal C (um-cc pass only)
		o="$OUT/$(basename "${s%.*}").clang19.o"
		log="$OUT/$(basename "${s%.*}").clang19.log"
		"$CLANG19" -x c++ -target x86_64-apple-macos26.0 -std=gnu++2b -fsized-deallocation -fapple-kext -mkernel \
			-static -nostdlibinc -fno-builtin -fno-common -msoft-float -fno-exceptions -fno-rtti -O2 \
			-Wall -Wextra -Wno-unused-parameter -Wno-c99-designator -Wno-reorder-init-list \
			-Wno-missing-designated-field-initializers -DKERNEL=1 -DKERNEL_PRIVATE=1 -DAPPLE -D__MACHO__=1 -DXNU_UM=1 \
			'-D__builtin_xnu_type_signature(...)=""' '-D__builtin_xnu_type_summary(...)=0U' \
			'-D__builtin_xnu_types_compatible(...)=1' \
			-Wno-framework-include-private-from-public -I "$(dirname "$(find "$R/xnu/machine/um/x86_64" -name um_proc_reg.h)")" \
			-I "$R/drivers/UMDisplay/third_party/IOGraphics/include" -I "$KF/PrivateHeaders" -I "$KF/Headers" \
			-idirafter "$R/xnu/out/x86_64/fakeroot/usr/include" -I "$R/include" -I "$(dirname "$R/$s")" \
			-c "$R/$s" -o "$o" > "$log" 2>&1
		st=$?
		own=$(grep -E "^$R/drivers/(UMDisplay/[^/:]+|UMGPU/[^/:]+|UMGPU/user/[^/:]+):[0-9]+:[0-9]+: (warning|error)" "$log" | wc -l)
		if [ $st -ne 0 ] || [ "$own" -ne 0 ]; then
			echo "FAIL clang-19 $s (exit $st, $own diagnostics in our code):"; grep -E "(warning|error)" "$log" | grep "$R/drivers" | head -20
			rc=1
		else
			echo "ok   clang-19 $s -> $o ($(stat -c %s "$o") bytes, $(grep -c warning "$log") header warnings)"
		fi
	done
fi
exit $rc
