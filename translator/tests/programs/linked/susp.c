/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A program suspends its own threads and reads their registers with Mach messages, as a garbage collector does. Also the fault address of an access
 * that crosses into a bad page. Takes the place of the dynamic linker, as reg.c. No Apple code. Last line SUSP PASS. */
#include "sv.h"
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

/* ---- the messages, as MIG's callers send them ---- */
static uint32_t ask(uint32_t *m, uint32_t id, uint32_t port, uint32_t size, uint32_t room)	/* the answer's result, or 1000 + what is wrong with it */
{
	m[0] = 0x1513, m[1] = size, m[2] = port, m[3] = 0x707, m[4] = 0, m[5] = id;
	struct ret r = SYS8(-47, m, 3, 0x1513 | (uint64_t)size << 32, port | 0x707ull << 32, (uint64_t)id << 32, 0x707ull << 32, room, 0);
	return r.v ? 1001 : m[5] != id + 100 ? 1002 : m[2] || m[3] != 0x707 ? 1003 : m[8] ? (m[1] == 36 ? m[8] : 1004) : 0;
}
static uint32_t suspend(uint32_t port) { uint32_t m[11]; return ask(m, 3605, port, 24, sizeof m); }
static uint32_t resume(uint32_t port) { uint32_t m[11]; return ask(m, 3606, port, 24, sizeof m); }
struct state { uint32_t m[10], s[160]; };
static uint32_t state(uint32_t port, struct state *st, uint32_t form, uint32_t n, uint32_t want)
{
	st->m[8] = form, st->m[9] = n;
	uint32_t e = ask(st->m, 3603, port, 40, sizeof *st);
	return e ? e : st->m[9] != want || st->m[1] != 40 + 4 * want ? 1005 : 0;
}
static uint64_t word(const uint32_t *s, int i) { return s[2 * i] | (uint64_t)s[2 * i + 1] << 32; }

/* ---- threads ---- */
#define N 6
static struct thr { uint64_t self, tsd[16], id; uint32_t port, on, done; uint64_t count, wrong; } thr[N];
static _Alignas(16) char stack[N][0x10000];
static uint32_t enough;
static uint64_t pipe_in, pipe_out;
void spin(uint64_t *count, uint32_t *stop);
extern char spin_end[];
/* counts in x20 and in memory; x19, d9 and q17 have known values */
__asm__(".globl _spin, _spin_end\n.p2align 2\n_spin:\n\tstp x19, x20, [sp, #-32]!\n\tstr d9, [sp, #16]\n\tmov x19, #0x5a5a\n\tmovk x19, #0x1234, lsl #48\n\tmov x20, #0\n"
	"\tfmov d9, x19\n\tdup v17.2d, x19\n1:\tadd x20, x20, #1\n\tstr x20, [x0]\n\tldr w2, [x1]\n\tcbz w2, 1b\n"
	"_spin_end:\n\tldr d9, [sp, #16]\n\tldp x19, x20, [sp], #32\n\tret\n");
void block(uint64_t fd, char *b, uint32_t *on);
extern char block_end[];
__asm__(".globl _block, _block_end\n.p2align 2\n_block:\n\tmov w9, #1\n\tstlr w9, [x2]\n\tmov x2, #1\n\tmov x16, #3\n\tmov x11, #0x77\n\tsvc #0x80\n_block_end:\n\tret\n");

