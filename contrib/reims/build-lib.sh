#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build-lib.sh STEP: one step of contrib/reims's build INSIDE the build image (Dockerfile here); build.sh starts it.
# Mounts: /w the work folder (read-write), /r this repository (read-only), /up an upstream checkout (read-only,
# only where build.sh was given REIMS_SRC), /o the output folder (read-write, device and test only).
#   fetch   (network) the upstream source at the pin (from /up, else over https), checked and exported to /w/src
#           with patches/lib and patches/kext applied; the Apple headers of headers.sha256 into /w/hdr (unless
#           build.sh was given HEADERS); rustup, the toolchain upstream's rust-toolchain.toml names, the crates of
#           its Cargo.lock and cargo-nextest, into /w/rustup and /w/cargo
#   lib     (no network) reims-vgpu's library: `cargo xtask dist --out /w/dist`
#   device  (no network) the device program: /o/device/reims-shell
#   test    (no network) upstream's device tests on one Vulkan driver (ICD: its loader file, default lavapipe's)
set -euo pipefail
. /r/contrib/reims/pin.sh
export HOME=/w/home CARGO_HOME=/w/cargo RUSTUP_HOME=/w/rustup CARGO_TARGET_DIR=/w/target TMPDIR=/w/home/tmp
export PATH=/w/cargo/bin:/usr/sbin:/usr/bin:/sbin:/bin CARGO_BUILD_JOBS=${JOBS:-4}
mkdir -p /w/home/tmp
C=/r/contrib/reims
step=${1:?step}

versions() {
	echo "rustc: $(rustc -V)"
	echo "cargo: $(cargo -V)"
	echo "cc: $(cc --version | head -n 1)"
	echo "debian: $(cat /etc/debian_version)"
}

