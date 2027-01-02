#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Link the xnu-um kernel image: an MH_DYLIB, no libSystem, -undefined error, exporting _um_kernel_entry.
#
# Inputs:  XNU objects (component filelists of compile.sh)        minus  xnu/config/exclude-<arch>.txt
#          + machine layer  every source below xnu/machine/um (without the other architecture's folder)  [UM_USE_MACHINE=1]
#          + every source below xnu/stubs/common and xnu/stubs/<arch> (hand-written temporary stubs, entry stub)
#          + the drivers' sources
#          Subfolders are read. A source that is not to be compiled must be in config/link-not-compiled.txt; the link
#          stops when any other source was compiled not at all or twice, or when two sources would write one object.
#          + generated UM-STUBs for everything still undefined
# Auto-exclusion: an XNU object that defines a symbol the machine layer (or a hand stub) also defines is dropped
# (UM_AUTO_EXCLUDE=1); what else it defined becomes a generated stub unless provided elsewhere.
set -euo pipefail
. "$(dirname "$0")/env.sh"
# The image must be built with the xnu-builtin clang (image xnu-um-xnubuild, /opt/xnu-um-llvm). On another image
# env.sh falls back to clang-19, which cannot build kext-mode TUs (corecrypto, IOStorageFamily, libpthread) and would
# silently yield a different kernel: refuse. UM_DISCOVERY_CLANG=1 links anyway (discovery only, never ship it).
if [ "$UM_ARCH" = x86_64 ] && { [ ! -x /opt/xnu-um-llvm/bin/clang ] || [ "$CROSS_CLANG" != /opt/xnu-um-llvm/bin/clang ]; }; then
	if [ "${UM_DISCOVERY_CLANG:-0}" != 1 ]; then
		echo "[link] ERROR: CROSS_CLANG=$CROSS_CLANG; the image needs /opt/xnu-um-llvm/bin/clang (run in docker image xnu-um-xnubuild, not xnu-um-dev). UM_DISCOVERY_CLANG=1 overrides (discovery only)." >&2
		exit 1
	fi
	echo "[link] WARNING: UM_DISCOVERY_CLANG=1: linking with $CROSS_CLANG (discovery image, not the product)" >&2
fi
B=$OBJROOT/$XNU_OBJDIR
# scratch links (testing a change to other people's files without touching them or the shared product):
# UM_LINK_WORK (work dir), UM_LINK_IMAGE (output image), UM_MACHINE_DIR (a copy of xnu/machine/um; its ../../src must
# resolve to xnu/src, e.g. via a symlink, because machine TUs include XNU sources as "src/...")
W=${UM_LINK_WORK:-$OUT/link}
MD=${UM_MACHINE_DIR:-$X/machine/um}
mkdir -p "$W/um" "$LOGS"
# several links may run at once: serialize on the shared work dir (waits, never fails)
[ -e "$W/.lock" ] && [ ! -w "$W/.lock" ] && rm -f "$W/.lock"
exec 9> "$W/.lock"
flock 9
LOG=$LOGS/$UM_ARCH-link.log
[ -n "${UM_LINK_WORK:-}" ] && LOG=$W/link.log
[ -e "$LOG" ] && [ ! -w "$LOG" ] && rm -f "$LOG"
: > "$LOG"
T0=$(date +%s%N)
say() { local t=$(( ($(date +%s%N) - T0) / 100000000 )); printf '[link %4d.%ds] %s\n' $((t / 10)) $((t % 10)) "$*" | tee -a "$LOG"; }
# files left by a run under another uid (e.g. `docker run` without `-u $(id -u):$(id -g)`, which writes them as
# root) cannot be overwritten; they are all regenerated below, and their directories are ours, so unlink them.
[ "$(id -u)" = 0 ] && say "WARNING: linking as root leaves root-owned files that other users cannot overwrite; run docker with -u \$(id -u):\$(id -g)"
foreign=$(find "$W" -type f ! -user "$(id -u)" 2>/dev/null | wc -l)
if [ "$foreign" -gt 0 ] && [ "$(id -u)" != 0 ]; then
	say "WARNING: removing $foreign files under $W owned by another uid (run docker with -u \$(id -u):\$(id -g))"
	find "$W" -type f ! -user "$(id -u)" -exec rm -f {} + 2>/dev/null || true
