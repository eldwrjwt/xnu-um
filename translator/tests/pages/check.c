/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * check: loads, stores, exclusives and atomic operations at every place around the end of a page, on pages without the right to write or to read, with
 * tagged and with impossible addresses. Runs under host.c in both modes and must answer the same in both, but for the one line that says so. */
#pragma clang diagnostic ignored "-Wunused-function"
#include "rt.h"
#include "serv.h"

#define PAGE 4096ull
#define LINE 0x600000000ull	/* a 512 MiB line: two pieces of the table meet */
#define ROOM 0x200000000ull	/* eight pages with changing rights */
#define MOVED 0x210000000ull	/* one page that gets other host memory */
static int bad;
static struct fault f;

static void check(const char *what, int ok)
{
	rt_puts(what);
	rt_puts(ok ? " ok\n" : " BAD\n");
	bad |= !ok;
}

static uint8_t pat(uint64_t a) { return (uint8_t)(a * 167 + (a >> 8) * 29 + (a >> 16)); }
static void fill(uint64_t a, uint64_t n) { for (uint64_t i = a; i < a + n; i++) *(volatile uint8_t *)i = pat(i); }
static int same(uint64_t a, uint64_t n) { for (uint64_t i = a; i < a + n; i++) if (*(volatile uint8_t *)i != pat(i)) return 0; return 1; }
static void right(uint64_t a, int r) { sys3(SERV_RIGHT, (long)a, PAGE, r); }

/* One load of each form at a; how many bytes were wrong. */
static uint64_t loads(uint64_t a)
{
	uint64_t n = 0, v, w;
	uint8_t q[64] __attribute__((aligned(64)));
#define ONE(size, insn) do { __asm__ volatile(insn : "=r"(v) : "r"(a) : "memory"); for (int i = 0; i < size; i++) n += (uint8_t)(v >> 8 * i) != pat(a + (uint64_t)i); } while (0)
	ONE(1, "ldrb %w0, [%1]");
	ONE(2, "ldrh %w0, [%1]");
	ONE(4, "ldr %w0, [%1]");
	ONE(8, "ldr %0, [%1]");
	ONE(4, "ldapur %w0, [%1]");
	__asm__ volatile("ldp %0, %1, [%2]" : "=&r"(v), "=&r"(w) : "r"(a) : "memory");
	for (int i = 0; i < 8; i++)
		n += ((uint8_t)(v >> 8 * i) != pat(a + (uint64_t)i)) + ((uint8_t)(w >> 8 * i) != pat(a + 8 + (uint64_t)i));
#define VEC(size, insn) do { __asm__ volatile(insn "\n\tst1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%1]" : : "r"(a), "r"(q) : "v0", "v1", "v2", "v3", "memory"); for (int i = 0; i < size; i++) n += q[i] != pat(a + (uint64_t)i); } while (0)
	VEC(2, "ldr h0, [%0]");
	VEC(4, "ldr s0, [%0]");
	VEC(8, "ldr d0, [%0]");
	VEC(16, "ldr q0, [%0]");
	VEC(32, "ldp q0, q1, [%0]");
	VEC(64, "ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0]");
	return n;
}

static uint64_t stores(uint64_t a)
{
	uint64_t n = 0, v = 0, w = 0;
	uint8_t q[64] __attribute__((aligned(64)));
	for (int i = 0; i < 8; i++) {
		v |= (uint64_t)pat(a + (uint64_t)i) << 8 * i;
		w |= (uint64_t)pat(a + 8 + (uint64_t)i) << 8 * i;
	}
	for (int i = 0; i < 64; i++)
		q[i] = pat(a + (uint64_t)i);
#define PUT(size, insn) do { for (int i = -2; i < size + 2; i++) *(volatile uint8_t *)(a + (uint64_t)(int64_t)i) = 0xa5; \
	__asm__ volatile("ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%3]\n\t" insn : : "r"(v), "r"(a), "r"(w), "r"(q) : "v0", "v1", "v2", "v3", "memory"); \
	for (int i = -2; i < size + 2; i++) n += *(volatile uint8_t *)(a + (uint64_t)(int64_t)i) != (i < 0 || i >= size ? 0xa5 : pat(a + (uint64_t)(int64_t)i)); } while (0)
	PUT(1, "strb %w0, [%1]");
	PUT(2, "strh %w0, [%1]");
	PUT(4, "str %w0, [%1]");
	PUT(8, "str %0, [%1]");
	PUT(4, "stlur %w0, [%1]");
	PUT(16, "stp %0, %2, [%1]");
	PUT(2, "str h0, [%1]");
	PUT(4, "str s0, [%1]");
	PUT(8, "str d0, [%1]");
	PUT(16, "str q0, [%1]");
	PUT(32, "stp q0, q1, [%1]");
	PUT(64, "st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%1]");
	return n;
}

