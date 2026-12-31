#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile-check UMHostFS kernel-side sources. Run inside the xnu-um-dev image with
#   -v $WORK:/k
# Objects go to $OUT (scratch). Modes:
#   build.sh x86_64      in-kernel flags: replays the xnu-um x86_64 build's recorded command for
#                        bsd/miscfs/devfs/devfs_vnops.c (and iokit/Kernel/IOService.cpp for the .cpp),
#                        i.e. Debian clang-19 --target=x86_64-apple-macos26.0, XNU_KERNEL_PRIVATE,
#                        BSD_KERNEL_PRIVATE, -Weverything set of XNU, + -Werror. (primary)
#   build.sh x86_64-kpi  kext-style KPI flags only (KERNEL_PRIVATE, no XNU_KERNEL_PRIVATE) against the x86_64
#                        Kernel.framework installed by the xnu-um build: proves the driver also builds as a kext.
#   build.sh arm64e      replays the UniXNU arm64e (BCM2837) recorded command with xnu-builtin clang-24.
#   build.sh all         all three (default)
set -eu
K=${K:-/k}
R=${R:-$K/xnu-um}
XNU=${XNU:-$K/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/xnu-work}
# The xnu-um x86_64 objroot whose recorded commands we replay: obj/ (xnu-um-xnubuild image, /opt/xnu-um-llvm clang-24;
# run this script in xnu-um-xnubuild). [xnu-build: the earlier clang-19 obj-clang19-discovery/ objroot is obsolete and scheduled for deletion
# (coordinator request, 2026-12-21).] Take it if it is complete and its recorded compiler exists here.
if [ -z "${X86OBJROOT:-}" ]; then
	for c in $R/xnu/out/x86_64/obj; do
		j=$c/DEVELOPMENT_X86_64/bsd/DEVELOPMENT/devfs_vnops.o.json
		[ -f "$j" ] && [ -f "$c/DEVELOPMENT_X86_64/bsd/DEVELOPMENT/meta_features.h" ] || continue
		cc=$(sed -n 's/.*"arguments": *\["\([^"]*\)".*/\1/p' "$j" | head -1)
		[ -x "$cc" ] && { X86OBJROOT=$c; break; }
	done
fi
X86OBJROOT=${X86OBJROOT:-$R/xnu/out/x86_64/obj}
X86OBJ=$X86OBJROOT/DEVELOPMENT_X86_64
ARMCC=${ARMCC:-$K/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/compile_commands.json}
OUT=${OUT:-/tmp/xnu-um-hostfs/kobj}
D=$R/drivers/UMHostFS
SRCS="umhostfs_vfsops.c umhostfs_vnops.c umhostfs_kext.c"
mkdir -p "$OUT/shim"

# Debian clang-19 lacks UniXNU's __builtin_xnu_type_* (kalloc_type). Same fallback the xnu-um x86_64
# discovery build uses ($R/xnu/config/clang-no-xnu-builtins.h); a private copy keeps this script standalone.
cat > "$OUT/shim/no-xnu-builtins.h" <<'EOF'
#if !__has_builtin(__builtin_xnu_type_summary)
#define __builtin_xnu_type_summary(...)     (0x4u)
#define __builtin_xnu_type_signature(...)   ""
#define __builtin_xnu_types_compatible(...) 1
#endif
EOF

