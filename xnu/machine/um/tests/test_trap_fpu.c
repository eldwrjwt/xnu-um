/*
 * Host unit test for x86_64/um_fpu_core.h (hardware-free FPU layer helpers). Also checks the
 * helpers against this machine's real CPUID leaf 0xD / XCR0 (the values the kernel sees through the
 * pass-through virtual CPUID).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <cpuid.h>
#include <um/hostops.h>
#include "um_fpu_core.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void
test_default_image(void)
{
	static uint8_t img[2752] __attribute__((aligned(64)));

	memset(img, 0xa5, sizeof(img));
	um_fpu_default_image(img, sizeof(img), 0xffff);
	CHECK(img[0] == 0x7f && img[1] == 0x03);                  /* fcw 0x37f */
	CHECK(um_fpu_get32(img, 24) == 0x1f80);                   /* mxcsr */
	CHECK(um_fpu_get32(img, 28) == 0xffff);                   /* mxcsr_mask */
	CHECK(um_fpu_get64(img, 512) == 3);                       /* xstate_bv x87|SSE */
	CHECK(um_fpu_get64(img, 520) == 0);                       /* xcomp_bv: standard format */
	int zero = 1;
	for (uint32_t i = 2; i < sizeof(img); i++) {
		if (i == 24 || i == 25 || i == 28 || i == 29 || i == 512) {
			continue;
		}
		if (img[i] != 0) {
			zero = 0;
		}
	}
	CHECK(zero);
	/* legacy-only (FXSAVE) image: no header written */
	uint8_t fx[512];
	memset(fx, 1, sizeof(fx));
	um_fpu_default_image(fx, sizeof(fx), 0xffbf);
	CHECK(um_fpu_get32(fx, 28) == 0xffbf && fx[511] == 0);
}

static void
test_import_sanitize(void)
{
	static uint8_t dst[2752], src[4096];

	for (uint32_t i = 0; i < sizeof(dst); i++) {
		dst[i] = 0x11;
	}
	for (uint32_t i = 0; i < sizeof(src); i++) {
		src[i] = (uint8_t)(i * 13 + 7);
	}
	/* XNU's fp_valid (496) / fp_save_layout (500) survive; Linux sw_bytes are not imported */
	um_fpu_put32(dst, 496, 1);
	um_fpu_put32(dst, 500, 4);
	CHECK(um_fpu_import(dst, sizeof(dst), src, 2696) == 2696);
	CHECK(memcmp(dst, src, 464) == 0);
	CHECK(memcmp(dst + 512, src + 512, 2696 - 512) == 0);
	CHECK(um_fpu_get32(dst, 496) == 1 && um_fpu_get32(dst, 500) == 4);
	CHECK(dst[464] == 0x11 && dst[495] == 0x11 && dst[511] == 0x11);
	CHECK(dst[2696] == 0x11);                                 /* nothing beyond n */
	/* capped at the save-area size */
	CHECK(um_fpu_import(dst, 832, src, 4096) == 832);

	um_fpu_put32(dst, 24, 0xffffffffu);
	um_fpu_put64(dst, 512, ~0ull);
	um_fpu_put64(dst, 520, 0x8000000000000000ull);
	dst[600 - 1] = 0;  /* outside header */
	dst[540] = 0x55;   /* reserved header byte */
	um_fpu_sanitize_for_host(dst, 2696, 0x2e7, 0xffff);
	CHECK(um_fpu_get32(dst, 24) == 0xffff);
	CHECK(um_fpu_get64(dst, 512) == 0x2e7);
	CHECK(um_fpu_get64(dst, 520) == 0 && dst[540] == 0);
}

