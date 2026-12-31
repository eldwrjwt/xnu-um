/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * unmap WORD FILE...: signed files of one form (dfile.c, TAG 2 to 9) come and go while other threads run. Started by gonel, whose code stays.
 * first: each file is mapped, called and unmapped once.
 * loopN: one thread maps the files in turn, N times in all, runs each and hands it on; another one runs it again and unmaps it; a third stays in this program's own
 * code, so that a64run has to call it out before it may give a file's code back, and does that on its way out; the first thread forks all the time. A child is alone: it
 * runs every file that is there, then maps, runs and unmaps two itself. onlyN: the same without a fork.
 * Each file gives a number of its own, so that code of another file, or none, is seen. */
#include "sv.h"
#define NT 3
#define STACK 0x20000
#define SLOTS 4
#define FILES 8
struct thr { uint64_t self, tsd[16]; void (*fn)(void); uint32_t done; };
static struct thr thr[NT];
static _Alignas(16) char stacks[NT][STACK];
static struct { uint64_t fd, len, text; } g_f[FILES];
enum { EMPTY, FULL, GOING };
static struct { uint32_t state; int file; uint64_t at; } g_s[SLOTS];
static uint32_t g_files, g_times, g_stop, g_over, g_right, g_again;
static int bad;
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
#define BAD() __atomic_store_n(&bad, 1, __ATOMIC_RELEASE)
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
	t->fn();
	SET(t->done, 1);
	SYS(516, 1, &t->done, 0, 0, 0, 0);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static void begin(int i, void (*fn)(void))
{
	thr[i] = (struct thr){ .self = (uint64_t)&thr[i], .fn = fn };
	if (SYS(360, fn, 0, stacks[i] + STACK, &thr[i], 0x01000000, 0).err)
		out("no thread BAD\n"), leave(98);
}
static int open_lib(uint32_t i, const char *path)	/* as dyld: signature first, then the code */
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
static uint64_t map(int i)
{
	struct ret r = SYS(197, 0, g_f[i].len, 5, 2, g_f[i].fd, 0);
	if (r.err)
		out("map BAD\n"), leave(1);
	return r.v;
}
static int run(int i, uint64_t at) { return ((uint64_t (*)(uint64_t))(at + g_f[i].text))(3) == (uint64_t)i + 2; }
static void unmap(int i, uint64_t at)
{
	if (SYS(73, at, g_f[i].len, 0, 0, 0, 0).err)
		out("unmap BAD\n"), BAD();
}
static void until(uint32_t *state, uint32_t want)
{
	for (uint32_t v; (v = GET(*state)) != want;)
		SYS(515, 1, state, v, 0, 0, 0);
}
static void now(uint32_t *state, uint32_t v) { SET(*state, v); SYS(516, 1, state, 0, 0, 0, 0); }
static void opens(void)
{
	for (uint32_t k = 0; k < g_times; k++) {
		const uint32_t s = k % SLOTS;
		until(&g_s[s].state, EMPTY);
		const int i = (int)(k % g_files);
		const uint64_t at = map(i);
		if (run(i, at))
			g_right++;
		else
			out("a new file runs other code BAD\n"), BAD();
		g_s[s].file = i, g_s[s].at = at;
		now(&g_s[s].state, FULL);
	}
}
static void closes(void)
{
	for (uint32_t k = 0; k < g_times; k++) {
		const uint32_t s = k % SLOTS;
		until(&g_s[s].state, FULL);
		if (run(g_s[s].file, g_s[s].at))
			g_again++;
		else
			out("a file runs other code before it goes BAD\n"), BAD();
		SET(g_s[s].state, GOING);	/* a child does not touch it any more */
		unmap(g_s[s].file, g_s[s].at);
		now(&g_s[s].state, EMPTY);
	}
	SET(g_over, 1);
}
static void own(void) { for (volatile uint64_t n = 0; !GET(g_stop); n++) ; }
static uint64_t ticks(void) { uint64_t t; __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); return t; }
static uint64_t second(void) { uint64_t t; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(t)); return t; }
static void once(int i)
{
	const uint64_t at = map(i);
	if (!run(i, at))
		out("a file runs other code BAD\n"), BAD();
	unmap(i, at);
}
static int one_fork(uint32_t k)
{
	const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v;
	struct ret f = SYS(2, 0, 0, 0, 0, 0, 0), w;
	if (f.err)
		out("fork BAD\n"), leave(1);
	if (SYS(20, 0, 0, 0, 0, 0, 0).v != me) {	/* the child: no other thread is left */
		bad = 0;
		for (int s = 0; s < SLOTS; s++)
			if (GET(g_s[s].state) == FULL && !run(g_s[s].file, g_s[s].at))
				out("a child runs other code BAD\n"), bad = 1;
		once((int)(k % g_files));
		once((int)((k + 1) % g_files));
		leave(bad != 0);
	}
	int status = -1;
	const uint64_t end = ticks() + 60 * second();
	do w = SYS(7, f.v, &status, 1, 0, 0, 0); while (!w.err && !w.v && ticks() < end);
	if (w.err || w.v != f.v) {
		number(w.err ? "wait BAD" : "a child hangs BAD", k);
		SYS(37, f.v, 9, 1, 0, 0, 0);
		return 0;
	}
	if (status)
		number("a child failed BAD", (uint64_t)(uint32_t)status);
	return !status;
}
void start(uint64_t at, uint64_t size, const uint64_t *sp) __asm__("_main");
void start(uint64_t at, uint64_t size, const uint64_t *sp)
{
	(void)at, (void)size;
	const char *const word = sp[1] > 1 ? (const char *)sp[3] : "";
	const int forks = starts(word, "loop");
	rd = (struct regdata){ .version = sizeof rd, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
	if (SYS(366, thread_start, 0, sizeof(struct thr), &rd, sizeof rd, 0).err)
		out("bsdthread_register BAD\n"), leave(1);
	for (uint64_t i = 2; i < sp[1] && g_files < FILES; i++, g_files++)	/* sp[1]: how many words, the program's name included; they begin at sp[2] */
		if (!open_lib(g_files, (const char *)sp[2 + i]))
			out("a file BAD\n"), leave(1);
	if (g_files < 2)
		out("two files or more are needed BAD\n"), leave(2);
	if (!forks && !starts(word, "only")) {
		for (uint32_t i = 0; i < g_files; i++)
			once((int)i);
		out(bad ? "UNMAP FAIL\n" : "UNMAP PASS\n");
		leave(bad != 0);
	}
	for (const char *s = word + 4; *s >= '0' && *s <= '9'; s++)
		g_times = g_times * 10 + (uint32_t)(*s - '0');
	begin(0, opens), begin(1, closes), begin(2, own);
	uint32_t children = 0, good = 0;
	while (!GET(g_over))
		if (forks)
			good += (uint32_t)one_fork(children++);
	SET(g_stop, 1);
	for (int i = 0; i < NT; i++)
		until(&thr[i].done, 1);
	number("opened and right", g_right);
	number("right again before it went", g_again);
	number("children", children);
	number("children right", good);
	if (!g_times || g_right != g_times || g_again != g_times || good != children || (forks && children < 5))
		BAD();
	out(bad ? "UNMAP FAIL\n" : "UNMAP PASS\n");
	leave(bad != 0);
}
