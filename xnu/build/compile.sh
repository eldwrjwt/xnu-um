#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Kernel SDK fakeroot + installhdrs + XNU's own makefiles for all objects of the um configuration.
# The XNU makefiles also try their normal static-kernel link at the end; that link is not our product
# (xnu/build/link.sh makes the um dylib) and may fail without affecting the result.
set -euo pipefail
. "$(dirname "$0")/env.sh"
mkdir -p "$LOGS" "$OUT"

# 0. generated machine/um sources must equal their generator's output (25 Dec: two k122u lines had been added to
#    x86_64/um_machine_routines.c by hand only, so regenerating would have dropped them). Change the generator, then
#    regenerate; never edit the generated file.
if [ "$UM_ARCH" = x86_64 ]; then
	gen_out="$OUT/.um-gen-machine-routines.c"
	python3 -I "$X/machine/um/tools/gen-machine-routines.py" "$X/src" "$gen_out"
	if ! cmp -s "$gen_out" "$X/machine/um/x86_64/um_machine_routines.c"; then
		echo "compile: machine/um/x86_64/um_machine_routines.c differs from tools/gen-machine-routines.py output:" >&2
		diff "$gen_out" "$X/machine/um/x86_64/um_machine_routines.c" >&2 || true
		exit 1
	fi
	gen_out="$OUT/.um-gen-trap.c"
	python3 -I "$X/machine/um/tools/gen-trap.py" "$X/src" "$gen_out"
	if ! cmp -s "$gen_out" "$X/machine/um/x86_64/um_w_trap.c"; then
		echo "compile: machine/um/x86_64/um_w_trap.c differs from tools/gen-trap.py output:" >&2
		diff "$gen_out" "$X/machine/um/x86_64/um_w_trap.c" >&2 || true
		exit 1
	fi
	echo "[compile] generated sources match their generators (um_machine_routines.c, um_w_trap.c)"
fi

# 1. fakeroot: non-xnu kernel SDK parts (availability.pl, libplatform + libdispatch os/ headers, TargetConditionals.h)
#    copied once from the UniXNU build tree, then xnu's own headers installed for this arch.
if [ ! -f "$FAKEROOT/.um-base" ]; then
	rm -rf "$FAKEROOT"; mkdir -p "$FAKEROOT"
	cp -R "$UNIXNU_FAKEROOT/." "$FAKEROOT/"
	rm -f "$FAKEROOT"/.xnu-*-headers
	# arm64e-only archives are useless for x86_64 (and the link is ours)
	[ "$UM_ARCH" = x86_64 ] && rm -f "$FAKEROOT/usr/local/lib/kernel/libcc_kext.a" "$FAKEROOT/usr/local/lib/kernel/libcc_kext.target" \
		"$FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a"
	touch "$FAKEROOT/.um-base"
fi

HOST_ARGS=(TIGHTBEAMC=tightbeamc-not-supported BUILD_DSYM=0
	MEMORY_SIZE="$(( $(getconf _PHYS_PAGES) * $(getconf PAGE_SIZE) ))"
	SYSCTL_HW_PHYSICALCPU="$(nproc)" SYSCTL_HW_LOGICALCPU="$(nproc)")
COMMON=(SDKROOT=macosx ARCH_CONFIGS=$XNU_ARCH_CONFIG KERNEL_CONFIGS=$UM_KERNEL_CONFIG
	RC_DARWIN_KERNEL_VERSION="$UM_DARWIN_VERSION" RC_ProjectSourceVersion="$UM_XNU_VERSION"
	"${HOST_ARGS[@]}")
[ "$UM_ARCH" = arm64 ] && COMMON+=(MACHINE_CONFIGS=$UM_ARM64_MACHINE_CONFIG)

# re-install when a patch changed since the last installhdrs: kext-style um code (drivers/UMPthread, um-cc.py
# `UM-COMPONENT: kext`) compiles against these exported headers
hdrs_stale=0
[ -f "$FAKEROOT/.um-headers" ] && [ -n "$(find "$X/patches" -newer "$FAKEROOT/.um-headers" -type f | head -1)" ] && hdrs_stale=1
if [ ! -f "$FAKEROOT/.um-headers" ] || [ "$hdrs_stale" = 1 ] || [ "${UM_FORCE_HDRS:-0}" = 1 ]; then
	echo "[compile] installhdrs -> $FAKEROOT (log: $LOGS/$UM_ARCH-installhdrs.log)"
	make -C "$SRC" installhdrs "${COMMON[@]}" MAKEJOBS=-j"$JOBS" \
		OBJROOT="$OUT/hdrobj" SYMROOT="$OUT/hdrsym" DSTROOT="$FAKEROOT" > "$LOGS/$UM_ARCH-installhdrs.log" 2>&1 \
		|| { tail -40 "$LOGS/$UM_ARCH-installhdrs.log"; exit 1; }
	touch "$FAKEROOT/.um-headers"
