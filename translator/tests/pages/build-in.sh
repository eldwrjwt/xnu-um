# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Inside the container of run.sh: the programs, and host four times: today (the engine as it is), pages (with the table), pagesck (that with the engine's assertions), same (PAGES=same).
set -euo pipefail
trap 'echo "peak $(cat /sys/fs/cgroup/memory.peak)"' EXIT
LL=/opt/unixnu-linux/llvm/bin/clang LD="/opt/unixnu-linux/CommandLineTools/usr/bin/ld -arch arm64 -platform_version macos 26.0 26.0 -static -e _start -adhoc_codesign"
W="-Wall -Wextra -Werror" A=arm64-apple-macos26.0
F="-O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables -ffp-contract=off $W -I/m/programs/fp -I/m/programs/bare -I/m/pages"
X=-march=armv8.5-a+crypto+sha3+sm4+fp16+fp16fml+dotprod+flagm+rcpc+pauth
mkdir -p /o/prog /o/obj; cd /o/obj
for f in check loops; do $LL -target $A -march=armv8.5-a $F -fno-pic -static -c /m/pages/$f.c -o $f.o; $LD -o /o/prog/$f $f.o; done
$LL -target $A $X $F -fno-pic -static -c /m/programs/bare/insn.c -o insn.o; $LL -target $A $X $F -fno-pic -static -c /m/pages/os_pages.c -o os.o; $LD -o /o/prog/insn insn.o os.o
for f in frt oldval; do python3 -I /m/programs/fp/$f.py $f.S; $LL -target $A -c $f.S -o $f.s.o; $LL -target $A $F -fno-pic -static -c /m/programs/fp/$f.c -o $f.o; $LD -o /o/prog/$f $f.o $f.s.o; done
clang-19 $F -fno-pic -static -nostdlib -o /o/prog/loops-native /m/pages/loops.c
b() { mkdir -p /o/$1; cd /o/$1; make -j"$JOBS" -f /m/pages/pages.mk T=linux DYN=$2 ND=$3 PAGES=$4; }
b today /dyn -DNDEBUG ''
b pages /dynp -DNDEBUG 1
b pagesck /dynp '' 1
b same /dynp '' same
echo "BUILD OK"