fi

if [ "$UM_TESTS" != "$(cat "$OUT/.um-tests" 2>/dev/null || echo 0)" ]; then
	say "ERROR: UM_TESTS=$UM_TESTS, but the objects in $OUT were built with the other setting"; exit 1
fi

# 1. XNU objects
: > "$W/xnu.objs"
for c in osfmk bsd libkern iokit pexpert libsa security san; do
	f=$B/$c/$UM_KERNEL_CONFIG/$c.filelist
	[ -f "$f" ] || { say "missing $f (run compile.sh)"; exit 1; }
	sed -e "/^\//!s|^|$B/|" "$f" >> "$W/xnu.objs"
done
for o in lastkerneldataconst.o lastkernelconstructor.o nonlto.o version.o; do
	[ -f "$B/$o" ] && echo "$B/$o" >> "$W/xnu.objs"
done
[ -f "$OUT/firehose/firehose_buffer.o" ] && echo "$OUT/firehose/firehose_buffer.o" >> "$W/xnu.objs"
say "xnu objects: $(wc -l < "$W/xnu.objs")"
# machine-layer headers that stock XNU objects include through patched XNU headers (patches/um): editing them needs
# `build.sh compile` (make rebuilds what depends on them), a link alone would mix old and new inlines.
if [ "$UM_ARCH" = x86_64 ]; then
	md_proc_reg=$(um_md um_proc_reg.h)
	for h in "$md_proc_reg"; do
		# compile.sh records the header content it built with; without that record fall back to mtimes
		stale=0
		if [ -f "$B/um-md-headers.sha256" ]; then
			(cd "$(dirname "$h")" && sha256sum --quiet -c "$B/um-md-headers.sha256" > /dev/null 2>&1) || stale=1
		elif [ -f "$h" ] && [ "$h" -nt "$B/osfmk/$UM_KERNEL_CONFIG/osfmk.filelist" ]; then
			stale=1
		fi
		if [ "$stale" != 0 ]; then
			say "ERROR: $h differs from the copy the XNU objects were built with (included by every object via osfmk/i386/proc_reg.h): run build.sh compile first (UM_STALE_OK=1 to link anyway)"
			[ "${UM_STALE_OK:-0}" = 1 ] || exit 1
		fi
	done
fi

