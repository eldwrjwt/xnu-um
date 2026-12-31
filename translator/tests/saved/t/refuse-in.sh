# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part refuse: a refused open is the last one, and what programs with marks get. Our own programs only. The refusals here are
# those of file modes (EACCES); a real sandbox is not tested.
r=0
M=${M:-}; E="/e/a64run $M" S=/private/var/db/xnu-um/a64sys H=/private/var/db/xnu-um/a64-hints W="python3 -I /t/fmt4.py watch"
bad() { r=1; echo "BAD $*"; }
umask 022
[ "$(id -u)" != 0 ] || { echo "BAD as root nothing is refused"; exit 1; }
norm() { sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g' "$1"; }
from() { grep -h 'files used' "$1" | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1; }
opens() { grep -h 'saved translations: [0-9]* opens' "$1" | sed 's/.*translations: //'; }
aside() { mkdir -p /o/aside; mv $H/* /o/aside/ 2> /dev/null; }
D="-d /g/fd"
# NAME PROGRAM...: runs it, looks at output and exit code; seen = opens the kernel saw, own = what a64run says about them, h = hints
go() { local n=$1 x; shift; x=$($W /o/$n $S $H timeout -s KILL 100 $E -N -c -s -A $S -H $H $D "$@"); seen=${x% *}; [ "${x#* }" = 0 ] || bad "$n: rc ${x#* }"; diff <(norm /o/plain) <(norm /o/$n) > /dev/null || bad "$n: other output"
	own=$(opens /o/${n}e); b=$(from /o/${n}e); h=$(ls -A $H | wc -l); echo "$n: $own; the kernel saw $seen; ${b:-no} blocks from files, $h hints"; }
mkdir $S; mkdir $H; chmod 1733 $H
$E -N $D /g/d0 > /o/plain 2> /o/plaine || bad "plain: rc $?"
go first /g/d0; [ $h = 2 ] || bad "first: not two hints"; aside; cp /o/aside/* $H/
timeout -s KILL 100 $E -N -c -A $S -H $H -F > /o/keep 2>&1 || bad "keeper: rc $?"; [ "$(ls $S | wc -l)" = 2 ] || bad "not two files"
go use /g/d0; all=$b; [ "$all" -gt 0 ] && [ "$seen" -gt 2 ] || bad "use: nothing used, so this tests nothing"
# 1. the folder is refused: one open, no hint
BLOCK=$S go folder /g/d0; case $own in "1 opens; one was refused"*) ;; *) bad "folder: not one open" ;; esac; [ "$seen" = 0 ] && [ "$b" = 0 ] && [ $h = 0 ] || bad "folder"; aside
# 2, 3. one file is refused, each in turn: the first of the two, then nothing is loaded; the second, then the first one's code stays in use. No hint, no further open
none=0 some=0
for f in $S/*; do BLOCK=$f go file$((none + some)) /g/d0; case $own in *"one was refused"*) ;; *) bad "file: not refused" ;; esac; [ $h = 0 ] || bad "file: a hint after a refusal"; o=${own%% *}
	if [ "$b" = 0 ]; then none=$((none + 1)); [ $o = 2 ] && [ "$seen" = 1 ] || bad "first file: $o opens, seen $seen"; else some=$((some + 1)); [ "$b" -lt "$all" ] || bad "second file: used all the same"; [ "$seen" = $((o - 2)) ] || bad "second file: $o opens, seen $seen"; fi; aside; done
[ $none = 1 ] && [ $some = 1 ] || bad "files: $none and $some"
# 4. the folder for hints is refused: the first try is the last, there are two images
mv $S /o/sys-full; mkdir $S; BLOCK=$H go nohints /g/d0
n=$(opens /o/firste); n=$((${n%% *} - 2)); case $own in "$n opens; a hint was refused"*) ;; *) bad "hints: not $n opens" ;; esac; [ $h = 0 ] || bad "hints: a hint"	# Linux: the folder itself can be entered (O_PATH), the new file is refused
mv $S /o/sys-empty; mv /o/sys-full $S
# 5. another error is about one file only: a link in place of the first and of the second file
none=0; for f in $S/*; do mv $f /o/kept; ln -s /o/kept $f; go link$none /g/d0; none=$((none + 1)); case $own in *refused*) bad "link: ends everything" ;; esac; [ $h -gt 0 ] || bad "link: no hint"; mv $f /o/aside/link$none; mv /o/kept $f; aside; done
# 6. a marked copy has another code hash, so only the linker's file is used, and one hint is left: what an unmarked copy gets is the measure
python3 -I /t/fmt4.py flag /g/d0 /o/d0-0 4; go copy /o/d0-0; like="$b $h"; [ "$b" -gt 0 ] && [ $h = 1 ] || bad "copy: $like"; aside
# user, 31 Dec: every translated program may use files, so hard, kill, signed pages only, library validation (both marks), and one of them with the hardened runtime
# as well. NOFILES: marks that are to stay without all the same: no open at all, no hint
for m in 100 200 1000 2000 10 12000 10200; do python3 -I /t/fmt4.py flag /g/d0 /o/d0-$m $m || bad "flag $m"; go out$m /o/d0-$m
	if [[ " ${NOFILES:-} " = *" $m "* ]]; then [ "$own" = "0 opens; not for this program" ] && [ "$seen" = 0 ] && [ $h = 0 ]; else [ "$b $h" = "$like" ]; fi || bad "mark $m: $b $h"; aside; done
# 7. hardened runtime, restricted, both: from the fixed folder as any program (the marked copy has another code hash, so only the linker's file is used, and one hint is left)
S1=$S H1=$H S2=/o/other H2=/o/otherhints; cp -a $S $S2; mkdir $H2; chmod 1733 $H2
for m in 10000 800 10800; do python3 -I /t/fmt4.py flag /g/d0 /o/d0-$m $m; go fixed$m /o/d0-$m; [ "$b $h" = "$like" ] || bad "mark $m: $b $h, not $like"; aside
	# good files in another folder that an option names: not looked at. In the variables and in the program's own arguments: no effect
	S=$S2 H=$H2; go other$m /o/d0-$m; [ "$own" = "0 opens; not for this program" ] && [ "$seen" = 0 ] && [ $h = 0 ] || bad "mark $m: another folder"
	S=$S1 H=$H2; go otherhints$m /o/d0-$m; [ "$b $h" = "${like% *} 0" ] || bad "mark $m: another folder for hints: $b $h"
	S=$S1 H=$H1; x=$(A64_FOLDER=$S2 A64_HINTS=$H2 A64RUN_OPTIONS="-A $S2 -H $H2" DYLD_LIBRARY_PATH=$S2 PERF_BUILDID_DIR=$S2 TMPDIR=$S2 $W /o/words$m $S2 $H2 $E -N -c -s -A $S -H $H $D /o/d0-$m -A $S2 -H $H2); [ "${x% *}" = 0 ] && [ -z "$(ls -A $H2)" ] && [ "$(ls $S2 | wc -l)" = 2 ] || bad "mark $m: variables or arguments: $x"
	echo "variables and arguments $m: the kernel saw ${x% *} opens in the other folders, $(from /o/words${m}e) blocks from the fixed one"; [ "$(from /o/words${m}e)" = "${like% *}" ] || bad "mark $m: variables: other blocks"; aside; done
S=$S2 H=$H2; go plainother /g/d0; [ "$b" = "$all" ] || bad "an unmarked program does not use the other folder, so this tests nothing"; S=$S1 H=$H1
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "FMT4TEST PASS" || echo "FMT4TEST FAIL"
exit $r
