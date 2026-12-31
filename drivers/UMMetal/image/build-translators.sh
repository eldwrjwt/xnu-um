#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the pinned host-side shader translators in the xnu-um-metal image (drivers/UMMetal/image/Dockerfile).
# Untrusted third-party code: it is only ever built and run inside a container, never on the host, and every build
# step runs with --network=none. The one networked step (fetch) downloads sources only and runs nothing from them
# except `cargo vendor` (which resolves and copies crates; build scripts do not run).
#
#   drivers/UMMetal/image/build-translators.sh fetch   git at the pinned commits + cargo vendor   (network)
#   drivers/UMMetal/image/build-translators.sh build   metal2vulkan CLI + Indium                  (--network=none)
#
# Pins (scratch/metal/PINS.txt): metal2vulkan 01f1c20beba19d0db8a50ea25cb3b69ee6096593 (GPL-2.0-or-later OR
# LGPL-3.0-or-later: stays a separate executable, DESIGN.md section 10), Indium de86b88d3f353307ce83f8cdbfbcef2c807db252
# (0BSD). Output and sources live in $WORK/scratch/metal (never in the repo). Measured peaks (memory.peak):
# metal2vulkan release build 3.13 GiB (3365502976 B) with -Zthreads=1 (the tree's own -Zthreads=0 was OOM-killed at 3 GiB), Indium 509 MiB.
# Run through tools/bootslot.sh with XNU_UM_JOB_MB=4096.
set -eu
K=$WORK
S=$K/scratch/metal
M2V=01f1c20beba19d0db8a50ea25cb3b69ee6096593
IND=de86b88d3f353307ce83f8cdbfbcef2c807db252
DR="docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $K:/k"
RUSTENV="-e CARGO_HOME=/k/scratch/metal/cargo-home -e RUSTC_WRAPPER= -e RUSTUP_TOOLCHAIN=nightly-2026-11-03"

fetch_one() {   # dir repo sha: a fresh directory per source tree
	[ -d "$S/src/$1" ] && return 0
	git init -q "$S/src/$1"
	git -C "$S/src/$1" fetch -q --depth 1 "https://github.com/$2" "$3"
	git -C "$S/src/$1" checkout -q FETCH_HEAD
	[ "$(git -C "$S/src/$1" rev-parse HEAD)" = "$3" ]
}

case "${1:-}" in
fetch)
	mkdir -p "$S/src" "$S/cargo-home" "$S/hbuild"
	fetch_one metal2vulkan-01f1c20 steelbrain/metal2vulkan $M2V
	fetch_one indium-de86b88 darlinghq/indium $IND
	# shellcheck disable=SC2086
	$DR $RUSTENV --memory=2048m --memory-swap=2048m --name xnu-um-metal-fetch -w /k/scratch/metal/src/metal2vulkan-01f1c20 \
	    xnu-um-metal:latest sh -c 'cargo generate-lockfile && cargo vendor --locked /k/scratch/metal/src/m2v-vendor \
	    > /k/scratch/metal/src/m2v-vendor.config.toml'
	;;
build)
	# shellcheck disable=SC2086
	$DR $RUSTENV --network=none --memory=4096m --memory-swap=4096m --name xnu-um-metal-m2v \
	    -e CARGO_TARGET_DIR=/k/scratch/metal/hbuild/m2v-target -e CARGO_PROFILE_RELEASE_CODEGEN_UNITS=8 \
	    -w /k/scratch/metal/src/metal2vulkan-01f1c20 xnu-um-metal:latest sh -c 'cargo \
	    --config /k/scratch/metal/src/m2v-vendor.config.toml --config "profile.release.rustflags=[\"-Zthreads=1\"]" \
	    build --release --offline --locked -j2 -p metal2vulkan --features cli'
	$DR --network=none --memory=3072m --memory-swap=3072m --name xnu-um-metal-ind -w /k/scratch/metal/src/indium-de86b88 \
	    xnu-um-metal:latest sh -c 'cmake -S . -B /k/scratch/metal/hbuild/indium -G Ninja -DCMAKE_BUILD_TYPE=Release \
	    -DCMAKE_C_COMPILER=clang-19 -DCMAKE_CXX_COMPILER=clang++-19 && ninja -C /k/scratch/metal/hbuild/indium -j3'
	;;
*)
	echo "usage: $0 fetch|build" >&2
	exit 2
	;;
esac
