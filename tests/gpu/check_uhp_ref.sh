#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# check_uhp_ref.sh OUT UHP_REF_HOST: display0 (test_uhp --probe, no guest) against OSPrism's reference host: the
# picture, input to changed pixel, drops and held buffers, and reconnecting to the same socket. Build the host from
# https://github.com/eldwrjwt/osprism ("cargo build --release --offline -p uhp-ref-host": no other crates) in a
# container and run this there without network:
#   tools/drun.sh -v ... IMAGE sh tests/gpu/check_uhp_ref.sh OUT .../uhp-ref-host
set -eu
out=$1 ref=$2
dir=$(mktemp -d "$out/uhp-ref.XXXXXX")
sock=$dir/s.sock
"$out/test_uhp" "$out" --probe "$sock" 40 > "$dir/guest.log" 2>&1 &
guest=$!
i=0
while [ ! -S "$sock" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
n=0
# run NAME ARGS: one connection; the host's own verdict is its exit status
run() {
	name=$1
	shift
	if "$ref" --socket "$sock" --headless "$@" > "$dir/$name.json" 2> "$dir/$name.err"; then
		echo "$name: ok"
	else
		echo "$name: FAILED"
		tail -n 3 "$dir/$name.err"
		n=$((n + 1))
	fi
	grep -E '"(frames_shown|frames_dropped|full_frames|configure_rejects|cursor_moves|visual_flip_us)"' "$dir/$name.json" || true
}
run probe --width 640 --height 400 --vsync --hold-buffers --color-probe 20
run probe-novsync --width 640 --height 400 --color-probe 20
run other-size --width 1280 --height 720 --vsync --hold-buffers --color-probe 20
run no-cursor --width 640 --height 400 --vsync --hold-buffers --no-cursor --frames 60
run no-input --width 640 --height 400 --vsync --hold-buffers --no-input --no-cursor --frames 30
kill "$guest" 2> /dev/null || true
wait "$guest" 2> /dev/null || true
grep "umdisplay: uhp" "$dir/guest.log" || true
[ $n = 0 ] && echo "check_uhp_ref: ok" || { echo "check_uhp_ref: $n FAILED"; exit 1; }
