#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um kernel image build driver. Runs INSIDE xnu-um-dev (or the derived image with the patched clang):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k -w "/k/${R##*/}" \
#       xnu-um-xnubuild:latest xnu/build/build.sh [all|prepare|compile|link|analyze|info]
# (xnu-um-xnubuild = xnu-um-dev + patched x86 clang, see build/llvm/; plain xnu-um-dev falls back to clang-19.)
# Needs no network. The inputs in $WORK are listed in QUICKSTART.md section 3.
# Env: UM_ARCH=x86_64 (default) | arm64; JOBS; UM_USE_MACHINE=0/1; UM_NO_XNU_BUILTINS=1 (clang without the
# xnu kalloc_type builtins: discovery only). Output: xnu/out/xnu-um.kernel, logs in xnu/out/logs/.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
. "$H/env.sh"
mkdir -p "$LOGS"

# pick the compiler: the patched clang (xnu kalloc_type builtins, X86 target) if present
if [ "$UM_ARCH" = x86_64 ] && [ -z "${UM_NO_XNU_BUILTINS:-}" ]; then
	if "$CROSS_CLANG" -target x86_64-apple-macos26.0 -x c -fsyntax-only - <<<'_Static_assert(__has_builtin(__builtin_xnu_type_summary), "");' 2>/dev/null; then
		export UM_NO_XNU_BUILTINS=0
	else
		echo "[build] $CROSS_CLANG lacks __builtin_xnu_type_summary: discovery build with xnu/config/clang-no-xnu-builtins.h"
		export UM_NO_XNU_BUILTINS=1
	fi
fi

info() {
	IMG=$X/out/xnu-um.kernel
	[ -f "$IMG" ] || { echo "no image"; return; }
	echo "== $IMG: $(stat -c %s "$IMG") bytes"
	"$CLT/bin/otool" -hv "$IMG"
	"$CLT/bin/otool" -l "$IMG" | awk '/LC_SEGMENT_64/{s=1} s&&/segname/{n=$2} s&&/vmaddr/{a=$2} s&&/vmsize/{z=$2} s&&/initprot/{print n, a, z, "initprot", $2; s=0}'
	echo "stubs: $(python3 -c 'import json,sys;d=json.load(open(sys.argv[1]));print(d["count"])' "$X/stubs/generated/$UM_ARCH/um_stubs_auto.json")"
}

case "${1:-all}" in
prepare) bash "$H/prepare-src.sh" ;;
compile) bash "$H/compile.sh" ;;
link) bash "$H/link.sh" ;;
analyze)
	python3 "$H/md-analyze.py" "$OBJROOT/$XNU_OBJDIR" "$SRC" "$OUT/MD-SYMBOLS.generated.md" "$OUT/md-analysis.json" | tee "$LOGS/$UM_ARCH-analyze.log"
	cat "$H/MD-SYMBOLS.preface.md" "$OUT/MD-SYMBOLS.generated.md" > "$H/MD-SYMBOLS.md"
	;;
info) info ;;
all)
	bash "$H/prepare-src.sh" 2>&1 | tee "$LOGS/$UM_ARCH-prepare.log"
	bash "$H/compile.sh"
	bash "$H/link.sh"
	"$0" analyze
	info
	;;
*) echo "usage: $0 [all|prepare|compile|link|analyze|info]"; exit 2 ;;
esac
