# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part grow: does a program that changes its code, forks, or opens and closes a library grow? n/drop.c, dbig.c and dlarge.c are compiled here; libraries and gonel are the built ones (/g). forksee.py watches from outside.
r=0 S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir -m 755 $S; mkdir $H /o/b; chmod 1733 $H
LL=/opt/unixnu-linux/llvm/bin/clang
$LL -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -I/gd -fPIC -c /n/drop.c -o /o/b/drop.o || exit 1
/usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -adhoc_codesign -o /o/b/drop /o/b/drop.o /gd/arm.tbd || exit 1
$LL -target arm64-apple-macos26.0 -O2 -fPIC -c /n/dbig.c -o /o/b/dbig.o && /usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -dylib -install_name /own/dbig -adhoc_codesign -o /o/b/dbig /o/b/dbig.o /gd/arm.tbd || exit 1
for t in 1 2; do $LL -target arm64-apple-macos26.0 -O2 -fPIC -DTAG=$t -c /n/dlarge.c -o /o/b/dlarge$t.o && /usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -dylib -install_name /own/dlarge -adhoc_codesign -o /o/b/dlarge$t /o/b/dlarge$t.o /gd/arm.tbd || exit 1; done
L1=/g/dlib1 L2=/g/dlib2
go() { local n=$1 w=$2; shift 2; timeout -s KILL 400 ${E:-/e/tiny/a64run} -N -c -s "$@" -d /g/gonel /o/b/drop $L1 $L2 $w ${F:-} > /o/$n 2> /o/${n}e || bad "$n: rc $?"; grep -q '^DROP PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: output"; head -n 5 /o/$n; }
	echo "$n: $(grep -E '^(children|calls|openings)' /o/$n | tr '\n' ' ') $(tail -n 90 /o/${n}e | grep -hoE 'longest hold of the lock:.*|[0-9]+ blocks, [0-9]+ instructions translated into [0-9]+ bytes|[0-9]+ units dropped later|closed files that had.*|lock held.*|full code cache emptied [0-9]+ times' | tr '\n' ' ')"; }
for k in 1 2; do go first$k first -A $S -H $H; timeout -s KILL 240 /e/tiny/a64run -N -c -A $S -H $H -F > /o/keep$k 2>&1 || bad "keeper $k"; go warm$k "" -A $S -H $H; done
timeout -s KILL 240 /e/tiny/a64run -N -c -A $S -H $H -F > /o/keep3 2>&1 || bad "keeper 3"
waits() { local g; g=$(grep -hoE 'given back, [0-9]+' /o/${1}e | grep -oE '[0-9]+$' | sort -n | tail -n 1); [ "${g:-1}" = 0 ] || bad "$1: ${g:-?} closed files still wait at the end"; }  # the highest of the program and its children
grow() { local p=$1 m=$2; shift 2	# p: which build; two runs each
	for k in 1 2; do [ $p = s ] || { go fork120$m$k forkbusy120 "$@"; go only120$m$k onlyforkbusy120 "$@"; }; go swap120$p$m$k swapbusy120 "$@"; go open500$p$m$k openbusy500 "$@"
		F=/o/b/dbig; go fill160$p$m$k fillbusy160 -S "$@"; F=; n=$(grep -hoE 'emptied [0-9]+' /o/fill160$p$m${k}e | grep -oE '[0-9]+'); [ "${n:-0}" -ge 2 ] || bad "fill160$p$m$k: emptied ${n:-0} times, not 2 or more"
		L1=/o/b/dlarge1 L2=/o/b/dlarge2; go large50$p$m$k manybusy50 "$@"; L1=/g/dlib1 L2=/g/dlib2
		[ $m = n ] || for n in swap120 open500 fill160 large50; do waits $n$p$m$k; used $n$p$m$k; done
		[ $m = n ] || { n=$(grep -hoE '[0-9]+ given back' /o/large50$p$m${k}e | tail -n 1); [ "${n%% *}" -ge 49 ] 2>/dev/null || bad "large50$p$m$k: ${n:-nothing} of the large file, not 49 or more"; }; done; }
used() { [ "$(grep -oE '[0-9]+ files used' /o/${1}e | tail -n 1 | grep -oE '^[0-9]+')" -gt 0 ] 2>/dev/null || bad "$1: no file used, void"; }
# files of dlarge1 and 2, for both builds; then the runs
own() { local s=$1 h=$2; L1=/o/b/dlarge1 L2=/o/b/dlarge2; for k in 1 2; do go larger$3$k first -A $s -H $h; timeout -s KILL 240 $E -N -c -A $s -H $h -F > /o/keepl$3$k 2>&1 || bad "keeper $3$k"; done; L1=/g/dlib1 L2=/g/dlib2; }
E=/e/tiny/a64run; own $S $H p
grow p a -A $S; grow p x -A $S -X; grow p n
# one or two threads are kept at the door until 40 closed files wait for them; then they leave it at the same time, and both give files back. A build number of
# its own, so files of its own
for D in door door2; do E=/e/$D/a64run; mkdir -m 755 /o/s$D; mkdir /o/h$D; chmod 1733 /o/h$D; go first$D first -A /o/s$D -H /o/h$D; timeout -s KILL 240 $E -N -c -A /o/s$D -H /o/h$D -F > /o/keep$D 2>&1 || bad "keeper $D"
	for m in a x; do M=; [ $m = a ] || M=-X; for k in 1 2; do n=held120$D$m$k; go $n heldbusy120 -A /o/s$D $M; waits $n; used $n; l=$(grep -c '^test door: a thread leaves it' /o/${n}e); w=$(grep -hoE 'leaves it, [0-9]+' /o/${n}e | grep -oE '[0-9]+$' | sort -n | head -n 1)
		echo "$n: $l threads were kept, ${w:-0} closed files or more waited for each"; [ "$l" = $([ $D = door ] && echo 1 || echo 2) ] && [ "${w:-0}" -ge 40 ] || bad "$n: the door kept nothing"; done; done; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "GROW RUN OK" || echo "GROW RUN FAIL"
exit $r
