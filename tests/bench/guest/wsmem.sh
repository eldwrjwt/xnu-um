#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# wsmem.sh [SETTLE 60 [N1 1000 [N2 10000]]]: um_ws memory bound (coordinator 12-27 14:3x (3)): guest and host memory
# after N1 and after N2 execs. The switch is set from boot (boot-arg um_ws=0 or 3; one boot per arm, same sequence),
# nothing here changes it. Execs cycle over every program of the list below that exists (more distinct programs than
# um_ws's table of 96 programs, so eviction is exercised; each run with stdin /dev/null and an argument that makes it
# exit at once). Memory marks "@@PERF memmark wsm-0 / wsm-N1 / wsm-N2" for the host's memmon.py (container anon, shmem,
# per process kind), and in the guest at each mark: vm_stat (free, wired, active, compressor), machdep.um.ws_st, and
# zprint's three largest zones. No timing is taken from this boot (memory only). Writes no files. Nothing is deleted.
# Leak trend (wsk1, coordinator 14:5x): also a mark every STEP [2500] execs (wsm-dN), then phase 2: NREP [6000]
# execs of one program repeated (/usr/bin/true), marks wsm-rN every STEP and wsm-r-end, then idle 30 s (wsm-r-idle30).
SETTLE=${1:-60}; N1=${2:-1000}; N2=${3:-10000}; STEP=${4:-2500}; NREP=${5:-6000}
L="/bin/cat /bin/chmod /bin/cp /bin/date /bin/dd /bin/df /bin/echo /bin/ed /bin/expr /bin/hostname /bin/link /bin/ln
/bin/ls /bin/mkdir /bin/mv /bin/pax /bin/ps /bin/pwd /bin/realpath /bin/sleep /bin/stty /bin/test /bin/bash /bin/zsh
/bin/ksh /bin/tcsh /bin/dash /usr/bin/awk /usr/bin/basename /usr/bin/bc /usr/bin/cal /usr/bin/cksum /usr/bin/cmp
/usr/bin/comm /usr/bin/csplit /usr/bin/cut /usr/bin/diff /usr/bin/dirname /usr/bin/du /usr/bin/env /usr/bin/expand
/usr/bin/false /usr/bin/fold /usr/bin/getconf /usr/bin/getopt /usr/bin/grep /usr/bin/gzip /usr/bin/head /usr/bin/hexdump
/usr/bin/iconv /usr/bin/id /usr/bin/join /usr/bin/jot /usr/bin/lam /usr/bin/locale /usr/bin/logname /usr/bin/look
/usr/bin/md5 /usr/bin/nice /usr/bin/nl /usr/bin/od /usr/bin/paste /usr/bin/pr /usr/bin/printenv /usr/bin/printf
/usr/bin/rev /usr/bin/seq /usr/bin/sort /usr/bin/split /usr/bin/stat /usr/bin/sum /usr/bin/tail /usr/bin/tee /usr/bin/tr
/usr/bin/true /usr/bin/tsort /usr/bin/tty /usr/bin/uname /usr/bin/unexpand /usr/bin/uniq /usr/bin/units /usr/bin/users
/usr/bin/uuencode /usr/bin/uudecode /usr/bin/vis /usr/bin/unvis /usr/bin/wc /usr/bin/what /usr/bin/which /usr/bin/who
/usr/bin/whoami /usr/bin/xargs /usr/bin/zcat /usr/bin/bzip2 /usr/bin/bunzip2 /usr/bin/xz /usr/bin/tar /usr/bin/cpio
/usr/bin/zip /usr/bin/unzip /usr/bin/base64 /usr/bin/xxd /usr/bin/col /usr/bin/colrm /usr/bin/column /usr/bin/fmt
/usr/bin/groups /usr/bin/hostinfo /usr/bin/machine /usr/bin/sed /usr/bin/uptime /usr/bin/banner /usr/bin/apply
/usr/bin/compress /usr/bin/uncompress /usr/bin/rs /usr/bin/ul /usr/bin/patch /usr/bin/ditto /usr/bin/plutil
/usr/bin/sw_vers /usr/bin/file /usr/bin/openssl /usr/bin/sqlite3 /usr/bin/perl /usr/bin/find /usr/bin/lsvfs /usr/bin/pagesize
/usr/bin/arch /usr/bin/csrutil /usr/bin/tput /usr/bin/w /usr/bin/last"
E=""; ne=0
for p in $L; do [ -x "$p" ] && { E="$E $p"; ne=$((ne + 1)); }; done
mark() {
	echo "@@PERF memmark wsm-$1"
	echo "@@WSM $1 epoch=$(/bin/date +%s) execs=$2 ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"
	echo "@@WSM $1 vm $(/usr/bin/vm_stat | /usr/bin/awk -F: '/Pages free|Pages wired|Pages active|occupied by compressor/{gsub(/[ .]/,"",$2); n=$1; gsub(/ /,"_",n); printf "%s=%s ", n, $2}')"
	echo "@@WSM $1 zones $(/usr/bin/zprint -d 2>/dev/null | /usr/bin/sort -k2 -n -r 2>/dev/null | /usr/bin/head -3 | /usr/bin/tr -s ' ' | /usr/bin/tr '\n' '|')"
}
echo "@@PERF tg begin wsmem settle=$SETTLE n1=$N1 n2=$N2 programs=$ne ws=$(/usr/sbin/sysctl -n machdep.um.ws)"
sleep "$SETTLE"
mark 0 0
i=0
while [ $i -lt "$N2" ]; do
	for p in $E; do
		"$p" --version < /dev/null > /dev/null 2>&1
		i=$((i + 1))
		[ $i -eq "$N1" ] && { sleep 5; mark $N1 $i; }
		[ $((i % STEP)) -eq 0 ] && [ $i -lt "$N2" ] && { sleep 5; mark d$i $i; }
		[ $i -ge "$N2" ] && break
	done
done
sleep 5
mark $N2 $i
sleep 30
mark $N2-idle30 $i
j=0
while [ $j -lt "$NREP" ]; do
	/usr/bin/true
	j=$((j + 1))
	[ $((j % STEP)) -eq 0 ] && { sleep 5; mark r$j $((i + j)); }
done
sleep 5
mark r-end $((i + j))
sleep 30
mark r-idle30 $((i + j))
echo "@@PERF tg done"
