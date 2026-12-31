/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * In the place of the dynamic linker: calls code in a large stand-in for the shared region, made by mkbig.py (A64SR_FAKE=large). No Apple code.
 * regbig FIRST COUNT PAGE PAGES THREADS [pause]: in COUNT stretches of 4 MiB from FIRST on, the functions of PAGES pages from PAGE on; each of THREADS threads
 * calls all of them. change FILE (dlazy.c with FILL): of two pages of the first stretch the start is called, then FILE's page of ret is mapped over the first one, then
 * blocks of both are called that were not called before. pause: after the first stretch it says so and waits for a line. */
#include "sv.h"
#define BASE 0x180000000ull
#define STRETCHES 60
#define NT 4
#define STACK 0x20000
struct thr { uint64_t self, tsd[16]; int id; uint32_t done; };
static struct thr thr[NT];
static _Alignas(16) char stacks[NT][STACK];
static uint32_t bad;
static uint64_t first, count, page, pages, wait;
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static uint64_t call(uint64_t at, uint64_t a)
{
	register uint64_t x0 __asm__("x0") = a;
	__asm__ volatile("blr %1" : "+r"(x0) : "r"(at) : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory");
	return x0;
}
static uint32_t lib(const char *path)	/* as dyld: signature first */
{
	struct { int64_t start; uint64_t blob, size; } s = { 0, 0, 0 };
	struct ret o = SYS(5, path, 0, 0, 0, 0, 0), r = SYS(197, 0, 0x4000, 1, 2, o.v, 0);
	if (o.err || r.err)
		out("the file BAD\n"), leave(1);
	const uint32_t *h = (const uint32_t *)r.v, *c = h + 8;
	for (uint32_t k = 0; k < h[4]; k++, c = (const uint32_t *)((const char *)c + c[1]))
		if (c[0] == 0x1d)
			s.blob = c[2], s.size = c[3];
	if (!s.size || SYS(92, o.v, 97, &s, 0, 0, 0).err)
		out("the file's signature BAD\n"), leave(1);
	return (uint32_t)o.v;
}
static void is(uint64_t got, uint64_t want, const char *what) { if (got != want) out(what), out(" BAD\n"), bad++; }
static void change(const char *path)
{
	const uint64_t a = BASE + first * 0x400000 + 0x10000, b = a + 0x18000;	/* block k of a page starts at 12 + 8 (k - 1) and has 125 - k still to add */
	const uint32_t fd = lib(path);
	is(call(a, 5), 130, "first"), is(call(b, 5), 130, "first, other page");
	is(call(a + 12, 5), 5 + 124, "a second block"), is(call(b + 12, 5), 5 + 124, "a second block, other page");
	struct ret r = SYS(197, a, 0x4000, 5, 0x12, fd, 0x4000);
	if (r.err || r.v != a)
		out("map BAD\n"), leave(1);
	is(call(a + 20, 5), 5, "changed page, a new one"), is(call(a + 12, 5), 5, "changed page, called before"), is(call(a, 5), 5, "changed page, its start");
	is(call(b + 20, 5), 5 + 123, "other page, a new one"), is(call(b + 12, 5), 5 + 124, "other page, called before");
	is(call(a + 0x400000, 5), 130, "next stretch");
}
static void work(void)
{
	for (uint64_t s = first; s < first + count; s++) {
		for (uint64_t p = page; p < page + pages; p++)	/* the last page's code goes on in the next stretch, to the last one */
			if (call(BASE + s * 0x400000 + 0x10000 + p * 0x18000, 5) != 5 + 125 * (p == 39 ? STRETCHES - s : 1))
				__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
		char c;
		if (wait && s == first)
			out("waiting\n"), SYS(3, 0, &c, 1, 0, 0, 0);
	}
}
__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port)
{
	work();
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	SYS(516, 1, &t->done, 0, 0, 0, 0);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
static uint64_t number(const char *s) { uint64_t n = 0; while (*s >= '0' && *s <= '9') n = n * 10 + (uint64_t)(*s++ - '0'); return n; }
__attribute__((noreturn, used)) static void cmain(const uint64_t *sp)
{
	uint64_t s = 0, threads;
	if (sp[1] < 6)
		out("arguments BAD\n"), leave(2);
	first = number((const char *)sp[3]), count = number((const char *)sp[4]), page = number((const char *)sp[5]), pages = number((const char *)sp[6]), threads = number((const char *)sp[7]);
	wait = sp[1] == 7;
	struct ret r = SYS(294, &s, 0, 0, 0, 0, 0);
	if (r.err || s != BASE)
		out("no region BAD\n"), leave(1);
	if (threads > NT)
		leave(2);
	if (sp[1] > 7)
		change((const char *)sp[9]);
	else if (threads > 1) {
		rd = (struct regdata){ .version = sizeof rd, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
		if (SYS(366, thread_start, 0, sizeof(struct thr), &rd, sizeof rd, 0).err)
			out("bsdthread_register BAD\n"), leave(1);
		for (uint64_t i = 0; i < threads; i++) {
			thr[i] = (struct thr){ .self = (uint64_t)&thr[i], .id = (int)i };
			if (SYS(360, 1, 0, stacks[i] + STACK, &thr[i], 0x01000000, 0).err)
				out("no thread BAD\n"), leave(1);
		}
		for (uint64_t i = 0; i < threads; i++)
			while (!__atomic_load_n(&thr[i].done, __ATOMIC_ACQUIRE))
				SYS(515, 1, &thr[i].done, 0, 0, 0, 0);
	} else
		work();
	out(bad ? "REGBIG FAIL\n" : "REGBIG PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