static void
test_select_layout(void)
{
	uint32_t off[32] = {0}, sz[32] = {0};

	CHECK(um_fpu_select_xstate(0, 1, 0xff) == UM_XSTATE_FP);
	CHECK(um_fpu_select_xstate(1, 1, 0x2e7) == UM_XSTATE_AVX512);
	CHECK(um_fpu_select_xstate(1, 0, 0x2e7) == UM_XSTATE_AVX);   /* boot-arg avx512=0 */
	CHECK(um_fpu_select_xstate(1, 1, 0x207) == UM_XSTATE_AVX);   /* AVX-512 not enabled by host */
	CHECK(um_fpu_select_xstate(1, 0, 0x3) == UM_XSTATE_FP);

	off[2] = 576; sz[2] = 256;
	off[5] = 1088; sz[5] = 64; off[6] = 1152; sz[6] = 512; off[7] = 1664; sz[7] = 1024;
	off[9] = 2688; sz[9] = 8;           /* PKRU */
	off[17] = 2752; sz[17] = 64; off[18] = 2816; sz[18] = 8192;   /* AMX, excluded */
	CHECK(um_fpu_layout_ok(UM_XSTATE_AVX512, off, sz, UM_XSAVE_MAX));
	CHECK(um_fpu_std_size(0x602e7, off, sz) == 2696);
	CHECK(um_fpu_std_size(0x7, off, sz) == 832);
	CHECK(um_fpu_std_size(0x3, off, sz) == 576);
	off[6] = 1160;                      /* ends in Hi16_ZMM */
	CHECK(!um_fpu_layout_ok(UM_XSTATE_AVX512, off, sz, UM_XSAVE_MAX));
	CHECK(um_fpu_layout_ok(UM_XSTATE_AVX, off, sz, UM_XSAVE_MAX));
	/* AMD's places; tests/test_fpu_state.c has the other refused ones */
	off[5] = 832; off[6] = 896; off[7] = 1408; off[9] = 2432;
	off[17] = sz[17] = off[18] = sz[18] = 0;
	CHECK(um_fpu_layout_ok(UM_XSTATE_AVX512, off, sz, UM_XSAVE_MAX));
	CHECK(um_fpu_layout_ok(UM_XSTATE_AVX512, off, sz, 2432) && !um_fpu_layout_ok(UM_XSTATE_AVX512, off, sz, 2431));
	CHECK(um_fpu_std_size(0xe7, off, sz) == 2432 && um_fpu_std_size(0x2e7, off, sz) == 2440);
	CHECK(um_fpu_area_size(2688, 2696) == 2752);
	CHECK(um_fpu_area_size(832, 832) == 832);
	CHECK(um_fpu_area_size(2688, 576) == 2688);
}

/* the real host: what init_fpu() will compute here */
static void
test_this_host(void)
{
	unsigned a, b, c, d;
	uint32_t off[32] = {0}, sz[32] = {0};

	__cpuid(1, a, b, c, d);
	if (!(c & (1u << 27))) {          /* OSXSAVE */
		printf("host: no OSXSAVE, skipped\n");
		return;
	}
	uint32_t lo, hi;
	__asm__ volatile ("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	uint64_t xcr0 = ((uint64_t)hi << 32) | lo;
	__cpuid_count(7, 0, a, b, c, d);
	int avx512f = (b >> 16) & 1;
	for (uint32_t i = 2; i < 32; i++) {
		if (xcr0 & (1ull << i)) {
			__cpuid_count(0xd, i, a, b, c, d);
			sz[i] = a;
			off[i] = b;
		}
	}
	__cpuid_count(0xd, 0, a, b, c, d);
	int xs = um_fpu_select_xstate(1, avx512f, xcr0);
	uint32_t std = um_fpu_std_size(xcr0, off, sz);
	uint32_t area = um_fpu_area_size(xs == UM_XSTATE_AVX512 ? 2688 : xs == UM_XSTATE_AVX ? 832 : 512, std);
	char name[49] = "";
	unsigned n[12];
	if (__get_cpuid_max(0x80000000u, NULL) >= 0x80000004u) {
		for (unsigned i = 0; i < 3; i++) {
			__cpuid(0x80000002u + i, n[4 * i], n[4 * i + 1], n[4 * i + 2], n[4 * i + 3]);
		}
		memcpy(name, n, 48);
	}
	printf("host: %s: xcr0=0x%llx, AVX-512 parts at %u, %u, %u\n", name[0] ? name : "CPU without a name",
	    (unsigned long long)xcr0, off[5], off[6], off[7]);
	printf("host: xstate=%d cpuid(0xd,0).ebx=%u std_size=%u area=%u layout_ok=%d\n",
	    xs, b, std, area, um_fpu_layout_ok(xs, off, sz, UM_XSAVE_MAX));
	CHECK(um_fpu_layout_ok(xs, off, sz, UM_XSAVE_MAX));
	if (!(xcr0 & (3ull << 17))) {
		CHECK(std == b);                 /* no AMX: equals the CPU's own size for XCR0 */
	}
	CHECK(area <= UM_XSAVE_MAX);
}

int
main(void)
{
	test_default_image();
	test_import_sanitize();
	test_select_layout();
	test_this_host();
	if (failures) {
		printf("test_trap_fpu: %d failures\n", failures);
		return 1;
	}
	printf("test_trap_fpu: all passed\n");
	return 0;
}
