# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part own: the runs of part unmap in a build that measures each hold of the engine's lock both ways (owntime.h): by the clock and in the thread's own time,
# with how often the thread lost its processor or waited in it. Each run on two processors and on all four of the container: the test has up to four threads that want to run.
# FAIL: closing or giving back took more than 1 ms of own time, or the thread waited for something in a hold of more than 1 ms. Opening a file and a unit's first use are only printed.
r=0
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir /o/b
LL=/opt/unixnu-linux/llvm/bin/clang LD="/usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -adhoc_codesign"
$LL -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -I/gd -fPIC -c /n/unmap.c -o /o/b/unmap.o && $LD -o /o/b/unmap /o/b/unmap.o /gd/arm.tbd || exit 1
SMALL= LARGE=
for t in 2 3 4 5 6 7 8 9; do for k in "s 40" "l 1000"; do set -- $k; f=/o/b/$1$t
	$LL -target arm64-apple-macos26.0 -O2 -fPIC -DTAG=$t -DREP=$2 -c /n/dfile.c -o $f.o && $LD -dylib -install_name /own/dfile -o $f $f.o /gd/arm.tbd || exit 1
	[ $1 = s ] && SMALL="$SMALL $f" || LARGE="$LARGE $f"; done; done
ulimit -c 0
[ "$(nproc)" -ge 4 ] || bad "$(nproc) processors, not four or more: the runs with a spare one say nothing"
two=$(python3 -I -c 'import os; print(",".join(map(str, sorted(os.sched_getaffinity(0))[:2])))')
all=$(python3 -I -c 'import os; print(",".join(map(str, sorted(os.sched_getaffinity(0)))))')
S=/o/s H=/o/h; mkdir -m 755 $S; mkdir $H; chmod 1733 $H
go() { local n=$1 on=$2 w=$3 l=$4 c; shift 4; timeout -s KILL 400 taskset -c $on /e/own/a64run -N -c -s "$@" -d /g/gonel /o/b/unmap $w $l > /o/$n 2> /o/${n}e; c=$?
	[ $c = 0 ] && grep -q '^UNMAP PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: rc $c"; head -n 5 /o/$n; }; }
for k in 1 2; do go first$k-s $all first "$SMALL" -A $S -H $H; go first$k-l $all first "$LARGE" -A $S -H $H
	timeout -s KILL 400 /e/own/a64run -N -c -A $S -H $H -F > /o/keep$k 2>&1 || bad "keeper $k"; done
n=$(ls $S | grep -c 'a64$'); echo "$n files; two processors: $two, all: $all"; [ $n -ge 16 ] || bad "$n files for 16 libraries"
line() { grep -h "^own: $2:" /o/${1}e | tail -n 1; }	# the last one: the program's own; children of fork print before it
num() { grep -oE "$1" | grep -oE '[0-9]+' | tail -n 1; }
for m in "" -X; do for w in loop only; do for z in s l; do
	[ $z = s ] && t=2000 l=$SMALL || { t=300; l=$LARGE; }
	for p in two all; do n=$w-$z$m-$p; go $n ${!p} $w$t "$l" -A $S $m
		for x in open close give-back first-use; do echo "$n: $(line $n $x)"; done
		g=$(line $n give-back | num '[0-9]+ holds'); [ "${g:-0}" -ge $((t * 9 / 10)) ] || bad "$n: ${g:-no} give-backs: void"
		for x in close give-back; do v=$(line $n $x | num 'longest own [0-9]+ us, over 1 ms [0-9]+') q=$(line $n $x | num 'waited [0-9]+, neither')
			[ "${v:-9}" = 0 ] || bad "$n: $x: ${v:-?} times more than 1 ms of own time"; [ "${q:-9}" = 0 ] || bad "$n: $x: ${q:-?} holds of more than 1 ms in which the thread waited"; done
	done
done; done; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "OWNTIME PASS" || echo "OWNTIME FAIL"
exit $r