# 2. our objects
NOTC=$X/config/link-not-compiled.txt
src_rel() { case $1 in "$MD"/*) printf '%s\n' "xnu/machine/um/${1#"$MD"/}" ;; *) printf '%s\n' "${1#"$R"/}" ;; esac; }
list_sources() {   # dir  -- every source below dir, without the other architecture and config/link-not-compiled.txt
	local f rel pat skip
	find "$1" -xtype f \( -name '*.c' -o -name '*.cpp' -o -name '*.s' -o -name '*.S' -o -name '*.cc' -o -name '*.cxx' -o -name '*.m' \
		-o -name '*.mm' \) | sort | while read -r f; do
		rel=$(src_rel "$f"); skip=0
		case $rel in
		xnu/machine/um/"$UM_ARCH"/*|xnu/stubs/"$UM_ARCH"/*) ;;
		xnu/machine/um/x86_64/*|xnu/machine/um/arm64/*|xnu/stubs/x86_64/*|xnu/stubs/arm64/*) continue ;;
		esac
		while read -r pat _; do
			case $pat in ''|'#'*) continue ;; esac
			# shellcheck disable=SC2254
			case $rel in $pat) skip=1; break ;; esac
		done < "$NOTC"
		[ $skip = 1 ] || printf '%s\n' "$f"
	done
}
compile_dir() {   # dir tag [folder to leave out]  -- parallel (JOBS), incremental (um-cc.py: content-hash stamps, per-object lock)
	local d=$1 tag=$2
	local srcs dup
	list_sources "$d" > "$W/$tag.sources"
	if [ -n "${3:-}" ]; then
		grep -vF -- "$3/" "$W/$tag.sources" > "$W/$tag.sources.t" || true; mv "$W/$tag.sources.t" "$W/$tag.sources"
	fi
	mapfile -t srcs < "$W/$tag.sources"
	dup=$(sed 's|.*/||' "$W/$tag.sources" | sort | uniq -d)
	[ -z "$dup" ] || { say "ERROR: $tag: two sources of one name would write one object:" $dup; exit 1; }
	[ ${#srcs[@]} -gt 0 ] || { say "$tag: no sources ($d)"; return 0; }
	for s in "${srcs[@]}"; do printf '%s\0%s\0' "$s" "$W/um/$tag-$(basename "$s").o"; done \
		| B="$B" UMCC="$X/build/um-cc.py" INC="$inc" xargs -0 -n2 -P "${JOBS:-8}" sh -c \
			'if python3 "$UMCC" "$B" "$0" "$1" $INC > "$1.log" 2>&1; then
				if grep -q "^um-cc: up to date" "$1.log"; then echo "CACHED $0 $1"; else echo "OK $0 $1"; fi
			 else echo "FAIL $0 $1"; fi' > "$W/$tag.results"
	awk '{print $2}' "$W/$tag.results" >> "$W/um.compiled"
	sort -k3 "$W/$tag.results" | while read -r st s o; do
		cat "$o.log" >> "$LOG"
		case $st in OK|CACHED) echo "$o" >> "$W/um.objs" ;; FAIL) echo "$s" >> "$W/um.failed" ;; esac
	done
	say "$tag: $(grep -c '^OK' "$W/$tag.results" || true) compiled, $(grep -c '^CACHED' "$W/$tag.results" || true) up to date, $(grep -c '^FAIL' "$W/$tag.results" || true) failed ($d)"
}
: > "$W/um.objs"; : > "$W/um.failed"; : > "$W/um.compiled"; roots=("$X/stubs"); inc=
compile_dir "$X/stubs/common" stubs-common
compile_dir "$X/stubs/$UM_ARCH" stubs-$UM_ARCH
if [ "$UM_USE_MACHINE" = 1 ]; then
	: > "$W/machine.objs.start"
	n0=$(wc -l < "$W/um.objs")
	# quoted includes of the machine layer: its own headers by name, Apple's sources as "src/...", drivers as "drivers/..."
	other=arm64; [ "$UM_ARCH" = arm64 ] && other=x86_64
	find "$MD" \( -path "$MD/tests" -o -path "$MD/$other" \) -prune -o -name '*.h' -print | sort > "$W/machine.headers"
	dup=$(sed 's|.*/||' "$W/machine.headers" | sort | uniq -d)
	[ -z "$dup" ] || { say "ERROR: two headers of one name below machine/um:" $dup; exit 1; }
	inc="$(sed 's|/[^/]*$||' "$W/machine.headers" | sort -u | sed 's/^/-iquote/' | tr '\n' ' ')"
	inc="$inc-iquote$(cd "$MD/../.." && pwd) -iquote$R"
	compile_dir "$MD" machine "$MD/$UM_ARCH"
	compile_dir "$MD/$UM_ARCH" machine-$UM_ARCH
	inc=
	roots+=("$MD")
