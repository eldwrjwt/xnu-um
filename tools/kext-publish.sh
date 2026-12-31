#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# kext-publish.sh: publish one of our own built kexts at the shared location build/kexts/ (PROPOSALS.md P-B4).
#
#   tools/kext-publish.sh SRC.kext [NAME]      NAME defaults to the basename of SRC without .kext
#
# - Checks SRC: Contents/Info.plist and Contents/MacOS/<CFBundleExecutable> must exist.
# - Copies SRC into its own version directory build/kexts/.v/NAME.kext.<sha256-12 of Info.plist + executable>/
#   (written under a temp name, then renamed; never modified afterwards). Publishing identical content again
#   reuses that directory.
# - Points build/kexts/NAME.kext (a symlink) at it with one rename (ln -s to a temp name, mv -T), so readers
#   see either the old or the new bundle, never a half-written one.
# - Keeps every version. Versions older than the newest 3 are only listed, as cleanup candidates (AGENTS.md: no
#   deletion from scripts). A VM that has started never needs them again: the host maps a snapshot of each
#   kext executable from scratch/imgcache (host/README.md "Snapshot cache").
# Only our own kexts (drivers/...) go here, never Apple binaries.
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
SRC=${1:?usage: kext-publish.sh SRC.kext [NAME]}
SRC=$(realpath -e "$SRC")
NAME=${2:-$(basename "$SRC" .kext)}
case "$NAME" in */*|.*|"") echo "kext-publish: bad name '$NAME'" >&2; exit 1;; esac
PL="$SRC/Contents/Info.plist"
[ -f "$PL" ] || { echo "kext-publish: $SRC: no Contents/Info.plist" >&2; exit 1; }
# a regex, not plistlib: our Info.plists are not always strict XML (e.g. a bare '&' in a string)
EXE=$(python3 -I -c 'import re,sys; m=re.search(rb"<key>CFBundleExecutable</key>\s*<string>([^<]*)</string>", open(sys.argv[1],"rb").read()); print(m.group(1).decode() if m else "")' "$PL")
[ -n "$EXE" ] && [ -f "$SRC/Contents/MacOS/$EXE" ] || { echo "kext-publish: $SRC: no Contents/MacOS/${EXE:-<CFBundleExecutable>}" >&2; exit 1; }
H=$(cat "$PL" "$SRC/Contents/MacOS/$EXE" | sha256sum | cut -c1-12)
D="$R/build/kexts"
V="$D/.v"
mkdir -p "$V"
VER="$NAME.kext.$H"
if [ ! -d "$V/$VER" ]; then
	T=$(mktemp -d "$V/.tmp.$NAME.XXXXXX")
	cp -a "$SRC/." "$T/"
	chmod 755 "$T"
	mv -T "$T" "$V/$VER"
fi
L="$D/.$NAME.kext.lnk.$$"
ln -s ".v/$VER" "$L"
mv -T "$L" "$D/$NAME.kext"
echo "kext-publish: $D/$NAME.kext -> .v/$VER"
OLD=$(ls -1dt "$V/$NAME.kext."* 2>/dev/null | tail -n +4 || true)
if [ -n "$OLD" ]; then
	echo "kext-publish: older versions of $NAME (cleanup candidates, newest 3 kept):"
	echo "$OLD" | sed 's/^/  /'
fi
