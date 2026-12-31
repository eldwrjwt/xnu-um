# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part lazy: a block of a saved unit that is first used after its page changed (n/lazy.c, dlazy.c, and regbig.c's `change` in the stand-in region). Copied and mapped. Our own programs only.
r=0 S=/o/sys H=/o/hints E=/e/tiny/a64run
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir -m 755 $S; mkdir $H /o/b; chmod 1733 $H
L=/opt/unixnu-linux; CC="$L/llvm/bin/clang -target arm64-apple-macos26.0 -O2 -Wall -Wextra -Werror -fPIC" LD="/usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -adhoc_codesign"
$CC -ffreestanding -fno-builtin -fno-stack-protector -I/gd -c /n/lazy.c -o /tmp/lazy.o && $LD -o /o/b/lazy /tmp/lazy.o /gd/arm.tbd || exit 1
for t in TAG=1 TAG=2 FILL; do n=dlazy${t#TAG=}; $CC -D$t -c /n/dlazy.c -o /tmp/$n.o && $LD -dylib -install_name /own/dlazy -o /o/b/$n /tmp/$n.o /gd/arm.tbd || exit 1; done
python3 -I /t/mkbig.py /o/b/cache || exit 1
$CC -ffreestanding -fno-builtin -fno-stack-protector -I/gd -c /n/regbig.c -o /tmp/p.o &&
	$L/CommandLineTools/usr/bin/ld -arch arm64 -platform_version macos 26.0 26.0 -dylinker -dylinker_install_name /own/regbig -e __start -adhoc_codesign -o /o/b/regbig /tmp/p.o || exit 1
say() { echo "$1: $(grep -hoE '[0-9]+ files used, .*dropped later|[0-9]+ of these blocks were looked up|lock held: [0-9]+ files opened.*' /o/${1}e | tail -n 3 | tr '\n' ';')"; }
val() { grep -hoE "$2" "/o/$1e" | tail -n 1 | grep -oE '[0-9]+' | head -n 1; }
go() { local n=$1 w=$2; shift 2; timeout -s KILL 200 $E -N -c -s "$@" -d /g/gonel /o/b/lazy /o/b/dlazy1 /o/b/dlazy2 $w > /o/$n 2> /o/${n}e || { bad "$n: rc $?"; tail -n 4 /o/${n}e; }; grep -q '^LAZY PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: output"; head -n 8 /o/$n; }; say $n; }
keep() { timeout -s KILL 200 $E -N -c -A $S -H $H -F 2>&1 | cat > /o/$1; [ ${PIPESTATUS[0]} = 0 ] || bad "$1"; ! grep -h DROPPED /o/$1 || bad "$1: dropped"; }
go none ""; go make make -A $S -H $H; keep keep1
# all functions of both libraries are in the files, so what lazy gets of them comes from there; most of them are never looked up in one turn
for m in "" -X; do for k in 1 2 3; do go lazy$m$k "" -A $S $m; b=$(val lazy$m$k '[0-9]+ units, [0-9]+ blocks'); u=$(val lazy$m$k '[0-9]+ of these blocks'); [ "${b:-0}" -gt 0 ] && [ "${u:-0}" -gt 0 ] || bad "lazy$m$k: nothing from files, void"; done; go small$m "" -S -A $S $m; done
# the shared cache's stand-in
export A64SR_FAKE=large A64SR_FILE=/o/b/cache
reg() { local n=$1; shift; timeout -s KILL 200 $E -R -c -s "$@" -d /o/b/regbig /g/d0 7 2 0 2 1 $W > /o/$n 2> /o/${n}e < /dev/null || { bad "$n: rc $?"; tail -n 4 /o/${n}e; }; grep -q '^REGBIG PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: output"; head -n 8 /o/$n; }; say $n; }
W="pause /o/b/dlazyFILL"; reg rnone; W=; reg rmake -A $S -H $H; timeout -s KILL 200 $E -c -A $S -H $H -F > /o/keep2 2>&1 || bad "keep2"
W="pause /o/b/dlazyFILL"; for m in "" -X; do reg region$m -A $S $m; [ "$(val region$m '[0-9]+ with files')" -gt 0 ] 2> /dev/null || bad "region$m: no stretch from files, void"; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "LAZYTEST PASS" || echo "LAZYTEST FAIL"
exit $r
