#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# lowstore.sh TEST DIR: runs test_lowstore in a new folder below DIR: makes the lower layer, then tests on the overlay.
# The overlay is mounted in a user and mount namespace of its own. Leaves the folder for inspection.
set -eu
t=$(realpath "$1")
w=$(mktemp -d "$(realpath "$2")/lowstore-XXXXXX")
mkdir "$w/lower" "$w/upper" "$w/work" "$w/merged"
"$t" make "$w/lower"
o=userxattr,lowerdir=$w/lower,upperdir=$w/upper,workdir=$w/work
if unshare -Urm mount -t overlay overlay -o "$o" "$w/merged"; then
	# shellcheck disable=SC2016
	unshare -Urm bash -c 'mount -t overlay overlay -o "$1" "$2" && exec "$3" run "$2"' sh "$o" "$w/merged" "$t"
else
	echo "test_lowstore: SKIP, no overlay in a user namespace here"
fi
