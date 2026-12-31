#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# score-native.sh [LANE 0 [NCPU 3 [SECS 10 [SETTLE 5 [SCEN 0 [FILES 0]]]]]]: native Linux beside the guest scorecard. Runs the same
# tests/bench/guest/score.sh, with SB = the Linux build of tests/bench/scorebench.c (scratch/perf/build/score/
# scorebench-linux, staged by the perf agent's build) and FINDROOT = the pristine macOS export's /System ($M/root/System,
# read-only), in the xnu-um-dev container on NCPU cpus of timing lane LANE (bootslot XNU_UM_BOOT_TIMED=1, like a
# guest boot), no network. Output: scratch/perf/runs/scorenat.DATE.XXXX/console.log (plus the host load before and
# after); then tools/bench/score.py prints it. Nothing is deleted.
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); K=$(dirname "$R"); S=$K/scratch/perf; M=${M:-$K/macos26}
if [ "${1:-}" = "--inner" ]; then   # inside bootslot: XNU_UM_CPUSET = the lane's cpus
	D=$2; NCPU=$3; SECS=$4; SETTLE=$5; SCEN=${6:-0}; FILES=${7:-0}
	CPUS=$(echo "$XNU_UM_CPUSET" | tr , '\n' | head -n "$NCPU" | paste -sd, -)
	B=/k${S#"$K"}/build/score/scorebench-linux
	{
		echo "@@PERF native lane cpus=$CPUS of $XNU_UM_CPUSET load $(cut -d' ' -f1-3 /proc/loadavg)"
		echo "@@PERF native scorebench sha256=$(sha256sum "$S/build/score/scorebench-linux" | cut -c1-16) host_kernel=$(uname -r)"
	} > "$D/console.log"
	"$R/tools/drun.sh" --memory=1024m --memory-swap=1024m --cpuset-cpus="$CPUS" --network=none \
	    --name "xnu-um-perf-scorenat-$$" -u "$(id -u):$(id -g)" -v "$R":"/k${R#"$K"}":ro \
	    -v "$S/build/score":"/k${S#"$K"}/build/score":ro -v "$M/root/System":"/k${M#"$K"}/root/System":ro \
	    -e SB="$B" -e SCENDIR=/tmp/scen.$$ -e FWDIR=/tmp -e FINDROOT="/k${M#"$K"}/root/System" xnu-um-dev:latest \
	    sh "/k${R#"$K"}/tests/bench/guest/score.sh" "$SECS" "$SETTLE" "$SCEN" 1 "$FILES" >> "$D/console.log" 2>&1 || echo "@@PERF native rc=$?" >> "$D/console.log"
	echo "@@PERF native end load $(cut -d' ' -f1-3 /proc/loadavg)" >> "$D/console.log"
	exit 0
fi
LANE=${1:-0}; NCPU=${2:-3}; SECS=${3:-10}; SETTLE=${4:-5}; SCEN=${5:-0}; FILES=${6:-0}
D=$(mktemp -d "$S/runs/scorenat.$(date +%Y%m%d-%H%M%S).XXXX")
cd "$R"
XNU_UM_BOOT_TIMED=1 XNU_UM_BOOT_LANE=$LANE XNU_UM_JOB_MB=1024 tools/bootslot.sh "$R/tools/bench/score-native.sh" --inner "$D" "$NCPU" "$SECS" "$SETTLE" "$SCEN" "$FILES"
echo "score-native: $D"
python3 -I "$R/tools/bench/score.py" "$D"
