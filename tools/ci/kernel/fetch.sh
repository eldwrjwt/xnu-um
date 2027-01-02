#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# fetch.sh DIR tools|sources: the sources named in tools.pins or sources.pins, each as DIR/NAME, one commit without
# history. Fetched by commit, so a moved tag or branch changes nothing. One that is there is only checked.
set -euo pipefail
dir=$1 pins=$(dirname "$0")/$2.pins
mkdir -p "$dir"
while read -r name url commit; do
	case $name in ''|\#*) continue ;; esac
	d=$dir/$name
	if [ ! -e "$d/.git/fetched" ]; then
		git init -q "$d"
		for try in 1 2 3; do
			git -C "$d" fetch -q --depth 1 "$url" "$commit" && break
			[ $try != 3 ] || { echo "fetch.sh: $name: not fetched" >&2; exit 1; }
			sleep $((try * 10))
		done
		git -C "$d" -c advice.detachedHead=false checkout -q --force "$commit"
		touch "$d/.git/fetched"
	fi
	have=$(git -C "$d" rev-parse HEAD)
	[ "$have" = "$commit" ] || { echo "fetch.sh: $name is $have, not $commit" >&2; exit 1; }
	echo "fetch.sh: $name $commit"
done < "$pins"
