# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part exechint: a program that ends by exec, as xpcproxy does, leaves its hints before, one for each file although it tries twice, and is served from files the next time.
# Then a shell that starts a program 20 times by fork and exec: its children leave no hint for it. Hints of several programs for one file are joined: one file is written for each.
# Only execve: the Linux stand-in has no posix_spawn that replaces the caller.
r=0 S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir /o/b; mkdir -m 755 $S; mkdir $H; chmod 1733 $H
LL=/opt/unixnu-linux/llvm/bin/clang
for p in execs other shell; do D=; case $p in other) D=-DEND ;; shell) D=-DFORKS ;; esac
	$LL -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror $D -I/gd -fPIC -c /n/execs.c -o /o/b/$p.o &&
		/usr/bin/ld64.lld-19 -arch arm64 -platform_version macos 26.0 26.0 -adhoc_codesign -o /o/b/$p /o/b/$p.o /gd/arm.tbd || exit 1; done
of() { grep -la "/o/b/$1" $H/* 2> /dev/null | wc -l; }	# hints for this program; execs itself never calls exit, so its hint can only be from before the exec
linker() { grep -la "/g/gonel" $H/* 2> /dev/null | wc -l; }
go() { local n=$1 c; shift; timeout -s KILL 100 /e/tiny/a64run -N -c -s "$@" -d /g/gonel /o/b/execs /o/b/other > /o/$n 2> /o/${n}e; c=$?
	[ $c = 0 ] && [ "$(tr '\n' ' ' < /o/$n)" = "EXECS goes EXECS END " ] || { bad "$n: rc $c"; head -n 5 /o/$n; }
	echo "$n: rc $c, hints for execs $(of execs), for other $(of other); $(grep -hoE '[0-9]+ files used.*from them' /o/${n}e | tr '\n' ';')"; }
go none
go first -A $S -H $H; [ "$(of execs)" = 1 ] || bad "not one hint before the exec"; [ "$(of other)" = 1 ] || bad "not one hint from the program that ends by exit"
keep() {	# NAME FOLDER: execs, other or shell, and the linker: so many files, however many hints
	local n f=$(ls -A $H | wc -l) w; timeout -s KILL 100 /e/tiny/a64run -N -c -A $2 -H $H -F > /o/$1 2>&1 || bad "$1"
	n=$(ls $2 | grep -c 'a64$') w=$(grep '^a64run: helper: .* hints taken' /o/$1); echo "$1: $f hints, $n files; $w"
	[ $n = 3 ] && [[ $w = *" $f hints taken, 3 files written, 0 dropped, 0 ignored"* ]] || bad "$1: not all hints taken, or not one file written for each of the three programs' files"; }
[ "$(linker)" = 2 ] || bad "$(linker) hints for the linker, not one from each of the two programs"
keep keep $S
go second -A $S -H $H; n=$(grep -c '^a64run: check: saved translations: .* 1 files, .* blocks not in them' /o/seconde); echo "files looked at before the end: $n"; [ $n -ge 4 ] || bad "second: the programs did not have their files"
mkdir /o/aside; [ -z "$(ls -A $H)" ] || mv $H/* /o/aside/
mkdir -m 755 /o/s2; timeout -s KILL 200 /e/tiny/a64run -N -c -s -A /o/s2 -H $H -d /g/gonel /o/b/shell /o/b/other > /o/shell 2> /o/shelle; c=$?
echo "shell: rc $c, $(grep -c 'EXECS END' /o/shell) programs started, hints for shell $(of shell), for other $(of other), for the linker $(linker)"
[ $c = 0 ] && grep -q 'SHELL END' /o/shell && [ "$(grep -c 'EXECS END' /o/shell)" = 20 ] || bad "shell: did not run right"
[ "$(of shell)" = 1 ] || bad "shell: not one hint for it"; [ "$(of other)" = 20 ] || bad "shell: not one hint from each program it started"
[ "$(linker)" = 21 ] || bad "shell: its children left hints for the linker before they became another program"
keep keep2 /o/s2
echo "not tested here: posix_spawn that replaces the caller (SETEXEC), as xpcproxy does it: only a macOS boot can show that"
[ $r = 0 ] && echo "EXECHINT PASS" || echo "EXECHINT FAIL"
exit $r
