/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the kernel's own mappings cost on Windows: the calls of a text boot, as counted in fast mode, made anew through
 * mem/mem.c. 111,580 maps of one page, 6,111 of them over a page that is filled, and 5,508 unmaps. The sizes of the
 * unmaps were counted in classes; here each has the middle of its class. One thread; nothing else runs. */
#include "os.h"
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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

#define PG 4096ull
#define LIVE 50000u                        /* pages filled at a time */
#define OVER 6111u
#define MAPS 111580u
static const struct { unsigned calls, pages; } sizes[] = {
	{ 4537, 1 }, { 4, 2 }, { 7, 3 }, { 271, 6 }, { 408, 12 }, { 16, 24 }, { 12, 48 }, { 99, 96 }, { 142, 192 },
	{ 3, 384 }, { 9, 2232 },
};
#define UNMAPS 5508u
static unsigned g_unmap[UNMAPS];

static struct um_hostops o;
static uint8_t *g_va;
static const uint64_t g_base = 0x800000000ull, g_ram = 1ull << 30;
static unsigned g_bad, g_next;

struct cost { uint64_t ns; unsigned calls, pages; };
static void say(const char *what, struct cost c)
{
	printf("%-22s %6u calls %6u pages %8.1f ms %7.2f us a call %6.2f us a page\n", what, c.calls, c.pages, (double)c.ns / 1e6,
	       (double)c.ns / 1e3 / (c.calls ? c.calls : 1), (double)c.ns / 1e3 / (c.pages ? c.pages : 1));
}

/* pages from .. from + n - 1, one call each, each with another page of RAM than its neighbours */
static void map(struct cost *c, unsigned from, unsigned n)
{
	const uint64_t t = os_now_ns();
	for (unsigned i = from; i < from + n; i++) {
		const uint64_t pa = g_base + (256ull << 20) + (uint64_t)(g_next++ * 7919u % 131072u) * PG;
		g_bad += o.kmem_map_phys(g_va + i * PG, pa, PG, UM_PROT_READ | UM_PROT_WRITE) != 0;
	}
	c->ns += os_now_ns() - t;
	c->calls += n;
	c->pages += n;
}
static void unmap(struct cost *c, unsigned from, unsigned n)
{
	const uint64_t t = os_now_ns();
	g_bad += o.kmem_unmap(g_va + from * PG, n * PG) != 0;
	c->ns += os_now_ns() - t;
	c->calls++;
	c->pages += n;
}
static void touch(struct cost *c, unsigned n)
{
	const uint64_t t = os_now_ns();
	for (unsigned i = 0; i < n; i++)
		*(volatile uint8_t *)(g_va + i * PG) = 1;
	c->ns += os_now_ns() - t;
	c->calls += n;
	c->pages += n;
}

static void boot(void)
{
	struct cost first = { 0 }, seen = { 0 }, over = { 0 }, again = { 0 }, one = { 0 }, more = { 0 }, rest = { 0 };
	unsigned at = 0, left = MAPS - LIVE - OVER;
	map(&first, 0, LIVE);
	touch(&seen, LIVE);
	map(&over, 0, OVER);
	for (unsigned i = 0; i < UNMAPS; i++) {
		const unsigned n = g_unmap[i], fill = n < left ? n : left;
		if (at + n > LIVE)
			at = 0;
		unmap(n == 1 ? &one : &more, at, n);
		map(&again, at, fill);
		left -= fill;
		at += n;
	}
	say("map, empty before", first);
	say("map, filled before", over);
	say("map after an unmap", again);
	say("unmap of one page", one);
	say("unmap of more", more);
	printf("all maps and unmaps of the boot: %.1f ms\n",
	       (double)(first.ns + over.ns + again.ns + one.ns + more.ns) / 1e6);
	say("first write to a page", seen);
	unmap(&rest, 0, LIVE);
	say("unmap of all at last", rest);
}

int main(void)
{
	unsigned n = 0;
	uint32_t x = 1;
	_putenv_s("XNU_UM_SLIDE", "0");
	_putenv_s("XNU_UM_GPU_MB", "0");
	_putenv_s("XNU_UM_NAT_MB", "0");
	if (um_kwin_init() || um_physmem_init(g_base, g_ram, 16ull << 20))
		return 1;
	um_mem_fill_ops(&o);
	g_va = o.kmem_reserve(LIVE * PG, PG);
	if (!g_va)
		return 1;
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++)
		for (unsigned k = 0; k < sizes[i].calls; k++)
			g_unmap[n++] = sizes[i].pages;
	for (unsigned i = UNMAPS - 1; i; i--) {    /* mixed, in every run the same way */
		x = x * 1664525u + 1013904223u;
		const unsigned k = (x >> 8) % (i + 1), v = g_unmap[i];
		g_unmap[i] = g_unmap[k];
		g_unmap[k] = v;
	}
	for (int i = 1; i <= 3; i++) {
		printf("round %d\n", i);
		boot();
	}
	printf("test-cost: %u calls failed\n", g_bad);
	return g_bad || n != UNMAPS;
}