fi
# the exported i386/proc_reg.h includes <um_proc_reg.h> (patches/um/x86-proc-reg-paravirt.patch): install the machine
# layer's header next to it so kext-style KPI consumers (e.g. drivers/UMHostFS build.sh x86_64-kpi) resolve it.
# Copied on every run (cheap), so it tracks edits to the machine-layer header. [xnu-machine, coordinator-approved]
if [ "$UM_ARCH" = x86_64 ]; then
	for d in Headers PrivateHeaders; do
		install -m 0644 "$X/machine/um/x86_64/um_proc_reg.h" \
			"$FAKEROOT/System/Library/Frameworks/Kernel.framework/Versions/A/$d/um_proc_reg.h"
	done
fi

# 1b. libfirehose_kernel (libdispatch src/firehose/firehose_buffer.c), as UniXNU scripts/build-firehose.sh does on Linux
LIBDISPATCH=${LIBDISPATCH:-$K/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/libdispatch-work}
FH=$OUT/firehose
if [ ! -f "$FH/firehose_buffer.o" ]; then
	mkdir -p "$FH" "$FAKEROOT/usr/local/lib/kernel" "$FAKEROOT/usr/local/include/kernel/os"
	ARCHF=(-arch x86_64 -mmacosx-version-min="$UM_MACOS_VERSION")
	[ "$UM_ARCH" = arm64 ] && ARCHF=(-arch arm64e)
	"$CLT/bin/clang" "${ARCHF[@]}" -std=gnu11 -Os -g -mkernel -nostdinc -Wno-packed \
		-DKERNEL=1 -DDISPATCH_USE_DTRACE=0 -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 \
		-I"$LIBDISPATCH" -I"$FAKEROOT/System/Library/Frameworks/Kernel.framework/PrivateHeaders" \
		-I"$FAKEROOT/System/Library/Frameworks/Kernel.framework/Headers" \
		-I"$FAKEROOT/usr/local/include/os" -I"$FAKEROOT/usr/local/include/firehose" \
		-I"$FAKEROOT/usr/include" -I"$FAKEROOT/usr/local/include" -I"$SRC/EXTERNAL_HEADERS" \
		-c "$LIBDISPATCH/src/firehose/firehose_buffer.c" -o "$FH/firehose_buffer.o" > "$LOGS/$UM_ARCH-firehose.log" 2>&1 \
		|| { tail -30 "$LOGS/$UM_ARCH-firehose.log"; exit 1; }
	rm -f "$FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a"
	"$CLT/bin/libtool" -static -o "$FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a" "$FH/firehose_buffer.o"
	unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
		-o "$FAKEROOT/usr/local/include/kernel/os/firehose_buffer_private.h" "$LIBDISPATCH/os/firehose_buffer_private.h" || [ $? -eq 1 ]
	echo "[compile] libfirehose_kernel.a built"
fi

# 2. objects
EXTRA_CFLAGS="-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers \
-Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-unknown-warning-option -Wno-unsafe-buffer-usage -Wno-shadow-header -Wno-missing-include-dirs ${UM_EXTRA_CFLAGS:-}"
[ "${UM_NO_XNU_BUILTINS:-0}" = 1 ] && EXTRA_CFLAGS="$EXTRA_CFLAGS -include $X/config/clang-no-xnu-builtins.h"
# machine-layer headers that patched XNU headers include under XNU_UM (patches/um/x86-proc-reg-paravirt.patch)
UM_MD_INC=
[ "$UM_ARCH" = x86_64 ] && UM_MD_INC="-I$X/machine/um/x86_64"
echo "[compile] make ${XNU_BUILD_TARGET:-build} ($UM_ARCH) log: $LOGS/$UM_ARCH-kernel.log"
set +e
make -C "$SRC" "${XNU_BUILD_TARGET:-build}" "${COMMON[@]}" \
	BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j"$JOBS" ${UM_MAKE_ARGS:-} \
	CFLAGS_EXTRA="$EXTRA_CFLAGS" RC_NONARCH_CFLAGS="-DXNU_UM=1 $UM_MD_INC ${UM_RC_NONARCH_CFLAGS:-}" \
	OBJROOT="$OBJROOT" SYMROOT="$SYMROOT" DSTROOT="$DSTROOT" > "$LOGS/$UM_ARCH-kernel.log" 2>&1
rc=$?
set -e
echo "[compile] make exit $rc"
grep -E "error:|Error [0-9]|\*\*\*" "$LOGS/$UM_ARCH-kernel.log" | grep -v "warning" | head -40 > "$LOGS/$UM_ARCH-kernel.errors" || true
B=$OBJROOT/$XNU_OBJDIR
n=0; for c in osfmk bsd libkern iokit pexpert libsa security san; do
	f=$B/$c/$UM_KERNEL_CONFIG/$c.filelist
	if [ -f "$f" ]; then echo "[compile] $c: $(wc -l < "$f") objects"; n=$((n+1)); else echo "[compile] $c: MISSING filelist"; fi
done
[ $n = 8 ] || { echo "[compile] incomplete; first errors:"; cat "$LOGS/$UM_ARCH-kernel.errors"; exit 1; }
# content of the machine headers every XNU object was just built with (link.sh refuses to mix in an edited one)
if [ "$UM_ARCH" = x86_64 ]; then (cd "$X/machine/um/x86_64" && sha256sum um_proc_reg.h) > "$B/um-md-headers.sha256"; fi