case $step in
fetch)
	[ ! -e /w/src ] || { echo "build-lib.sh: /w/src exists: use a new BUILD folder"; exit 2; }
	if [ -d /up ]; then
		SRC=/up
	else
		git init -q /w/upstream
		git -C /w/upstream fetch -q --depth 1 "$REIMS_URL" "$REIMS_PIN"
		git -C /w/upstream checkout -q FETCH_HEAD
		SRC=/w/upstream
	fi
	have=$(git -C "$SRC" rev-parse HEAD)
	[ "$have" = "$REIMS_PIN" ] || { echo "build-lib.sh: upstream is at $have, not $REIMS_PIN"; exit 3; }
	[ -z "$(git -C "$SRC" status --porcelain --untracked-files=no)" ] ||
		{ echo "build-lib.sh: the upstream checkout has changes; give a clean one"; exit 3; }
	echo "upstream: $REIMS_URL at $have"
	mkdir /w/src.new
	git -C "$SRC" archive --format=tar "$REIMS_PIN" | tar -x -C /w/src.new
	for p in "$C"/patches/lib/*.patch "$C"/patches/kext/*.patch; do
		git -C /w/src.new apply --whitespace=nowarn "$p"
		echo "applied ${p#"$C"/}"
	done
	mv /w/src.new /w/src
	if [ "${HEADERS_GIVEN:-0}" != 1 ]; then
		[ -n "${HEADERS_URL:-}" ] || { echo "build-lib.sh: give HEADERS=DIR or HEADERS_URL=ADDRESS (README.md)"; exit 2; }
		mkdir -p /w/hdr
		grep -v '^#' "$C/headers.sha256" | while read -r sum dest proj tag path; do
			mkdir -p "$(dirname "/w/hdr/$dest")"
			curl -fsSL --retry 3 -o "/w/hdr/$dest.new" \
				"${HEADERS_URL%/}/$proj/$tag/$path"
			echo "$sum  /w/hdr/$dest.new" | sha256sum -c --quiet || { echo "build-lib.sh: $dest: wrong sha256"; exit 4; }
			mv "/w/hdr/$dest.new" "/w/hdr/$dest"
			echo "header: $dest ($proj $tag)"
		done
	fi
	mkdir -p /w/dl
	U=https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init
	curl -fsSL --retry 3 -o /w/dl/rustup-init "$U"
	curl -fsSL --retry 3 -o /w/dl/rustup-init.sha256 "$U.sha256"
	[ "$(cut -d' ' -f1 /w/dl/rustup-init.sha256)" = "$(sha256sum /w/dl/rustup-init | cut -d' ' -f1)" ] ||
		{ echo "build-lib.sh: rustup-init: wrong sha256"; exit 5; }
	chmod +x /w/dl/rustup-init
	/w/dl/rustup-init -y --no-modify-path --profile minimal --default-toolchain none > /w/dl/rustup-init.log 2>&1
	(cd /w/src && rustup toolchain install > /w/dl/toolchain.log 2>&1)
	(cd /w/src && cargo fetch > /w/dl/cargo-fetch.log 2>&1)
	curl -fsSL --retry 3 -o /w/dl/nextest.tar.gz \
		"https://github.com/nextest-rs/nextest/releases/download/cargo-nextest-$NEXTEST_VERSION/cargo-nextest-$NEXTEST_VERSION-x86_64-unknown-linux-gnu.tar.gz"
	echo "$NEXTEST_SHA256  /w/dl/nextest.tar.gz" | sha256sum -c --quiet || { echo "build-lib.sh: nextest: wrong sha256"; exit 6; }
	tar -xzf /w/dl/nextest.tar.gz -C /w/cargo/bin
	(cd /w/src && versions)
	echo "fetch done" ;;
lib)
	[ -d /w/src ] || { echo "build-lib.sh: no /w/src: run the fetch step first"; exit 2; }
	export CARGO_NET_OFFLINE=true
	cd /w/src
	versions
	cargo xtask dist --out /w/dist
	ls -l /w/dist/lib/libreims_vgpu.a /w/dist/include/reims_vgpu.h ;;
device)
	[ -f /w/dist/include/reims_vgpu.h ] || { echo "build-lib.sh: no /w/dist: run the lib step first"; exit 2; }
	make -C "$C/device" RV=/w/dist OUT=/o/device
	readelf -d /o/device/reims-shell | grep NEEDED
	sha256sum /o/device/reims-shell ;;
test)
	[ -d /w/src ] || { echo "build-lib.sh: no /w/src: run the fetch step first"; exit 2; }
	export CARGO_NET_OFFLINE=true VK_DRIVER_FILES=${ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
	[ -f "$VK_DRIVER_FILES" ] || { echo "build-lib.sh: no Vulkan loader file $VK_DRIVER_FILES"; exit 2; }
	echo "test: the device tests (nextest profile ci, its filter turned over) on $VK_DRIVER_FILES"
	cd /w/src
	run() { cargo nextest run --workspace --profile ci --ignore-default-filter --no-tests=fail "$@"; }
	if [ -n "${ICD:-}" ]; then
		run -E 'not default()' --no-fail-fast
		exit
	fi
	# lavapipe: as upstream's lavapipe job (.github/lavapipe-tests.sh) with its list of the tests that fail on
	# lavapipe (.github/lavapipe-expected-failures): every other device test must pass, each listed one alone must fail
	expected=()
	while read -r binary name rest; do
		case $binary in '' | '#'*) continue ;; esac
		[ -n "${name:-}" ] && [ -z "${rest:-}" ] || { echo "build-lib.sh: a bad line in the expected failures"; exit 2; }
		expected+=("binary_id(=$binary) & test(=$name)")
	done < .github/lavapipe-expected-failures
	others='not default()'
	if [ ${#expected[@]} -gt 0 ]; then
		any=$(printf ' | (%s)' "${expected[@]}")
		others="not default() & not (${any# | })"
	fi
	status=0
	run --no-fail-fast -E "$others" || status=1
	for e in "${expected[@]}"; do
		rc=0
		run -E "not default() & ($e)" || rc=$?
		case $rc in
		100) echo "test: failed, as upstream's list expects: $e" ;;
		0) echo "test: PASSED, upstream's list expects a failure: $e"; status=1 ;;
		*) echo "test: did not run to a failure ($rc): $e"; status=1 ;;
		esac
	done
	echo "test: $([ $status = 0 ] && echo "lavapipe: all as upstream's lavapipe job expects" || echo FAILED)"
	exit $status ;;
*)
	echo "build-lib.sh: steps: fetch, lib, device, test"; exit 2 ;;
esac
