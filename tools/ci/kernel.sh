#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# kernel.sh WORK [STEP...]: builds the x86_64 kernel from public sources and starts it with our own test programs. No
# file of macOS, no key, no corecrypto. The same steps run on a developer's machine and in .github/workflows/kernel.yml.
# WORK: a folder for everything that is not in the repo; empty at first. Needs bash, git and docker.
#
#   image    the container image: packages only (tools/ci/kernel/Dockerfile). Network
#   fetch    the sources by commit: for the compiler (fetch-tools) and the kernel (fetch-sources). Network
#   tools    compiler, linker and tools into WORK/opt; long, done once
#   build    the fakeroot, the kernel and the host program (into the repo, as QUICKSTART.md has them)
#   boots    the starts of tools/ci/kernel/boots.sh; the summary is WORK/out/summary.txt. BOOTS="SUITE..." for some only
#
# Without STEP all of them, without fetch-tools and tools when WORK/opt is complete. Every step but image and fetch runs
# without network. Variables: JOBS [4] compiler jobs, XNU_UM_CPUSET the CPUs as in tools/drun.sh, MEM_TOOLS [12000],
# MEM_BUILD [6000], MEM_BOOTS [5000] memory of the containers in MiB. Disk: about 10 GB, 1 GB of it without the
# compiler's sources and build (WORK/src/llvm-project, WORK/tools), which are not needed afterwards.
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
[ $# -gt 0 ] || { sed -n '3,20p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
case $1 in image|fetch|fetch-tools|fetch-sources|tools|build|boots)
	echo "kernel.sh: $1 is a step, but the first argument is the folder WORK: kernel.sh WORK $1 (a folder of that name: ./$1)" >&2
	exit 2 ;;
esac
W=$(realpath -m "$1"); shift
J=${JOBS:-4} IMG=xnu-um-kernel-ci
mkdir -p "$W/src" "$W/out" "$W/opt/unixnu-linux" "$W/opt/xnu-um-llvm"

# in_image NAME MEMORY OPTION... -- COMMAND...: the repo is /k/xnu-um, WORK is /k/work
in_image() {
	local name=$1 mem=$2 o=(); shift 2
	while [ "$1" != -- ]; do o+=("$1"); shift; done; shift
	"$R/tools/drun.sh" --name "xnu-um-ci-$name-$$" --memory="${mem}m" --memory-swap="${mem}m" -u "$(id -u):$(id -g)" \
		-e HOME=/tmp -e JOBS="$J" -e GITHUB_ACTIONS="${GITHUB_ACTIONS:-}" "${o[@]}" \
		-v "$R":/k/xnu-um -v "$W":/k/work -v "$W/opt/unixnu-linux":/opt/unixnu-linux \
		-v "$W/opt/xnu-um-llvm":/opt/xnu-um-llvm -w /k/xnu-um "$IMG" "$@"
}
one() {
	local s=$SECONDS
	case $1 in
	image) docker build -q -t "$IMG" "$R/tools/ci/kernel" ;;
	fetch) one fetch-tools; one fetch-sources; return ;;
	fetch-tools|fetch-sources) in_image "$1" 2000 --network bridge -- tools/ci/kernel/fetch.sh /k/work/src "${1#fetch-}" ;;
	tools) in_image tools "${MEM_TOOLS:-12000}" -- tools/ci/kernel/tools.sh /k/work/src /k/work/tools "$J" ;;
	build) in_image build "${MEM_BUILD:-6000}" -- tools/ci/kernel/build.sh /k/work/src /k/work "$J" ;;
	boots) in_image boots "${MEM_BOOTS:-5000}" --cap-add SYS_PTRACE --security-opt seccomp=unconfined -- \
		tools/ci/kernel/boots.sh /k/work/out ${BOOTS:-} ;;
	*) echo "kernel.sh: no step $1" >&2; exit 2 ;;
	esac
	echo "kernel.sh: $1 done in $((SECONDS - s)) s; $(df -h --output=avail "$W" | tail -n 1 | tr -d ' ') free"
}
if [ $# = 0 ]; then
	if [ -e "$W/opt/unixnu-linux/.done" ]; then set -- image fetch-sources build boots
	else set -- image fetch tools build boots; fi
fi
for step in "$@"; do one "$step"; done
