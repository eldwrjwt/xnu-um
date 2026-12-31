#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/cpuf.sh [MB [ITER]]: the SIMD level macOS userland sees in the guest (Accelerate / vImage /
# libcompression pick code paths from it) and LZFSE / LZ4 throughput:
#   sysctl hw.optional, machdep.cpu.{features,leaf7_features,extfeatures,xsave,brand_string,family,model};
#   `cpucap caps` (commpage _cpu_capabilities decoded, user CPUID / XCR0, one AVX2 and one AVX-512F instruction);
#   `cpucap lzfse MB ITER` [16 5]; /usr/bin/compression_tool presence.
P=/Library/xnu-um/perf
echo "@@PERF cf sysctl begin"
/usr/sbin/sysctl hw.optional 2>&1 | sed 's/^/@@PERF cf /'
for k in machdep.cpu.brand_string machdep.cpu.family machdep.cpu.model machdep.cpu.features machdep.cpu.leaf7_features \
	machdep.cpu.extfeatures machdep.cpu.xsave hw.cpufamily hw.vectorunit; do
	echo "@@PERF cf $k: $(/usr/sbin/sysctl -n $k 2>&1 | tr '\n' ' ')"
done
echo "@@PERF cf sysctl end"
$P/cpucap caps 2>&1
echo "@@PERF cf caps rc=$?"
$P/cpucap lzfse "${1:-16}" "${2:-5}" 2>&1
echo "@@PERF cf lzfse rc=$?"
ls -la /usr/bin/compression_tool 2>&1 | sed 's/^/@@PERF cf /'
echo "@@PERF cf done"
