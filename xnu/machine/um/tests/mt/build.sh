#!/bin/sh
# machine-layer userland tests (vm.shared_region, cs.exec_signing, exec.dyld_dylinker, time.commpage, signals,
# thread state, FP, fork). Run in xnu-um-dev from this directory: ROOT=<dir> sh ./build.sh; boot with
# --hostfs root=<dir> --boot-args "-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1".
# lib/ is a copy of tests/userland/lib.
set -e
cd "$(dirname "$0")"
TC=/opt/unixnu-linux/CommandLineTools/usr/bin
CC="clang-19 -target x86_64-apple-macos26.0"
CF="-O2 -g -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -fno-stack-check -mno-red-zone -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -I."
mkdir -p b
$CC $CF -fPIC -c lib/sys.c -o b/sys-pic.o
$CC -fPIC -c lib/start.S -o b/start-pic.o
$CC -fPIC -c dyld_start.S -o b/dyld_start.o
$CC $CF -fPIC -c dyld.c -o b/dyld.o
$CC $CF -fPIC -c dyn.c -o b/dyn.o
echo "" > b/empty.c; $CC -c b/empty.c -o b/empty.o
$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -dylib -install_name /usr/lib/system/libsystem_kernel.dylib -o b/libSystem.B.dylib b/empty.o
$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -dylinker -dylinker_install_name /usr/lib/dyld -e __dyld_start -dead_strip_dylibs -o b/dyld b/dyld_start.o b/dyld.o b/sys-pic.o b/start-pic.o b/libSystem.B.dylib 2>&1 | grep -v "directory not found" || true
$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -execute -pie -e _main -o b/dyn b/dyn.o b/sys-pic.o b/start-pic.o b/libSystem.B.dylib "$@" 2>&1 | grep -v 'directory not found' || true
ls -la b/dyld b/dyn
$TC/otool -hv b/dyld b/dyn
$TC/otool -l b/dyn | grep -A3 "LC_LOAD_DYLINKER\|LC_MAIN\|LC_LOAD_DYLIB" | head -20
$TC/otool -l b/dyld | grep "cmd LC_" | sort | uniq -c
CFS="$CF -static -fno-pic"
$CC $CFS -c lib/sys.c -o b/sys.o
$CC -c lib/start.S -o b/start.o
$CC -c mtasm.S -o b/mtasm.o
for p in mtinit true; do
  $CC $CFS -c $p.c -o b/$p.o
  $TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start -o b/$p b/$p.o b/sys.o b/start.o b/mtasm.o 2>&1 | grep -v 'directory not found' || true
done
$CC $CFS -c csstat.c -o b/csstat.o
LDS="$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start b/csstat.o b/sys.o b/start.o b/mtasm.o"
$LDS -no_adhoc_codesign -o b/cs_unsigned 2>&1 | grep -v 'directory not found' || true
$LDS -adhoc_codesign -o b/cs_adhoc 2>&1 | grep -v 'directory not found' || true
# tampered: the signed binary with one byte of g_probe's second page changed after signing
python3 - b/cs_adhoc b/cs_tampered <<'PY'
import sys
d = bytearray(open(sys.argv[1], 'rb').read())
i = d.find(b'MTPROBE-MTPROBE-')
assert i > 0 and i % 4096 == 0, i
d[i + 4096 + 64] ^= 0x5a
open(sys.argv[2], 'wb').write(d)
PY
$TC/otool -l b/cs_adhoc | grep -c LC_CODE_SIGNATURE
$TC/otool -l b/cs_unsigned | grep -c LC_CODE_SIGNATURE || true
R=${ROOT:-/tmp/xm/mtroot}
[ ! -e $R ] || { echo "ROOT $R exists: pass a fresh directory"; exit 1; }; mkdir -p $R/System/Library/dyld $R/sbin $R/bin $R/dev $R/usr/lib $R/private/tmp $R/private/var $R/private/etc
ln -s private/tmp $R/tmp; ln -s private/var $R/var; ln -s private/etc $R/etc
install -m 0755 b/mtinit $R/sbin/launchd
mkdir -p $R/srroot3/sbin $R/srroot3/System/Library/dyld $R/srroot3/dev
install -m 0755 b/mtinit $R/srroot3/sbin/launchd
install -m 0755 b/true $R/bin/true
install -m 0755 b/cs_unsigned b/cs_adhoc b/cs_tampered $R/bin/
install -m 0755 b/dyn $R/bin/dyn
install -m 0755 b/dyld $R/usr/lib/dyld
echo "root ready: $R"
