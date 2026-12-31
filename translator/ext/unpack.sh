#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# unpack.sh ARCHIVES EXT: the parts of the two archives in README.md that a64run is built with -> EXT/boost, EXT/zig (made new). No network, nothing of them is run.
# Boost: headers only. Zig: files that are linked into a64run (static.sums), and headers that are only read by the compiler.
set -euo pipefail
export LC_ALL=C
H=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] && [ -d "$1" ] || { echo "usage: unpack.sh ARCHIVES EXT"; exit 2; }
A=$(realpath -e "$1"); mkdir -p "$2"; X=$(realpath -e "$2")
[ ! -e "$X/boost" ] && [ ! -e "$X/zig" ] || { echo "$X/boost or $X/zig exists"; exit 2; }
(cd "$A" && sha256sum --strict -c "$H/archives.sums")
mkdir "$X/boost" "$X/zig" "$X/zig/inc" "$X/zig/static" "$X/zig/use" "$X/zig/use/c"
tar -xjf "$A/boost_1_93_0.tar.bz2" -C "$X/boost" --no-same-owner --strip-components=1 boost_1_93_0/boost boost_1_93_0/LICENSE_1_0.txt
Z=zig-0.14.1
tar -xJf "$A/$Z.tar.xz" -C "$X/zig/inc" --no-same-owner --no-same-permissions --strip-components=1 $Z/LICENSE $Z/lib/libcxx $Z/lib/libcxxabi $Z/lib/libc/musl $Z/lib/libc/include/any-macos-any
L=$X/zig/inc/lib
# linked into the program
cut -c67- "$H/static.sums" > "$X/zig/static.txt"
(cd "$L" && cpio -pdm --quiet "$X/zig/static" < "$X/zig/static.txt")
(cd "$X/zig/static" && sha256sum --quiet --strict -c "$H/static.sums")
# only read by the compiler: macOS C headers whose own text carries a clear open-source licence (headers.txt), libc++'s and libc++abi's headers
(cd "$L/libc/include/any-macos-any" && cpio -pdm --quiet "$X/zig/use/c" < "$H/headers.txt")
cp -r "$L/libcxx/include" "$X/zig/use/cxx" && cp "$L/libcxx/LICENSE.TXT" "$X/zig/use/cxx/"
cp -r "$L/libcxxabi/include" "$X/zig/cxxabi"
echo "ext OK: $(wc -l < "$H/static.sums") files to link, $(wc -l < "$H/headers.txt") C headers"
