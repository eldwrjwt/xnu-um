#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# objcpre.sh [SETTLE 90]: are the dyld shared cache's objc / Swift pre-optimizations in effect, and is the icon cache
# reused across boots (coordinator 12-26 10:3x, after P-PERF29)? GUI + AUTOLOGIN boot, untimed, run as root by mkcmd's
# runner. Read-only apart from launching / quitting Calculator.
#   1. objcpre dyld: dyld's SPI view (cache optimized, some image overridden, Swift optimizations version, ...).
#   2. objcpre run x6, alternating default / OBJC_DISABLE_PREOPTIMIZATION=YES, then once with
#      OBJC_PRINT_PREOPTIMIZATION=YES (libobjc's own verdict, stderr kept in the guest and summarized).
#   3. Calculator through `open --env` as uid 501 in its session: first launch of this boot (icon check: does
#      iconservicesagent open the GPU again?) with OBJC_PRINT_PREOPTIMIZATION=YES and the Swift prespecializations log;
#      then 2 x (default, SWIFT_DEBUG_ENABLE_SHARED_CACHE_PROTOCOL_CONFORMANCES=0) and 1 x OBJC_DISABLE_PREOPTIMIZATION=YES,
#      each: Calculator's CPU (ps time) 20 s after it appears, then quit.
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf/op
SETTLE=${1:-90}
mkdir -p $T; chmod 1777 $T
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
echo "@@PERF op dock_up $(date +%T)"
for a in Terminal Calculator TextEdit; do
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		w=0
		while /usr/bin/pgrep -x "$a" > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
		/usr/bin/pkill -KILL -x "$a" 2>/dev/null
	fi
done
S0=/Library/Caches/com.apple.iconservices.store
echo "@@PERF op icon store before: $(ls $S0 2>/dev/null | wc -l | tr -d ' ') files"
sleep "$SETTLE"
$P/objcpre dyld
for i in 1 2 3; do
	$P/objcpre run | sed "s/^@@PERF op run/@@PERF op run default $i/"
	OBJC_DISABLE_PREOPTIMIZATION=YES $P/objcpre run | sed "s/^@@PERF op run/@@PERF op run nopreopt $i/"
done
OBJC_PRINT_PREOPTIMIZATION=YES $P/objcpre run > /dev/null 2> $T/own-print.err
echo "@@PERF op own print: $(wc -l < $T/own-print.err | tr -d ' ') lines"
grep -E "is ENABLED|is DISABLED|selector opt|pre-sorted|pre-registered|not pre-optimized|metaclass lookups|libobjc is not" $T/own-print.err | head -12 | sed "s/^/@@PERF op own /"
echo "@@PERF op own honoring $(grep -c 'honoring preoptimized selectors' $T/own-print.err) IGNORING $(grep -c 'IGNORING' $T/own-print.err) reading-manually $(grep -c 'reading classes manually' $T/own-print.err)"
grep -E "IGNORING|reading classes manually" $T/own-print.err | head -5 | sed "s/^/@@PERF op own /"

calc() {   # calc LABEL [VAR=VAL ...]: launch Calculator as 501 with the given environment, CPU 20 s after it appears
	lab=$1; shift
	ev=""
	for e in "$@"; do ev="$ev --env $e"; done
	echo "@@PERF op calc $lab start $(date +%T)"
	# shellcheck disable=SC2086
	/bin/launchctl asuser 501 /usr/bin/perl -e '$( = $) = 20; $< = $> = 501; exec @ARGV' \
	    /usr/bin/open -n -a Calculator $ev --stdout $T/calc-$lab.out --stderr $T/calc-$lab.err
	w=0; pid=""
	while [ -z "$pid" ] && [ $w -lt 120 ]; do pid=$(/usr/bin/pgrep -x Calculator | head -1); [ -z "$pid" ] && sleep 0.25; w=$((w + 1)); done
	sleep 20
	echo "@@PERF op calc $lab pid ${pid:-none} cpu $(/bin/ps -o time= -p "${pid:-1}" 2>/dev/null | tr -d ' ') err_lines $(wc -l < $T/calc-$lab.err 2>/dev/null | tr -d ' ')"
	/bin/launchctl asuser 501 $P/appwin quit Calculator > /dev/null 2>&1
	w=0
	while /usr/bin/pgrep -x Calculator > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
	/usr/bin/pkill -KILL -x Calculator 2>/dev/null
	sleep 8
}
calc first OBJC_PRINT_PREOPTIMIZATION=YES SWIFT_DEBUG_ENABLE_LIB_PRESPECIALIZED_LOGGING=1 SWIFT_DEBUG_VALIDATE_SHARED_CACHE_PROTOCOL_CONFORMANCES=1
E=$T/calc-first.err
grep -E "is ENABLED|is DISABLED|selector opt|pre-sorted|pre-registered|not pre-optimized|metaclass lookups|Prespecializations library: Got|validation" $E | head -14 | sed "s/^/@@PERF op calc-first /"
echo "@@PERF op calc-first honoring $(grep -c 'honoring preoptimized selectors' $E) IGNORING $(grep -c 'IGNORING' $E) reading-manually $(grep -c 'reading classes manually' $E) conformance-mismatch $(grep -c 'Checking conformance' $E)"
grep -E "IGNORING|reading classes manually|Checking conformance" $E | head -5 | cut -c1-300 | sed "s/^/@@PERF op calc-first /"
echo "@@PERF op icon store after first: $(ls $S0 2>/dev/null | wc -l | tr -d ' ') files, newest $(ls -t $S0 2>/dev/null | head -1)"
for i in 1 2; do
	calc d$i
	calc s$i SWIFT_DEBUG_ENABLE_SHARED_CACHE_PROTOCOL_CONFORMANCES=0
done
calc o1 OBJC_DISABLE_PREOPTIMIZATION=YES
echo "@@PERF op done"