fi
# corecrypto (com.apple.kec.corecrypto equivalent): built from a LOCAL source that is never copied into xnu-um (Apple
# corecrypto Internal Use License: no redistribution; drivers/UMCoreCrypto/README.md). UM_CORECRYPTO=auto (default:
# link it when the source is present) | 1 (required) | 0 (keep the machine layer's interim provider).
UM_CORECRYPTO=${UM_CORECRYPTO:-auto}
CC_OUT=$OUT/corecrypto
: > "$W/corecrypto.objs"
CC_DRV=
if [ "$UM_CORECRYPTO" != 0 ]; then
	rc=0; python3 "$X/build/corecrypto/build-corecrypto.py" "$B" "$CC_OUT" > "$W/corecrypto.log" 2>&1 || rc=$?
	if [ $rc = 0 ]; then
		cp "$CC_OUT/objs.txt" "$W/corecrypto.objs"; CC_DRV=UMCoreCrypto
		say "$(tail -1 "$W/corecrypto.log")"
	else
		cat "$W/corecrypto.log" >> "$LOG"
		say "corecrypto not built: $(tail -1 "$W/corecrypto.log")"
		# auto: only an absent local input (exit 3) degrades to the interim provider; a build failure is an error
		[ "$UM_CORECRYPTO" = 1 ] || [ $rc != 3 ] && { say "ERROR: corecrypto build failed (UM_CORECRYPTO=0 links without it)"; exit 1; }
		say "WARNING: corecrypto source absent: linking without corecrypto (machine layer's interim um_crypto.c provider)"
	fi
fi
# in-kernel drivers (docs/drivers.md). The kext-only entry points are left out of the static image.
python3 "$X/build/kexts/gen-builtin-kexts.py" --check >> "$LOG" 2>&1 || { say "builtin-kexts table is stale (run xnu/build/kexts/gen-builtin-kexts.py)"; exit 1; }
for drv in ${UM_DRIVERS:-UMHostFS UMPthread UMStorageFamily UMBuiltinKexts} $CC_DRV; do
	[ -d "$R/drivers/$drv" ] || { say "ERROR: no folder drivers/$drv"; exit 1; }
	if [ -f "$R/drivers/$drv/tools/gen-personalities.py" ]; then
		python3 "$R/drivers/$drv/tools/gen-personalities.py" --check >> "$LOG" 2>&1 || { say "$drv: generated personalities are stale (run drivers/$drv/tools/gen-personalities.py)"; exit 1; }
	fi
	tag=drv-$(echo "$drv" | tr 'A-Z' 'a-z')
	compile_dir "$R/drivers/$drv" "$tag"
	roots+=("$R/drivers/$drv")
	grep -v -- "$tag-[a-z_]*_kext\.c\.o\$" "$W/um.objs" > "$W/um.objs.t" || true; mv "$W/um.objs.t" "$W/um.objs"
done
# every source exactly once: what lies in the source folders against what was handed to the compiler
for d in "${roots[@]}"; do list_sources "$d"; done | sort > "$W/um.want"
sort "$W/um.compiled" > "$W/um.got"
if ! cmp -s "$W/um.want" "$W/um.got"; then
	say "ERROR: sources not compiled exactly once (< never, > twice or unexpected; exceptions: config/link-not-compiled.txt):"
	diff "$W/um.want" "$W/um.got" | grep '^[<>]' | tee -a "$LOG"
	exit 1
fi
if [ -z "${UM_MACHINE_DIR:-}" ]; then   # a line that matches no file is out of date
	while read -r pat _; do
		case $pat in ''|'#'*) continue ;; esac
		hit=0
		while read -r f; do
			# shellcheck disable=SC2254
			case $(src_rel "$f") in $pat) hit=1; break ;; esac
		done < <(find "${roots[@]}" -type f)
		[ $hit = 1 ] || { say "ERROR: config/link-not-compiled.txt: nothing matches $pat"; exit 1; }
	done < "$NOTC"
fi
say "sources: $(wc -l < "$W/um.got"), each compiled once"
# Every TU under stubs/, machine/um/ and drivers/ must compile: a dropped TU (e.g. um_platform.cpp -> no
# UMPlatformExpert) would otherwise ship silently. Exceptions only by name in config/link-optional-tus.txt.
OPT=$X/config/link-optional-tus.txt
: > "$W/um.failed.fatal"
while read -r f; do
	rel=${f#"$R"/}; ok=0
	if [ -f "$OPT" ]; then
		while read -r pat _; do
			case $pat in ''|'#'*) continue ;; esac
			# shellcheck disable=SC2254
			case $rel in $pat) ok=1; break ;; esac
		done < "$OPT"
	fi
	if [ $ok = 1 ]; then say "WARNING: $rel does not compile; excluded (listed in config/link-optional-tus.txt)"
	else echo "$rel" >> "$W/um.failed.fatal"; fi
