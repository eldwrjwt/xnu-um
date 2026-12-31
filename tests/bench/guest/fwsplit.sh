#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# fwsplit.sh [SETTLE 60 [NB 3 [NFE 2 [FES 6]]]]: fault split by backing and type (coordinator 12-27 16:0x), untimed,
# um_ws off (not set here; the live kernel has none). NB passes of wsbuild.sh's build load (about 540 execs each), then
# NFE forkexec windows of FES s. Around each window: machdep.um.fwatch='*' (counts every process; the write clears
# the counters), pid of a fresh sh (pid delta = processes created), machdep.um.stats (hex u64[5]) before and after,
# then machdep.um.fwstat and machdep.um.fwtasks after ("@@FW WIN ..." lines). Analysis: scratch/perf/rl/fwsum.py.
# Writes only under /private/var/tmp/xnu-um-perf/fws-*. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; NB=${2:-3}; NFE=${3:-2}; FES=${4:-6}
B=/private/var/tmp/xnu-um-perf/fws-$(/bin/date +%H%M%S); /bin/mkdir -p $B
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
pid() { /bin/sh -c 'echo $$'; }
w0() { /usr/sbin/sysctl machdep.um.fwatch='*' > /dev/null; echo "@@FW $1 begin pid=$(pid) st=$(st)"; }
w1() {
	echo "@@FW $1 end pid=$(pid) st=$(st)"
	echo "@@FW $1 fwstat $(/usr/sbin/sysctl -n machdep.um.fwstat)"
	/usr/sbin/sysctl -n machdep.um.fwtasks | sed "s/^/@@FW $1 task /"
}
echo "@@PERF tg begin fwsplit settle=$SETTLE nb=$NB nfe=$NFE fes=$FES ncpu=$(/usr/sbin/sysctl -n hw.ncpu) ws=$(/usr/sbin/sysctl -n machdep.um.ws 2>/dev/null) fwatch=$(/usr/sbin/sysctl -n machdep.um.fwatch 2>&1 | head -c 40)"
sleep "$SETTLE"
$SB phase forkexec 2 > /dev/null
n=0
while [ $n -lt "$NB" ]; do
	n=$((n + 1))
	w0 b$n
	$SB time b$n /bin/sh $B/bt.sh $B/p$n | sed "s/^@@PERF sc time /@@PERF tg build pass=$n /"
	w1 b$n
	sleep 2
done
k=0
while [ $k -lt "$NFE" ]; do
	k=$((k + 1))
	w0 fe$k
	$SB phase forkexec "$FES" | sed "s/^@@PERF sc /@@PERF tg win fe$k /"
	w1 fe$k
	sleep 2
done
/usr/sbin/sysctl machdep.um.fwatch= > /dev/null 2>&1
echo "@@PERF tg done"