static uint64_t mix(uint64_t v) { v ^= v >> 29; v *= 0xbf58476d1ce4e5b9ull; return v ^ v >> 32; }
static void busy(struct thr *t)		/* memory calls, messages about memory, signals, and a sum that must stay right */
{
	uint64_t a = t->id, b = t->id;
	uint32_t n = 0;
	while (!GET(enough)) {
		for (int i = 0; i < 50; i++)
			a = mix(a + 1);
		for (volatile int i = 0; i < 50; i++)
			b = mix(b + 1);
		t->wrong += a != b;
		struct ret r = SYS(197, 0, 0x8000, 3, 0x1002, -1, 0);
		if (r.err) {
			t->wrong++;
		} else {
			*(volatile uint64_t *)r.v = a;
			t->wrong += *(volatile uint64_t *)r.v != b || SYS(73, r.v, 0x8000, 0, 0, 0, 0).err;
		}
		if (++n % 8 == 0)
			t->wrong += SYS(20, 0, 0, 0, 0, 0, 0).err;
		t->count++;
	}
}
__attribute__((noreturn, used)) static void entry(struct thr *t, uint64_t port)
{
	SET(t->port, (uint32_t)port);
	if (t->id == 0) {
		SET(t->on, 1);
		spin(&t->count, &t->done);
	} else if (t->id == 1) {
		char b[1];
		block(pipe_in, b, &t->on);
		SET(t->done, b[0] == 'x' ? 1 : 2);
	} else if (t->id == 2) {		/* stops itself */
		SET(t->on, 1);
		t->wrong = suspend((uint32_t)port);
		SET(t->done, 1);
	} else {
		SET(t->on, 1);
		busy(t);
		SET(t->done, 1);
	}
	SET(t->on, 2);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static void start(int i)
{
	thr[i].self = (uint64_t)&thr[i], thr[i].id = (uint64_t)i;
	check("thread", !SYS(360, entry, 0, stack[i] + sizeof stack[i], &thr[i], 0x01000000, 0).err);
	while (!GET(thr[i].on))
		;
}
static void nap(void) { for (volatile uint32_t i = 0; i < 3000000; i++) ; }

/* ---- signals ---- */
void tramp(void);
__asm__(".globl _tramp\n.p2align 2\n_tramp:\n\tmov x19, x4\n\tmov x20, x5\n\tmov x9, x0\n\tmov w0, w2\n\tmov x1, x3\n\tmov x2, x4\n\tblr x9\n"
	"\tmov x0, x19\n\tmov w1, #0x1e\n\tmov x2, x20\n\tmov x16, #184\n\tsvc #0x80\n\tbrk #1\n");
static int handler(int sig, void (*fn)(int, uint64_t *, uint64_t *))
{
	struct { uint64_t handler, tramp; uint32_t mask, flags; } a = { (uint64_t)fn, (uint64_t)tramp, 0, 0x42 };
	return !SYS(46, sig, &a, 0, 0, 0, 0).err;
}
static uint64_t far, si;
static uint32_t came;
static void on_fault(int s, uint64_t *info, uint64_t *uc)	/* leaves the access out */
{
	(void)s;
	si = info[3], far = ((uint64_t *)uc[6])[0];
	((uint64_t *)uc[6])[2 + 32] += 4;
}
static void on_usr1(int s, uint64_t *info, uint64_t *uc) { (void)s, (void)info, (void)uc; __atomic_fetch_add(&came, 1, __ATOMIC_RELAXED); }

static void crossing(void)
{
	struct ret r = SYS(197, 0, 0x8000, 3, 0x1002, -1, 0);
	uint64_t edge = r.v + 0x4000, v = 0;
	check("pages", !r.err && !SYS(74, edge, 0x4000, 0, 0, 0, 0).err && handler(11, on_fault) && handler(10, on_fault));
#define TRY(name, code, at, want) far = 0; __asm__ volatile(code : "+r"(v) : "r"(at) : "memory", "x9", "v0", "v1"); check("fault address: " name, far == (want) && si == (want))
	TRY("load inside", "ldr %w0, [%1]", edge + 8, edge + 8);
	TRY("2 bytes, 1 before", "ldrh %w0, [%1]", edge - 1, edge);
	TRY("4 bytes, 3 before", "ldr %w0, [%1]", edge - 3, edge);
	TRY("8 bytes, 1 before", "ldr %0, [%1]", edge - 1, edge);
	TRY("16 bytes, 6 before", "ldr q0, [%1]", edge - 6, edge);
	TRY("8 bytes stored, 4 before", "str %0, [%1]", edge - 4, edge);
	TRY("16 bytes stored, 15 before", "str q0, [%1]", edge - 15, edge);
	TRY("pair, second one bad", "ldp %0, x9, [%1]", edge - 8, edge);
	SYS(73, r.v, 0x8000, 0, 0, 0, 0);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	(void)sp;
	static struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } d;
	static struct state st;
	const uint32_t *s = st.s;
	uint64_t pid = SYS(20, 0, 0, 0, 0, 0, 0).v;
	crossing();
	d.version = sizeof d, d.tsd = offsetof(struct thr, tsd);
	check("register", !SYS(366, entry, 0, sizeof(struct thr), &d, sizeof d, 0).err && handler(30, on_usr1));

	/* a thread in a loop without calls */
	start(0);
	uint32_t p = thr[0].port;
	check("suspend", suspend(p) == 0);
	uint64_t c = GET(thr[0].count);
	nap();
	check("it stands", c == GET(thr[0].count));
	check("registers", state(p, &st, 6, 68, 68) == 0);
	uint64_t pc = word(s, 32), n = word(s, 20);
	check("x19", word(s, 19) == 0x1234000000005a5aull);
	check("x20 is the count or one more", n == c || n == c + 1);
	check("x0", word(s, 0) == (uint64_t)&thr[0].count);
	check("pc in the loop", pc >= (uint64_t)spin && pc < (uint64_t)spin_end && !(pc & 3));
	check("sp in its stack", word(s, 31) > (uint64_t)stack[0] && word(s, 31) < (uint64_t)stack[1]);
	check("no signatures", s[67] == 1);
	check("registers again, with a head", state(p, &st, 1, 144, 70) == 0 && s[0] == 6 && s[1] == 68 && word(s + 2, 20) == n && word(s + 2, 32) == pc);
	check("vector registers", state(p, &st, 17, 132, 132) == 0 && word(s, 34) == 0x1234000000005a5aull && word(s, 35) == word(s, 34) && word(s, 18) == word(s, 34) && !word(s, 19));
	check("fault state", state(p, &st, 7, 4, 4) == 0);
	check("too little room", state(p, &st, 6, 67, 68) == 4);
	check("suspend twice", suspend(p) == 0 && resume(p) == 0);
	nap();
	check("still stands", c == GET(thr[0].count) || n == GET(thr[0].count));
	c = GET(thr[0].count);
	check("resume", resume(p) == 0);
	while (GET(thr[0].count) <= c + 100)
		;
	check("runs again", 1);
	check("registers of a running thread", state(p, &st, 6, 68, 68) == 0 && word(s, 19) == 0x1234000000005a5aull && word(s, 20) > c);
	c = GET(thr[0].count);
	while (GET(thr[0].count) <= c + 100)
		;
	check("goes on by itself", 1);
	SET(thr[0].done, 1);

	/* one that waits in the kernel */
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x16 __asm__("x16") = 42;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
	pipe_in = x0, pipe_out = x1;
	start(1);
	p = thr[1].port;
	nap();
	check("waiting: suspend", suspend(p) == 0);
	check("waiting: registers", state(p, &st, 6, 68, 68) == 0 && word(s, 32) == (uint64_t)block_end && word(s, 0) == pipe_in && word(s, 11) == 0x77 && word(s, 16) == 3);
	SYS(4, pipe_out, "x", 1, 0, 0, 0);
	nap();
	check("waiting: does not come back", !GET(thr[1].done));
	check("waiting: resume", resume(p) == 0);
	while (!GET(thr[1].done))
		;
	check("waiting: has its byte", thr[1].done == 1);

	/* one that stops itself */
	start(2);
	p = thr[2].port;
	nap();
	check("itself: stands", !GET(thr[2].done) && state(p, &st, 6, 68, 68) == 0);
	check("itself: resume", resume(p) == 0);
	while (!GET(thr[2].done))
		;
	check("itself: answer", !thr[2].wrong);
	while (GET(thr[2].on) != 2)
		;

	/* busy ones, stopped at any place; all of them at once, as a collector does; fork beside them */
	for (int i = 3; i < N; i++)
		start(i);
	int wrong = 0, moved = 0, forks = 0;
	for (int k = 0; k < 4000; k++) {
		uint64_t at[N];
		for (int i = 3; i < N; i++)
			wrong += suspend(thr[i].port) != 0;
		for (int i = 3; i < N; i++) {
			at[i] = GET(thr[i].count);
			wrong += state(thr[i].port, &st, 6, 68, 68) != 0;
			uint64_t q = word(s, 31);
			wrong += q <= (uint64_t)stack[i] || q > (uint64_t)stack[i] + sizeof stack[i];
		}
		if (k % 16 == 0)
			SYS(37, pid, 30, 1, 0, 0, 0);
		struct ret r = SYS(197, 0, 0x4000, 3, 0x1002, -1, 0);	/* needs what a stopped thread could hold */
		wrong += r.err || SYS(73, r.v, 0x4000, 0, 0, 0, 0).err;
		for (int i = 3; i < N; i++) {
			moved += at[i] != GET(thr[i].count);
			wrong += resume(thr[i].port) != 0;
		}
		if (k % 400 == 0) {
			register uint64_t f0 __asm__("x0") = 0, f1 __asm__("x1") = 0, f16 __asm__("x16") = 2;
			__asm__ volatile("svc #0x80" : "+r"(f0), "+r"(f1) : "r"(f16) : "memory", "cc");
			if (f1)
				leave(state(thr[3].port, &st, 6, 68, 68) ? 5 : 6);	/* not in the child: the stand-in or XNU says no */
			int how = 0;
			SYS(7, f0, &how, 0, 0, 0, 0);
			forks += how == 5 << 8;
		}
	}
	check("busy: every message answered", !wrong);
	check("busy: nobody moved while stopped", !moved);
	check("busy: children of fork", forks == 10);
	check("busy: signals", GET(came) > 0);
	SET(enough, 1);
	for (int i = 3; i < N; i++)
		while (!GET(thr[i].done))
			;
	for (int i = 3; i < N; i++)
		wrong += thr[i].wrong != 0 || !thr[i].count;
	check("busy: sums right, all came to their end", !wrong);
	out(bad ? "SUSP FAIL\n" : "SUSP PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