/* The access is refused, at addr, with these rights asked; the registers are those of before. INSN uses x1 (address) and x9, x10, v0. */
#define REFUSED(what, insn, at, want_addr, want_write) do { \
	register uint64_t x1 __asm__("x1") = (at); register uint64_t x9 __asm__("x9") = 0x1111; register uint64_t x10 __asm__("x10") = 0x2222; register uint64_t x11 __asm__("x11") = 0x3333; \
	f.count = 0; sys3(SERV_FAULT, (long)&f, 0, 0); \
	x1 = (at); \
	__asm__ volatile("mov x11, #0x4444\n\t" insn "\n\tmov x11, #0x5555" : "+r"(x1), "+r"(x9), "+r"(x10), "+r"(x11) : : "x12", "x13", "v0", "v1", "memory", "cc"); \
	const int good = f.count == 1 && f.addr == (want_addr) && f.write == (want_write) && f.x[1] == (at) && f.x[9] == 0x1111 && f.x[10] == 0x2222 && f.x[11] == 0x4444 && x11 == 0x5555; \
	check(what, good); \
	if (!good) { rt_puts("  addr "); rt_puthex(f.addr); rt_puts(" write "); rt_putu(f.write); rt_puts(" x9 "); rt_puthex(f.x[9]); rt_puts(" x11 "); rt_puthex(f.x[11]); rt_puts("\n"); } \
} while (0)

static void atomics(uint64_t a, const char *what)
{
	uint64_t r, s;
	int ok = 1;
#define AT(insn, before, arg, after) do { *(volatile uint64_t *)LOW(a) = (before); __asm__ volatile(insn : "=&r"(r) : "r"(a), "r"((uint64_t)(arg)) : "memory"); ok &= r == (before) && *(volatile uint64_t *)LOW(a) == (after); } while (0)
#define LOW(v) ((v) << 8 >> 8)
	AT("ldaddal %2, %0, [%1]", 40ull, 2, 42ull);
	AT("ldclr %2, %0, [%1]", 0xffull, 0xf, 0xf0ull);
	AT("ldeor %2, %0, [%1]", 0xffull, 0xf, 0xf0ull);
	AT("ldset %2, %0, [%1]", 0xf0ull, 0xf, 0xffull);
	AT("ldsmax %2, %0, [%1]", -5ull, 3, 3ull);
	AT("ldsmin %2, %0, [%1]", 5ull, -3ull, -3ull);
	AT("ldumax %2, %0, [%1]", 5ull, -3ull, -3ull);
	AT("ldumin %2, %0, [%1]", -3ull, 5, 5ull);
	AT("swpal %2, %0, [%1]", 7ull, 9, 9ull);
	AT("ldaddb %w2, %w0, [%1]", 250ull, 10, 4ull);
	AT("ldaddh %w2, %w0, [%1]", 65530ull, 10, 4ull);
	*(volatile uint64_t *)LOW(a) = 11;
	r = 11;
	__asm__ volatile("casal %0, %2, [%1]" : "+r"(r) : "r"(a), "r"(12ull) : "memory");
	ok &= r == 11 && *(volatile uint64_t *)LOW(a) == 12;
	__asm__ volatile("casal %0, %2, [%1]" : "+r"(r) : "r"(a), "r"(13ull) : "memory");
	ok &= r == 12 && *(volatile uint64_t *)LOW(a) == 12;
	__asm__ volatile("1: ldaxr %0, [%2]\n\tadd %0, %0, #1\n\tstlxr %w1, %0, [%2]\n\tcbnz %w1, 1b" : "=&r"(r), "=&r"(s) : "r"(a) : "memory");
	ok &= r == 13 && *(volatile uint64_t *)LOW(a) == 13;
	__asm__ volatile("clrex\n\tstxr %w0, %2, [%1]" : "=&r"(r) : "r"(a), "r"(99ull) : "memory");
	ok &= (r & 1) == 1 && *(volatile uint64_t *)LOW(a) == 13;
	*(volatile uint64_t *)LOW(a + 8) = 21;
	__asm__ volatile("1: ldaxp %0, x9, [%2]\n\tadd %0, %0, #1\n\tadd x9, x9, #1\n\tstlxp %w1, %0, x9, [%2]\n\tcbnz %w1, 1b" : "=&r"(r), "=&r"(s) : "r"(a) : "x9", "memory");
	ok &= *(volatile uint64_t *)LOW(a) == 14 && *(volatile uint64_t *)LOW(a + 8) == 22;
	__asm__ volatile("mov x2, #14\n\tmov x3, #22\n\tmov x4, #1\n\tmov x5, #2\n\tcaspal x2, x3, x4, x5, [%1]\n\tmov %0, x2" : "=&r"(r) : "r"(a) : "x2", "x3", "x4", "x5", "memory");
	ok &= r == 14 && *(volatile uint64_t *)LOW(a) == 1 && *(volatile uint64_t *)LOW(a + 8) == 2;
	check(what, ok);
}

