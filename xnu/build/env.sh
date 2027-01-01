# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um kernel build environment. Sourced by build.sh INSIDE the xnu-um-dev container
# (mount: -v $WORK:/k). Adapted from UniXNU scripts/unixnu/kernel.py:linux_env()
# for an x86_64 (primary) or arm64e (secondary) target.
# Inputs outside this repo: PRISTINE, UNIXNU, UNIXNU_FAKEROOT below, LIBDISPATCH (compile.sh) and CORECRYPTO_SRC
# (corecrypto/build-corecrypto.py). QUICKSTART.md section 3 says how to get each one.

K=${K:-/k}
R=${R:-$K/xnu-um}
X=$R/xnu
UM_ARCH=${UM_ARCH:-x86_64}           # x86_64 (primary) | arm64 (secondary: links xnu-um-arm64.kernel)

# shellcheck disable=SC1091
. "$X/config/um.conf"

PRISTINE=${PRISTINE:-$K/UniXNU/out/feeds/xnu-3199e8bc}            # git repo at xnu-12377.121.6 (ac9718fb)
UNIXNU=${UNIXNU:-$K/UniXNU}
UNIXNU_FAKEROOT=${UNIXNU_FAKEROOT:-$K/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/fakeroot}

SRC=$X/src
OUT=$X/out/$UM_ARCH
OBJROOT=$OUT/obj
SYMROOT=$OUT/sym
DSTROOT=$OUT/dst
FAKEROOT=$OUT/fakeroot
LOGS=$X/out/logs

TC=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
CLT=$TC/CommandLineTools/usr
XCT=$TC/XcodeDefault.xctoolchain/usr

export LC_ALL=C
export CLT_PREFIX=$CLT XCTOOLCHAIN_PREFIX=$XCT
export XNU_TOOLCHAIN_BIN="$CLT/bin $XCT/bin"
export PATH="$CLT/bin:$TC/bin:$PATH"
export UNIXNU_SDKROOT=$FAKEROOT
export KERNEL_SDKROOT=$FAKEROOT
export XNU_AVAILABILITY_PL=$FAKEROOT/usr/local/libexec/availability.pl
export PLATFORM=MacOSX
export HOST_CC=$CLT/bin/xnu-host-cc
export MIGCOM=$CLT/libexec/migcom
# Two warnings upstream clang has and Apple clang does not.
export CCC_OVERRIDE_OPTIONS='# +-Wno-missing-designated-field-initializers +-Wno-unused-but-set-global'

case "$UM_ARCH" in
x86_64)
	# The CLT clang wrapper execs $CROSS_CLANG -target $DARWIN_TRIPLE $CROSS_EXTRA_FLAGS "$@".
	# The xnu-builtin clang-24 in /opt/unixnu-linux/llvm is AArch64-only. Preferred: the same LLVM (58c46bae +
	# UniXNU llvm-xnu-builtin-type.patch) built with the X86 target, baked into image xnu-um-xnubuild at
	# /opt/xnu-um-llvm (recipe: build/llvm/). Fallback: Debian clang-19 (no __builtin_xnu_type_*; discovery only).
	if [ -z "${CROSS_CLANG:-}" ]; then
		if [ -x /opt/xnu-um-llvm/bin/clang ]; then CROSS_CLANG=/opt/xnu-um-llvm/bin/clang; else CROSS_CLANG=/usr/bin/clang-19; fi
	fi
	export CROSS_CLANG
	export DARWIN_TRIPLE=x86_64-apple-macos$UM_MACOS_VERSION
	export CROSS_EXTRA_FLAGS='-mllvm -disable-atexit-based-global-dtor-lowering'
	export XNU_CLANG_DROP_FLAGS=' '
	export UNIXNU_SDK_VERSION=$UM_MACOS_VERSION
	export UNIXNU_PLATFORM_PATH=$FAKEROOT/Platforms/MacOSX.platform
	XNU_ARCH_CONFIG=X86_64
	XNU_OBJDIR=DEVELOPMENT_X86_64
	;;
arm64)
	# Secondary target. UniXNU's xnu-builtin clang-24 (same LLVM 58c46bae, AArch64 target) is already in the
	# image at $TC/llvm: no extra toolchain build is needed. macOS flavour (arm64e-apple-macos), like the x86_64
	# image, so that macOS arm64e kexts (BootKernelExtensions.kc) are the matching ABI. Machine config: XNU has no
	# "UM" one, so Apple's sources are configured for VMAPPLE (Apple's virtual machine board); machine/um/arm64 holds
	# the first pieces of the own machine layer.
	export CROSS_CLANG=${CROSS_CLANG:-$TC/llvm/bin/clang}
	export DARWIN_TRIPLE=arm64e-apple-macos$UM_MACOS_VERSION
	export CROSS_EXTRA_FLAGS='-fptrauth-function-pointer-type-discrimination -mllvm -disable-atexit-based-global-dtor-lowering'
	unset XNU_CLANG_DROP_FLAGS    # CLT wrapper default: drop the Apple-only -mno-implicit-sme
	export UNIXNU_SDK_VERSION=$UM_MACOS_VERSION
	export UNIXNU_PLATFORM_PATH=$FAKEROOT/Platforms/MacOSX.platform
	UM_ARM64_MACHINE_CONFIG=${UM_ARM64_MACHINE_CONFIG:-VMAPPLE}
	XNU_ARCH_CONFIG=ARM64
	XNU_OBJDIR=DEVELOPMENT_ARM64_$UM_ARM64_MACHINE_CONFIG
	;;
*) echo "UM_ARCH must be x86_64 or arm64" >&2; return 1 ;;
esac

JOBS=${JOBS:-12}

# um_md NAME: path of the one machine-layer file with this name, in whatever subfolder of machine/um it lies.
# No such file, or two of them, is an error.
um_md() {
	local other=arm64 n
	[ "$UM_ARCH" = arm64 ] && other=x86_64
	n=$(find "$X/machine/um" \( -path "$X/machine/um/tests" -o -path "$X/machine/um/$other" \) -prune -o -name "$1" -print)
	if [ -z "$n" ] || [ "$(printf '%s\n' "$n" | wc -l)" != 1 ]; then
		echo "um_md: need exactly one $1 below machine/um, found: ${n:-none}" >&2
		return 1
	fi
	printf '%s\n' "$n"
}
