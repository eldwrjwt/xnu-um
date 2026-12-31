/*
 * Host unit test: the kernel's virtual CPUID view (x86_64/um_cpuid_core.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../x86_64/um_cpuid_core.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* fake AMD Zen-like host */
static void
amd_host(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	memset(r, 0, 16);
	switch (leaf) {
	case 0: r[0] = 0x10; r[1] = 0x68747541; r[3] = 0x69746e65; r[2] = 0x444d4163; break; /* AuthenticAMD */
	case 1: r[0] = 0x00a20f10; r[1] = 0x00100800; r[2] = 0xfed83203 | (1u << 5); r[3] = 0x178bfbff; break;
	case 7: if (sub == 0) { r[1] = 0x219c97a9 | (1u << 16); r[2] = (1u << 3) | (1u << 4); } break;
	case 0xD: r[0] = sub == 0 ? 0x2e7 : 0; r[1] = 0x988; r[2] = 0x988; break;
	case 0x80000000u: r[0] = 0x80000021u; break;
	case 0x80000001u: r[2] = 0x75c237ff; r[3] = 0x2fd3fbff; break;
	case 0x80000007u: r[3] = 0x6799; break;
	case 0x8000001Du:
		if (sub == 0) { r[0] = 0x4121; r[1] = 0x01c0003f; r[2] = 0x3f; }
		else if (sub == 3) { r[0] = 0x3c163; r[1] = 0x03c0003f; r[2] = 0x7fff; }
		break;
	default: break;
	}
}

#if defined(__x86_64__)
static void
real_host(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	__asm__ volatile ("cpuid" : "=a" (r[0]), "=b" (r[1]), "=c" (r[2]), "=d" (r[3]) : "a" (leaf), "c" (sub));
}
#endif

static void
check_common(const struct um_cpuid_cfg *c, um_cpuid_host_fn h)
{
	uint32_t r[4];
	char vendor[13];

	um_cpuid_filter(c, h, 0, 0, r);
	memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4); vendor[12] = 0;
	CHECK(strcmp(vendor, "GenuineIntel") == 0);
	CHECK(r[0] <= UM_CPUID_MAX_BASIC);

	um_cpuid_filter(c, h, 1, 0, r);
	uint32_t family = (r[0] >> 8) & 0xf, model = ((r[0] >> 4) & 0xf) | (((r[0] >> 16) & 0xf) << 4);
	CHECK(family == 6);
	CHECK(model == (c->host_avx512f ? 0x55u : 0x9Eu));
	CHECK((r[1] >> 24) == c->cpu);
	CHECK(((r[1] >> 16) & 0xff) == c->ncpus);
	CHECK(r[2] & (1u << 31));                      /* hypervisor */
	CHECK(!(r[2] & ((1u << 5) | (1u << 3))));  /* no VMX, MONITOR */
	CHECK(r[2] & (1u << 21));                      /* x2APIC (emulated) */
	CHECK(!(r[3] & ((1u << 12) | (1u << 14) | (1u << 7)))); /* no MTRR, MCA, MCE */

	um_cpuid_filter(c, h, 0x40000000u, 0, r);
	CHECK(r[0] == UM_CPUID_HV_MAX);
	memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[2], 4); memcpy(vendor + 8, &r[3], 4);
	CHECK(strcmp(vendor, "XnuUmVirtCPU") == 0);
	um_cpuid_filter(c, h, 0x40000010u, 0, r);
	CHECK(r[0] == c->tsc_khz);

	um_cpuid_filter(c, h, 6, 0, r);
	CHECK(r[0] == 0 && r[1] == 0 && r[2] == 0 && r[3] == 0);
	um_cpuid_filter(c, h, 0xA, 0, r);
	CHECK(r[0] == 0);

	um_cpuid_filter(c, h, 7, 0, r);
	CHECK(!(r[2] & ((1u << 3) | (1u << 4))));      /* no PKU/OSPKE */
	CHECK(((r[1] >> 16) & 1) == c->host_avx512f);

	um_cpuid_filter(c, h, 0xB, 1, r);
	CHECK(r[1] == c->ncpus && ((r[2] >> 8) & 0xff) == 2 && (1u << r[0]) >= c->ncpus);
	um_cpuid_filter(c, h, 0xB, 0, r);
	CHECK(r[1] == 1 && ((r[2] >> 8) & 0xff) == 1 && r[3] == c->cpu);

	/* leaf 4: L3 shared by all, L1 private */
	um_cpuid_filter(c, h, 4, 0, r);
	CHECK((r[0] & 0x1f) != 0);
	CHECK(((r[0] >> 14) & 0xfff) == 0);
	CHECK(((r[0] >> 26) & 0x3f) == c->ncpus - 1);
	um_cpuid_filter(c, h, 4, 3, r);
	CHECK(((r[0] >> 5) & 7) == 3);
	CHECK(((r[0] >> 14) & 0xfff) == c->ncpus - 1);

	/* beyond max basic: same as max basic leaf */
	uint32_t a[4], b[4];
	um_cpuid_filter(c, h, 0, 0, a);
	um_cpuid_filter(c, h, a[0], 0, b);
	um_cpuid_filter(c, h, 0x3fffffffu, 0, r);
	CHECK(memcmp(b, r, 16) == 0);

	um_cpuid_filter(c, h, 0x80000000u, 0, r);
	CHECK(r[0] <= UM_CPUID_MAX_EXT);
	um_cpuid_filter(c, h, 0x80000001u, 0, r);
	CHECK(!(r[2] & (1u << 2)));                    /* no SVM */
	CHECK(r[3] & (1u << 29));                      /* long mode */
}

int
main(void)
{
	struct um_cpuid_cfg c;

	memset(&c, 0, sizeof(c));
	um_cpuid_cfg_from_host(&c, amd_host);
	CHECK(c.host_amd && c.host_avx512f && c.host_max_basic == 0x10);
	c.ncpus = 4; c.cpu = 2; c.tsc_khz = 3000000;
	check_common(&c, amd_host);
	uint32_t r[4];
	um_cpuid_filter(&c, amd_host, 2, 0, r);
	CHECK(r[0] == 0x0000FF01u);

#if defined(__x86_64__)
	memset(&c, 0, sizeof(c));
	um_cpuid_cfg_from_host(&c, real_host);
	c.ncpus = 8; c.cpu = 5; c.tsc_khz = 2500000;
	if (c.host_max_basic >= 4) {
		check_common(&c, real_host);
	}
	/* XSAVE leaf passes through (sizes must match the host) */
	uint32_t h[4];
	real_host(0xD, 0, h);
	um_cpuid_filter(&c, real_host, 0xD, 0, r);
	CHECK(r[1] == h[1] && r[2] == h[2]);
	printf("host: amd=%d avx512f=%d max_basic=0x%x max_ext=0x%x xsave_size=%u\n",
	    c.host_amd, c.host_avx512f, c.host_max_basic, c.host_max_ext, h[2]);
#endif
	if (fails) {
		printf("test_cpuid: %d failures\n", fails);
		return 1;
	}
	printf("test_cpuid: all passed\n");
	return 0;
}