# replay <ref-json-file|compile_commands.json> <ref-suffix> <out-dir> <tag> <src>...
replay() {
	python3 - "$@" <<'PY'
import json, os, subprocess, sys
ref_db, suffix, out, tag = sys.argv[1:5]
srcs = sys.argv[5:]
inc, shim, k = os.environ["R"] + "/include", os.environ["OUT"] + "/shim", os.environ["K"]
txt = open(ref_db).read()
# Recorded databases are not always strict JSON (xnu-um's starts "[$", per-object .o.json files end with ",",
# UniXNU's has a bad entry elsewhere): decode only the one entry whose "file" ends with the suffix.
ref = None
pos = 0
while ref is None:
    i = txt.find(suffix + '"', pos)
    if i < 0:
        sys.exit("no reference entry for " + suffix + " in " + ref_db)
    pos = i + 1
    st = txt.rfind("{", 0, i)
    while st >= 0:
        try:
            e, _ = json.JSONDecoder().raw_decode(txt, st)
            if isinstance(e, dict) and e.get("file", "").endswith(suffix) and "arguments" in e:
                ref = e
            break
        except ValueError:
            st = txt.rfind("{", 0, st)
remap = [(f, t) for f, t in (x.split("=", 1) for x in os.environ.get("REMAP", "").split() if "=" in x)]
def fix(a):  # UniXNU recorded /w/UniXNU/... (its docker mount); we mount $WORK at /k
    if a.startswith("/w/") or "=/w/" in a or a.startswith("-I/w/"):
        a = a.replace("/w/", k + "/", 1)
    for f, t in remap:
        a = a.replace(f, t)
    return a
args = [fix(a) for a in ref["arguments"]]
cwd = fix(ref["directory"])
rfile = fix(ref["file"])
for s in srcs:
    a = list(args)
    a[a.index("-o") + 1] = os.path.join(out, os.path.basename(s).rsplit(".", 1)[0] + ".o")
    a = [s if x in (ref["file"], rfile) else x for x in a]
    # also drop dependency-file outputs that would land in the (read-only for us) reference objdir
    b = []
    skip = 0
    for x in a:
        if skip: skip -= 1; continue
        if x in ("-MD", "-MMD"): continue
        if x in ("-MF", "-MT", "-MQ"): skip = 1; continue
        b.append(x)
    # strict (-Werror) when XNU's headers are warning-free under the recorded compiler (Debian clang-19); with
    # clang-24 -Weverything they emit lifetime-safety suggestions, so then only diagnostics in our files fail
    strict = os.environ.get("STRICT", "1" if "llvm-19" in b[0] or "clang-19" in b[0] else "0") == "1"
    b += ["-I", inc, "-I", os.path.dirname(s), "-DXNU_UM=1"] + (["-Werror"] if strict else [])
    # the source's own UM-CFLAGS -I lines (relative to its directory), as xnu/build/um-cc.py adds them
    import re, shlex
    for line in re.findall(r"UM-CFLAGS:\s*(.*)", "".join(open(s).readlines()[:40])):
        for f in shlex.split(line.split("*/")[0]):
            if f.startswith("-I") and len(f) > 2:
                b.append("-I" + os.path.normpath(os.path.join(os.path.dirname(s), f[2:])))
    b += [
          "-Wno-missing-prototypes", "-Wno-unused-parameter", "-Wno-missing-include-dirs",
          "-Wno-shadow-header", "-Wno-unsafe-buffer-usage"]   # same as the xnu-um x86_64 build
    if "clang-no-xnu-builtins.h" not in " ".join(b) and "/llvm-19/" in b[0] + " ".join(b[:3]):
        b += ["-include", shim + "/no-xnu-builtins.h"]
    r = subprocess.run(b, cwd=cwd if os.path.isdir(cwd) else out, capture_output=True, text=True)
    sys.stdout.write(r.stderr)
    if r.returncode:
        sys.exit("%s compile failed: %s" % (tag, s))
    # non-strict: XNU's own headers may warn under a newer clang; any diagnostic in our sources still fails
    own = [l for l in r.stderr.splitlines() if os.path.dirname(s) + "/" in l and ("warning:" in l or "error:" in l)]
    if own:
        sys.exit("%s: %d diagnostics in %s" % (tag, len(own), s))
    hdr = sum(1 for l in r.stderr.splitlines() if "warning:" in l)
    if hdr:
        print("note: %d warnings, all in XNU headers" % hdr)
    print("ok", tag, os.path.basename(s))
PY
}

x86_64() {
	mkdir -p "$OUT/x86_64"
	echo "x86_64: replaying recorded commands from $X86OBJROOT"
	export REMAP="$R/xnu/out/x86_64/obj/=$X86OBJROOT/"
	for s in $SRCS; do
		replay "$X86OBJ/bsd/DEVELOPMENT/devfs_vnops.o.json" devfs/devfs_vnops.c "$OUT/x86_64" x86_64 "$D/$s"
	done
	replay "$X86OBJ/iokit/DEVELOPMENT/IOService.cpo.json" Kernel/IOService.cpp "$OUT/x86_64" x86_64 \
		"$D/umhostfs_rootdev.cpp"
}

x86_64_kpi() {
	mkdir -p "$OUT/x86_64-kpi"
	# The kext SDK: Kernel.framework installed for x86_64 by the xnu-um build (installhdrs, incl. MIG headers)
	KF=${KF:-$R/xnu/out/x86_64/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A}
	[ -d "$KF/PrivateHeaders" ] || { echo "x86_64-kpi: $KF missing (run the xnu-um x86_64 installhdrs)" >&2; exit 1; }
	COMMON="-target x86_64-apple-macos26.0 -nostdinc -nostdlibinc -mkernel -fno-builtin -fno-common
	  -fsigned-bitfields -fno-strict-aliasing -mno-red-zone -O2 -g
	  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-framework-include-private-from-public
	  -include $OUT/shim/no-xnu-builtins.h
	  -DKERNEL -DKERNEL_PRIVATE -DPRIVATE -DDRIVER_PRIVATE -DAPPLE -DXNU_UM=1
	  -I$R/include -I$KF/PrivateHeaders -I$KF/Headers -I$R/xnu/out/x86_64/fakeroot/usr/include"
	for s in $SRCS; do
		clang-19 $COMMON -std=gnu11 -c "$D/$s" -o "$OUT/x86_64-kpi/${s%.c}.o"
		echo "ok x86_64-kpi $s"
	done
	clang++-19 $COMMON -std=gnu++20 -fno-exceptions -fno-rtti -fapple-kext \
	    -Wno-c99-designator -Wno-reorder-init-list -Wno-missing-designated-field-initializers -I"$R/drivers/UMStorageFamily/include" -c "$D/umhostfs_rootdev.cpp" \
	    -o "$OUT/x86_64-kpi/umhostfs_rootdev.o"
	echo "ok x86_64-kpi umhostfs_rootdev.cpp"
}

arm64e() {
	mkdir -p "$OUT/arm64e"
	for s in $SRCS; do
		replay "$ARMCC" devfs/devfs_vnops.c "$OUT/arm64e" arm64e "$D/$s"
	done
	replay "$ARMCC" Kernel/IOService.cpp "$OUT/arm64e" arm64e "$D/umhostfs_rootdev.cpp"
}

export R K OUT
case "${1:-all}" in
x86_64) x86_64 ;;
x86_64-kpi) x86_64_kpi ;;
arm64e) arm64e ;;
all) x86_64; x86_64_kpi; arm64e ;;
*) echo "usage: $0 [x86_64|x86_64-kpi|arm64e|all]" >&2; exit 2 ;;
esac
