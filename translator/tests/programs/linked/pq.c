/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * mach_vm_page_range_query (message 4820) with one number for each 16 KiB (page_query in mem.c). For each question: the kernel's answer, the count
 * in it, every number, and what is behind them. Takes the place of the dynamic linker, as adv.c. No Apple code.
 * The stand-in for the kernel (host_linux.c) gives 0x10d for a page in core that starts with a byte other than 0, 0xd for another one in core,
 * 0x10 for a mapped one that is not in core, and 0 for none. */
#include "sv.h"
#define AT(n) (0x3000000000ull + (uint64_t)(n) * 0x1000000ull)
#define K4 0x1000ull
#define K16 0x4000ull
#define MARK 0x5a5a5a5au
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static void number(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = (char)('0' + v % 10); while (v /= 10); out(b + i); }
static void put8(uint32_t *m, int w, uint64_t v) { m[w] = (uint32_t)v; m[w + 1] = (uint32_t)(v >> 32); }
static uint64_t get8(const uint32_t *m, int w) { return m[w] | (uint64_t)m[w + 1] << 32; }
static uint32_t task, reply;
static void whole(uint64_t at, uint64_t n) { uint64_t a = at; if ((uint32_t)SYS(-10, task, &a, n, 0, 0, 0).v || a != at) leave(11); }
static void touch(uint64_t at, char c) { *(volatile char *)at = c; }

static uint32_t query(uint64_t at, uint64_t n, uint64_t to, uint64_t *count)
{
	uint32_t m[20] = { 0 };
	m[0] = 0x1513, m[1] = 64, m[2] = task, m[3] = reply, m[5] = 4820, m[7] = 1;
	put8(m, 8, at), put8(m, 10, n), put8(m, 12, to), put8(m, 14, *count);
	struct ret r = SYS8(-47, m, 0x200000003, m[0] | (uint64_t)64 << 32, task | (uint64_t)reply << 32, (uint64_t)4820 << 32, (uint64_t)reply << 32, sizeof m, 0);
	if ((uint32_t)r.v || m[5] != 4920)
		leave(12);
	if (!m[8])
		*count = get8(m, 9);
	else if (m[1] != 36)
		leave(13);
	return m[8];
}

/* want: a letter for each number that must be written: v validated, i in core and not validated, o paged out, - nothing there. */
static void check(const char *what, uint64_t at, uint64_t n, uint64_t count, uint64_t got, const char *want)
{
	static uint32_t v[512];
	const size_t k = len(want);
	size_t i, wrong = 0;
	for (i = 0; i < 512; i++)
		v[i] = MARK;
	const uint32_t kr = query(at, n, (uint64_t)v, &count);
	for (i = 0; i < k; i++)
		wrong += v[i] != (want[i] == 'v' ? 0x10du : want[i] == 'i' ? 0xdu : want[i] == 'o' ? 0x10u : 0u);
	for (; i < 512; i++)
		wrong += v[i] != MARK;
	const int ok = !kr && count == got && !wrong;
	out(what), out(": answer "), number(kr), out(", count "), number((uint32_t)count), out(", wrong "), number((uint32_t)wrong), out(ok ? " ok\n" : " BAD\n");
	bad += !ok;
}

static void refused(const char *what, uint64_t at, uint64_t n, uint64_t to, uint64_t count, uint32_t want)
{
	const uint32_t kr = query(at, n, to, &count);
	out(what), out(": answer "), number(kr), out(kr == want ? " ok\n" : " BAD\n");
	bad += kr != want;
}

__attribute__((noreturn, used)) static void cmain(void)
{
	uint64_t a = AT(0);
	task = (uint32_t)SYS(-28, 0, 0, 0, 0, 0, 0).v, reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v;

	whole(a, 5 * K16);
	for (uint64_t i = 0; i < 4; i++)
		touch(a + i * K4, 1);					/* all four parts, all validated */
	touch(a + K16 + 3 * K4, 1);					/* one part, validated */
	touch(a + 2 * K16, 1), touch(a + 2 * K16 + K4, 0);		/* two parts, one of them not validated */
	check("four blocks", a, 4 * K16, 4, 4, "vvio");
	check("room for two", a, 4 * K16, 2, 2, "vv");
	check("one block, room for more", a, K16, 100, 1, "v");		/* the kernel's own steps would give 4 */
	check("one byte", a + K16 + 5, 1, 8, 1, "v");
	check("from the middle of a block", a + 2 * K4, K16, 8, 2, "vv");
	check("one byte more than a block", a + 2 * K16, K16 + 1, 8, 2, "io");
	check("no size", a, 0, 7, 7, "");
	check("no count", a, K16, 0, 0, "");
	check("nothing there", AT(1), 2 * K16, 8, 2, "--");

	a = AT(2), whole(a, 200 * K16);					/* more than a64run asks for at once */
	static char want[151];
	for (int i = 0; i < 150; i++) {
		want[i] = i % 3 ? 'o' : i & 1 ? 'i' : 'v';
		if (i % 3 == 0)
			touch(a + (uint64_t)i * K16 + K4 * (uint64_t)(i & 3), !(i & 1));
	}
	check("150 blocks", a, 150 * K16, 512, 150, want);

	a = AT(3), whole(a, K16);					/* the numbers end with the block, and nothing is behind it */
	uint64_t count = 2;
	uint32_t kr = query(AT(0), 2 * K16, a + K16 - 8, &count);
	int ok = !kr && count == 2 && *(volatile uint32_t *)(a + K16 - 4) == 0x10d;
	out(ok ? "numbers that end with their block ok\n" : "numbers that end with their block BAD\n"), bad += !ok;
	refused("one number too many", AT(0), 2 * K16, a + K16 - 4, 2, 14);
	refused("an end past the last address", AT(0), ~0ull - 100, a, 2, 4);
	out(bad ? "PQ FAIL\n" : "PQ PASS\n");
	leave(!!bad);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
