#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Empty $WORK/scratch/.trash (coordinator-owned). No arguments: the only target is the fixed trash dir.
# Runs as root inside a throwaway container so root-owned entries (overlay work/ dirs) go too.
#   tools/trash-empty.sh        # report size, then empty
set -eu
T=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)/scratch/.trash
[ -d "$T" ] || { echo "trash-empty: no $T"; exit 0; }
echo "trash-empty: $(du -sh "$T" 2>/dev/null | cut -f1) in $(find "$T" -mindepth 1 -maxdepth 1 | wc -l) entries"
docker run --rm --network none --cpuset-cpus 6,7,14,15 --cpu-shares 64 --memory=256m --memory-swap=256m -v "$T":/t xnu-um-rootfs:latest \
	find /t -mindepth 1 -delete
echo "trash-empty: done ($(find "$T" -mindepth 1 | wc -l) left)"
