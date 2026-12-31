/*
 * cpucap: what SIMD level macOS userland sees in an xnu-um guest, and LZFSE throughput (macOS only; built by build.sh).
 * Accelerate/vImage and libcompression choose their code paths from the commpage _cpu_capabilities word (and
 * hw.optional.*, which the kernel derives from the same data); user-mode CPUID and XGETBV run natively on the host CPU.
 *
 *   cpucap caps                  commpage capabilities (0x7fffffe00010) decoded, user CPUID leaf 1 / 7.0 and XCR0,
 *                                and whether an AVX2 and an AVX-512F instruction execute (they do unless masked)
 *   cpucap lzfse MB ITER         libcompression LZFSE (and LZ4) encode / decode of an MB MiB text-like buffer, ITER
 *                                times each: MB/s on wall time and on process CPU time (getrusage)
 * Output "@@PERF cc ..." lines and "@@PERF b cc_<algo>_<enc|dec>_mbps" summaries.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
typedef unsigned char uint8_t;
int memcmp(const void *, const void *, size_t);

struct dtimeval { long tv_sec; int tv_usec; };
struct drusage {
	struct dtimeval ru_utime, ru_stime;
	long ru_rest[14];
};
int getrusage(int, struct drusage *);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
typedef size_t (*cbuf_fn)(uint8_t *, size_t, const uint8_t *, size_t, void *, int);
typedef size_t (*cscratch_fn)(int);

static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }
static uint64_t cpu_us(void)
{
	struct drusage r;
	getrusage(0, &r);
	return (uint64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000ULL + (uint64_t)(r.ru_utime.tv_usec + r.ru_stime.tv_usec);
}

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	__asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

/* osfmk/i386/cpu_capabilities.h bit names (x86_64) */
static const struct { uint64_t bit; const char *name; } capn[] = {
	{ 0x00000001, "MMX" }, { 0x00000002, "SSE" }, { 0x00000004, "SSE2" }, { 0x00000008, "SSE3" },
	{ 0x00000010, "Cache32" }, { 0x00000020, "Cache64" }, { 0x00000040, "Cache128" }, { 0x00000080, "FastThreadLocal" },
	{ 0x00000100, "SupplementalSSE3" }, { 0x00000200, "64Bit" }, { 0x00000400, "SSE4_1" }, { 0x00000800, "SSE4_2" },
	{ 0x00001000, "AES" }, { 0x00002000, "InOrderPipeline" }, { 0x00004000, "Slow" }, { 0x00008000, "UP" },
	{ 0x01000000, "AVX1_0" }, { 0x02000000, "RDRAND" }, { 0x04000000, "F16C" }, { 0x08000000, "ENFSTRG" },
	{ 0x10000000, "FMA" }, { 0x20000000, "AVX2_0" }, { 0x40000000, "BMI1" }, { 0x80000000ULL, "BMI2" },
	{ 0x0000000100000000ULL, "HLE" }, { 0x0000000200000000ULL, "RTM" }, { 0x0000000400000000ULL, "ADX" },
	{ 0x0000000800000000ULL, "RDSEED" }, { 0x0000001000000000ULL, "MPX" }, { 0x0000002000000000ULL, "SGX" },
	{ 0x0000004000000000ULL, "AVX512F" }, { 0x0000008000000000ULL, "AVX512CD" }, { 0x0000010000000000ULL, "AVX512DQ" },
	{ 0x0000020000000000ULL, "AVX512BW" }, { 0x0000040000000000ULL, "AVX512IFMA" },
	{ 0x0000080000000000ULL, "AVX512VBMI" }, { 0x0000100000000000ULL, "AVX512VL" },
	{ 0x0000200000000000ULL, "VAES" }, { 0x0000400000000000ULL, "VPCLMULQDQ" },
	{ 0x0000800000000000ULL, "AVX512VNNI" }, { 0x0001000000000000ULL, "AVX512BITALG" },
	{ 0x0002000000000000ULL, "AVX512VPOPCNTDQ" },
};

