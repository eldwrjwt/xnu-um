/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * drop FILE1 FILE2 [fork|first|forkbusy[N]|swapbusy[N]]: code from a signed file is replaced while threads run in it. Started by gonel, whose code stays.
 * 1. Four threads loop without end in FILE1's code; FILE2 is mapped over it, and all four come back. The caller itself gets the new code at once.
 * first: each file is mapped once and only its first function called, so that a run without it has more to tell about the same page: a second unit.
 * forkbusy: four threads call the code all the time, a file takes the other's place, and the program forks at once; N or 40 times (swapbusy: all the same, but no fork). Every other time the threads
 * wait at a gate during the change, so that all four ask for the new code while it forks. The child is alone: it calls the code, changes the file, calls again.
 * onlyforkbusy: forks, no change (but the child makes one). heldbusy: as swapbusy, but nobody waits for the threads to be at the gate, they get 20 ms: a64run's test build keeps one or two at the door. fillbusy (a third
 * file, FILE3, after the word): as swapbusy, and 8,000 blocks of FILE3 are translated anew at every change, so that the code cache is emptied several times.
 * manybusy: as openbusy, for dlarge.c's files, and each time 500 calls to one of its functions from code that is in no file.
 * openbusy: FILE1 is mapped, called and unmapped again and again, never changed; three threads stay in this program's own code, one waits in the kernel.
 * 2. Four threads call the code all the time while the files change places. Who has seen the change before the call gets the new code. */
