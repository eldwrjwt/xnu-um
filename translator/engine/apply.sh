#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# apply.sh DOWNLOAD OUT: the engine that a64run is built from. DOWNLOAD is the untouched checkout named in BASE, with its submodules; OUT is made new.
# Copies the parts that are used, applies a64run.patch and compares every file with SUMS. Needs patch and sha256sum; no network.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] && [ -d "$1/src/dynarmic" ] && [ ! -e "$2" ] || { echo "usage: apply.sh DOWNLOAD OUT   (OUT must not exist)"; exit 2; }
mkdir -p "$2/externals"
S=$(realpath -e "$1") O=$(realpath -e "$2")
cp -r "$S/src" "$S/LICENSE.txt" "$O/"
for e in fmt mcl robin-map xbyak zycore zydis; do
	mkdir "$O/externals/$e"
	for p in include src xbyak LICENSE LICENSE.txt LICENSE.rst COPYRIGHT; do
		[ ! -e "$S/externals/$e/$p" ] || cp -r "$S/externals/$e/$p" "$O/externals/$e/"
	done
done
patch -d "$O" -p1 -s -E --fuzz=0 --no-backup-if-mismatch < "$H/a64run.patch"
(cd "$O" && sha256sum --quiet --strict -c "$H/SUMS")
[ "$(find "$O" ! -type d | wc -l)" = "$(wc -l < "$H/SUMS")" ] || { echo "FAIL: files that are not in SUMS"; exit 1; }
echo "engine OK: $(wc -l < "$H/SUMS") files as in SUMS"
