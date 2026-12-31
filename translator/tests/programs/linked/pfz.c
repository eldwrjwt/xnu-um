/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The three functions behind the start string "pfz=": put into and take from a queue, set the upper bits of TPIDR_EL0.
 * Takes the place of the dynamic linker, as reg.c. No Apple code. run: last line PFZ PASS; null: a queue at address 8, must end by SIGSEGV. */
#include "sv.h"
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

struct node { uint64_t from, number; struct node *next; };
static _Alignas(16) struct { struct node *first, *last; uint32_t lock, after; } q;
static uint64_t base;

/* plain blr; also looks whether a register that a function must keep and the stack pointer are as before */
static uint64_t call(uint64_t at, uint64_t a, uint64_t b, uint64_t c)
{
	register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
	__asm__ volatile("blr %3" : "+r"(x0), "+r"(x1), "+r"(x2) : "r"(at) : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
		"x16", "x17", "x30", "cc", "memory");
	return x0;
}
static void put(struct node *n) { call(base, (uint64_t)&q, (uint64_t)n, offsetof(struct node, next)); }
static struct node *take(void) { return (struct node *)call(base + 4, (uint64_t)&q, offsetof(struct node, next), 0); }

#define THREADS 4
#define EACH 20000
static struct node nodes[THREADS][EACH];
static struct thr { uint64_t self, tsd[16], id, last[THREADS], got, wrong; uint32_t state; } thr[THREADS + 1];	/* the last one only sends a signal */
static _Alignas(16) char stack[THREADS + 1][0x8000];
static uint32_t go, waiting, used;
static uint64_t pid;
static void block(void) { uint32_t m = 1u << 29; SYS(329, 1, &m, 0, 0, 0, 0); }	/* signal 30, this thread */
static void unblock(void) { uint32_t m = 1u << 29; SYS(329, 2, &m, 0, 0, 0, 0); }

/* Puts its own ones in and takes one after each. What it gets from one thread must come in that thread's order. */
static void work(struct thr *t)
{
	for (uint64_t i = 0; i < EACH; i++) {
		struct node *n = &nodes[t->id][i];
		n->from = t->id, n->number = i + 1, n->next = (struct node *)77;
		put(n);
		if ((n = take())) {
			t->wrong += n->next != 0 || n->from > THREADS || (n->from < THREADS && n->number <= t->last[n->from]);
			if (n->from < THREADS)
				t->last[n->from] = n->number;
			t->got++;
		}
		if (!t->id && i % 16 == 0)
			SYS(37, pid, 30, 1, 0, 0, 0);
	}
}
__attribute__((noreturn, used)) static void entry(struct thr *t, uint64_t port)
{
	if (t->id == THREADS) {		/* with signal 30 blocked: the first thread is to get it */
		while (!GET(waiting))
			;
		for (volatile uint32_t i = 0; i < 3000000; i++)
			;
		SYS(37, pid, 30, 1, 0, 0, 0);
		SYS(361, 0, 0, port, 0, 0, 0);
		leave(98);
	}
	while (!GET(go))
		;
	work(t);
	while (!GET(used))	/* the first thread sends its first signal at its own pace; it comes to one of these threads */
		;
	block();
	SET(t->state, 1);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}

/* ---- signals: tramp gives the handler what the kernel gives: number, siginfo, context ---- */
void tramp(void);
__asm__(".globl _tramp\n.p2align 2\n_tramp:\n\tmov x19, x4\n\tmov x20, x5\n\tmov x9, x0\n\tmov w0, w2\n\tmov x1, x3\n\tmov x2, x4\n\tblr x9\n"
	"\tmov x0, x19\n\tmov w1, #0x1e\n\tmov x2, x20\n\tmov x16, #184\n\tsvc #0x80\n\tbrk #1\n");
static int handler(int sig, void (*fn)(int, uint64_t *, uint64_t *))
{
	struct { uint64_t handler, tramp; uint32_t mask, flags; } a = { (uint64_t)fn, (uint64_t)tramp, 0, 0x40 };
	return !SYS(46, sig, &a, 0, 0, 0, 0).err;
}
#define MORE 4096
static struct node more[MORE];
static uint32_t taken;
static void on_usr1(int s, uint64_t *info, uint64_t *uc)	/* uses the queue that the interrupted code is just using */
{
	(void)s, (void)info, (void)uc;
	uint32_t i = __atomic_fetch_add(&used, 1, __ATOMIC_RELAXED);
	if (i < MORE) {
		more[i].from = THREADS;
		put(&more[i]);
		if (take())
			__atomic_fetch_add(&taken, 1, __ATOMIC_RELAXED);
	}
}
static uint64_t far, pc, lr, si;
static uint32_t esr;
static void on_fault(int s, uint64_t *info, uint64_t *uc)	/* notes what the kernel tells and goes back to the caller */
{
	(void)s;
	uint64_t *mc = (uint64_t *)uc[6];
	si = info[3], far = mc[0], esr = (uint32_t)mc[1], lr = mc[2 + 30], pc = mc[2 + 32];
	mc[2 + 32] = lr;
}
static uint64_t page;
static uint32_t mended, freed;
static void on_mend(int s, uint64_t *info, uint64_t *uc)	/* makes the page usable; the access is then made again */
{
	(void)s, (void)uc;
	if (mended++ > 9 || info[3] >> 14 != page >> 14)
		leave(99);
	SYS(74, page, 0x4000, 3, 0, 0, 0);
}
static void rights(int r) { mended = 0; SYS(74, page, 0x4000, r, 0, 0, 0); }
static void on_free(int s, uint64_t *info, uint64_t *uc)	/* gives the lock back that nobody else would */
{
	(void)s, (void)info;
	pc = ((uint64_t *)uc[6])[2 + 32];
	freed++;
	SET(q.lock, 0);
}
static void faults(const char *name, uint64_t entry, uint64_t a, uint64_t b, uint64_t c, uint64_t at, int write)
{
	far = pc = si = 0;
	call(entry, a, b, c);
	check(name, far == at && si == at && pc == entry && lr && (esr >> 6 & 1) == (uint32_t)write && esr >> 26 == 0x24);
}

