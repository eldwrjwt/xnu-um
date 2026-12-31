# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Inside the container of build.sh: our own arm64 test programs. /p = programs, /n = saved/n, /t = unit, /o = new output folder. Each has the linker's ad-hoc signature with 4 KiB hashes.
set -euo pipefail
trap 'echo "peak $(cat /sys/fs/cgroup/memory.peak)"' EXIT
LL=/opt/unixnu-linux/llvm/bin/clang TC=/opt/unixnu-linux/CommandLineTools/usr/bin
LD=/usr/bin/ld64.lld-19		# reads .tbd files, which $TC/ld can not
V="-platform_version macos 26.0 26.0" A=arm64-apple-macos26.0 E=arm64e-apple-macos26.0
W="-Wall -Wextra -Werror" F="-ffreestanding -fno-builtin"; CF="-O2 $F -fno-stack-protector $W"
ALL=-march=armv8.5-a+crypto+sha3+sm4+fp16+fp16fml+dotprod+flagm+rcpc+pauth
mkdir /tmp/b; cd /tmp/b
# bare: static programs, plain arm64 and arm64e
for t in $A: $E:e; do e=${t#*:}
	for f in insn m1; do $LL -target ${t%:*} $ALL $CF -I/p/bare -fno-pic -static -c /p/bare/$f.c -o $f$e.o; done
	$TC/ld -arch arm64$e $V -static -e _start -adhoc_codesign -o /o/m1$e m1$e.o insn$e.o
done
for f in p3 sigs; do $LL -target $E $ALL $CF -fno-pic -static -c /p/linked/$f.c -o $f.o; $TC/ld -arch arm64e $V -static -e _start -adhoc_codesign -o /o/$f $f.o; done
$LL -target $E -march=armv8.5-a+pauth $CF -fno-pic -static -c /p/linked/pac.c -o pac.o; $TC/ld -arch arm64e $V -static -e _start -adhoc_codesign -o /o/pac pac.o
# in the place of the dynamic linker
one() { $LL -target $A -march=armv8.5-a+pauth $CF -fPIC -c /p/linked/$1.c -o $2.o; $TC/ld -arch arm64 $V -dylinker -dylinker_install_name /own/$2 -e __start -adhoc_codesign -o /o/$2 $2.o; }
one fd fd; cp fd.o /o/fd.o
for f in reg fill asks pfz susp sigw maps rt adv pq; do $LL -target $A $CF -fPIC -I/src -c /p/linked/$f.c -o $f.o; $TC/ld -arch arm64 $V -dylinker -dylinker_install_name /own/$f -e __start -adhoc_codesign -o /o/$f $f.o; done
$LL -target $A $CF -fPIC -I/src -c /p/linked/moves2.c -o moves.o; $TC/ld -arch arm64 $V -dylinker -dylinker_install_name /own/moves -e __start -adhoc_codesign -o /o/moves moves.o
python3 -I /t/nofix.py /o/sigw
$LL -target $A $CF -fPIC -DGONE_LINKER -c /p/linked/gone.c -o gonel.o; $TC/ld -arch arm64 $V -dylinker -dylinker_install_name /own/gone -e _start -adhoc_codesign -o /o/gonel gonel.o
# started by one of these
$LL -target $A -march=armv8.5-a+pauth $CF -fPIC -c /p/linked/d0.c -o d0.o; $LD -arch arm64 $V -adhoc_codesign -o /o/d0 d0.o /p/linked/arm.tbd
$LL -target $A $CF -fPIC -c /p/linked/gone.c -o gone.o; $LD -arch arm64 $V -adhoc_codesign -o /o/gone gone.o /p/linked/arm.tbd
$LL -target $A $CF -fPIC -c /p/linked/lib.c -o golib.o; $LD -arch arm64 $V -dylib -install_name /own/golib -adhoc_codesign -o /o/golib golib.o /p/linked/arm.tbd
$LL -target $A $CF -I/p/linked -fPIC -c /n/drop.c -o drop.o; $LD -arch arm64 $V -adhoc_codesign -o /o/drop drop.o /p/linked/arm.tbd
for t in 1 2; do $LL -target $A $CF -DTAG=$t -fPIC -c /n/dlib.c -o dlib$t.o; $LD -arch arm64 $V -dylib -install_name /own/dlib$t -adhoc_codesign -o /o/dlib$t dlib$t.o /p/linked/arm.tbd; done
# fp: floating point and faults; two of them made by a script
FP="$CF -fno-pic -fno-asynchronous-unwind-tables -I/p/fp -static"
clang-19 -target $A $FP -fno-math-errno -ffp-contract=off -c /p/fp/pf.c -o pf.o; $TC/ld -arch arm64 $V -static -e _start -adhoc_codesign -o /o/pf pf.o
for f in frt oldval; do python3 -I /p/fp/$f.py $f.S; $LL -target $A -c $f.S -o $f.s.o; $LL -target $A $FP -c /p/fp/$f.c -o $f.o; $TC/ld -arch arm64 $V -static -e _start -adhoc_codesign -o /o/$f $f.o $f.s.o; done
# guest: for a test VM with Apple's own arm64 dyld and libSystem
mkdir /o/guest; G=/o/guest
$LL -target $A -O2 -fno-stack-protector $W -c /p/bare/../guest/m2.c -o m2.o; $LD -arch arm64 $V -adhoc_codesign -o $G/m2 m2.o /p/linked/arm.tbd
for f in d1 own; do $LL -target $A -march=armv8.5-a+pauth $CF -I/p/linked -fPIC -c /p/guest/$f.c -o $f.o; done
$LD -arch arm64 $V -dylib -install_name @executable_path/libown.dylib -adhoc_codesign -o $G/libown.dylib own.o /p/linked/arm.tbd
$LD -arch arm64 $V -adhoc_codesign -o $G/d1 d1.o $G/libown.dylib /p/linked/arm.tbd
for f in te rf; do $LL -target $A -O2 -fno-stack-protector $W -c /p/guest/$f.c -o $f.o; $LD -arch arm64 $V -adhoc_codesign -o $G/$f $f.o /p/guest/$f.tbd; done
clang-19 -target x86_64-apple-macos26.0 $CF -c /p/guest/nat.c -o nat.o; $LD -arch x86_64 $V -no_adhoc_codesign -o $G/nat nat.o /p/guest/nat.tbd
cd /o; find . -type f ! -name '*.log' | sort | xargs sha256sum
echo "PROGRAMS OK"
