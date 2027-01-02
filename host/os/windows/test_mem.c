/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * mem/mem.c on Windows: guest RAM and kernel memory in the kernel window, through the functions the kernel calls. */
#include "os.h"
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <test_sys.h>
#include <um/hostops.h>

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);
void um_mem_fill_ops(struct um_hostops *ops);

int um_verbose;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static int g_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); g_fail = 1; } } while (0)

int main(void)
{
	static struct um_hostops o;
	const uint64_t base = 0x800000000ull, ram = 256ull << 20, pg = 4096, pa = base + (64ull << 20);
	const uint32_t rw = UM_PROT_READ | UM_PROT_WRITE;
	_putenv_s("XNU_UM_SLIDE", "0");
	_putenv_s("XNU_UM_GPU_MB", "0");
	_putenv_s("XNU_UM_NAT_MB", "0");

	const int k = um_kwin_init(), r = um_physmem_init(base, ram, 16ull << 20);
	printf("kernel window %d, RAM %d\n", k, r);
	CHECK(!k && !r);
	if (k || r)
		return 1;
	void *area;
	CHECK(!os_area_take(NULL, 1 << 20, 0, false, &area) && (uintptr_t)area > (uintptr_t)&area);  /* fit for a stack */
	um_mem_fill_ops(&o);
	uint8_t *const p = um_phys_to_host(pa);
	uint8_t *const a = o.kmem_reserve(64 * pg, pg), *const b = o.kmem_reserve(64 * pg, 2ull << 20);
	CHECK((uintptr_t)a == UM_KWIN_BASE && b && !((uintptr_t)b & ((2ull << 20) - 1)) && !can_read(a) && !can_read(b));
	if (!a || !b)
		return 1;

	CHECK(!o.kmem_map_phys(a, pa, 32 * pg, rw) && !o.kmem_map_phys(b + pg, pa + 3 * pg, pg, UM_PROT_READ));
	a[3 * pg + 5] = 7;
	CHECK(p[3 * pg + 5] == 7 && b[pg + 5] == 7 && !can_write(b + pg) && !can_read(b) && !can_read(b + 2 * pg));
	CHECK(!o.kmem_unmap(a + 4 * pg, pg) && !can_read(a + 4 * pg) && can_write(a + 5 * pg) && a[3 * pg + 5] == 7);
	CHECK(!o.kmem_map_phys(a + 4 * pg, pa + 3 * pg, pg, rw) && a[4 * pg + 5] == 7);
	CHECK(!o.kmem_protect(a + 8 * pg, 4 * pg, UM_PROT_READ) && !can_write(a + 9 * pg) && can_write(a + 12 * pg));
	CHECK(!o.kmem_protect(a + 9 * pg, pg, rw) && can_write(a + 9 * pg) && !can_write(a + 10 * pg));

	/* code written through the RAM's own address runs at the kernel's */
	p[20 * pg] = 0xc3;                         /* ret */
	CHECK(!o.kmem_protect(a + 20 * pg, pg, UM_PROT_READ | UM_PROT_EXEC));
	o.icache_sync(a + 20 * pg, 1);
	((void (*)(void))(uintptr_t)(a + 20 * pg))();

	CHECK(o.kmem_map_phys(a, base + ram, pg, rw) < 0 && o.kmem_map_phys(a + 1, pa, pg, rw) < 0);
	CHECK(o.kmem_unmap((void *)(uintptr_t)(UM_KWIN_END - pg), pg) < 0);
	CHECK(!o.kmem_unmap(a, 64 * pg) && !can_read(a) && !can_read(a + 31 * pg) && p[3 * pg + 5] == 7);
	printf("test-mem: %s\n", g_fail ? "FAIL" : "PASS");
	return g_fail;
}
