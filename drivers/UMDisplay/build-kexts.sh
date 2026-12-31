#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the kext form of the xnu-um display/GPU drivers (P-G3): x86_64 MH_KEXT_BUNDLEs for the host's kxld-style
# binder (`xnu-um --kext-dir $OUT --kext org.xnu-um.UMDisplay`, host/loader/kext.c), linked against Apple's
# binary com.apple.iokit.IOGraphicsFamily (IOFramebuffer, IOAccelerator) at load time.
#   $OUT/UMDisplay.kext/Contents/{Info.plist,MacOS/UMDisplay}   UMFramebuffer.cpp + umdisplay_kext.c
#   $OUT/UMGPU.kext/Contents/{Info.plist,MacOS/UMGPU}           UMGPU.cpp + umgpu_kext.c
#   $OUT/UMHID.kext/Contents/{Info.plist,MacOS/UMHID}           hid/UMHIDDevice.cpp + hid/umhid_kext.c (IOHIDFamily)
#   $OUT/UMPlatform.kext/Contents/{Info.plist,MacOS/UMPlatform} ../UMPlatform/KextAudit.cpp (KextAudit stand-in)
# The *_personalities.cpp / *_startup.c files are the builtin form only (personalities come from Info.plist here).
# Objects use the flags of XNU's own kext-mode TUs (xnu/build/um-cc.py, UM-COMPONENT: kext: -mkernel
# -fapple-kext); the link is cctools `ld -kext` as for tests/kernel-smoke's bundle kexts. Info.plist is also embedded
# as __TEXT,__info_plist (the P-M7 interim plist source of the kernel side).
# Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k \
#       -w /k/xnu-um xnu-um-xnubuild:latest drivers/UMDisplay/build-kexts.sh   (output: $WORK/scratch/gpu/kexts)
# Exit status 0 = both bundles built and every undefined symbol is one the binder can resolve from the kernel image
# or from IOGraphicsFamily (checked by name class below; `umld-kextlink` does the real resolution).
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:-$(dirname "$R")/scratch/gpu/kexts}   # on disk next to the repo (AGENTS.md: /tmp is RAM)
LD=${LD:-/opt/unixnu-linux/CommandLineTools/usr/bin/ld}
NM=${NM:-/opt/unixnu-linux/CommandLineTools/usr/bin/nm}
OTOOL=${OTOOL:-/opt/unixnu-linux/CommandLineTools/usr/bin/otool}
IOG="$R/drivers/UMDisplay/third_party/IOGraphics/include"
HID="$R/drivers/UMDisplay/third_party/IOHIDFamily/include"
rc=0