#include "sv.h"
#define NT 4
#define STACK 0x20000
struct thr { uint64_t self, tsd[16]; void (*fn)(int); int id; uint32_t done; };
static struct thr thr[NT];
static _Alignas(16) char stacks[NT][STACK];
static uint64_t g_at, g_calls[NT];
static uint32_t g_gate, g_waiting;
static uint32_t g_in, g_stop, g_gen;	/* odd: FILE1 is there */
static int bad;
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static void number(const char *n, uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do b[--i] = (char)('0' + v % 10); while (v /= 10);
	out(n), out(" "), out(b + i), out("\n");
}
__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port)
{
	t->fn(t->id);
	SET(t->done, 1);
	SYS(516, 1, &t->done, 0, 0, 0, 0);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static void begin(int i, void (*fn)(int))
{
	thr[i] = (struct thr){ .self = (uint64_t)&thr[i], .fn = fn, .id = i };
	if (SYS(360, fn, 0, stacks[i] + STACK, &thr[i], 0x01000000, 0).err) {
		out("no thread BAD\n");
		leave(98);
	}
}
static void join(int i)
{
	while (!GET(thr[i].done))
		SYS(515, 1, &thr[i].done, 0, 0, 0, 0);
}
static uint64_t call(int which, uint64_t n) { return ((uint64_t (*)(uint64_t))(g_at + 4ull * (uint64_t)which))(n); }

static struct { uint64_t fd, len, text; } g_f[3];
static int open_lib(int i, const char *path)	/* as dyld: signature first, then the code */
{
	struct { int64_t start; uint64_t blob, size; } s = { 0, 0, 0 };
	struct ret f = SYS(5, path, 0, 0, 0, 0, 0);
	struct ret r = SYS(197, 0, 0x4000, 1, 2, f.v, 0);
	if (f.err || r.err)
		return 0;
	const uint32_t *h = (const uint32_t *)r.v, *c = h + 8;
	for (uint32_t k = 0; k < h[4]; k++, c = (const uint32_t *)((const char *)c + c[1])) {
		if (c[0] == 0x1d)
			s.blob = c[2], s.size = c[3];
		if (c[0] == 0x19 && !g_f[i].len)
			g_f[i].len = ((const uint64_t *)c)[6], g_f[i].text = c[18 + 12];
	}
	g_f[i].fd = f.v;
	return s.size && g_f[i].text && !SYS(92, f.v, 97, &s, 0, 0, 0).err;
}
static void swap(int i)		/* only the mapping */
{
	const uint64_t base = g_at - g_f[0].text;
	struct ret r = SYS(197, base, g_f[i].len, 5, 0x12, g_f[i].fd, 0);
	if (r.err || r.v != base) {
		out("map BAD\n");
		leave(1);
	}
}
static void put(int i)		/* FILE1 or FILE2 now, in one step; the caller must see it at once */
{
	const uint64_t base = g_at - g_f[0].text;
	struct ret r = SYS(197, base, g_f[i].len, 5, 0x12, g_f[i].fd, 0);
	if (r.err || r.v != base || call(0, 3) != (uint64_t)i + 1) {
		out(r.err ? "map BAD\n" : "the caller runs old code BAD\n");
		bad++;
	}
}
static void spins(int id)
{
	__atomic_add_fetch(&g_in, 1, __ATOMIC_ACQ_REL);
	SYS(516, 1, &g_in, 0, 0, 0, 0);	/* the caller may wait without a time limit: our Linux host has none */
	call(1 + id % 3, 0);
}
static void calls(int id)
{
	uint64_t n = 0;
	for (; !GET(g_stop); n++) {
		if (GET(g_gate)) {
			__atomic_add_fetch(&g_waiting, 1, __ATOMIC_ACQ_REL);
			while (GET(g_gate))
				;
			__atomic_sub_fetch(&g_waiting, 1, __ATOMIC_ACQ_REL);
		}
		const uint32_t before = GET(g_gen);
		const uint64_t got = call(0, 40 + n % 7), want = before & 1 ? 1 : 2;
		const uint32_t after = GET(g_gen);
		if ((got != 1 && got != 2) || (before == after && !(before & 0x80000000u) && got != want)) {
			__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
			out("a thread runs old code BAD\n");
			return;
		}
	}
	g_calls[id] = n;
}
static void rounds(void)
{
	for (int k = 0; k < 40; k++) {
		put(0);
		g_in = 0;
		for (int i = 0; i < NT; i++)
			begin(i, spins);
		for (uint32_t v; (v = GET(g_in)) != NT;)
			SYS(515, 1, &g_in, v, 100, 0, 0);
		for (volatile int w = 0; w < 1000 * (k % 5) + 200; w++)
			;
		put(1);
		for (int i = 0; i < NT; i++)
			join(i);
	}
	out("all threads came back, 40 times\n");
	g_stop = 0, g_gen = 2;
	for (int i = 0; i < NT; i++)
		begin(i, calls);
	for (uint32_t k = 3; k < 103; k++) {
		SET(g_gen, (k - 1) | 0x80000000u);	/* it changes now: either is right */
		put(k & 1 ? 0 : 1);
		SET(g_gen, k);
		for (volatile int w = 0; w < 3000; w++)
			;
	}
	SET(g_stop, 1);
	uint64_t n = 0;
	for (int i = 0; i < NT; i++) {
		join(i);
		n += g_calls[i];
	}
	if (n < 100) {
		number("too few calls BAD", n);
		bad++;
	}
	out("100 changes under calls\n");
}
static uint32_t digits(const char *s)
{
	uint32_t n = 0;
	while (*s >= '0' && *s <= '9')
		n = n * 10 + (uint32_t)(*s++ - '0');
	return n ? n : 40;
}
static void own(int id)
{
	uint64_t n = 0;
	while (!GET(g_stop))
		if (id)
			n++;
		else	/* this one waits in the kernel all the time */
			SYS(515, 1, &g_stop, 0, 0, 0, 0);
	g_calls[id] = n;
}
static void openbusy(uint32_t times, int many)
{
	uint64_t right = 0;
	SYS(73, g_at - g_f[0].text, g_f[0].len, 0, 0, 0, 0);
	for (int i = 0; i < NT; i++)
		begin(i, own);
	for (uint32_t k = 0; k < times; k++) {
		struct ret r = SYS(197, 0, g_f[0].len, 5, 2, g_f[0].fd, 0);
		if (r.err)
			out("map BAD\n"), leave(1);
		g_at = r.v + g_f[0].text;
		right += call(0, 3) == 1;
		if (many && call(3, 0) != 7)	/* code that no file has: its links to a function of the file stay behind each time */
			out("the many calls BAD\n"), bad = 1;
		for (volatile int w = 0; w < 100000; w++)
			;
		right -= SYS(73, r.v, g_f[0].len, 0, 0, 0, 0).err != 0;
	}
	SET(g_stop, 1);
	SYS(516, 1, &g_stop, 0, 0, 0, 0);
	for (int i = 0; i < NT; i++)
		join(i);
	number("openings right", right);
	if (right != times)
		bad = 1;
}
static uint64_t ticks(void) { uint64_t t; __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); return t; }
static uint64_t second(void) { uint64_t t; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(t)); return t; }
static void forkbusy(int forks, uint32_t FORKS, int change, int gates, uint64_t big)
{
	const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v;
	uint64_t right = 0, n = 0;
	put(1);
	g_stop = 0, g_gen = 2;
	for (int i = 0; i < NT; i++)
		begin(i, calls);
	for (uint32_t k = 3; k < 3 + FORKS; k++) {
		const int now = !change ? 1 : k & 1 ? 0 : 1, gate = gates && (k >> 1 & 1);
		if (gate) {
			while (gates == 1 && GET(g_waiting))	/* the last ones leave the gate before it closes again */
				;
			SET(g_gate, 1);
			const uint64_t end = ticks() + second() / 50;
			while (gates == 1 ? GET(g_waiting) != NT && !GET(bad) : ticks() < end)
				;
		}
		if (change) {
			SET(g_gen, (k - 1) | 0x80000000u);
			swap(now);
			SET(g_gen, k);
		}
		SET(g_gate, 0);
		if (big) {
			struct ret b = SYS(197, big, g_f[2].len, 5, 0x12, g_f[2].fd, 0);
			if (b.err || ((uint64_t (*)(uint64_t))(big + g_f[2].text))(k) != k + 8000)
				out("the large file BAD\n"), __atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
		}
		if (!forks) {
			right++;
			for (volatile int w = 0; w < 100000; w++)
				;
			if (call(0, 3) != (uint64_t)now + 1)
				out("the caller runs old code BAD\n"), __atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
			continue;
		}
		struct ret f = SYS(2, 0, 0, 0, 0, 0, 0);
		if (f.err)
			out("fork BAD\n"), leave(1);
		if (SYS(20, 0, 0, 0, 0, 0, 0).v != me) {	/* the child: no other thread is left */
			bad = 0;
			if (call(0, 5) != (uint64_t)now + 1)
				out("a child runs old code BAD\n"), bad = 1;
			put(!now);
			if (call(0, 6) != (uint64_t)!now + 1)
				out("a child runs old code after its own change BAD\n"), bad = 1;
			leave(bad != 0);
		}
		int status = -1;
		const uint64_t end = ticks() + 20 * second();
		struct ret w;
		do w = SYS(7, f.v, &status, 1, 0, 0, 0); while (!w.err && !w.v && ticks() < end);
		if (w.err || w.v != f.v) {
			number(w.err ? "wait BAD" : "a child hangs BAD", k);
			SYS(37, f.v, 9, 1, 0, 0, 0);
			__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
			break;
		}
		if (status) {
			number("a child failed BAD", (uint64_t)(uint32_t)status);
			__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
		} else
			right++;
		if (call(0, 3) != (uint64_t)now + 1)
			out("the caller runs old code BAD\n"), __atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
	}
	SET(g_gate, 0);
	SET(g_stop, 1);
	for (int i = 0; i < NT; i++) {
		join(i);
		n += g_calls[i];
	}
	number("children right", right);
	number("calls by the threads", n);
	if (right != FORKS || n < 100)
		__atomic_add_fetch(&bad, 1, __ATOMIC_ACQ_REL);
}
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
	if (sp[1] > 3 && starts((const char *)sp[5], "first")) {
		put(0);
		put(1);
		out(bad ? "DROP FAIL\n" : "DROP PASS\n");
		leave(bad != 0);
	}
	static const struct { const char *name; int n, forks, change, gates, big; } how[] = {
		{ "forkbusy", 8, 1, 1, 1, 0 }, { "swapbusy", 8, 0, 1, 1, 0 }, { "onlyforkbusy", 12, 1, 0, 1, 0 }, { "heldbusy", 8, 0, 1, 2, 0 }, { "fillbusy", 8, 0, 1, 1, 1 },
	};
	const char *const word = sp[1] > 3 ? (const char *)sp[5] : "";
	if (starts(word, "openbusy") || starts(word, "manybusy")) {
		openbusy(digits(word + 8), word[0] == 'm');
		out(bad ? "DROP FAIL\n" : "DROP PASS\n");
		leave(bad != 0);
	}
	for (unsigned i = 0; i < sizeof how / sizeof *how; i++) {
		if (!starts(word, how[i].name))
			continue;
		uint64_t big = 0;
		if (how[i].big) {
			struct ret b = { 0, 1 };
			if (sp[1] < 5 || !open_lib(2, (const char *)sp[6]) || (b = SYS(197, 0, g_f[2].len, 5, 2, g_f[2].fd, 0)).err)
				out("the large file BAD\n"), leave(1);
			big = b.v;
		}
		forkbusy(how[i].forks, digits(word + how[i].n), how[i].change, how[i].gates, big);
		out(bad ? "DROP FAIL\n" : "DROP PASS\n");
		leave(bad != 0);
	}
	rounds();
	if (sp[1] > 3 && starts((const char *)sp[5], "fork")) {
		struct ret f = SYS(2, 0, 0, 0, 0, 0, 0);
		if (f.err)
			out("fork BAD\n"), leave(1);
		rounds();
		SYS(7, -1, 0, 0, 0, 0, 0);
	}
	out(bad ? "DROP FAIL\n" : "DROP PASS\n");
	leave(bad != 0);
}
