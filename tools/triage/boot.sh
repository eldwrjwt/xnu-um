#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# tools/triage/boot.sh: one triage boot of real macOS through tools/run-macos.sh, then the boot report.
#
#   tools/triage/boot.sh LOG [EXTRA BOOT-ARGS...]
#
# Defaults: RUNROOT=$M/run/triage, MEM=2G, CPUS=2, TMO=180, boot-args launchd_log_serial=1 um_ufault_log=64 um_pslog=60.
# All run-macos.sh variables (KERNEL, HOSTBIN, KC, KEXTS, SEALED, CMD, ...) pass through.
# run-macos.sh has no container-name option, so a `docker` shim earlier in PATH adds
# `--name xnu-um-triage-<n>` to every `docker run` (AGENTS.md "Running in parallel").
# After the boot: tools/triage/boot-report.py LOG > LOG.report.md
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
K=$(dirname "$R")
M=${M:-$K/macos26}
LOG=${1:?usage: boot.sh LOG [boot-args...]}; shift
export RUNROOT=${RUNROOT:-$M/run/triage} MEM=${MEM:-2G} CPUS=${CPUS:-2} TMO=${TMO:-180}
SHIM=$(mktemp -d "$K/scratch/triage/shim.XXXXXX")
REAL=$(command -v docker)
cat > "$SHIM/docker" <<EOF
#!/bin/bash
if [ "\${1:-}" = run ]; then
	shift
	n=\$(date +%s%N | tail -c 7)
	exec "$REAL" run --name "xnu-um-triage-\$n" "\$@"
fi
exec "$REAL" "\$@"
EOF
chmod +x "$SHIM/docker"
BA="launchd_log_serial=1 um_ufault_log=${UFAULT:-64} um_pslog=${PSLOG:-60}"
echo "triage boot: $(date -u +%FT%TZ) kernel=${KERNEL:-xnu/out/xnu-um.kernel} host=${HOSTBIN:-host/build/x86_64/xnu-um}" \
    "runroot=$RUNROOT mem=$MEM cpus=$CPUS tmo=$TMO" >&2
for f in "${KERNEL:-$R/xnu/out/xnu-um.kernel}" "${HOSTBIN:-$R/host/build/x86_64/xnu-um}"; do
	[ -e "$f" ] && echo "  $(stat -c '%y %s' "$f") $(md5sum "$f" | cut -c1-12) $f" >&2
done
rc=0
# bash reads scripts lazily; run-macos.sh is edited by its owner while boots run, so load it whole first
PATH="$SHIM:$PATH" bash -c "$(cat "$R/tools/run-macos.sh")" "$R/tools/run-macos.sh" --log "$LOG" $BA "$@" || rc=$?
python3 -I -B "$R/tools/triage/boot-report.py" "$LOG" > "$LOG.report.md" || true
echo "triage boot: run-macos rc=$rc, report $LOG.report.md" >&2
exit $rc
