#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh STEP...: builds the reims pieces for xnu-um (README.md here). Each step runs in a container through
# tools/drun.sh, as the user who runs this; only `image` and `fetch` have network (outbound only, no port).
#   image    the build image xnu-um-reims-build from Dockerfile here
#   fetch    upstream at the pin, patched, the Apple headers, Rust and the crates, into BUILD (see build-lib.sh)
#   lib      reims-vgpu's library into BUILD/dist
#   device   the device program: OUT/device/reims-shell
#   kext     ReimsGraphics.kext (image xnu-um-xnubuild): OUT/kext/ReimsGraphics.kext
#   bundle   the Metal bundle of upstream's prebuilt RgfxGate: OUT/guest/reims-graphics.bundle
#   test     upstream's device tests on one Vulkan driver (ICD=<its loader file>, default lavapipe's)
#   all      fetch lib device kext bundle
# Environment:
#   BUILD=DIR      [required] a folder of yours for sources, toolchain and the library; made if missing
#   OUT=DIR        [required for device, kext, bundle] the output folder; made if missing
#   REIMS_SRC=DIR  [none] a clean upstream checkout at the pin, taken instead of the fetch over https
#   HEADERS=DIR    [none] a folder with the files of headers.sha256 at their places, taken instead of the fetch
#   HEADERS_URL=ADDRESS  [none] without HEADERS: fetch takes them from ADDRESS/project/tag/path
#   KC=DIR KERNEL=FILE  [none] for kext: link check against the macOS root's kernel collections (the folder with
#                  BootKernelExtensions.kc and SystemKernelExtensions.kc) and the xnu-um kernel image
#   FAKEROOT=DIR   [xnu/out/x86_64/fakeroot of this repository] for kext: the folder of XNU's exported headers that
#                  a kernel build made (QUICKSTART.md, section 3)
#   AGDC=1         [0] for kext: with the device control (RgfxDeviceControl), for a display pipe (README.md)
#   ICD=FILE DRV=DIR RENDER=NODE  [none] for test: the driver's loader file; a folder of the host with that driver,
#                  mounted read-only at the same path; a GPU's render node (/dev/dri/renderD<N>) given to the container
#   WSL=1          [0] for test, on WSL2: the container gets /dev/dxg and /usr/lib/wsl, read-only
#   JOBS=N [4]  MB=N [6144]  compile jobs and the memory cap of each container in MiB
set -euo pipefail
C=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$C/../.." && pwd)
. "$C/pin.sh"
IMAGE=xnu-um-reims-build
JOBS=${JOBS:-4} MB=${MB:-6144}
[ $# -gt 0 ] || { sed -n '3,27p' "$0"; exit 2; }
abs() { case "$1" in /*) printf '%s\n' "$1" ;; *) echo "build.sh: $2 must be an absolute path" >&2; exit 2 ;; esac; }
need_build() { [ -n "${BUILD:-}" ] || { echo "build.sh: BUILD= a folder of yours for the build"; exit 2; }; BUILD=$(abs "$BUILD" BUILD); mkdir -p "$BUILD"; }
need_out() { [ -n "${OUT:-}" ] || { echo "build.sh: OUT= the output folder"; exit 2; }; OUT=$(abs "$OUT" OUT); mkdir -p "$OUT"; }
run() {   # run NAME NETWORK IMAGE MOUNTS... -- CMD...
	local name=$1 net=$2 image=$3; shift 3
	local mounts=()
	while [ "$1" != -- ]; do mounts+=("$1"); shift; done
	shift
	"$R/tools/drun.sh" -u "$(id -u):$(id -g)" --network="$net" --memory="${MB}m" --memory-swap="${MB}m" \
		--pids-limit=4096 --cap-drop=ALL --security-opt no-new-privileges --name "xnu-um-reims-$name-$$" \
		-e HEADERS_URL="${HEADERS_URL:-}" -e JOBS="$JOBS" -e ICD="${ICD:-}" -e HEADERS_GIVEN="$([ -n "${HEADERS:-}" ] && echo 1 || echo 0)" \
		-v "$R:/r:ro" "${mounts[@]}" "$image" "$@"
}
for step in "$@"; do
	case $step in
	all) set -- fetch lib device kext bundle; exec "$0" "$@" ;;
	image)
		docker build -t "$IMAGE" -f "$C/Dockerfile" "$C" ;;
	fetch)
		need_build
		m=(-v "$BUILD:/w")
		[ -z "${REIMS_SRC:-}" ] || m+=(-v "$(abs "$REIMS_SRC" REIMS_SRC):/up:ro")
		run fetch bridge "$IMAGE" "${m[@]}" -- bash /r/contrib/reims/build-lib.sh fetch ;;
	lib)
		need_build
		run lib none "$IMAGE" -v "$BUILD:/w" -- bash /r/contrib/reims/build-lib.sh lib ;;
	device)
		need_build; need_out
		run device none "$IMAGE" -v "$BUILD:/w" -v "$OUT:/o" -- bash /r/contrib/reims/build-lib.sh device ;;
	test)
		need_build
		m=(-v "$BUILD:/w")
		[ -z "${DRV:-}" ] || m+=(-v "$(abs "$DRV" DRV):$DRV:ro")
		if [ -n "${RENDER:-}" ]; then
			[ -c "$RENDER" ] || { echo "build.sh: RENDER=$RENDER is not a character device"; exit 2; }
			m+=(--device "$RENDER" --group-add "$(stat -c %g "$RENDER")")
		fi
		if [ "${WSL:-0}" = 1 ]; then
			[ -c /dev/dxg ] || { echo "build.sh: WSL=1: no character device /dev/dxg on this host"; exit 2; }
			m+=(--device /dev/dxg -v /usr/lib/wsl:/usr/lib/wsl:ro -e LD_LIBRARY_PATH=/usr/lib/wsl/lib)
		fi
		run test none "$IMAGE" "${m[@]}" -- bash /r/contrib/reims/build-lib.sh test ;;
	kext)
		need_build; need_out
		H=${HEADERS:+$(abs "$HEADERS" HEADERS)}
		m=(-v "$BUILD/src:/w/src:ro" -v "${H:-$BUILD/hdr}:/h:ro" -v "$OUT:/o")
		[ -z "${FAKEROOT:-}" ] || m+=(-v "$(abs "$FAKEROOT" FAKEROOT):/fake:ro")
		m+=(-e AGDC="${AGDC:-0}")
		if [ -n "${KC:-}" ]; then
			[ -n "${KERNEL:-}" ] || { echo "build.sh: KC= needs KERNEL= too"; exit 2; }
			m+=(-v "$(abs "$KC" KC):/kc:ro" -v "$(abs "$KERNEL" KERNEL):/kern/xnu-um.kernel:ro")
		fi
		run kext none xnu-um-xnubuild:latest "${m[@]}" -- bash /r/contrib/reims/build-kext.sh ;;
	bundle)
		need_build; need_out
		G=$BUILD/src/guest/prebuilt/RgfxGate.kext/Contents/MacOS/RgfxGate
		# upstream's record of that executable's sha256 (guest/prebuilt/set.toml)
		want=$(awk '/^BundlePath = "RgfxGate.kext"/ {f = 1} f && /^sha256 = / {gsub(/"/, "", $3); print $3; exit}' \
			"$BUILD/src/guest/prebuilt/set.toml")
		have=$(sha256sum "$G" | cut -d' ' -f1)
		[ -n "$want" ] && [ "$want" = "$have" ] ||
			{ echo "build.sh: $G is not the one upstream's set.toml names ($have, $want)"; exit 3; }
		python3 -I "$C/tools/extract-bundle.py" "$G" "$OUT/guest" ;;
	*)
		echo "build.sh: unknown step $step"; exit 2 ;;
	esac
done