static uint64_t tpidr(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	if (sp[0] > 100)
		sp++;
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "run";
	const char **s = (const char **)&sp[sp[0] + 2];
	while (*s++)
		;		/* the environment */
	int n = 0;
	for (; *s; s++)
		if (starts(*s, "pfz=0x")) {
			n++;
			for (const char *p = *s + 6; *p; p++)
				base = base << 4 | (uint64_t)(*p <= '9' ? *p - '0' : *p - 'a' + 10);
		}
	check("one start string pfz=", n == 1 && base);
	if (starts(a, "null")) {
		call(base + 4, 8, 0, 0);
		out("not ended BAD\n");
		leave(3);
	}
	struct node m[3] = { { 0, 1, m }, { 0, 2, m }, { 0, 3, m } };
	check("empty", !take() && !q.first && !q.last && !q.lock);
	put(&m[0]);
	check("one in", q.first == m && q.last == m && !m[0].next && !q.lock);
	put(&m[1]);
	put(&m[2]);
	check("three in", q.first == m && m[0].next == &m[1] && m[1].next == &m[2] && !m[2].next && q.last == &m[2]);
	check("first out", take() == &m[0] && !m[0].next && q.first == &m[1]);
	check("second out", take() == &m[1] && !m[1].next && q.first == &m[2]);
	check("third out", take() == &m[2] && !m[2].next && !q.first && !q.last && !q.lock && !q.after);
	check("empty again", !take());
	uint64_t t = tpidr();
	call(base + 8, 0x0001000000000abcull, 0, 0);
	check("TPIDR_EL0 upper bits", tpidr() == (0x0001000000000000ull | (t & 0xfff)));
	call(base + 8, 0, 0, 0);
	check("TPIDR_EL0 back", tpidr() == (t & 0xfff));

	check("handlers", handler(30, on_usr1) && handler(11, on_fault) && handler(10, on_fault));
	faults("fault: lock", base + 4, 8, 16, 0, 24, 1);
	faults("fault: new element", base, (uint64_t)&q, 0x100, 16, 0x110, 1);
	check("queue untouched", !q.first && !q.last && !q.lock);
	q.first = (struct node *)0x1000;
	faults("fault: link of the first element", base + 4, (uint64_t)&q, 16, 0, 0x1010, 0);
	check("lock free, queue as before", !q.lock && q.first == (struct node *)0x1000 && !q.last);
	q.first = 0;

	struct ret r = SYS(197, 0, 0x4000, 3, 0x1002, -1, 0);
	page = r.v;
	check("page", !r.err && handler(11, on_mend) && handler(10, on_mend));
	struct node *g = (struct node *)page;
	rights(0);
	put(g);
	check("mended: put", mended == 1 && q.first == g && q.last == g && !g->next && !q.lock);
	rights(0);
	put(&m[0]);
	check("mended: put behind it", mended == 1 && q.first == g && g->next == m && q.last == m && !q.lock);
	rights(0);
	check("mended: take", take() == g && mended == 1 && !g->next && q.first == m && q.last == m && !q.lock);
	check("the other one", take() == m && !q.first && !q.last);
	put(g);
	put(&m[0]);
	rights(1);
	check("mended: take, page only readable", take() == g && mended == 1 && !g->next && q.first == m && q.last == m && !q.lock);
	rights(3);
	put(g);
	check("both out", take() == m && take() == g && !take() && !q.first && !q.last && !q.lock);
	check("handlers", handler(11, on_fault) && handler(10, on_fault));

	static struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } d;
	d.version = sizeof d, d.tsd = offsetof(struct thr, tsd);
	check("register", !SYS(366, entry, 0, sizeof(struct thr), &d, sizeof d, 0).err);
	pid = SYS(20, 0, 0, 0, 0, 0, 0).v;
	block();
	thr[THREADS].self = (uint64_t)&thr[THREADS], thr[THREADS].id = THREADS;
	check("thread", !SYS(360, entry, 0, stack[THREADS] + sizeof stack[THREADS], &thr[THREADS], 0x01000000, 0).err);
	unblock();
	check("handler", handler(30, on_free));
	put(&m[0]);
	q.lock = 1;
	SET(waiting, 1);
	check("a signal comes while the lock is held", take() == m && freed == 1 && pc == base + 4 && !q.first && !q.last && !q.lock);
	check("handler", handler(30, on_usr1));
	for (uint64_t i = 1; i < THREADS; i++) {
		thr[i].self = (uint64_t)&thr[i], thr[i].id = i;
		check("thread", !SYS(360, entry, 0, stack[i] + sizeof stack[i], &thr[i], 0x01000000, 0).err);
	}
	block();
	SET(go, 1);
	work(&thr[0]);
	SET(thr[0].state, 1);
	uint64_t got = 0, wrong = 0, left = 0;
	for (int i = 0; i < THREADS; i++) {
		while (!GET(thr[i].state))
			;
		got += thr[i].got, wrong += thr[i].wrong;
	}
	while (take())
		left++;
	uint32_t extra = GET(used);
	check("signals came", extra && extra <= MORE);
	check("every element once", got + left + GET(taken) == THREADS * EACH + extra);
	check("in order", !wrong);
	check("queue empty and open", !q.first && !q.last && !q.lock);
	out(bad ? "PFZ FAIL\n" : "PFZ PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
