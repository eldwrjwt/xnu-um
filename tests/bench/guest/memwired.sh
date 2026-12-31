#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/memwired.sh [SETTLE_S [OPEN_WAIT_S]]: where a GUI guest's wired and anonymous memory goes
# (coordinator, 2026-12-24: hostfs saw 404 MiB wired, 572 MiB anon at MEM=1G with Finder, TextEdit, Calculator and
# System Settings open). GUI=1 AUTOLOGIN=1.
#   1. wait for the Dock (uid 501), then SETTLE_S [60] s; open TextEdit, Calculator and System Settings (Finder runs
#      already) as uid 501, then OPEN_WAIT_S [90] s;
#   2. snapshots: vm_stat, sysctl vm / kern / named machdep.um nodes (never the whole subtree), zprint -s -w (zones and wired memory by tag and site,
#      including the boot / static kernelcache counts), ioalloccount, ioclasscount, kextstat, top by memory with
#      purgeable / compressed columns, and `faultsamp mem` (per-process footprint, wired, anon, compressed; footprint -a
#      wrote nothing in 180 s in the first run);
#   3. vm_stat again 30 s later (drift).
# Files in /private/var/tmp/xnu-um-perf (copied to runs/<id>/guest/ by bench.sh); "@@PERF mw ..." summary lines.
SETTLE=${1:-60}; OWAIT=${2:-90}
T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF mw error no Dock after 600 s"; break; }
	sleep 2
done
sleep "$SETTLE"
/usr/bin/vm_stat > $T/mw-vmstat-0.txt 2>&1
for a in TextEdit Calculator "System Settings"; do
	/bin/launchctl asuser 501 /usr/bin/open -a "$a" > $T/mw-open.txt 2>&1
	echo "@@PERF mw open $a rc=$? t=$(date +%T)"
	sleep 10
done
sleep "$OWAIT"
/bin/ps -axo pid=,uid=,rss=,vsz=,ucomm= > $T/mw-ps.txt 2>&1
for a in Finder TextEdit Calculator "System Settings"; do
	c=$(/usr/bin/pgrep -x "$a" | head -1)
	echo "@@PERF mw app $a pid=${c:-none}" | sed 's/System Settings/System_Settings/'
done
/usr/bin/vm_stat > $T/mw-vmstat-1.txt 2>&1
/usr/sbin/sysctl vm > $T/mw-sysctl-vm.txt 2>&1
/usr/sbin/sysctl hw.memsize hw.pagesize kern.num_threads kern.num_tasks kern.num_taskthreads kern.stack_size \
    kern.stack_depth_max kern.maxproc > $T/mw-sysctl-kern.txt 2>&1
# named machdep.um nodes only: reading the whole subtree (or sysctl -a) runs the machdep.um.osser_timing self-test on
# current kernels (20 x 1 MB serializations, ~725k pages wired/unwired, buffer growth until reboot; slimxnu 12-27)
for s in pool uchunk memsplit native freerep kfaults pmlock slide_runs slide_fallback slide_pages slide_inuse \
    dax_pages dax_maps dax_validated klazy; do
	/usr/sbin/sysctl machdep.um.$s 2>&1
done > $T/mw-sysctl-um.txt
/usr/bin/zprint -s -w > $T/mw-zprint.txt 2>&1
echo "@@PERF mw zprint rc=$? lines=$(wc -l < $T/mw-zprint.txt | tr -d ' ')"
/usr/sbin/ioalloccount > $T/mw-ioalloc.txt 2>&1
/usr/sbin/ioclasscount > $T/mw-ioclass.txt 2>&1
/usr/sbin/kextstat > $T/mw-kextstat.txt 2>&1
sleep 30
/usr/bin/vm_stat > $T/mw-vmstat-2.txt 2>&1
for f in 0 1 2; do
	w=$(grep 'wired down' $T/mw-vmstat-$f.txt | tr -dc '0-9')
	an=$(grep 'Anonymous pages' $T/mw-vmstat-$f.txt | tr -dc '0-9')
	fb=$(grep 'File-backed pages' $T/mw-vmstat-$f.txt | tr -dc '0-9')
	cm=$(grep 'occupied by compressor' $T/mw-vmstat-$f.txt | tr -dc '0-9')
	fr=$(grep 'Pages free' $T/mw-vmstat-$f.txt | tr -dc '0-9')
	echo "@@PERF mw vmstat$f wired=$w anon=$an file=$fb compressor=$cm free=$fr"
done
grep -E 'kern.num_threads|kern.num_tasks|kern.stack_size' $T/mw-sysctl-kern.txt | sed 's/^/@@PERF mw /'
# last, because the run before this order (20261224-103704) was OOM-killed on the host (+850 MiB in 5 s) while
# top -l 1 or faultsamp mem walked every task: each step is marked on the console and printed there directly
echo "@@PERF mw step faultsamp_mem start t=$(date +%s)"
/Library/xnu-um/perf/faultsamp mem
echo "@@PERF mw step faultsamp_mem end rc=$? t=$(date +%s)"
sleep 20
echo "@@PERF mw step top start t=$(date +%s)"
/usr/bin/top -l 1 -o mem -n 40 -stats pid,command,mem,purg,cmprs,vprvt,rprvt,threads
echo "@@PERF mw step top end rc=$? t=$(date +%s)"
sleep 20
kill $CAF 2> /dev/null
echo "@@PERF mw done"
