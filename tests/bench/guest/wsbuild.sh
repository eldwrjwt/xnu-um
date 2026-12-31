#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# wsbuild.sh ORDER [SETTLE 60 [WSECS 60]]: build-type CLI load for um_ws (coordinator 12-27 14:3x (1)): many different
# short programs (about 20 binaries, about 540 execs per pass: generate sources with awk, then per file sed, grep, tr,
# cut, sort, uniq, wc, cksum, cp, cmp, head, tail, gzip, basename; then find, xargs, cat, paste, bc, tar, diff, ls,
# stat, date, env, id, uname), not one binary repeated. ORDER = the machdep.um.ws value of each pass, e.g.
# "3 0 0 3 3 0 0 3 3 0" (a mirrored boot uses "0 3 3 0 0 3 3 0 0 3"). Pass 1 of a boot runs on a cold page cache and,
# when ws=3, is the learning run of every program (first-run cost; compare with pass 1 of the mirrored boot, which is
# off); the first ws=3 pass after an off pass 1 is learning on a warm cache. Every pass is an untraced window
# ("@@PERF loopstart tgs-bN WSECS", "@@PERF tg mark bN-0/1") for the host poller (gc/thrcsw4.py: container CPU, PSI,
# memory), timed by scorebench time, with machdep.um.ws_st / machdep.um.fastfault / machdep.um.stats read just outside
# the window. Each pass writes into its own new directory /private/var/tmp/xnu-um-perf/wsb-<boot time>/pN (guest only).
# FE ["3 0 0 3"] / FES [6] (4th / 5th arguments, coordinator 14:5x): after the passes, one forkexec window per value
# of FE (machdep.um.ws set, 2 s untimed warm-up, then `scorebench phase forkexec FES` between "@@PERF tg mark feK-0/1",
# lines "@@PERF tg win feK ws=W forkexec ...", @@WSC counters around). machdep.um.ws_us is logged at the start.
# Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
ORDER=${1:?order}; SETTLE=${2:-60}; WSECS=${3:-60}; FE=${4:-3 0 0 3}; FES=${5:-6}
B=/private/var/tmp/xnu-um-perf/wsb-$(/bin/date +%H%M%S); /bin/mkdir -p $B
cat > $B/bt.sh <<'X'
D=$1; /bin/mkdir -p $D/src $D/out
/usr/bin/awk -v D=$D 'BEGIN{for(i=0;i<40;i++){f=sprintf("%s/src/f%02d.c",D,i); for(j=0;j<200;j++) printf "int f%d_%d(int x){return x*%d+%d;}\n",i,j,j,i > f; close(f)}}'
for f in $D/src/*.c; do
	b=$(/usr/bin/basename $f .c)
	/usr/bin/sed 's/int/long/g' $f > $D/out/$b.i
	/usr/bin/grep -c long $D/out/$b.i > $D/out/$b.n
	/usr/bin/tr a-z A-Z < $D/out/$b.i | /usr/bin/cut -c1-20 | /usr/bin/sort | /usr/bin/uniq > $D/out/$b.u
	/usr/bin/wc -l $D/out/$b.u > $D/out/$b.w
	/usr/bin/cksum $D/out/$b.i > $D/out/$b.k
	/bin/cp $D/out/$b.k $D/out/$b.k2
	/usr/bin/cmp -s $D/out/$b.k $D/out/$b.k2
	/usr/bin/head -5 $D/out/$b.u | /usr/bin/tail -2 > /dev/null
	/usr/bin/gzip -c $D/out/$b.i > $D/out/$b.gz
done
/usr/bin/find $D/out -name '*.n' | /usr/bin/xargs /bin/cat | /usr/bin/paste -sd+ - | /usr/bin/bc > $D/total
/usr/bin/tar -cf $D/out.tar -C $D out
/usr/bin/diff -r $D/out $D/out > /dev/null
/bin/ls -l $D/out | /usr/bin/wc -l > /dev/null
/usr/bin/stat -f %z $D/out.tar > /dev/null
/bin/date > /dev/null; /usr/bin/env > /dev/null; /usr/bin/id > /dev/null; /usr/bin/uname -a > /dev/null
/bin/cat $D/total
X
st() { /usr/sbin/sysctl -x machdep.um.stats | sed 's/.*Dump://' | tr -d ' '; }
ctr() { echo "@@WSC $1 pid=$(/bin/sh -c 'echo $$') epoch=$(/bin/date +%s) st=$(st) ff=$(/usr/sbin/sysctl -n machdep.um.fastfault | tr ' ' ',') ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"; }
echo "@@PERF tg begin wsbuild order='$ORDER' settle=$SETTLE ncpu=$(/usr/sbin/sysctl -n hw.ncpu) ws=$(/usr/sbin/sysctl -n machdep.um.ws) ws_us=$(/usr/sbin/sysctl -n machdep.um.ws_us 2>/dev/null) fe='$FE' fes=$FES dir=$B"
sleep "$SETTLE"
n=0
for w in $ORDER; do
	n=$((n + 1))
	/usr/sbin/sysctl machdep.um.ws=$w > /dev/null
	echo "@@PERF loop""start tgs-b$n $WSECS"
	ctr b$n-0
	sleep 3
	echo "@@PERF tg mark b$n-0"
	$SB time b$n /bin/sh $B/bt.sh $B/p$n | sed "s/^@@PERF sc time /@@PERF tg build ws=$w pass=$n /"
	echo "@@PERF tg mark b$n-1"
	ctr b$n-1
	echo "@@PERF tg out b$n total=$(/bin/cat $B/p$n/total 2>/dev/null) files=$(/bin/ls $B/p$n/out 2>/dev/null | /usr/bin/wc -l | tr -d ' ')"
	sleep 4
done
k=0
for w in $FE; do
	k=$((k + 1))
	/usr/sbin/sysctl machdep.um.ws=$w > /dev/null
	$SB phase forkexec 2 > /dev/null
	echo "@@PERF loop""start tgs-fe$k 30"
	ctr fe$k-0
	sleep 3
	echo "@@PERF tg mark fe$k-0"
	$SB phase forkexec "$FES" | sed "s/^@@PERF sc /@@PERF tg win fe$k ws=$w /"
	echo "@@PERF tg mark fe$k-1"
	ctr fe$k-1
	sleep 4
done
/usr/sbin/sysctl machdep.um.ws=0 > /dev/null
echo "@@PERF tg done"
