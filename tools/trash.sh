#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Move files or dirs into the shared trash instead of deleting them.
#   tools/trash.sh <path>...
# Scripts and helpers never delete anything: they mv it here, and the owner of the host empties the trash with one
# standalone command. Only paths under the folder that holds this repo are accepted. Root-owned paths (overlay work/
# dirs) are renamed as root through a throwaway container.
set -eu
BASE=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
[ -d "$BASE/scratch/.trash" ] || { echo "trash: no $BASE/scratch/.trash: run the main repo's tools/trash.sh" >&2; exit 2; }
TRASH=$BASE/scratch/.trash/$(date +%Y%m%d-%H%M%S)-$$
mkdir -p "$TRASH"
for p in "$@"; do
	# Resolve the parent only: trashing a symlink moves the link itself, never its target.
	a=$(realpath -m -- "$(dirname -- "$p")")/$(basename -- "$p")
	case "$a" in
	"$BASE"/*) ;;
	*) echo "trash: refusing $p (outside $BASE)" >&2; exit 2 ;;
	esac
	case "$a" in
	"$BASE"/scratch/.trash*|"$BASE"/xnu-um|"$BASE"/macos26|"$BASE"/macos26/root|"$BASE"/macos26/layer|"$BASE"/scratch)
		echo "trash: refusing protected path $p" >&2; exit 2 ;;
	esac
	[ -e "$a" ] || [ -L "$a" ] || { echo "trash: $p does not exist" >&2; continue; }
	n=$(printf '%s' "${a#"$BASE"/}" | tr '/' '_')
	if ! mv -- "$a" "$TRASH/$n" 2>/dev/null; then
		# Root-owned (e.g. overlay work/): rename as root in a throwaway container (same filesystem, so a cheap rename).
		"$BASE/xnu-um/tools/drun.sh" --network none --memory=256m --memory-swap=256m -v "$BASE":/k xnu-um-rootfs:latest \
			mv -- "/k/${a#"$BASE"/}" "/k/${TRASH#"$BASE"/}/$n"
	fi
	echo "trash: $p -> $TRASH/$n"
done
