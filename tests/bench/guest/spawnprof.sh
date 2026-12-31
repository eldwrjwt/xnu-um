#!/bin/sh
# tests/bench/guest/spawnprof.sh [SETTLE_S [N]]: where one spawn's time goes (perf, coordinator 2026-12-27 01:xx).
# CLI boot. After SETTLE_S [90] s of quiet:
#   1. untimed-by-trace counts: "@@PERF sp ff STAGE ..." (machdep.um.fastfault / stats) around
#      a. `scorebench phase spawn 8` (posix_spawn(/usr/bin/true) + waitpid, back to back),
#      b. N [200] fork+execve(/usr/bin/true)+exit+wait from /bin/sh (`scorebench time forkexec /bin/sh -c LOOP`),
#      each followed by 12 s of quiet so the host's 10 s XNU_UM_SKAS_STATS dumps fall between the loops;
#   2. the same two loops again (spawn 3 s, N/4 forks) under kdrec (option vm) into $T/kd-sp.{raw,thr,cthr,hdr} for the
#      host-side phase split (scratch/perf/dpan/spph.py). "@@PERF memmark sp-*" marks each loop.
SETTLE=${1:-90}; N=${2:-200}
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
B=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/')
ff() { echo "@@PERF sp ff $1 uptime_s=$(( $(date +%s) - B )) $(/usr/sbin/sysctl -n machdep.um.fastfault 2> /dev/null) stats=$(/usr/sbin/sysctl -x machdep.um.stats 2> /dev/null | sed 's/.*Dump://' | tr -d ' ')"; }
mark() { echo "@@PERF memmark $1 uptime_s=$(( $(date +%s) - B ))"; }
LOOP="i=0; while [ \$i -lt $N ]; do /usr/bin/true; i=\$((i+1)); done"
LOOPT="i=0; while [ \$i -lt $((N / 4)) ]; do /usr/bin/true; i=\$((i+1)); done"
sleep "$SETTLE"
ff pre
mark sp-spawn-0
$P/scorebench phase spawn 8
mark sp-spawn-1
ff spawn
sleep 12
ff quiet1
mark sp-fork-0
$P/scorebench time forkexec /bin/sh -c "$LOOP"
mark sp-fork-1
ff fork
sleep 12
ff quiet2
[ -e "$T/kd-sp.stop" ] && mv "$T/kd-sp.stop" "$T/kd-sp.stop.old.$$"
$P/kdrec run "$T/kd-sp" 60 512 vm > "$T/kd-sp.out" 2>&1 &
KDP=$!
sleep 2
mark sp-kspawn-0
$P/scorebench phase spawn 3
mark sp-kspawn-1
sleep 1
mark sp-kfork-0
$P/scorebench time kforkexec /bin/sh -c "$LOOPT"
mark sp-kfork-1
sleep 1
: > "$T/kd-sp.stop"
wait $KDP
echo "@@PERF sp kd $(grep -a '@@PERF kd' $T/kd-sp.out | tr '\n' ' ')"
ff end
echo "@@PERF sp done"
