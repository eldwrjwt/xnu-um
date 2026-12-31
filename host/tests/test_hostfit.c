/*
 * xnu-um host: unit test of P-PERF20, the host-reserved RAM fit (runtime/mem.c: um_phys_host_alloc growing down from
 * the top of RAM, um_phys_host_fit shrinking the reservation before the kernel learns avail_end). Runs the real mem.c
 * on a 256 MiB guest RAM memfd in this process.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);

/* runtime.c / crash.c stand-ins (this test links mem.c, dax.c and errno.c only) */
int um_verbose;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
void um_add_fault_hook(um_fault_hook_t hook)
{
	(void)hook;
}

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static int all_zero(const uint8_t *p, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

int main(void)
{
	setenv("XNU_UM_DAX", "0", 1);
	setenv("XNU_UM_SLIDE", "0", 1);
	setenv("XNU_UM_GPU_MB", "0", 1);
	const uint64_t base = 0x800000000ull, ram = 256ull << 20, top = base + ram, M = 1ull << 20;
	CHECK(um_physmem_init(base, ram, 64 * M) == 0, "um_physmem_init");
	CHECK(um_phys_avail_end() == top - 64 * M, "avail_end = top - 64 MiB (%#llx)", (unsigned long long)um_phys_avail_end());

	/* allocations come from the top down, aligned, zeroed, disjoint */
	memset(um_phys_to_host(top - 8 * M), 0xa5, 8 * M);
	uint64_t a = um_phys_host_alloc(3 * M, 0x4000);
	CHECK(a == top - 3 * M, "first alloc at top - 3 MiB (%#llx)", (unsigned long long)a);
	CHECK(a && all_zero(um_phys_to_host(a), 3 * M), "first alloc zeroed");
	uint64_t b = um_phys_host_alloc(0x5000, 0x10000);
	CHECK(b && !(b & 0xffff) && b + 0x5000 <= a, "second alloc below the first, 64 KiB aligned (%#llx)",
	      (unsigned long long)b);
	CHECK(b && all_zero(um_phys_to_host(b), 0x5000), "second alloc zeroed");
	CHECK(um_phys_host_alloc(0, 0x4000) == 0, "zero-size alloc refused");
	CHECK(um_phys_host_alloc(128 * M, 0x4000) == 0, "alloc larger than the reservation refused");

	/* fit: never below what is handed out, 2 MiB aligned, only grows guest RAM */
	uint64_t e = um_phys_host_fit(2 * M);
	CHECK(e == ((b & ~(2 * M - 1))), "fit(2 MiB) stops at the lowest allocation, 2 MiB aligned (%#llx)",
	      (unsigned long long)e);
	CHECK(e == um_phys_avail_end() && e > top - 64 * M, "avail_end raised to %#llx", (unsigned long long)e);
	uint64_t e2 = um_phys_host_fit(128 * M);
	CHECK(e2 == e, "fit never grows the reservation (%#llx)", (unsigned long long)e2);
	/* what is left between avail_end and the lowest allocation can still be handed out; then nothing */
	uint64_t c = um_phys_host_alloc(0x4000, 0x4000);
	CHECK(c == 0 || (c >= e && c + 0x4000 <= b), "alloc after fit stays above avail_end (%#llx)", (unsigned long long)c);
	int n = 0;
	while (um_phys_host_alloc(0x4000, 0x4000) && n < 1000)
		n++;
	CHECK(n < 1000, "the fitted reservation runs out (%d more 16 KiB allocs)", n);
	CHECK(um_phys_boot_alloc(16 * M, 0x4000) == base, "boot alloc still from the bottom");

	printf("test-hostfit: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
