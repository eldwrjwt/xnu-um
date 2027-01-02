#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# apply-pages.sh ENGINE OUT: the engine for a64_config.pages. ENGINE is apply.sh's output and stays as it is; OUT is made new: a copy with pages.patch on top, compared with PAGES.SUMS.
# Without it the engine is the one that every other build uses.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] && [ -d "$1/src/dynarmic" ] && [ ! -e "$2" ] || { echo "usage: apply-pages.sh ENGINE OUT   (OUT must not exist)"; exit 2; }
(cd "$1" && sha256sum --quiet --strict -c "$H/SUMS")
cp -r "$1" "$2"
chmod -R u+w "$2"
patch -d "$2" -p1 -s -E --fuzz=0 --no-backup-if-mismatch < "$H/pages.patch"
(cd "$2" && sha256sum --quiet --strict -c "$H/PAGES.SUMS")
echo "engine with pages OK"
