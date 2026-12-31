#!/bin/sh
# g1cli.sh [SETTLE 20]: CLI correctness / cost check for G1 native anonymous memory (boot-arg um_native_anon=1).
# Kernel snapshots (vm_stat faults and zero fills, machdep.um.native / fdefer / fa) around: cliwork.sh's sh8 and mix,
# an anonymous-memory loop (perfbench micro pagefault ops if present, else dd through /dev/zero into a shell pipe),
# and a fork / exec churn. memmarks for memmon. "@@PERF g1cli done" at the end.
P=/Library/xnu-um/perf
echo "@@PERF profstart"   # perfrec PERFREC_CONT=1: one perf recording from here to the end of the boot
# machine: per-site pmap lock counters (s1 kernel) from here; dumped by snap
/usr/sbin/sysctl -w machdep.um.pmlock_reset=1 2>&1 | sed "s/^/@@PERF g1 pmlock_reset /"
SETTLE=${1:-20}
snap() {
	/usr/bin/vm_stat | /usr/bin/awk -v L="$1" '/Translation faults/ {f=$3} /Pages zero filled/ {z=$4}
	    /Pages copy-on-write/ {c=$3} END {gsub(/\./, "", f); gsub(/\./, "", z); gsub(/\./, "", c);
	    printf "@@PERF g1 snap %s vm faults=%s zerofill=%s cow=%s\n", L, f, z, c}'
	for s in machdep.um.native machdep.um.fdefer machdep.um.fa machdep.um.fastfault machdep.um.kfaults machdep.um.spin_yield machdep.um.cpustate; do
		echo "@@PERF g1 snap $1 sysctl $(/usr/sbin/sysctl $s 2>&1 | tr '\n' ' ')"
	done
	# u64[5]: as_batch calls, as_batch ops, ref/mod-emulation faults, vm_fault user faults, fault-around (machine)
	echo "@@PERF g1 snap $1 stats $(/usr/sbin/sysctl -x machdep.um.stats 2>&1 | tr '\n' ' ')"
	# machine's fault census (s1 kernel on): one line per region x access x outcome, cumulative
	/usr/sbin/sysctl -n machdep.um.fcensus 2>&1 | sed "s/^/@@PERF g1 snap $1 fcensus /"
	for s in pmlock uchunk; do /usr/sbin/sysctl -n machdep.um.$s 2>&1 | sed "s/^/@@PERF g1 snap $1 $s /"; done
}
snap start
sh $P/cliwork.sh "$SETTLE"
snap work
echo "@@PERF memmark churn0"
/usr/bin/time -p sh -c 'i=0; while [ $i -lt 400 ]; do /bin/ls / > /dev/null; /usr/bin/true; i=$((i + 1)); done' 2>&1 |
    sed 's/^/@@PERF g1cli churn /'
/usr/bin/time -p sh -c 'i=0; while [ $i -lt 20 ]; do /bin/dd if=/dev/zero bs=1m count=64 2>/dev/null | /usr/bin/wc -c > /dev/null; i=$((i + 1)); done' 2>&1 |
    sed 's/^/@@PERF g1cli dd /'
echo "@@PERF memmark churn1"
snap end
echo "@@PERF profstop"   # perfrec: closes cpu-all.json (host CPU of the pass)
echo "@@PERF g1cli done"
