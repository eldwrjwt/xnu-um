/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * madvise over the unmapped rest of a 16 KiB block (mem_advice in mem.c), and mincore with one byte for each 16 KiB (do_mincore in run.c).
 * What each call must say, and for mincore every byte of the vector and the bytes behind it. Each case has its own address, so the lines of
 * a64run and of the stand-in name the case. Takes the place of the dynamic linker, as rt.c. No Apple code. */
#include "sv.h"
#define AT(n) (0x3000000000ull + (uint64_t)(n) * 0x1000000ull)
#define K4 0x1000ull
#define K16 0x4000ull
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static void number(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = (char)('0' + v % 10); while (v /= 10); out(b + i); }
static void put8(uint32_t *m, int w, uint64_t v) { m[w] = (uint32_t)v; m[w + 1] = (uint32_t)(v >> 32); }
static uint32_t task, reply;
static _Alignas(16384) char src[0x8000] = { 1 };

/* n bytes at at and no more: a second mapping of our own data (message 4813), as in rt.c */
static void place(uint64_t at, uint64_t n)
{
	uint32_t m[40] = { 0 };
	m[0] = 0x80001513, m[1] = 92, m[2] = task, m[3] = reply, m[5] = 4813, m[6] = 1, m[7] = task, m[9] = 0x130000, m[11] = 1;
	put8(m, 12, at), put8(m, 14, n);
	m[18] = 0x100000;
	put8(m, 19, (uint64_t)src);
	m[22] = 2;
	struct ret r = SYS8(-47, m, 0x200000003, m[0] | (uint64_t)92 << 32, task | (uint64_t)reply << 32, (uint64_t)4813 << 32, 1 | (uint64_t)reply << 32, 160, 0);
	if ((uint32_t)r.v || m[8] || (m[9] | (uint64_t)m[10] << 32) != at)
		leave(10);
}
static void whole(uint64_t at, uint64_t n) { uint64_t a = at; if ((uint32_t)SYS(-10, task, &a, n, 0, 0, 0).v || a != at) leave(11); }

static void advice(const char *what, uint64_t at, uint64_t n, uint32_t want)
{
	struct ret r = SYS(75, at, n, 5, 0, 0, 0);	/* MADV_FREE */
	const uint32_t e = r.err ? (uint32_t)r.v : 0;
	out("madvise, "), out(what), out(": "), number(e), out(e == want ? " ok\n" : " BAD\n");
	bad += e != want;
}

/* want: one letter for each byte that must be written: 1 in core, 0 not, ? either. Everything behind them must stay as it was. */
static void core(const char *what, uint64_t at, uint64_t n, const char *want)
{
	static uint8_t v[256];
	size_t i, m = len(want), wrong = 0;
	memset(v, 0x1b, sizeof v);			/* a value the kernel never writes: 0x10 and 8 are no answers */
	struct ret r = SYS(78, at, n, v, 0, 0, 0);
	for (i = 0; i < m; i++)
		wrong += v[i] & 0x18 || (want[i] != '?' && (v[i] & 1) != want[i] - '0');
	for (; i < sizeof v; i++)
		wrong += v[i] != 0x1b;
	out("mincore, "), out(what), out(": "), number((uint32_t)m), out(" bytes"), out(!r.err && !r.v && !wrong ? " ok\n" : " BAD\n");
	bad += r.err || r.v || wrong;
}

__attribute__((noreturn, used)) static void cmain(void)
{
	uint64_t a;
	task = (uint32_t)SYS(-28, 0, 0, 0, 0, 0, 0).v, reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v;

	a = AT(0), place(a, K4), advice("4 KiB, asked for 16", a, K16, 0);
	a = AT(1), place(a, K4), advice("4 KiB, asked for 16 less a few bytes", a, K16 - 100, 0);
	a = AT(2), place(a, 5 * K4), advice("20 KiB, asked for 32", a, 2 * K16, 0);
	a = AT(3), place(a, K4), advice("4 KiB, asked for 4", a, K4, 0);
	a = AT(4), whole(a, K16), advice("16 KiB of its own", a, K16, 0);
	a = AT(5), place(a, K4), advice("4 KiB, from its byte 100 on", a + 100, K16 - 100, 0);
	/* these go to the kernel unchanged, and its answer is the program's */
	a = AT(6), advice("nothing there", a, K16, 22);
	a = AT(7), place(a, K4), place(a + 3 * K4, K4), advice("a hole in the middle", a, K16, 22);
	a = AT(8), place(a, K4), whole(a + K16, K16), advice("a hole in an earlier block", a, 2 * K16, 22);
	a = AT(9), whole(a, K16), advice("a block with nothing behind a whole one", a, 2 * K16, 22);
	a = AT(10), place(a, K4), advice("only the rest", a + 2 * K4, 2 * K4, 22);
	a = AT(11), place(a + K4, K4), advice("the start is not mapped", a, K16, 22);

	a = AT(20), whole(a, 5 * K16);
	*(volatile char *)a = 1, *(volatile char *)(a + K16 + 3 * K4) = 1, *(volatile char *)(a + 4 * K16 - 1) = 1;
	core("four blocks", a, 4 * K16, "1101");
	core("one byte of a block", a + K16 + 5, 1, "1");
	core("16 KiB from the middle of a block", a + 2 * K4, K16, "11");
	core("one byte more than a block", a + 2 * K16, K16 + 1, "01");
	core("nothing", a, 0, "");
	a = AT(21), place(a, K4), *(volatile char *)src = 1;
	core("a block with 4 KiB in it", a, K16, "?");
	a = AT(22), whole(a, 110 * K16);		/* more than a64run asks for at once */
	static char want[101];
	for (int i = 0; i < 100; i++) {
		want[i] = (char)('0' + (i % 3 == 0));
		if (i % 3 == 0)
			*(volatile char *)(a + (uint64_t)i * K16 + K4 * (uint64_t)(i & 3)) = 1;
	}
	core("100 blocks", a, 100 * K16, want);

	a = AT(23), whole(a, K16);			/* the vector is the last byte of its block, and nothing is behind it */
	struct ret r = SYS(78, AT(20), K16, a + K16 - 1, 0, 0, 0);
	int ok = !r.err && *(volatile uint8_t *)(a + K16 - 1) & 1;
	out(ok ? "mincore, a vector that ends with its block ok\n" : "mincore, a vector that ends with its block BAD\n"), bad += !ok;
	r = SYS(78, AT(20), 2 * K16, a + K16 - 1, 0, 0, 0);
	ok = r.err && r.v == 14;
	out(ok ? "mincore, a vector one byte too short ok\n" : "mincore, a vector one byte too short BAD\n"), bad += !ok;
	r = SYS(78, AT(20), ~0ull - 100, a, 0, 0, 0);
	ok = r.err && r.v == 22;
	out(ok ? "mincore, an end past the last address ok\n" : "mincore, an end past the last address BAD\n"), bad += !ok;
	out(bad ? "ADV FAIL\n" : "ADV PASS\n");
	leave(!!bad);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
