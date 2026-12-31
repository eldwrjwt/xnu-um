/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * lazy FILE1 FILE2 [make]: of a unit of saved code one block is used, then its page changes, then another block of the same unit is called for the first time. It must
 * be the new code. Started by gonel. make: calls everything once, for the files. The libraries: dlazy.c. */
#include "sv.h"
#define NT 4
#define STACK 0x20000
#define FUNCTIONS 200
struct thr { uint64_t self, tsd[16]; int id; uint32_t done; };
static struct thr thr[NT];
static _Alignas(16) char stacks[NT][STACK];
static uint64_t g_at, g_calls[NT];
static uint32_t g_stop, g_gen, bad;	/* g_gen: odd: FILE1 is there */
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static void is(const char *what, uint64_t got, uint64_t want)
{
	if (got == want)
		return;
	out(what), out(" BAD\n");
	__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
}
static uint64_t f(uint64_t n) { return ((uint64_t (*)(void))(g_at + 8 * n))(); }
static uint64_t chain(uint64_t a) { return ((uint64_t (*)(uint64_t))(g_at + 8 * FUNCTIONS))(a); }
#define WANT(tag, n) (((uint64_t)(tag) << 12) + (n))
#define CHAIN(tag, a) ((a) + 200 + 5 * ((uint64_t)(tag) << 8))
static struct { uint64_t fd, len, text; } g_f[2];
static int open_lib(int i, const char *path)	/* as dyld: signature first, then the code */
{
	struct { int64_t start; uint64_t blob, size; } s = { 0, 0, 0 };
	struct ret o = SYS(5, path, 0, 0, 0, 0, 0), r = SYS(197, 0, 0x4000, 1, 2, o.v, 0);
	if (o.err || r.err)
		return 0;
	const uint32_t *h = (const uint32_t *)r.v, *c = h + 8;
	for (uint32_t k = 0; k < h[4]; k++, c = (const uint32_t *)((const char *)c + c[1])) {
		if (c[0] == 0x1d)
			s.blob = c[2], s.size = c[3];
		if (c[0] == 0x19 && !g_f[i].len)
			g_f[i].len = ((const uint64_t *)c)[6], g_f[i].text = c[18 + 12];
	}
	g_f[i].fd = o.v;
	return s.size && g_f[i].text && !SYS(92, o.v, 97, &s, 0, 0, 0).err;
}
static void map(int i, uint64_t from, uint64_t n)	/* FILE1 or FILE2, all of it or a part, in one step */
{
	const uint64_t base = g_at - g_f[0].text;
	struct ret r = SYS(197, base + from, n, 5, 0x12, g_f[i].fd, from);
	if (r.err || r.v != base + from)
		out("map BAD\n"), leave(1);
}
static void put(int i) { map(i, 0, g_f[i].len); }
static void work(int id)
{
	uint64_t n = 0;
	for (uint64_t k = (uint64_t)id * 50; !GET(g_stop); n++, k = k * 5 + 1) {
		const uint64_t which = k % FUNCTIONS;
		const uint32_t before = GET(g_gen);
		const uint64_t got = n % 16 ? f(which) : chain(7), one = n % 16 ? WANT(1, which) : CHAIN(1, 7), two = n % 16 ? WANT(2, which) : CHAIN(2, 7);
		const uint32_t after = GET(g_gen);
		/* the chain leaves for another page and may find the change on its way */
		if (before == after && !(before & 0x80000000u) ? got != (before & 1 ? one : two) : n % 16 && got != one && got != two) {
			is("a thread runs old code", 0, 1);
			return;
		}
	}
	g_calls[id] = n;
}
__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port)
{
	work(t->id);
	SET(t->done, 1);
	SYS(516, 1, &t->done, 0, 0, 0, 0);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
void start(uint64_t at, uint64_t size, const uint64_t *sp) __asm__("_main");
void start(uint64_t at, uint64_t size, const uint64_t *sp)
{
	(void)at, (void)size;
	rd = (struct regdata){ .version = sizeof rd, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
	if (SYS(366, thread_start, 0, sizeof(struct thr), &rd, sizeof rd, 0).err)
		out("bsdthread_register BAD\n"), leave(1);
	if (sp[1] < 3 || !open_lib(0, (const char *)sp[3]) || !open_lib(1, (const char *)sp[4]) || g_f[0].len != g_f[1].len || g_f[0].text != g_f[1].text)
		out("the two files BAD\n"), leave(1);
	struct ret r = SYS(197, 0, g_f[0].len, 5, 2, g_f[0].fd, 0);
	if (r.err)
		out("first map BAD\n"), leave(1);
	g_at = r.v + g_f[0].text;
	const uint64_t text = g_f[0].text;
	if (sp[1] > 3) {
		for (int i = 0; i < 2; i++) {
			put(i);
			for (uint64_t n = 0; n < FUNCTIONS; n++)
				is("make", f(n), WANT(i + 1, n));
			is("make: chain", chain(3), CHAIN(i + 1, 3));
		}
		out(bad ? "LAZY FAIL\n" : "LAZY PASS\n");
		leave(bad != 0);
	}
	/* 1. the whole file, forth and back; each function is called for the first time after a change */
	put(0);
	is("first", f(0), WANT(1, 0));
	is("second of the same unit", f(1), WANT(1, 1));
	is("chain", chain(3), CHAIN(1, 3));
	put(1);
	is("2nd file, one called before", f(1), WANT(2, 1));
	is("2nd file, a new one", f(2), WANT(2, 2));
	put(0);
	is("1st file again, a new one", f(3), WANT(1, 3));
	/* 2. only the page itself; then only _far's */
	map(1, text, 0x4000);
	is("one page, a new one", f(4), WANT(2, 4));
	is("one page, called before", f(3), WANT(2, 3));
	is("one page, chain", chain(3), 3 + 200 + 5 * (1 << 8));
	put(0);
	is("before _far", f(5), WANT(1, 5));
	map(1, text + 0x4000, 0x4000);
	is("_far changed", chain(3), 3 + 200 + 5 * (2 << 8));
	is("_far changed, a new one", f(6), WANT(1, 6));
	/* 3. the right to run goes; the same file is mapped again (a64run refuses to give the right back by mprotect) */
	put(0);
	is("before the right goes", f(7), WANT(1, 7));
	if (SYS(74, g_at, 0x4000, 1, 0, 0, 0).err)
		is("mprotect", 0, 1);
	put(0);
	is("the right is back, a new one", f(8), WANT(1, 8));
	/* 4. the program says that code changed, though it did not */
	put(0);
	is("before ic ivau", f(9), WANT(1, 9));
	__asm__ volatile("ic ivau, %0\n\tdsb ish\n\tisb" : : "r"(g_at + 8 * 9) : "memory");
	is("after ic ivau, a new one", f(10), WANT(1, 10));
	is("after ic ivau, called before", f(9), WANT(1, 9));
	/* 5. a fork child finds the unit in use, and changes it for itself */
	put(0);
	is("before fork", f(11), WANT(1, 11));
	const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v;
	struct ret k = SYS(2, 0, 0, 0, 0, 0, 0);
	if (k.err)
		out("fork BAD\n"), leave(1);
	if (SYS(20, 0, 0, 0, 0, 0, 0).v != me) {	/* the child */
		bad = 0;
		is("child, a new one", f(12), WANT(1, 12));
		put(1);
		is("child after its change, a new one", f(13), WANT(2, 13));
		leave(bad != 0);
	}
	int status = -1;
	SYS(7, k.v, &status, 0, 0, 0, 0);
	is("child", (uint64_t)(uint32_t)status, 0);
	is("parent after fork, a new one", f(14), WANT(1, 14));
	/* 6. four threads call all of it while the files change places */
	g_gen = 1;
	for (int i = 0; i < NT; i++) {
		thr[i] = (struct thr){ .self = (uint64_t)&thr[i], .id = i };
		if (SYS(360, 1, 0, stacks[i] + STACK, &thr[i], 0x01000000, 0).err)
			out("no thread BAD\n"), leave(1);
	}
	for (uint32_t n = 2; n < 202; n++) {
		SET(g_gen, (n - 1) | 0x80000000u);
		put(n & 1 ? 0 : 1);
		SET(g_gen, n);
		is("the caller runs old code", f(n % FUNCTIONS), WANT(n & 1 ? 1 : 2, n % FUNCTIONS));
		for (volatile int w = 0; w < 3000 * (int)(n % 4); w++)
			;
	}
	SET(g_stop, 1);
	uint64_t all = 0;
	for (int i = 0; i < NT; i++) {
		while (!GET(thr[i].done))
			SYS(515, 1, &thr[i].done, 0, 0, 0, 0);
		all += g_calls[i];
	}
	is("too few calls", all > 1000, 1);
	out(bad ? "LAZY FAIL\n" : "LAZY PASS\n");
	leave(bad != 0);
}