/* The same translated block before and after the change of a page's right. */
__attribute__((noinline)) static uint64_t sum(volatile uint64_t *p, int n) { uint64_t s = 0; for (int i = 0; i < n; i++) s += p[i]; return s; }

/* One thread counts in a page, each time through two base registers, while the other gives the page other host memory. */
static volatile uint64_t g_stop, g_counted, g_wrong;
static uint8_t g_stack[65536] __attribute__((aligned(16)));
static void counter(uint64_t at)
{
	register uint64_t x1 __asm__("x1") = at;
	register uint64_t x2 __asm__("x2") = at;
	uint64_t n = 0, wrong = 0;
	while (!g_stop) {
		uint64_t a, b, c;
		__asm__ volatile("ldr %0, [%3]\n\tldr %1, [%4]\n\tadd %1, %1, #1\n\tstr %1, [%3]\n\tldr %1, [%4]\n\tldr %2, [%3]" : "=&r"(a), "=&r"(b), "=&r"(c) : "r"(x1), "r"(x2) : "memory");
		wrong += a != n || b != n + 1 || c != n + 1;
		n++;
		g_counted = n;
	}
	g_wrong = wrong;
}

/* The same with copies made by the host, in and out, as system calls make them. */
static void copier(uint64_t at)
{
	static volatile uint64_t from[32], to[32];
	uint64_t n = 0, wrong = 0;
	while (!g_stop) {
		for (int i = 0; i < 32; i++)
			from[i] = n + 1;
		wrong += sys3(SERV_COPY, (long)(at + 64), (long)from, sizeof from) != 1;
		wrong += sys3(SERV_COPY, (long)to, (long)(at + 64), sizeof to) != 1;
		for (int i = 0; i < 32; i++)
			wrong += to[i] != n + 1;
		n++;
		*(volatile uint64_t *)at = n;
		g_counted = n;
	}
	g_wrong = wrong;
}

static uint8_t g_stack2[65536] __attribute__((aligned(16)));
static volatile uint64_t g_forks, g_bad_forks;
static void forker(uint64_t at)
{
	for (int i = 0; i < 200; i++) {
		g_bad_forks += sys3(SERV_FORK, (long)at, 0, 0) != 1;
		g_forks = g_forks + 1;
	}
}