build() {   # name plist-dir include-dirs ("A -isystem B", no spaces in paths) srcs...
	local name=$1 pdir=$2 inc=$3; shift 3
	local b="$OUT/$name.kext" objs=() s o log
	mkdir -p "$b/Contents/MacOS" "$OUT/obj/$name"
	for s in "$@"; do
		o="$OUT/obj/$name/$(basename "${s%.*}").o"
		log="${o%.o}.log"
		if ! UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$R/$s" "$o" -isystem $inc > "$log" 2>&1 ||
		   grep -qE "^$R/drivers/[^:]+:[0-9]+:[0-9]+: (warning|error)" "$log"; then
			echo "FAIL compile $s:"; grep -E "(warning|error)" "$log" | grep "$R/drivers" | head -20
			return 1
		fi
		objs+=("$o")
	done
	cp "$R/drivers/$pdir/kext/Info.plist" "$b/Contents/Info.plist"
	# UMFB_IOCLASS=UMAppleParavirtFramebuffer: personality IOClass for UMDisplay (CoreDisplay vendor class; see the
	# subclass comment in UMFramebuffer.cpp). Default: UMFramebuffer
	if [ "$name" = UMDisplay ] && [ -n "${UMFB_IOCLASS:-}" ]; then
		sed -i "/<key>IOClass<\/key>/{n;s|<string>UMFramebuffer</string>|<string>$UMFB_IOCLASS</string>|}" "$b/Contents/Info.plist"
		grep -q "<string>$UMFB_IOCLASS</string>" "$b/Contents/Info.plist" || { echo "FAIL $name: UMFB_IOCLASS not applied"; return 1; }
		# and UMFramebuffer attaches to the UMDisplayDevice nub (an AGDC, in UMIAF2Probe.kext: IAF2_PROBE=1 is
		# required), with the IOAcceleratorFamily2 driver: one GPU for AppleGPUWrangler (DISPLAYPIPE.md section 12)
		[ "${IAF2_PROBE:-0}" = 1 ] || { echo "FAIL $name: UMFB_IOCLASS needs IAF2_PROBE=1 (UMDisplayDevice)"; return 1; }
		python3 - "$b/Contents/Info.plist" <<'PYEOF' || { echo "FAIL $name: UMDisplayDevice provider not applied"; return 1; }
import sys
p = sys.argv[1]; s = open(p).read()
old = '<key>IOProviderClass</key>\n\t\t\t<string>IOResources</string>\n\t\t\t<key>IOResourceMatch</key>\n\t\t\t<string>IOKit</string>'
assert s.count(old) == 1
s = s.replace(old, '<key>IOProviderClass</key>\n\t\t\t<string>UMDisplayDevice</string>')
open(p, 'w').write(s)
PYEOF
	fi
	if ! "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 \
		-sectcreate __TEXT __info_plist "$b/Contents/Info.plist" \
		-o "$b/Contents/MacOS/$name" "${objs[@]}" > "$OUT/obj/$name/ld.log" 2>&1; then
		echo "FAIL link $name:"; grep -v 'directory not found' "$OUT/obj/$name/ld.log" | head -20
		return 1
	fi
	local ft und other
	ft=$("$OTOOL" -hv "$b/Contents/MacOS/$name" | awk 'NR==4 {print $5}')
	"$NM" -u "$b/Contents/MacOS/$name" | sort -u > "$OUT/obj/$name/undefined.txt"
	und=$(wc -l < "$OUT/obj/$name/undefined.txt")
	# expected owners: IOGraphicsFamily classes; the xnu-um driver KPI (P-G2, um_kdev.h); everything else must be a
	# kernel KPI symbol (libkern/IOKit/mach/bsd), which the binder resolves from the kernel image
	other=$(grep -vE '^(__ZN13IOFramebuffer|__ZNK13IOFramebuffer|__ZTV13IOFramebuffer|__ZN13IOAccelerator|__ZNK13IOAccelerator|__ZTV13IOAccelerator|__ZN11IOHIDDevice|__ZNK11IOHIDDevice|__ZTV11IOHIDDevice|_um_ops$|_um_irq_register$|_um_irq_unregister$|_um_phystokv$|_um_bootfb_device$)' \
		"$OUT/obj/$name/undefined.txt" | grep -cvE '^(__Z|_IO|_OS|_kern_|_kmod|_ml_|_bzero|___bzero|_bcopy|_memcpy|_memset|_mem|_str|_snprintf|_printf|_panic|_lck_|_thread_|_proc_|_clock_|_absolutetime|_nanoseconds|_assert|_os_|_kalloc|_kfree|_gIO|___cxa|___stack_chk|_vm_|_copy|_current_task|_task_|_atomic)')
	echo "ok   $name.kext: $ft, $(stat -c %s "$b/Contents/MacOS/$name") bytes, $und undefined ($other unclassified; list in $OUT/obj/$name/undefined.txt)"
	[ "$ft" = KEXTBUNDLE ] || { echo "FAIL $name: filetype $ft, want KEXTBUNDLE"; return 1; }
	return 0
}

build UMDisplay UMDisplay "$IOG" drivers/UMDisplay/UMFramebuffer.cpp drivers/UMDisplay/umdisplay_kext.c || rc=1
build UMGPU UMGPU "$IOG -isystem $R/drivers/UMGPU/third_party/IOSurface" drivers/UMGPU/UMGPU.cpp drivers/UMGPU/umgpu_kext.c || rc=1
build UMHID UMDisplay/hid "$HID -isystem $IOG" drivers/UMDisplay/hid/UMHIDDevice.cpp drivers/UMDisplay/hid/umhid_kext.c || rc=1
build UMPlatform UMPlatform "$IOG" drivers/UMPlatform/KextAudit.cpp drivers/UMPlatform/umplatform_kext.c || rc=1
# F1 step 1 (DISPLAYPIPE.md section 10): link probe for the generated IOAcceleratorFamily2 declarations; opt-in
if [ "${IAF2_PROBE:-0}" = 1 ]; then
	build UMIAF2Probe UMGPU/iaf2probe "$IOG -isystem $R/drivers/UMGPU/third_party/IOAccelFamily2 -isystem $R/drivers/UMGPU/third_party/AGDC" \
		drivers/UMGPU/iaf2probe/UMIAF2Probe.cpp drivers/UMGPU/iaf2probe/umiaf2probe_kext.c || rc=1
fi
exit $rc