static int cmd_caps(void)
{
	uint64_t caps = *(volatile uint64_t *)0x7fffffe00010ULL;   /* _COMM_PAGE_CPU_CAPABILITIES64 */
	char buf[1024];
	int n = 0;
	for (unsigned i = 0; i < sizeof(capn) / sizeof(capn[0]); i++)
		if (caps & capn[i].bit)
			n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %s", capn[i].name);
	dprintf(1, "@@PERF cc commpage_caps=0x%llx ncpus=%u%s\n", (unsigned long long)caps, (unsigned)((caps >> 16) & 0xff), buf);
	uint32_t r1[4], r7[4];
	cpuid(1, 0, r1);
	cpuid(7, 0, r7);
	uint32_t lo, hi;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	dprintf(1, "@@PERF cc user_cpuid1 ecx=0x%08x edx=0x%08x avx=%u fma=%u f16c=%u osxsave=%u | leaf7 ebx=0x%08x "
	    "avx2=%u bmi1=%u bmi2=%u avx512f=%u avx512bw=%u avx512vl=%u | xcr0=0x%llx (ymm=%u zmm=%u)\n", r1[2], r1[3],
	    (r1[2] >> 28) & 1, (r1[2] >> 12) & 1, (r1[2] >> 29) & 1, (r1[2] >> 27) & 1, r7[1], (r7[1] >> 5) & 1,
	    (r7[1] >> 3) & 1, (r7[1] >> 8) & 1, (r7[1] >> 16) & 1, (r7[1] >> 30) & 1, (r7[1] >> 31) & 1,
	    ((unsigned long long)hi << 32) | lo, (lo & 6) == 6, (lo & 0xe0) == 0xe0);
	/* execute one AVX2 and one AVX-512F instruction (the guest would die with SIGILL if they were masked) */
	__asm__ volatile("vpxor %%ymm1, %%ymm1, %%ymm1" ::: "xmm1");
	dprintf(1, "@@PERF cc avx2_insn=ok\n");
	if ((r7[1] >> 16) & 1) {
		__asm__ volatile("vpxord %%zmm17, %%zmm17, %%zmm17" ::: "xmm17");
		dprintf(1, "@@PERF cc avx512_insn=ok\n");
	}
	return 0;
}

static uint32_t rnd = 2463534242u;
static uint32_t xs(void) { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; }

static int cmd_lzfse(int mb, int iter)
{
	void *h = dlopen("/usr/lib/libcompression.dylib", 2);
	cbuf_fn enc = h ? (cbuf_fn)dlsym(h, "compression_encode_buffer") : NULL;
	cbuf_fn dec = h ? (cbuf_fn)dlsym(h, "compression_decode_buffer") : NULL;
	if (!enc || !dec) {
		dprintf(1, "@@PERF cc lzfse dlsym failed\n");
		return 1;
	}
	size_t n = (size_t)mb << 20;
	uint8_t *src = malloc(n), *cmp = malloc(n + 4096), *out = malloc(n);
	static const char *words[] = { "icon ", "image ", "render ", "the ", "of ", "store ", "cache ", "metal ",
		"layer ", "vector ", "graphics ", "kernel ", "xnu-um ", "pixel ", "\n", "0123 " };
	for (size_t i = 0; i < n;) {
		const char *w = words[xs() & 15];
		while (*w && i < n)
			src[i++] = (uint8_t)*w++;
	}
	static const struct { int id; const char *name; } alg[] = { { 0x801, "lzfse" }, { 0x100, "lz4" } };
	for (unsigned a = 0; a < 2; a++) {
		size_t cn = 0;
		uint64_t ew = 0, ec = 0, dw = 0, dc = 0;
		for (int i = 0; i < iter; i++) {
			uint64_t t = now_ns(), c = cpu_us();
			cn = enc(cmp, n + 4096, src, n, NULL, alg[a].id);
			ew += now_ns() - t; ec += cpu_us() - c;
			t = now_ns(); c = cpu_us();
			size_t dn = dec(out, n, cmp, cn, NULL, alg[a].id);
			dw += now_ns() - t; dc += cpu_us() - c;
			if (dn != n || memcmp(out, src, n) != 0) {
				dprintf(1, "@@PERF cc %s roundtrip failed (cn=%lu dn=%lu)\n", alg[a].name, (unsigned long)cn, (unsigned long)dn);
				return 1;
			}
		}
		double tot = (double)mb * iter;
		dprintf(1, "@@PERF cc %s mb=%d iter=%d ratio=%.2f enc_wall_mbps=%.0f enc_cpu_mbps=%.0f dec_wall_mbps=%.0f "
		    "dec_cpu_mbps=%.0f\n", alg[a].name, mb, iter, (double)n / (double)cn, tot / (ew / 1e9),
		    ec ? tot / (ec / 1e6) : 0.0, tot / (dw / 1e9), dc ? tot / (dc / 1e6) : 0.0);
		dprintf(1, "@@PERF b cc_%s_enc_cpu_mbps %.0f MB/s\n", alg[a].name, ec ? tot / (ec / 1e6) : 0.0);
		dprintf(1, "@@PERF b cc_%s_dec_cpu_mbps %.0f MB/s\n", alg[a].name, dc ? tot / (dc / 1e6) : 0.0);
	}
	return 0;
}

int main(int argc, char **argv)
{
	mach_timebase_info(&tb);
	if (argc > 1 && strcmp(argv[1], "caps") == 0)
		return cmd_caps();
	if (argc > 1 && strcmp(argv[1], "lzfse") == 0)
		return cmd_lzfse(argc > 2 ? (int)strtol(argv[2], NULL, 10) : 16, argc > 3 ? (int)strtol(argv[3], NULL, 10) : 5);
	dprintf(2, "usage: cpucap caps | lzfse [MB [ITER]]\n");
	return 2;
}