done < "$W/um.failed"
if [ -s "$W/um.failed.fatal" ]; then
	say "ERROR: sources that do not compile (logs: $W/um/<tag>-<file>.o.log; opt-out: config/link-optional-tus.txt):"
	sed 's/^/[link]    /' "$W/um.failed.fatal" | tee -a "$LOG"
	for f in $(cat "$W/um.failed.fatal"); do grep -m3 "error:" "$W"/um/*-"$(basename "$f")".o.log 2>/dev/null | sed 's/^/[link]      /'; done
	exit 1
fi
if [ -n "$CC_DRV" ]; then
	if grep -q "/drivers/UMCoreCrypto/" "$W/um.failed"; then say "UMCoreCrypto boot TU failed to compile"; exit 1; fi
	# the real provider replaces the machine layer's interim one (um_crypto.c, um_aes.c, um_hash.c; um_crypto_register() is
	# provided by drivers/UMCoreCrypto as a no-op, the registration happens at STARTUP EARLY_BOOT)
	grep -vE -- "/machine-um_(crypto|aes|hash)\.c\.o\$" "$W/um.objs" > "$W/um.objs.t" || true; mv "$W/um.objs.t" "$W/um.objs"
	say "corecrypto: $(wc -l < "$W/corecrypto.objs") objects; dropping machine-layer um_crypto.c/um_aes.c/um_hash.c (interim provider)"
fi

# entry: the machine layer's _um_kernel_entry wins over the stub entry
NM=${NM:-llvm-nm-19}
defs() { { xargs -r "$NM" -P -g --defined-only --no-weak 2>/dev/null < "$1" || true; } | awk 'NF>=2 && $2!="U"{print $1}' | sort -u; }
{ grep -v "/stubs-" "$W/um.objs" | xargs -r "$NM" -P -g --defined-only 2>/dev/null || true; } > "$W/um.nondefault.defs"
if grep -q '^_um_kernel_entry ' "$W/um.nondefault.defs"; then
	say "using machine-layer _um_kernel_entry; dropping stub entry"
	grep -v "stubs-$UM_ARCH-um_entry_stub" "$W/um.objs" > "$W/um.objs.t" && mv "$W/um.objs.t" "$W/um.objs"
fi

# 3. exclusions (weak definitions such as clang block helpers / inline C++ never count as a replacement)
: > "$W/excluded.objs"
EXF=$X/config/exclude-$UM_ARCH.txt
if [ -f "$EXF" ]; then
	{ grep -v '^\s*#' "$EXF" || true; } | awk 'NF{print $1}' | while read -r pat; do
		grep -F "/$pat" "$W/xnu.objs" || true
	done | sort -u >> "$W/excluded.objs"
fi
if [ "${UM_AUTO_EXCLUDE:-1}" = 1 ] && [ -s "$W/um.objs" ]; then
	defs "$W/um.objs" > "$W/um.defs"
	# objects defining any of those symbols
	{ xargs -r "$NM" -P -g --defined-only --no-weak -A 2>/dev/null < "$W/xnu.objs" || true; } | awk 'NF>=3 && $3!="U"{sub(/:$/,"",$1); print $2, $1}' \
		| sort -k1,1 > "$W/xnu.defs.byname"
	{ join --nocheck-order "$W/um.defs" "$W/xnu.defs.byname" || true; } | awk '{print $2}' | sort -u > "$W/auto-excluded.objs"
	if [ -s "$W/auto-excluded.objs" ]; then
		say "auto-excluded XNU objects (symbols provided by xnu-um): $(wc -l < "$W/auto-excluded.objs")"
		sed 's/^/[link]    /' "$W/auto-excluded.objs" | tee -a "$LOG"
		cat "$W/auto-excluded.objs" >> "$W/excluded.objs"; sort -u -o "$W/excluded.objs" "$W/excluded.objs"
	fi
fi
grep -vxF -f "$W/excluded.objs" "$W/xnu.objs" > "$W/kept.objs" || cp "$W/xnu.objs" "$W/kept.objs"
say "excluded XNU objects: $(wc -l < "$W/excluded.objs"), kept: $(wc -l < "$W/kept.objs")"

# 4. generated stubs
cat "$W/kept.objs" "$W/um.objs" "$W/corecrypto.objs" > "$W/pre.objs"
GD=$X/stubs/generated/$UM_ARCH; PS=$X/out/$UM_ARCH-privscan.txt
GENI=()
# scratch: the generated file includes "../../um_stubs.h", which includes "../../include/um/hostops.h"; search paths make both resolve
[ -n "${UM_LINK_WORK:-}" ] && { GD=$W/generated; PS=$W/privscan.txt; GENI=(-I"$X/stubs/generated/$UM_ARCH" -I"$X/stubs"); }
mkdir -p "$GD"
GEN=$GD/um_stubs_auto.c
UM_ALIAS_LISTS="$B/all-alias.exp:$X/config/um-alias.exp" python3 "$X/build/gen-stubs.py" "$UM_ARCH" "$W/pre.objs" "$W/excluded.objs" "$GEN" "$GD/um_stubs_auto.json" ${CC_DRV:+corecrypto} | tee -a "$LOG"
python3 "$X/build/um-cc.py" "$B" "$GEN" "$W/um/um_stubs_auto.o" "${GENI[@]}" >> "$LOG" 2>&1 || { say "generated stubs failed to compile"; tail -20 "$LOG"; exit 1; }
cat "$W/pre.objs" > "$W/final.objs"; echo "$W/um/um_stubs_auto.o" >> "$W/final.objs"
dup=$(sort "$W/final.objs" | uniq -d)
[ -z "$dup" ] || { say "ERROR: objects listed twice:" $dup; exit 1; }

# 4b. strict privileged-instruction scan of everything that goes into the image (XNU kept objects + um objects).
# Fails the link on any hit not covered by xnu/config/priv-allow-<arch>.txt. UM_PRIV_SCAN=warn: report only; =0: skip.
if [ "${UM_PRIV_SCAN:-1}" != 0 ]; then
	if python3 "$X/build/privscan.py" "$UM_ARCH" "$W/final.objs" "$X/config/priv-allow-$UM_ARCH.txt" \
		"$W/privscan-cache.json" "$PS" | tee -a "$LOG"; then :
	elif [ "${UM_PRIV_SCAN:-1}" = warn ]; then say "privileged-instruction violations ignored (UM_PRIV_SCAN=warn)"
	else say "FAILED: privileged instructions in image objects (see $PS; allowlist: config/priv-allow-$UM_ARCH.txt)"; exit 1
	fi
fi

# 5. link
# the image base must be the host contract's UM_KIMAGE_BASE (include/um/hostops.h; UM_KWIN_BASE is the kext basement below it)
if [ "$UM_ARCH" = x86_64 ]; then
	kib=$(sed -n 's/^#define UM_KIMAGE_BASE \(0x[0-9a-fA-F]*\).*/\1/p' "$R/include/um/hostops.h")
	if [ -n "$kib" ] && [ $((kib)) -ne $((UM_IMAGE_BASE)) ]; then
		say "ERROR: UM_IMAGE_BASE $UM_IMAGE_BASE != hostops.h UM_KIMAGE_BASE $kib (xnu/config/um.conf)"; exit 1
	fi
