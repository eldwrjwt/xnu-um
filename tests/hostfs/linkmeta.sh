#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# linkmeta.sh TEST DIR: runs TEST (test_linkmeta, test_lastname) in a new folder below DIR, plain and on an overlay with a
# lower link.
# The overlay is mounted in a user and mount namespace of its own. Leaves the folder for inspection.
set -eu
t=$(realpath "$1")
w=$(mktemp -d "$(realpath "$2")/linkmeta-XXXXXX")
mkdir "$w/plain" "$w/lower" "$w/upper" "$w/work" "$w/merged"
ln -s lowtarget "$w/lower/low"
rc=0; "$t" "$w/plain" || rc=1
if unshare -Urm mount -t overlay overlay -o "userxattr,lowerdir=$w/lower,upperdir=$w/upper,workdir=$w/work" "$w/merged"; then
	unshare -Urm bash -c 'mount -t overlay overlay -o "userxattr,lowerdir=$1/lower,upperdir=$1/upper,workdir=$1/work" \
	    "$1/merged" && exec "$2" "$1/merged" low' sh "$w" "$t" || rc=1
	[ "$(readlink "$w/lower/low")" = lowtarget ]
else
	echo "${t##*/} (overlay): SKIP, no overlay in a user namespace here"
fi
exit $rc
