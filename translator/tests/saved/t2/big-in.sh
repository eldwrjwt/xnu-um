# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part big: the shared cache in stretches (AOT.md section 25). A stand-in region of our own: 60 stretches, 302,400 blocks (mkbig.py, regbig.c).
r=0 H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir $H /o/b; chmod 1733 $H; export A64SR_FAKE=large A64SR_FILE=/o/b/cache
python3 -I /t/mkbig.py /o/b/cache || exit 1
L=/opt/unixnu-linux; $L/llvm/bin/clang -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -fPIC -I/gd -c /n/regbig.c -o /tmp/p.o &&
	$L/CommandLineTools/usr/bin/ld -arch arm64 -platform_version macos 26.0 26.0 -dylinker -dylinker_install_name /own/regbig -e __start -adhoc_codesign -o /o/b/regbig /tmp/p.o || exit 1
val() { grep -hoE "$2" "/o/$1e" | tail -n 1 | grep -oE '[0-9]+' | head -n 1; }	# NAME PATTERN: the first number in the last match
# go NAME BUILD "OPTIONS" FIRST COUNT PAGE PAGES THREADS: runs, checks the output, one line of figures
go() { local n=$1 e=$2 o=$3; shift 3; timeout -s KILL 240 $e -R -c -s $o -d /o/b/regbig /g/d0 "$@" > /o/$n 2> /o/${n}e; local c=$?; [ $c = 0 ] && grep -q '^REGBIG PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: rc $c"; tail -n 5 /o/${n}e; }
	echo "$n: $(grep -hoE 'the largest size.*|[0-9]+ blocks, [0-9]+ instructions translated into [0-9]+ bytes in [0-9]+ us|[0-9]+ files used, .*taken from them in [0-9]+ us|[0-9]+ of these blocks were looked up|[0-9]+ stretches asked for.*|lock held: [0-9]+ files opened.*|hints: [0-9]+, for [0-9]+ blocks, in [0-9]+ us|translations: [0-9]+ opens.*' /o/${n}e | tr '\n' ';')"; }
is() { local v; v=$(val "$1" "$2"); [ "${v:-none}" = "$3" ] || bad "$1: '$2' is ${v:-none}, not $3"; }
blocks() { local v; v=$(val "$1" 'units, [0-9]+ blocks'); [ "${v:-0}" -ge "$2" ] && [ "$v" -le $(($2 + 400)) ] || bad "$1: ${v:-none} blocks from files, not $2 (and up to 400 of the program itself)"; }
keep() { local n=$1 e=$2 s=$3 t0; shift 3; t0=$(date +%s%N); timeout -s KILL 600 $e -c -A $s -H $H "$@" -F 2>&1 | cat > /o/keep$n; [ ${PIPESTATUS[0]} = 0 ] || bad "keeper $n"
	echo "keeper $n: $(grep -h 'hints taken' /o/keep$n | sed 's/.*helper: //; s/ (not a.*//'), $(( ($(date +%s%N) - t0) / 1000000 )) ms, largest worker $(grep -hoE 'at once [0-9]+' /o/keep$n | grep -oE '[0-9]+' | sort -n | tail -n 1) KiB, joined $(grep -c 'joined into one' /o/keep$n), $(ls $s | grep -c 'a64$') files $(du -cb $s/*.a64 | tail -n 1 | cut -f1) bytes, $(ls $s | grep -c 'old$') replaced"
	[ -z "$(ls -A $H)" ] || bad "keeper $n: hints left"; [ -z "$(find $s -name '*.new')" ] || bad "keeper $n: half a file"; ! grep -h DROPPED /o/keep$n || [ "${D:-}" ] || bad "keeper $n: dropped"; }
E=/e/a64run T=/e/tiny/a64run S=/o/s1; mkdir -m 755 $S
# all of it: without files, then the first run, then from the files, copied and mapped; one thread and four
go none1 $E "" 0 60 0 40 1; go none2 $E "" 0 60 0 40 1; go none4 $E "" 0 60 0 40 4
go first $E "-A $S -H $H" 0 60 0 40 1; echo "hints: $(ls $H | wc -l), $(du -cb $H/* | tail -n 1 | cut -f1) bytes, the largest $(ls -lS $H | awk 'NR == 2 {print $5}')"; keep first $E $S
[ "$(ls $S | wc -l)" -ge 60 ] || bad "first: fewer than 60 files"
for m in "" -X; do for k in 1 2; do go all$m$k $E "-A $S -H $H $m" 0 60 0 40 1; blocks all$m$k 302400; is all$m$k '[0-9]+ stretches asked' 60; is all$m$k 'stretches refused: [0-9]+' 0; is all$m$k '[0-9]+ with files' 60; done
	go four$m $E "-A $S -H $H $m" 0 60 0 40 4; is four$m '[0-9]+ stretches asked' 60
	# only what is used is opened
	go few$m $E "-A $S -H $H $m" 7 2 0 10 1; is few$m '[0-9]+ stretches asked' 2; blocks few$m 2520; done
