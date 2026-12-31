#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tools/bench/watch.sh: Phase 3 loop (performance agent). Every 30 min: if xnu/out/xnu-um.kernel or
# host/build/x86_64/xnu-um has a sha256 that has no successful standard-suite run yet, and host memory has room
# (used + 1536 MiB <= 80% of RAM), run the standard suite: 3 ring boots + 1 ptrace boot
# (tools/bench/bench.sh, timed on a bootslot timing lane); then regenerate scratch/perf/TRENDS.md.
#   tools/bench/watch.sh [ROUNDS]     ROUNDS checks [unlimited]; WATCH_PERIOD seconds [1800]
set -u
R=$(cd "$(dirname "$0")/../.." && pwd); K=$(dirname "$R"); S=$K/scratch/perf
PERIOD=${WATCH_PERIOD:-1800}; ROUNDS=${1:-0}; n=0
room() {
	# Only host memory gates the start. bench.sh itself queues on the run-root lock, and bootslot.sh puts each timed
	# boot on a pinned timing lane of its own (no global perf guest lock since 2026-12-23).
	read -r total used < <(awk '/^MemTotal:/ {t=$2} /^MemAvailable:/ {a=$2} END {print int(t/1024), int((t-a)/1024)}' /proc/meminfo)
	[ $(( (used + 1536) * 100 )) -le $(( total * 80 )) ]
}
tested() {   # kernel sha, host sha -> 0 when a successful ring full run with both exists
	python3 -I - "$S/results.jsonl" "$1" "$2" <<'PY'
import json, sys
import os
f, k, h = sys.argv[1:]
excl = set()
try:
    excl = {l.split("\t")[0] for l in open(os.path.join(os.path.dirname(f), "excluded.tsv")) if l.strip()}
except OSError:
    pass
try:
    for l in open(f):
        r = json.loads(l)
        if r.get("type") == "guest" and r.get("ok") and r["meta"].get("profile") == "full" and \
           r["meta"].get("id") not in excl and \
           r["meta"].get("mode") == "ring" and not r["meta"].get("bootargs_extra") and \
           not r["meta"].get("extra_env") and r["meta"].get("kernel_arg") == "xnu/out/xnu-um.kernel" and \
           r["meta"].get("hostbin_arg") == "host/build/x86_64/xnu-um" and \
           (r.get("images", {}).get("kernel") or {}).get("sha256") == k and \
           (r.get("images", {}).get("host") or {}).get("sha256") == h:
            sys.exit(0)
except OSError:
    pass
sys.exit(1)
PY
}
while :; do
	ks=$(sha256sum "$R/xnu/out/xnu-um.kernel" | cut -c1-64); hs=$(sha256sum "$R/host/build/x86_64/xnu-um" | cut -c1-64)
	if tested "$ks" "$hs"; then
		echo "watch: $(date -u +%FT%TZ) kernel ${ks:0:12} host ${hs:0:12}: already measured"
	elif room; then
		echo "watch: $(date -u +%FT%TZ) kernel ${ks:0:12} host ${hs:0:12}: new, running the suite"
		(cd "$R" && MODE=ring tools/bench/bench.sh 3; MODE=ptrace tools/bench/bench.sh 1) >> "$S/watch-runs.log" 2>&1
	else
		echo "watch: $(date -u +%FT%TZ) kernel ${ks:0:12} host ${hs:0:12}: new, but host memory is above the limit; next check"
	fi
	python3 -I "$R/tools/bench/trends.py" "$S/results.jsonl" "$S/TRENDS.md"
	n=$((n + 1)); [ "$ROUNDS" -gt 0 ] && [ "$n" -ge "$ROUNDS" ] && break
	sleep "$PERIOD"
done