fi
IMG=$X/out/xnu-um.kernel
[ "$UM_ARCH" = arm64 ] && IMG=$X/out/xnu-um-arm64.kernel
IMG=${UM_LINK_IMAGE:-$IMG}
LDARGS=(-nostdlib -dynamiclib -Wl,-undefined,error -Wl,-install_name,@rpath/xnu-um.kernel
	-Wl,-image_base,"$UM_IMAGE_BASE" -Wl,-headerpad,0x1000 -Wl,-function_starts -Wl,-version_load_command
	-Wl,-rename_section,__DATA,__const,__DATA_CONST,__const
	-Wl,-rename_section,__KLD,__const,__KLDDATA,__const -Wl,-rename_section,__KLD,__cstring,__KLDDATA,__cstring
	-Wl,-segprot,__KLDDATA,rw-,rw- -Wl,-segprot,__KLD,r-x,r-x -Wl,-segprot,__HIB,rwx,rwx
	-Wl,-sectcreate,__PRELINK_TEXT,__text,/dev/null -Wl,-sectcreate,__PRELINK_INFO,__info,/dev/null
	-Wl,-filelist,"$W/final.objs")
[ -f "$B/all-alias.exp" ] && LDARGS+=(-Wl,-alias_list,"$B/all-alias.exp")
LDARGS+=(-Wl,-alias,__mh_dylib_header,__mh_execute_header)
# ld64 refuses to emit any MH_DYLIB that does not link libSystem ("dynamic executables or dylibs must link
# with libSystem.dylib"); its only exemption is libSystem's own components. Satisfy the check with an EMPTY
# placeholder dylib whose install name is /usr/lib/system/libsystem_kernel.dylib (built here from an empty
# file, exports nothing) and -dead_strip_dylibs, which drops it again: the image has no LC_LOAD_DYLIB.
NOSYS=$W/nolibsystem; mkdir -p "$NOSYS"; : > "$NOSYS/empty.c"
case "$UM_ARCH" in x86_64) NOSYS_ARCH=(-arch x86_64 -mmacosx-version-min="$UM_MACOS_VERSION") ;; arm64) NOSYS_ARCH=(-arch arm64e) ;; esac
"$CLT/bin/clang" "${NOSYS_ARCH[@]}" -nostdlib -dynamiclib "$NOSYS/empty.c" -Wl,-install_name,/usr/lib/system/libsystem_kernel.dylib \
	-o "$NOSYS/libsystem_kernel.dylib" >> "$LOG" 2>&1 || { say "placeholder libsystem_kernel.dylib failed"; exit 1; }