echo "after the second runs: $(ls $H | wc -l) hints"; keep second $E $S
# nothing there: each stretch is asked for once, however many blocks are looked up
mkdir -m 755 /o/s2; go missing $E "-A /o/s2" 0 60 0 40 1; is missing '[0-9]+ stretches asked' 60; n=$(val missing 'translations: [0-9]+ opens'); [ "${n:-999}" -le 130 ] || bad "missing: $n opens for 60 stretches"
# two programs add to the same stretches; a third gets both parts
S=/o/s3; mkdir -m 755 $S; go partA $E "-A $S -H $H" 10 4 0 20 1; go partB $E "-A $S -H $H" 10 4 15 24 1; keep parts $E $S
for m in "" -X; do go parts$m $E "-A $S -H $H $m" 10 4 0 39 1; blocks parts$m $((4 * 39 * 126)); done
# more than eight pieces: they are joined, one program has the old ones mapped meanwhile, nothing is lost, and the replaced ones count and leave first
S=/o/s4; mkdir -m 755 $S
for i in 0 1 2 3 4 5 6 7; do go piece$i $T "-A $S -H $H" 20 10 $((i * 4)) 4 1 > /tmp/say; cat /tmp/say >> /o/pieces; keep piece$i $T $S > /tmp/say; tail -n 1 /tmp/say >> /o/pieces; done; echo "eight pieces: $(ls $S | grep -c 'a64$') files"; tail -n 1 /o/pieces
[ "$(ls $S | grep -c '\.7\.a64$')" -ge 10 ] || bad "not eight pieces of each"
mkfifo /tmp/go; exec 9<> /tmp/go; for m in "" -X; do timeout -s KILL 200 $T -R -c -s -A $S $m -d /o/b/regbig /g/d0 20 10 0 32 1 pause < /tmp/go > /o/held$m 2> /o/held${m}e & done
for i in $(seq 100); do [ "$(cat /o/held /o/held-X | grep -c waiting)" = 2 ] && break; sleep 0.1; done
go piece8 $T "-A $S -H $H" 20 10 32 4 1; keep join $T $S; printf 'xx' >&9; wait
grep -q 'joined into one' /o/keepjoin || bad "nothing was joined"; [ "$(ls $S | grep -c 'old$')" -ge 80 ] || bad "the replaced files are not there"
for m in "" -X; do grep -q '^REGBIG PASS' /o/held$m || bad "held$m: a program that had the old files"; echo "held$m: $(grep -hoE '[0-9]+ files used.*from them|[0-9]+ stretches asked for.*' /o/held${m}e | tr '\n' ';')"; go joined$m $T "-A $S -H $H $m" 20 10 0 36 1; blocks joined$m $((10 * 36 * 126)); done
live=$(du -cb $S/*.a64 | tail -n 1 | cut -f1); go piece9 $T "-A $S -H $H" 20 1 36 2 1; keep limit $T $S -L $((live / 1048576 + 2)); [ "$(ls $S | grep -c 'old$')" -lt 80 ] || bad "limit: no replaced file left"
go afterlimit $T "-A $S" 20 10 0 36 1; blocks afterlimit $((10 * 36 * 126))	# only replaced files went
# a damaged unit: the pieces are joined without it, then its blocks are added again
F=$(ls -S $S/*.a64 | head -n 1); python3 -I /f/fmt2.py flip $F code; go hurt $T "-A $S -H $H" 20 10 0 36 1; keep hurt $T $S; go healed $T "-A $S" 20 10 0 36 1; blocks healed $((10 * 36 * 126)); is healed '[0-9]+ damaged' 0
# a header that is wrong in the only file of a stretch
S=/o/s5; mkdir -m 755 $S; go one $T "-A $S -H $H" 5 1 0 2 1; keep one $T $S; printf '\x55' | dd of=$(ls $S/*.a64 | head -n 1) bs=1 seek=40 conv=notrunc 2> /dev/null; go head $T "-A $S -H $H" 5 1 0 2 1; keep head $T $S; go again $T "-A $S" 5 1 0 2 1; blocks again 252
# limits, made small in this build: 1,000 starts a hint, 7 hints a process. 4,914 blocks are 5 hints and the program itself has one; the next stretch gets none, and says so
W=/e/few/a64run S=/o/s6; mkdir -m 755 $S; go cut $W "-A $S -H $H" 30 2 0 39 1; echo "small limits: $(ls $H | wc -l) hints, the largest $(ls -lS $H | awk 'NR == 2 {print $5}') bytes; $(grep -h CUT /o/cute | cut -c1-200)"
[ "$(ls $H | wc -l)" = 6 ] || bad "cut: not 6 hints"; grep -q 'CUT: no hint for .* with 4914 blocks: a process leaves 7 hints at most' /o/cute || bad "cut: not said"; keep cut $W $S; go uncut $W "-A $S" 30 1 0 39 1; blocks uncut $((39 * 126))
# a file that is too large is dropped with its place
D=1; S=/o/s7; mkdir -m 755 $S; go large /e/low/a64run "-A $S -H $H" 40 1 0 39 1; keep large /e/low/a64run $S; D=; grep -q 'DROPPED: the hint for .* (shared cache, the 4 MiB from +0xa000000 on) with 4914 block starts: the file would have more than 65536 bytes' /o/keeplarge || bad "large: not said"
# the folder goes out of reach while the program runs: one refusal, no further open, right output
S=/o/s1; for m in "" -X; do timeout -s KILL 100 $E -R -c -s -A $S -H $H $m -d /o/b/regbig /g/d0 0 6 0 39 1 pause < /tmp/go > /o/shut$m 2> /o/shut${m}e & p=$!
	for i in $(seq 100); do grep -q waiting /o/shut$m && break; sleep 0.1; done; chmod 0 $S; printf x >&9; wait $p; chmod 755 $S; grep -q '^REGBIG PASS' /o/shut$m || bad "shut$m"
	echo "shut$m: $(grep -hoE '[0-9]+ stretches asked for.*|translations: [0-9]+ opens.*' /o/shut${m}e | tr '\n' ';')"; is shut$m '[0-9]+ with files' 1; is shut$m 'stretches refused: [0-9]+' 5; [ -z "$(ls -A $H)" ] || bad "shut$m: a hint after the refusal"; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "BIGTEST PASS" || echo "BIGTEST FAIL"
exit $r
