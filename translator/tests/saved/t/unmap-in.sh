# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part unmap: files are closed and given back by some threads while another one attaches and runs others, and a fork loop beside it (n/unmap.c, n/dfile.c).
# tiny: as built. unmap: 3 ms between the engine's lock and each unmapping. unmapopen: the same, but attaching does not wait for the unmapping: there the test has to fail, else it shows nothing.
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
start() { local n=$1 b=$2 w=$3 l=$4; shift 4; timeout -s KILL 400 /e/$b/a64run -N -c -s "$@" -d /g/gonel /o/b/unmap $w $l > /o/$n 2> /o/${n}e; }
val() { grep -hoE "$2" "/o/$1e" | grep -oE '[0-9]+' | sort -n | tail -n 1; }	# NAME PATTERN with one number: the highest of the program and its children
right() { grep -q '^UNMAP PASS' /o/$1 && ! grep -q BAD /o/$1; }
go() {	# NAME BUILD WORD FILES OPTIONS
	local n=$1 b=$2 w=$3 c v; start "$@"; c=$?
	[ $c = 0 ] && right $n || { bad "$n: rc $c"; head -n 5 /o/$n; tail -n 3 /o/${n}e; }
	echo "$n: rc $c; $(grep -E '^(opened|right|children)' /o/$n | tr '\n' ' ') $(tail -n 40 /o/${n}e | grep -hoE '[0-9]+ files used, [0-9]+ not usable|units not used: .* without room|closed files that had.*|lock held: .*|code cache emptied [0-9]+ times' | tr '\n' ';')"
	[ "$w" != first ] && [[ " $* " = *" -A "* ]] || return 0
	w=${w//[a-z]/}	# the program itself used a file at every opening, gave nearly all of them back, and none waits at the end
	v=$(val $n '[0-9]+ files used'); [ "${v:-0}" -ge "$w" ] || bad "$n: ${v:-no} files used, not $w: void"
	v=$(val $n '[0-9]+ given back'); [ "${v:-0}" -ge $((w * 9 / 10)) ] || bad "$n: ${v:-no} files given back, not $((w * 9 / 10)) or more: void"
	v=$(val $n '[0-9]+ with a thread that may'); [ "${v:-1}" = 0 ] || bad "$n: ${v:-?} closed files still wait at the end"
	for v in '[0-9]+ not usable' '[0-9]+ damaged' '[0-9]+ files without room'; do [ "$(val $n "$v")" = 0 ] || bad "$n: '$v' is $(val $n "$v"), not 0"; done; }
files() {	# BUILD: its files; each build has a number of its own, so none of another one's
	local b=$1 s=/o/s-$1 h=/o/h-$1 k; mkdir -m 755 $s; mkdir $h; chmod 1733 $h
	for k in 1 2; do go first$k-s-$b $b first "$SMALL" -A $s -H $h; go first$k-l-$b $b first "$LARGE" -A $s -H $h
		timeout -s KILL 400 /e/$b/a64run -N -c -A $s -H $h -F > /o/keep$k-$b 2>&1 || bad "keeper $k $b"; done
	k=$(ls $s | grep -c 'a64$'); echo "$b: $k files"; [ $k -ge 16 ] || bad "$b: $k files for 16 libraries"; }
files tiny
for k in 1 2; do
	go none-s$k tiny loop1000 "$SMALL"; go none-l$k tiny loop100 "$LARGE"
	for m in "" -X; do for w in loop only; do go $w-s$m$k tiny ${w}2000 "$SMALL" -A /o/s-tiny $m; go $w-l$m$k tiny ${w}300 "$LARGE" -A /o/s-tiny $m; done; done
done
files unmap
for k in 1 2 3; do for w in loop only; do go slow-$w-s$k unmap ${w}400 "$SMALL" -A /o/s-unmap -X; go slow-$w-l$k unmap ${w}100 "$LARGE" -A /o/s-unmap -X; done; done
# the control: the same runs without the wait in AttachSaved
files unmapopen; seen=0
for k in 1 2 3; do n=open-$k; start $n unmapopen only400 "$SMALL" -A /o/s-unmapopen -X; c=$?; [ $c = 0 ] && right $n || seen=$((seen + 1)); echo "$n: rc $c, $(grep -c BAD /o/$n) lines BAD, $(val $n '[0-9]+ files used') files used; first: $(grep -m 1 BAD /o/$n || tail -n 1 /o/${n}e | cut -c1-200)"; done
echo "control: $seen of 3 runs with the fault put back in fail"; [ $seen -gt 0 ] || bad "control: the fault is not seen, so the runs above say nothing about it"
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "UNMAPTEST PASS" || echo "UNMAPTEST FAIL"
exit $r