LDARGS+=(-Wl,-dead_strip_dylibs "$NOSYS/libsystem_kernel.dylib")
# The image must need no dynamic binding at all (no dyld, no dyld_stub_binder). The only binds left with
# -undefined error and no dylibs are exported weak definitions (coalescing goes through stubs + weak binds),
# so hide those. Chained fixups are off explicitly: XNU has unaligned pointers (ld would disable them anyway,
# and that implicit path segfaults ld64-956); the image carries classic LC_DYLD_INFO rebase opcodes.
xargs "$NM" -m --defined-only < "$W/final.objs" 2>/dev/null | grep ' weak external ' | grep -v 'private external' \
	| awk '{print $NF}' | sort -u > "$W/unexported-weak.txt" || true
say "hidden weak definitions: $(grep -c . "$W/unexported-weak.txt" || true)"
LDARGS+=(-Wl,-no_fixup_chains -Wl,-unexported_symbols_list,"$W/unexported-weak.txt")
case "$UM_ARCH" in
x86_64) LDARGS=(-arch x86_64 -mmacosx-version-min="$UM_MACOS_VERSION" "${LDARGS[@]}") ;;
arm64)
	# arm64e uses XNU's own kernel link model (makedefs LDFLAGS_KERNEL_GENARM64 + -kernel): MH_EXECUTE, -static -pie,
	# kernel chained fixups. ld64 rejects an arm64e MH_DYLIB with unaligned pointers even with -no_fixup_chains
	# ("unaligned pointer(s) for architecture arm64e"), and XNU packs every mach_assert descriptor to 4 bytes
	# (osfmk/kern/assert.h MACH_ASSERT_DESC_ALIGN; ~4800 __desc records). The kernel fixup format has a 4-byte
	# stride, so those pointers rebase. The host loader already takes this format (tests/kernel-smoke smoke-kernel.kern).
	# No dylib, so no libSystem placeholder and no __mh_dylib_header alias.
	LDARGS=(-arch arm64e -nostdlib -static -Wl,-kernel -Wl,-pie -Wl,-e,_um_kernel_entry -Wl,-pagezero_size,0x0
		-Wl,-undefined,error -Wl,-image_base,"$UM_IMAGE_BASE" -Wl,-headerpad,0x1000 -Wl,-function_starts
		-Wl,-version_load_command
		-Wl,-rename_section,__DATA,__const,__DATA_CONST,__const
		-Wl,-rename_section,__KLD,__const,__KLDDATA,__const -Wl,-rename_section,__KLD,__cstring,__KLDDATA,__cstring
		-Wl,-segprot,__KLDDATA,rw-,rw- -Wl,-segprot,__KLD,r-x,r-x -Wl,-segprot,__HIB,rwx,rwx
		-Wl,-sectcreate,__PRELINK_TEXT,__text,/dev/null -Wl,-sectcreate,__PRELINK_INFO,__info,/dev/null
		-Wl,-filelist,"$W/final.objs" -Wl,-unexported_symbols_list,"$W/unexported-weak.txt")
	[ -f "$B/all-alias.exp" ] && LDARGS+=(-Wl,-alias_list,"$B/all-alias.exp")
	;;
