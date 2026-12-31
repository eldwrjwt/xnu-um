# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part byexec: a64run as exec starts it (the Linux stand-in plays the kernel, A64SR_FAKE=exec...), with saved translations.
# There are no options then: the two fixed folders, and what the kernel says of the process. Not tested here: a signature with entitlements; macOS's own csops.
r=0
B=/private/var/db/xnu-um S=$B/a64sys H=$B/a64-hints E=/e/a64run
bad() { r=1; echo "BAD $*"; }
umask 022
mkdir /o/aside
# run NAME ENV...: d0 with fd as its dynamic linker; b: blocks from files, h: hints left. Every run must give the output of the first
run() { local n=$1; shift; env -i A64SR_FAKE=execempty A64SR_STATS=1 A64_APPLE0=security_config=0x0 A64_PROG=/g/d0 A64_DYLD=/usr/lib/dyld "$@" timeout -s KILL 60 bash -c 'exec -a /g/d0 "$@"' x $E > /o/$n 2> /o/${n}e; local c=$?
	[ $c = 0 ] && grep -q PASS /o/$n || bad "$n: rc $c"
	on=$(grep -c 'files used' /o/${n}e); b=$(grep -h 'files used' /o/${n}e | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1); b=${b:-0}; h=$(ls -A $H 2> /dev/null | wc -l)
	echo "$n: $([ $on = 1 ] && echo on || echo off), $b blocks from files, $h hints"; }
aside() { [ -z "$(ls -A $H)" ] || mv $H/* /o/aside/; }
keep() { timeout -s KILL 100 $E -N -c -A $S -H $H -F > /o/$1 2>&1 || bad "$1: rc $?"; }
# no folder: nothing. Only the folder for hints: nothing either
run none; [ $on$h = 00 ] || bad "none"
mkdir $H; chmod 1733 $H; run nosys; [ $on$h = 00 ] || bad "nosys"
mkdir -m 755 $S
# every translated program may use files. NOFILES: names from this list that are to stay without all the same. Asked before there are files
out() { [[ " ${NOFILES:-} " = *" $1 "* ]]; }
who="hard:A64SR_FLAGS=0x101 kill:A64SR_FLAGS=0x201 enforce:A64SR_FLAGS=0x1001 forcedlv:A64SR_FLAGS=0x11 lv:A64SR_FLAGS=0x2001 runtimelv:A64SR_FLAGS=0x12001 noflags:A64SR_FLAGS=none ent:A64SR_ENT=1 unclear:A64SR_ENT=-1 setid:A64SR_SETID=1"
for w in $who; do n=${w%%:*} v=${w#*:}; f=A64SR_FLAGS=1; run ${n}1 $f $v; if out $n; then [ $on$h = 00 ]; else [ $on = 1 ] && [ $b = 0 ] && [ $h = 2 ]; fi || bad "$n without files"; aside; done
run first A64SR_FLAGS=1; [ $on = 1 ] && [ $b = 0 ] && [ $h = 2 ] || bad "first"
for f in $H/*; do python3 -I -c "import sys,struct; b=open(sys.argv[1],'rb').read(); n,p,s,g=struct.unpack_from('<IIII',b,12); print(b[-4*n-p:-4*n].split(b'\0')[0].decode(), n, 'blocks, region', g)" $f; done | sort | tee /o/names
grep -q '^/g/d0 .*region 0' /o/names && grep -q '^/usr/lib/dyld .*region 0' /o/names || bad "names"
keep keep1; [ "$(ls $S | wc -l)" = 2 ] || bad "not two files"
aside
run plain A64SR_FLAGS=1; [ $on = 1 ] && [ $b -gt 20 ] && [ $h = 0 ] || bad "plain"; all=$b
for v in 0x10001 0x801 0x14010801; do run rt$v A64SR_FLAGS=$v; [ $on = 1 ] && [ $b = $all ] && [ $h = 0 ] || bad "flags $v"; done
for w in $who; do n=${w%%:*} v=${w#*:}; run ${n}2 A64SR_FLAGS=1 $v; if out $n; then [ $on$h = 00 ]; else [ $on = 1 ] && [ $b = $all ] && [ $h = 0 ]; fi || bad "$n with files"; done
# the kernel loaded another linker than the file with that name: it is left out, the program is not
cp /g/fd /o/fd2; run other A64SR_FLAGS=1 A64_DYLD=/o/fd2; [ $on = 1 ] && [ $b -gt 0 ] && [ $b -lt $all ] && [ $h = 0 ] || bad "other"
# environment variables that look like ours, and words that look like options, change nothing
run envs A64SR_FLAGS=1 A64RUN_A=/o/x A64RUN_H=/o/y; [ $b = $all ] || bad "envs"
# not root's alone: not used
chmod 775 $S; run open A64SR_FLAGS=1; [ $on$h = 00 ] || bad "open"; chmod 755 $S
# the first refusal ends all
chmod 000 $S; run refused A64SR_FLAGS=1; [ $on$h = 00 ] || bad "refused"; chmod 755 $S
chmod 000 $S/*; run files A64SR_FLAGS=1; [ $b = 0 ] && [ $h = 0 ] || bad "files"; chmod 644 $S/*
# with the region: the hint for the shared cache names the program
L=/opt/unixnu-linux; $L/llvm/bin/clang -target arm64e-apple-macos26.0 -march=armv8.5-a+pauth -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -fno-pic -static -I/gd -c /t/regcache.c -o /tmp/p.o &&
	$L/CommandLineTools/usr/bin/ld -arch arm64e -platform_version macos 26.0 26.0 -dylinker -dylinker_install_name /own/regcache -e _start -adhoc_codesign -o /o/regcache /tmp/p.o 2> /dev/null || bad "regcache does not build"
mkdir /o/s2; mv $S/* /o/s2/; run region A64SR_FAKE=execcache A64SR_FLAGS=1 A64_DYLD=/o/regcache; grep -la 'A64HINT' $H/* > /dev/null || bad "region: no hint"
for f in $H/*; do python3 -I -c "import sys,struct; b=open(sys.argv[1],'rb').read(); n,p,s,g=struct.unpack_from('<IIII',b,12); print(b[-4*n-p:-4*n].split(b'\0')[0].decode(), n, 'blocks, region', g)" $f; done | sort | tee /o/names2
grep -q '^/g/d0 .*region 1' /o/names2 || bad "region: no hint for the cache"
aside; mv /o/s2/* $S/
# files of an older build are not found, by neither way
if [ -x /old/a64run ]; then
mkdir -m 755 /o/old; timeout 60 /old/a64run -N -A /o/old -H $H -d /g/fd /g/d0 > /dev/null 2>&1; timeout 100 /old/a64run -N -A /o/old -H $H -F > /o/keepold 2>&1; [ "$(ls /o/old | wc -l)" = 2 ] || bad "old: not two files"
timeout 60 $E -N -s -A /o/old -d /g/fd /g/d0 > /dev/null 2> /o/olde; grep -h 'files used' /o/olde | grep -q ' 0 files used, 0 not usable' || bad "old files were looked at"
mkdir /o/s3; mv $S/* /o/s3/; cp /o/old/* $S/; run oldfiles A64SR_FLAGS=1; [ $on$b = 10 ] || bad "old"; aside
else echo "SKIPPED: files of an older build (OLD is not given)"; fi
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "BYEXEC PASS" || echo "BYEXEC FAIL"
exit $r
