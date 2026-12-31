#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Native Linux reference for tools/bench: run the Linux build of tests/bench/perfbench.c in the xnu-um-dev container
# (the same environment the VMs' host runs in), file tests in a fresh mktemp dir under scratch/perf (left in place,
# nothing is deleted), tree copy / find over the pristine macOS export ($M/root). One JSON line to results.jsonl.
#   tools/bench/native.sh [N]      N runs [1]
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); K=$(dirname "$R"); S=$K/scratch/perf; M=${M:-$K/macos26}
N=${1:-1}
mkdir -p "$S/build"
"$R/tools/drun.sh" --memory=1024m --memory-swap=1024m --name "xnu-um-perf-build-$$" -u "$(id -u):$(id -g)" \
    --network=none -v "$R":/k/xnu-um:ro -v "$S/build":/k/scratch/perf/build -w /k/xnu-um xnu-um-dev:latest bash tests/bench/build.sh /k/scratch/perf/build > /dev/null
for i in $(seq 1 "$N"); do
	D=$(mktemp -d "$S/runs/native.$(date +%Y%m%d-%H%M%S).XXXX")
	CMD="/k/scratch/perf/build/linux/perfbench all -d /k${D#"$K"}/tmp -s /k${M#"$K"}/root"
	"$R/tools/drun.sh" --memory=1024m --memory-swap=1024m --cpus=2 --security-opt seccomp=unconfined --name "xnu-um-perf-native-$$-$i" -u "$(id -u):$(id -g)" \
	    --network=none -v "$S/build/linux":/k/scratch/perf/build/linux:ro -v "$D":"/k${D#"$K"}" \
	    -v "$M/root":"/k${M#"$K"}/root":ro -w /k xnu-um-dev:latest sh -c "mkdir -p /k${D#"$K"}/tmp && $CMD" > "$D/console.log" 2>&1 || true
	python3 -I "$R/tools/bench/monitor.py" native --log "$D/console.log" --results "$S/results.jsonl" \
	    --meta "id=$(basename "$D")" --meta "command=docker run --cpus=2 --security-opt seccomp=unconfined xnu-um-dev $CMD" \
	    --meta "perfbench_sha256=$(sha256sum "$S/build/linux/perfbench" | cut -c1-64)" --meta "host_kernel=$(uname -r)"
	[ -d "$D/tmp" ] && { "$R/tools/trash.sh" "$D/tmp" > /dev/null || echo "native: trash.sh failed for $D/tmp" >&2; }
done
