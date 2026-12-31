#!/bin/sh
# xnu-um tests/userland: build the suite and populate the hostfs root tests/userland/root/.
#   ./build.sh [ROOT]     (default ROOT = tests/userland/root; needs clang-19 + cctools ld, e.g. xnu-um-dev)
#                         ROOT is populated in place (nothing is deleted); for a pristine root pass a fresh
#                         directory, e.g. ./build.sh "$(mktemp -d)"
#   SKIP="test.name ..." ./build.sh   writes /xnu-um/skip so the runner skips those tests (kernel-killers
#                                     that are logged in host/BOOTLOG.md and being fixed)
# Layout: /sbin/launchd (suite runner, pid 1), /bin/hello (exec target), /dev (devfs mount point),
# /usr/lib/dyld (our own test dylinker, tests/userland/dyld/), /usr/lib/libumtest.dylib, /bin/dyntest (dynamic PIE),
# /System/Library/dyld/dyld_shared_cache_x86_64 (synthetic 32 KiB cache from tools/mkcache.c),
# /private/{tmp,var,etc} with /tmp /var /etc symlinks, /xnu-um/hello.txt and /xnu-um/dir/{a,b,c} fixtures,
# empty /System/Library/{Extensions,CoreServices}, /usr/lib, /usr/bin. No Apple binaries.
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -e
cd "$(dirname "$0")"
ROOT=${1:-root}
make all check
mkdir -p "$ROOT/sbin" "$ROOT/bin" "$ROOT/dev" "$ROOT/private/tmp" "$ROOT/private/var/tmp" "$ROOT/private/etc" \
         "$ROOT/System/Library/Extensions" "$ROOT/System/Library/CoreServices" "$ROOT/System/Library/dyld" "$ROOT/usr/lib" "$ROOT/usr/bin" \
         "$ROOT/xnu-um/dir"
install -m 0755 build/launchd "$ROOT/sbin/launchd"
install -m 0755 build/hello "$ROOT/bin/hello"
install -m 0755 build/dyntest "$ROOT/bin/dyntest"
install -m 0755 build/dyld "$ROOT/usr/lib/dyld"
install -m 0755 build/libumtest.dylib "$ROOT/usr/lib/libumtest.dylib"
build/mkcache "$ROOT/System/Library/dyld/dyld_shared_cache_x86_64"
: > "$ROOT/xnu-um/skip"
for t in $SKIP; do printf '%s\n' "$t" >> "$ROOT/xnu-um/skip"; done
ln -sfn private/tmp "$ROOT/tmp"
ln -sfn private/var "$ROOT/var"
ln -sfn private/etc "$ROOT/etc"
chmod 1777 "$ROOT/private/tmp"
printf 'hello from the xnu-um hostfs root\n' > "$ROOT/xnu-um/hello.txt"
for f in a b c; do printf '%s\n' "$f" > "$ROOT/xnu-um/dir/$f"; done
printf 'xnu-um\n' > "$ROOT/private/etc/hostname"
echo "hostfs root ready: $ROOT"
find "$ROOT" | sort | sed "s|^$ROOT|  |"