esac
say "ld: $CLT/bin/clang ${LDARGS[*]} -o $IMG"
# link to a temp file in the same directory and rename it over the target (AGENTS.md: replace shared images
# atomically). The host maps image pages straight from the file (host/mem/mem.c um_phys_alias_file, MAP_PRIVATE): an
# in-place rewrite truncates the inode under a running VM and its kernel text faults with SIGBUS. The
# rename leaves running VMs on the old inode. The temp name is unique, so concurrent links of one target do not clash.
IMG_TMP="$IMG.tmp.$$"
if "$CLT/bin/clang" "${LDARGS[@]}" -o "$IMG_TMP" >> "$LOG" 2>&1; then
	if [ -n "$CC_DRV" ]; then   # corecrypto's FIPS POST integrity check: hmacfiletool's job, after the final link
		python3 "$X/build/corecrypto/seal-fips-hmac.py" "$IMG_TMP" > "$W/seal.log" 2>&1 || { cat "$W/seal.log"; exit 1; }
		say "corecrypto: $(cat "$W/seal.log")"
	fi
	mv -f "$IMG_TMP" "$IMG"
	say "linked $IMG ($(stat -c %s "$IMG") bytes)"
else
	say "LINK FAILED"; grep -E "error|Undefined|referenced from|ld:" "$LOG" | head -40; exit 1
fi
"$CLT/bin/otool" -hv "$IMG" | tee "$X/out/xnu-um.kernel.otool-h.txt" | tail -2 | tee -a "$LOG"
"$CLT/bin/otool" -l "$IMG" > "$X/out/xnu-um.kernel.otool-l.txt"
"$NM" -P -g --defined-only "$IMG" > "$W/image.exports" || true
if grep -q '^_um_kernel_entry T ' "$W/image.exports"; then say "exports _um_kernel_entry: yes"; else say "exports _um_kernel_entry: NO"; exit 1; fi
"$CLT/bin/otool" -L "$IMG" | tee -a "$LOG"
cp "$W/excluded.objs" "$X/out/$UM_ARCH-excluded-objects.txt"
NDYL=$(grep -cE 'cmd LC_(LOAD|LOAD_WEAK|REEXPORT|LAZY_LOAD|LOAD_UPWARD)_DYLIB$' "$X/out/xnu-um.kernel.otool-l.txt" || true)
say "dependent dylibs (LC_LOAD*_DYLIB): $NDYL"
[ "$NDYL" = 0 ] || { say "ERROR: image depends on a dylib"; exit 1; }
