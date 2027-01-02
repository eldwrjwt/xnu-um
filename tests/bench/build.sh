#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build perfbench for both targets. Run in xnu-um-dev:   tests/bench/build.sh OUTDIR
#   OUTDIR/darwin/perfbench  macOS 26 x86_64 Mach-O: clang-19 + ld64.lld-19, linked against a stub libSystem with the
#                            real install name (stubs.c; there is no SDK in the images), ad-hoc signed; dyld binds the
#                            run root's libSystem at run time (the tests/tty method)
#   OUTDIR/linux/perfbench   the same source for the Linux host (native reference numbers)
# Both use clang-19 -O2, so the CPU loops get the same code generation.
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O/darwin" "$O/linux"
CC="clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -c "$D/stubs.c" -o "$O/darwin/stubs.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/darwin/libSystem.B.dylib" "$O/darwin/stubs.o"
$CC -c "$D/perfbench.c" -o "$O/darwin/perfbench.o"
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/perfbench.tmp" "$O/darwin/perfbench.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/perfbench.tmp" "$O/darwin/perfbench"
$CC -c "$D/faultsamp.c" -o "$O/darwin/faultsamp.o"   # macOS only (libproc, machdep.um.fault_log)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/faultsamp.tmp" "$O/darwin/faultsamp.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/faultsamp.tmp" "$O/darwin/faultsamp"
$CC -c "$D/appwin.c" -o "$O/darwin/appwin.o"   # macOS only (app launch / desktop idle, CoreGraphics via dlsym)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/appwin.tmp" "$O/darwin/appwin.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/appwin.tmp" "$O/darwin/appwin"
$CC -fblocks -c "$D/xpcdelay.c" -o "$O/darwin/xpcdelay.o"   # macOS only (XPC error delivery after a denied look-up)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/xpcdelay.tmp" "$O/darwin/xpcdelay.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/xpcdelay.tmp" "$O/darwin/xpcdelay"
$CC -c "$D/sbtime.c" -o "$O/darwin/sbtime.o"   # macOS only (where sandbox_init time goes)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/sbtime.tmp" "$O/darwin/sbtime.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/sbtime.tmp" "$O/darwin/sbtime"
$CC -c "$D/cpucap.c" -o "$O/darwin/cpucap.o"   # macOS only (SIMD level userland sees; LZFSE throughput)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/cpucap.tmp" "$O/darwin/cpucap.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/cpucap.tmp" "$O/darwin/cpucap"
$CC -c "$D/nulltrap.c" -o "$O/darwin/nulltrap.o"   # macOS only (null BSD / Mach round trips, commpage clocks)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/nulltrap.tmp" "$O/darwin/nulltrap.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/nulltrap.tmp" "$O/darwin/nulltrap"
$CC -c "$D/kdrec.c" -o "$O/darwin/kdrec.o"   # macOS only (kdebug recorder for launch timelines, tools/bench/kdtl.py)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/kdrec.tmp" "$O/darwin/kdrec.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/kdrec.tmp" "$O/darwin/kdrec"
$CC -c "$D/mmapb.c" -o "$O/darwin/mmapb.o"   # offscreen-surface churn: mmap + memset + munmap (also Linux below)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/mmapb.tmp" "$O/darwin/mmapb.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/mmapb.tmp" "$O/darwin/mmapb"
$CC -c "$D/scorebench.c" -o "$O/darwin/scorebench.o"   # scheme scorecard micro workloads (also Linux below)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/scorebench.tmp" "$O/darwin/scorebench.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/scorebench.tmp" "$O/darwin/scorebench"
$CC -c "$D/manythreads.c" -o "$O/darwin/manythreads.o"   # macOS only (threads that wait for each other in the kernel; scaling.py)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/manythreads.tmp" "$O/darwin/manythreads.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/manythreads.tmp" "$O/darwin/manythreads"
$CC -c "$D/memlimit.c" -o "$O/darwin/memlimit.o"   # macOS only (memory at and beyond the container's limit)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/memlimit.tmp" "$O/darwin/memlimit.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/memlimit.tmp" "$O/darwin/memlimit"
$CC -c "$D/manymaps.c" -o "$O/darwin/manymaps.o"   # macOS only (more mappings than Linux allows a process)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/manymaps.tmp" "$O/darwin/manymaps.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/manymaps.tmp" "$O/darwin/manymaps"
$CC -c "$D/manyprogs.c" -o "$O/darwin/manyprogs.o"   # macOS only (programs that share nothing do not wait for each other)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/manyprogs.tmp" "$O/darwin/manyprogs.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/manyprogs.tmp" "$O/darwin/manyprogs"
$CC -c "$D/manyvec.c" -o "$O/darwin/manyvec.o"   # macOS only (vector registers of more threads than the ring has room for)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/manyvec.tmp" "$O/darwin/manyvec.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/manyvec.tmp" "$O/darwin/manyvec"
$CC -c "$D/manyfiles.c" -o "$O/darwin/manyfiles.o"   # macOS only (file calls, and a program beside them that must not wait)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/manyfiles.tmp" "$O/darwin/manyfiles.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/manyfiles.tmp" "$O/darwin/manyfiles"
$CC -c "$D/mapwrite.c" -o "$O/darwin/mapwrite.o"   # macOS only (writes and mappings of one file agree)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/mapwrite.tmp" "$O/darwin/mapwrite.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/mapwrite.tmp" "$O/darwin/mapwrite"
$CC -c "$D/mapshare.c" -o "$O/darwin/mapshare.o"   # macOS only (shared memory and mapped files of programs that end)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/mapshare.tmp" "$O/darwin/mapshare.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/mapshare.tmp" "$O/darwin/mapshare"
$CC -c "$D/privstale.c" -o "$O/darwin/privstale.o"   # macOS only (a private mapping sees writes of others, um_fs_priv)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/privstale.tmp" "$O/darwin/privstale.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/privstale.tmp" "$O/darwin/privstale"
$CC -c "$D/holdlock.c" -o "$O/darwin/holdlock.o"   # macOS only (long waits for the record of um_stall=MS)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/holdlock.tmp" "$O/darwin/holdlock.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/holdlock.tmp" "$O/darwin/holdlock"
$CC -c "$D/tasklock.c" -o "$O/darwin/tasklock.o"   # macOS only (a walk of all tasks beside forks, test kernels)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/tasklock.tmp" "$O/darwin/tasklock.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/tasklock.tmp" "$O/darwin/tasklock"
$CC -c "$D/cfill.c" -o "$O/darwin/cfill.o"   # macOS only (more memory of XNU's own than the guest has: the compressor)
$LD -execute -e _main -adhoc_codesign -o "$O/darwin/cfill.tmp" "$O/darwin/cfill.o" "$O/darwin/libSystem.B.dylib"
mv -f "$O/darwin/cfill.tmp" "$O/darwin/cfill"
clang-19 -O2 -Wall -Wextra -Werror -pthread -o "$O/linux/scorebench.tmp" "$D/scorebench.c"
mv -f "$O/linux/scorebench.tmp" "$O/linux/scorebench"
clang-19 -O2 -Wall -Wextra -Werror -pthread -o "$O/linux/hostcost.tmp" "$D/hostcost.c"   # host unit costs (Linux kernel split)
mv -f "$O/linux/hostcost.tmp" "$O/linux/hostcost"
clang-19 -O2 -Wall -Wextra -Werror -o "$O/linux/syscount.tmp" "$D/syscount.c"   # host syscall counter (ptrace; perfrec PERFREC_SYSCOUNT)
mv -f "$O/linux/syscount.tmp" "$O/linux/syscount"
clang-19 -O2 -Wall -Wextra -Werror -pthread -o "$O/linux/mmapb.tmp" "$D/mmapb.c"
mv -f "$O/linux/mmapb.tmp" "$O/linux/mmapb"
clang-19 -O2 -Wall -Wextra -Werror -pthread -o "$O/linux/nullnat.tmp" "$D/nullnat.c"   # host reference for nulltrap's hot calls
mv -f "$O/linux/nullnat.tmp" "$O/linux/nullnat"
clang-19 -O2 -Wall -Wextra -Werror -pthread -o "$O/linux/perfbench.tmp" "$D/perfbench.c"
mv -f "$O/linux/perfbench.tmp" "$O/linux/perfbench"
sha256sum "$O/darwin/perfbench" "$O/darwin/faultsamp" "$O/darwin/appwin" "$O/darwin/xpcdelay" "$O/darwin/sbtime" "$O/darwin/cpucap" "$O/darwin/nulltrap" "$O/darwin/mmapb" "$O/darwin/kdrec" "$O/linux/perfbench" "$O/linux/mmapb" "$O/darwin/scorebench" "$O/linux/scorebench"
