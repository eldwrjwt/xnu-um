#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the first program of a macOS 27 guest (launchd_um.c): static x86_64 Mach-O, position independent, unsigned like
# a64run. Run it in the xnu-um-dev image; it needs clang-19 and the cctools ld.
#   tools/macos-root/launchd-um/build.sh OUTDIR     -> OUTDIR/launchd.um
set -e
H=$(cd "$(dirname "$0")" && pwd)
B=${1:?usage: build.sh OUTDIR}
mkdir -p "$B"
clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -fPIC \
    -c "$H/launchd_um.c" -o "$B/launchd_um.o"
/opt/unixnu-linux/CommandLineTools/usr/bin/ld -arch x86_64 -platform_version macos 26.0 26.0 -static -pie -e start \
    -o "$B/launchd.um" "$B/launchd_um.o"
echo "built $B/launchd.um"