static void moves(const char *what, void (*fn)(uint64_t at), int forks)
{
	g_stop = g_counted = 0;
	*(volatile uint64_t *)MOVED = 0;
	sys3(SERV_THREAD, (long)fn, MOVED, (long)(g_stack + sizeof g_stack));
	while (!g_counted)
		;
	if (forks)
		sys3(SERV_THREAD, (long)forker, MOVED, (long)(g_stack2 + sizeof g_stack2));
	for (int i = 0; i < 2000 || (forks && g_forks < 200); i++) {
		const uint64_t n = g_counted;
		sys3(SERV_MOVE, MOVED, 0, 0);
		while (g_counted == n)
			;
	}
	g_stop = 1;
	sys3(SERV_JOIN, 0, 0, 0);
	check(what, !g_wrong && !g_bad_forks && *(volatile uint64_t *)MOVED == g_counted);
}

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	rt_puts(sys3(SERV_MODE, 0, 0, 0) ? "mode: table\n" : "mode: direct\n");
	sys3(SERV_MEMORY, LINE - 64 * PAGE, 128 * PAGE, RIGHT_WRITE);
	sys3(SERV_MEMORY, ROOM, 8 * PAGE, RIGHT_WRITE);
	const uint64_t ends[] = { LINE - 2 * PAGE, LINE - PAGE, LINE, LINE + PAGE };
	uint64_t wrong_l = 0, wrong_s = 0;
	fill(LINE - 4 * PAGE, 8 * PAGE);
	for (int e = 0; e < 4; e++)
		for (uint64_t a = ends[e] - 80; a < ends[e] + 80; a++)
			wrong_l += loads(a);
	for (int e = 0; e < 4; e++)
		for (uint64_t a = ends[e] - 80; a < ends[e] + 80; a++)
			wrong_s += stores(a);
	check("loads around page ends", !wrong_l);
	check("stores around page ends", !wrong_s);
	fill(LINE - 4 * PAGE, 8 * PAGE);
	check("byte by byte again", same(LINE - 4 * PAGE, 8 * PAGE));

	const uint64_t z = ROOM + 2 * PAGE + 128;
	fill(z - 64, 192);
	__asm__ volatile("dc zva, %0" : : "r"(z + 5) : "memory");
	int ok = same(z - 64, 64) && same(z + 64, 64);
	for (int i = 0; i < 64; i++)
		ok &= !*(volatile uint8_t *)(z + (uint64_t)i);
	check("dc zva", ok);

	atomics(ROOM + 64, "atomic operations");
	atomics(ROOM + 64 + (0x5aull << 56), "atomic operations, tagged address");
	const uint64_t tag = 0xc3ull << 56;
	fill(ROOM, 64);
	uint64_t v;
	__asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(ROOM + 8 + tag) : "memory");
	ok = (uint8_t)v == pat(ROOM + 8);
	__asm__ volatile("str %0, [%1]" : : "r"(0x1234ull), "r"(ROOM + 8 + tag) : "memory");
	check("tagged load and store", ok && *(volatile uint64_t *)(ROOM + 8) == 0x1234);

	/* page 1: read only. Page 3: nothing. */
	const uint64_t p1 = ROOM + PAGE, p3 = ROOM + 3 * PAGE;
	fill(ROOM, 4 * PAGE);
	right(p1, RIGHT_READ);
	right(p3, RIGHT_NONE);
	check("load from a read-only page", same(p1, PAGE));
	__asm__ volatile("ldaxp %0, x9, [%1]\n\tclrex" : "=&r"(v) : "r"(p1 + 32) : "x9", "memory");
	check("ldaxp from a read-only page", (uint8_t)v == pat(p1 + 32));
	REFUSED("store to a read-only page", "str x9, [x1]", p1 + 16, p1 + 16, 1);
	REFUSED("store of a vector to a read-only page", "str q0, [x1]", p1 + 16, p1 + 16, 1);
	REFUSED("store release to a read-only page", "stlr x9, [x1]", p1 + 16, p1 + 16, 1);
	REFUSED("ldadd on a read-only page", "ldadd x10, x9, [x1]", p1 + 16, p1 + 16, 1);
	REFUSED("ldset on a read-only page", "ldset x10, x9, [x1]", p1 + 16, p1 + 16, 1);
	REFUSED("cas on a read-only page", "cas x9, x10, [x1]", p1 + 16, p1 + 16, 1);
	check("read-only page unchanged", same(p1, PAGE));
	REFUSED("load from no page", "ldr x9, [x1]", p3 + 8, p3 + 8, 0);
	REFUSED("load of a pair from no page", "ldp x9, x10, [x1]", p3 + 8, p3 + 8, 0);
	REFUSED("store to no page", "str x9, [x1]", p3 + 8, p3 + 8, 1);
	REFUSED("load into no page", "ldr x9, [x1]", p3 - 3, p3, 0);
	REFUSED("store into no page", "str x9, [x1]", p3 - 3, p3, 1);
	REFUSED("store into a read-only page", "str w9, [x1]", p1 - 1, p1, 1);
	check("nothing was stored before the page", same(p3 - 64, 64) && same(p1 - 64, 64));
	REFUSED("load at zero", "ldr x9, [x1]", 0ull, 0ull, 0);
	REFUSED("load far away", "ldr x9, [x1]", 0x100000001000ull, 0x100000001000ull, 0);
	REFUSED("load above 47 bits", "ldr x9, [x1]", 0x0000800000000000ull + ROOM, 0x0000800000000000ull + ROOM, 0);
	REFUSED("store above 47 bits", "str x9, [x1]", 0x0040000000000000ull + ROOM, 0x0040000000000000ull + ROOM, 1);

	volatile uint64_t *w = (volatile uint64_t *)(ROOM + 5 * PAGE);
	w[0] = 1, w[1] = 2;
	ok = sum(w, 2) == 3 && sum(w, 2) == 3;
	right(ROOM + 5 * PAGE, RIGHT_NONE);
	f.count = 0;
	sys3(SERV_FAULT, (long)&f, 0, 0);
	__asm__ volatile("ldr x9, [%0]" : : "r"(w) : "x9", "memory");
	ok &= f.count == 1;
	right(ROOM + 5 * PAGE, RIGHT_READ);
	ok &= sum(w, 2) == 3;
	check("a page goes and comes back", ok);
	sys3(SERV_MEMORY, MOVED, PAGE, RIGHT_WRITE);
	moves("a page moves under a thread", counter, 0);
	moves("a page moves under copies of the host", copier, 0);
	moves("a page moves under copies and forks", copier, 1);
	rt_puts(bad ? "CHECK FAIL\n" : "CHECK PASS\n");
	rt_exit(bad);
}
RT_START;
