/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Test program for generated code (docs/JIT.md): static plain arm64, raw calls, no Apple code.
 * jit all | jit fill (with a64run -S: the code cache fills up several times) | jit plain, protect, anon, inherit (each must be stopped by a64run) */
#include "sv.h"

static int bad;
static void check(const char *name, int ok)
{
	out(name);
	out(ok ? " ok\n" : " BAD\n");
	bad += !ok;
}
static void number(const char *name, uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do b[--i] = (char)('0' + v % 10); while (v /= 10);
	out(name), out(" "), out(b + i), out("\n");
}
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { volatile char *p = d; const char *q = s; while (n--) *p++ = *q++; return d; }

/* ---- threads ---- */
#define NT 4
#define STACK 0x40000
struct thr { uint64_t self; uint64_t tsd[16]; void (*fn)(int); int id; uint32_t done; };
static struct thr thr[NT];
static _Alignas(16) char stacks[NT][STACK];

__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port)
{
	t->fn(t->id);
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	SYS(516, 1, &t->done, 0, 0, 0, 0);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}
static void start(int i, void (*fn)(int))
{
	thr[i].self = (uint64_t)&thr[i];
	thr[i].fn = fn;
	thr[i].id = i;
	thr[i].done = 0;
	if (SYS(360, fn, 0, stacks[i] + STACK, &thr[i], 0x01000000, 0).err) {
		out("no thread BAD\n");
		leave(98);
	}
}
static void join(int i)
{
	while (!__atomic_load_n(&thr[i].done, __ATOMIC_ACQUIRE))
		SYS(515, 1, &thr[i].done, 0, 0, 0, 0);
}
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

/* ---- code ---- */
#define RET 0xd65f03c0u
#define MOV(n) (0x52800000u | (uint32_t)(n) << 5)	/* mov w0, #n */
#define B(words) (0x14000000u | ((uint32_t)(words) & 0x3ffffff))
typedef uint32_t code_t(void);

static struct ret map(uint64_t at, uint64_t len, int prot, int flags) { return SYS(197, at, len, prot, flags, -1, 0); }
static uint32_t *code_page(uint64_t len)
{
	struct ret r = map(0, len, 7, 0x1802);
	if (r.err) {
		number("mmap MAP_JIT BAD, error", r.v);
		leave(1);
	}
	return (uint32_t *)r.v;
}
static void flush(const void *p, uint64_t n)	/* as sys_icache_invalidate */
{
	uint64_t a = (uint64_t)p & ~63ull, e = (uint64_t)p + n;
	__asm__ volatile("dsb ish" : : : "memory");
	for (; a < e; a += 64)
		__asm__ volatile("ic ivau, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb ish\n\tisb" : : : "memory");
}
static uint32_t run(const void *p) { return ((code_t *)p)(); }

static void simple(void)
{
	uint32_t *c = code_page(0x4000);
	int ok = 1;
	for (uint32_t i = 0; i < 1000; i++) {
		c[0] = MOV(i), c[1] = RET;
		flush(c, 8);
		ok &= run(c) == i;
	}
	check("write, flush, run 1000 times", ok);

	/* Only the first address of a 64-byte line is flushed; the patched word is its last one. */
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	check("CTR_EL0: flush needed, 64-byte lines", !(ctr >> 29 & 1) && (ctr & 15) == 4);
	for (int i = 0; i < 15; i++)
		c[i] = 0xd503201f;	/* nop */
	c[15] = MOV(1), c[16] = RET;
	flush(c, 68);
	ok = run(c) == 1;
	c[15] = MOV(2);
	__asm__ volatile("dsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb" : : "r"(c) : "memory");
	check("last word of a line", ok && run(c) == 2);

	/* rights, then the same address again with other code */
	c[0] = MOV(7), c[1] = RET;
	flush(c, 8);
	ok = run(c) == 7;
	for (uint32_t i = 0; i < 50; i++) {
		ok &= !SYS(74, c, 0x4000, 3, 0, 0, 0).err;
		c[0] = MOV(i + 100);
		flush(c, 4);
		ok &= !SYS(74, c, 0x4000, 5, 0, 0, 0).err && run(c) == i + 100;
	}
	check("write and execute in turn by mprotect", ok);
	int same = 0;
	ok = 1;
	for (uint32_t i = 0; i < 50; i++) {
		uint32_t *old = c;
		ok &= !SYS(73, c, 0x4000, 0, 0, 0, 0).err;
		struct ret r = map((uint64_t)old, 0x4000, 7, 0x1802);
		ok &= !r.err;
		c = (uint32_t *)r.v;
		same += c == old;
		c[0] = MOV(i + 500), c[1] = RET;	/* new memory: no flush of old code is owed by the program for the unmapped one */
		flush(c, 8);
		ok &= run(c) == i + 500;
	}
	check("munmap and new code", ok);
	number("same address again:", (uint64_t)same);
	check("commpage 0x10c is 0", *(volatile unsigned char *)0xfffffc10cull == 0);

	/* fork: each side changes its own copy */
	c[0] = MOV(1), c[1] = RET;
	flush(c, 8);
	run(c);
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 9, x16 __asm__("x16") = 2;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
	uint64_t pid = x0;
	int child = (int)x1;
	c[0] = MOV(child ? 2 : 3);
	flush(c, 4);
	uint32_t v = run(c);
	if (child)
		leave(v == 2 ? 0 : 1);
	int32_t st = -1;
	SYS(7, pid, &st, 0, 0, 0, 0);
	check("fork: both change their copy", v == 3 && st == 0);
}

/* ---- two threads ---- */
static uint32_t *g_c;
static uint32_t g_turn, g_seen, g_wrong, g_here;

static void spin(int id) { (void)id; SET(g_here, 1); g_seen = run(g_c); }
static void follow(int id)
{
	(void)id;
	for (uint32_t i = 1; i <= 2000; i++) {
		while (GET(g_turn) != i)
			;
		__asm__ volatile("isb");
		g_wrong += run(g_c) != i;
		SET(g_here, i);
	}
}
static uint32_t wait_patch(void)	/* called by the code that is patched meanwhile */
{
	SET(g_here, 1);
	while (!GET(g_turn))
		;
	__asm__ volatile("isb");
	return 0;
}
static void inside(int id) { (void)id; g_seen = run(g_c); }

static void threads(void)
{
	uint32_t *c = g_c = code_page(0x4000);
	for (int i = 0; i < 50; i++) {	/* a block that jumps to itself; then two blocks that jump to each other */
		SET(g_here, 0);
		if (i & 1)
			c[0] = B(0), c[1] = RET;
		else
			c[0] = B(2), c[1] = RET, c[2] = B(-2);
		flush(c, 12);
		start(0, spin);
		while (!GET(g_here))
			;
		for (volatile int k = 0; k < 20000; k++)
			;
		c[1] = RET;
		c[0] = 0xd503201f;	/* nop, then ret */
		flush(c, 8);
		join(0);
	}
	check("a running loop is patched to end", 1);

	g_turn = g_here = g_wrong = 0;
	start(0, follow);
	for (uint32_t i = 1; i <= 2000; i++) {
		c[0] = MOV(i), c[1] = RET;
		flush(c, 8);
		SET(g_turn, i);
		while (GET(g_here) != i)
			;
	}
	join(0);
	check("one thread patches, the other never runs old code", g_wrong == 0);

	int wrong = 0;
	for (int i = 0; i < 50; i++) {	/* patched behind the return address of a call in progress */
		g_turn = g_here = 0;
		c[0] = 0xa9bf7bfd;	/* stp x29, x30, [sp, #-16]! */
		c[1] = 0x58000000u | 7 << 5 | 9;	/* ldr x9, c[8] */
		c[2] = 0xd63f0120;	/* blr x9 */
		c[3] = MOV(1);
		c[4] = 0xa8c17bfd;	/* ldp x29, x30, [sp], #16 */
		c[5] = RET;
		uint64_t f = (uint64_t)wait_patch;
		memcpy(c + 8, &f, 8);
		flush(c, 40);
		start(0, inside);
		while (!GET(g_here))
			;
		c[3] = MOV(2);
		flush(c + 3, 4);
		SET(g_turn, 1);
		join(0);
		wrong += g_seen != 2;
	}
	check("return into patched code", !wrong);
}

/* ---- a full code cache ---- */
#define BLOCKS 16384
static uint32_t g_fail;
static int g_pipe[2];

static uint32_t deep(uint32_t n, code_t *f)	/* returns through many calls, so that a cleared cache is met on the way back */
{
	if (!n)
		return f() ? 1 : 0;
	return deep(n - 1, f) + 1;
}
static void fill(int id)
{
	if (id == NT - 1) {	/* blocked in the kernel all the time, called from translated code */
		char b = 0;
		struct ret r = SYS(3, g_pipe[0], &b, 1, 0, 0, 0);
		if (r.err || r.v != 1 || b != 'x' || deep(50, wait_patch) != 50)
			g_fail++;
		return;
	}
	uint32_t *c = code_page(BLOCKS * 8 + 16);
	for (uint32_t round = 1; round <= 12; round++) {
		for (int i = 0; i < BLOCKS; i++)	/* add w0, w0, #round; b next */
			c[2 * i] = 0x11000000u | round << 10, c[2 * i + 1] = B(1);
		c[2 * BLOCKS] = RET;
		flush(c, BLOCKS * 8 + 4);
		register uint32_t w0 __asm__("w0") = 0;
		register uint64_t x9 __asm__("x9") = (uint64_t)c;
		__asm__ volatile("blr x9" : "+r"(w0) : "r"(x9) : "x30", "memory", "cc");
		if (w0 != BLOCKS * round)
			__atomic_fetch_add(&g_fail, 1, __ATOMIC_RELAXED);
		if (deep(200, (code_t *)(c + 2 * BLOCKS)) < 200)
			__atomic_fetch_add(&g_fail, 1, __ATOMIC_RELAXED);
	}
}

/* ---- signals: the handler makes so much code that the cache is emptied, then goes back to the place it came from ---- */
#define SIG 30
void tramp(void);
__asm__(".globl _tramp\n.p2align 2\n_tramp:\n\tmov x19, x4\n\tmov x20, x5\n\tmov x9, x0\n\tmov w0, w2\n\tblr x9\n"
	"\tmov x0, x19\n\tmov w1, #0x1e\n\tmov x2, x20\n\tmov x16, #184\n\tsvc #0x80\n\tbrk #1\n");
static uint32_t g_handled;
static void on_signal(int s)
{
	if (s != SIG)
		g_fail++;
	fill(0);
	SET(g_handled, GET(g_handled) + 1);
	SET(g_turn, 1);
}
static void only_other_threads(void)	/* a signal to the process then goes to the one other thread */
{
	struct { uint64_t handler, tramp; uint32_t mask, flags; } a = { (uint64_t)on_signal, (uint64_t)tramp, 0, 0x40 };
	uint32_t m = 1u << (SIG - 1);
	check("sigaction", !SYS(46, SIG, &a, 0, 0, 0, 0).err);
	check("mask", !SYS(329, 1, &m, 0, 0, 0, 0).err);
}
static void unmask(void) { uint32_t m = 1u << (SIG - 1); SYS(329, 2, &m, 0, 0, 0, 0); }
static void send(void) { SYS(37, SYS(20, 0, 0, 0, 0, 0, 0).v, SIG, 1, 0, 0, 0); }

static void interrupted(int id)		/* waits in generated code; the handler changes many registers and all code */
{
	(void)id;
	unmask();
	register uint64_t x0 __asm__("x0") = 0, x9 __asm__("x9") = (uint64_t)g_c, x10 __asm__("x10") = (uint64_t)&g_turn;
	register uint64_t x11 __asm__("x11") = 0x123456789abcdefull, x12 __asm__("x12") = 77;
	register double d8 __asm__("d8") = 1.5;
	SET(g_here, 1);
	__asm__ volatile("blr x9" : "+r"(x0), "+r"(x9), "+r"(x10), "+r"(x11), "+r"(x12), "+w"(d8) : : "x2", "x30", "memory", "cc");
	g_wrong = !x0 || x11 != 0x123456789abcdefull || x12 != 77 || d8 != 1.5 || x10 != (uint64_t)&g_turn;
}
static void signals(void)
{
	only_other_threads();
	g_c = code_page(0x4000);
	g_c[0] = 0x91000400;	/* add x0, x0, #1 */
	g_c[1] = 0xb9400142;	/* ldr w2, [x10] */
	g_c[2] = 0x34ffffc2;	/* cbz w2, -2 */
	g_c[3] = RET;
	flush(g_c, 16);
	for (int i = 0; i < 3; i++) {
		g_turn = g_here = 0;
		start(0, interrupted);
		while (!GET(g_here))
			;
		send();
		join(0);
		if (g_wrong)
			g_fail++;
	}
	check("a handler empties the code cache and returns", !g_fail && g_handled == 3);
}

/* ---- restartable ranges ---- */
extern const uint32_t rr_from[], rr_to[], rr_back[];
uint32_t rr_wait(volatile uint32_t *here);
__asm__(".globl _rr_wait, _rr_from, _rr_to, _rr_back\n.p2align 2\n_rr_wait:\n\tmov w2, #1\n\tstr w2, [x0]\n_rr_from:\n\tnop\n1:\tadd x3, x3, #1\n\tb 1b\n_rr_to:\n"
	"\tmov w0, #5\n\tret\n_rr_back:\n\tmov w0, #77\n\tret\n");
static uint32_t range_message(uint32_t id, int count)
{
	struct __attribute__((packed)) { uint32_t bits, size, remote, local, voucher, id; uint64_t ndr; uint32_t n; uint64_t at; uint16_t len, back; uint32_t flags; char room[40]; }
		m = { 0, 0, 0, 0, 0, 0, 0, (uint32_t)count, (uint64_t)rr_from, (uint16_t)((char *)rr_to - (char *)rr_from), (uint16_t)((char *)rr_back - (char *)rr_from), 0, { 0 } };
	uint32_t task = (uint32_t)SYS(-28, 0, 0, 0, 0, 0, 0).v, reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v, size = count ? 52 : 24;
	m.bits = 0x1513, m.size = size, m.remote = task, m.local = reply, m.id = id, m.ndr = 1ull << 32;
	struct ret r = SYS8(-47, &m, 0x200000003ull, 0x1513ull | (uint64_t)size << 32, task | (uint64_t)reply << 32, (uint64_t)id << 32, (uint64_t)reply << 32, sizeof m, 0);
	return r.v ? (uint32_t)r.v : ((uint32_t *)&m)[8];
}
static void in_range(int id) { (void)id; unmask(); g_seen = rr_wait(&g_here); }
static void restart(void)
{
	check("ranges registered", !range_message(8000, 1));
	only_other_threads();
	int ok = 1;
	for (int i = 0; i < 20; i++) {
		g_here = g_seen = 0;
		start(0, in_range);
		while (!GET(g_here))
			;
		for (volatile int k = 0; k < 20000; k++)
			;
		if (i & 1)
			send();
		else
			ok &= !range_message(8001, 0);
		join(0);
		ok &= g_seen == 77;
	}
	check("a thread in a range starts again at its recovery place, by message and by signal", ok && !g_fail);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "all";
	struct __attribute__((packed)) {
		uint64_t version, dispatch_queue_offset, main_qos;
		uint32_t tsd_offset, return_to_kernel_offset, mach_thread_self_offset;
		uint64_t stack_address_hint;
		uint32_t mutex_default_policy, joinable_offset_bits, wq_quantum_expiry_offset;
	} data = { .version = sizeof data, .tsd_offset = offsetof(struct thr, tsd) };
	check("bsdthread_register", !SYS(366, thread_start, 0, sizeof(struct thr), &data, sizeof data, 0).err);
	if (starts(a, "plain")) {	/* writable and executable without MAP_JIT */
		map(0, 0x4000, 7, 0x1002);
	} else if (starts(a, "anon")) {	/* executable, not writable, without MAP_JIT */
		map(0, 0x4000, 5, 0x1002);
	} else if (starts(a, "protect")) {
		struct ret r = map(0, 0x4000, 3, 0x1002);
		SYS(74, r.v, 0x4000, 5, 0, 0, 0);
	} else if (starts(a, "inherit")) {
		SYS(250, code_page(0x4000), 0x4000, 0 /* VM_INHERIT_SHARE */, 0, 0, 0);
	} else if (starts(a, "exec")) {	/* starts the program named next with one argument */
		char *v[] = { (char *)sp[3], "all", 0 }, *e[] = { 0 };
		uint32_t *c = code_page(0x4000);
		c[0] = MOV(9), c[1] = RET;
		flush(c, 8);
		check("generated code before exec", run(c) == 9);
		SYS(59, sp[3], v, e, 0, 0, 0);
	} else if (starts(a, "signals") || starts(a, "restart")) {
		if (a[0] == 's')
			signals();
		else
			restart();
		out(bad ? "JIT FAIL\n" : "JIT PASS\n");
		leave(bad != 0);
	} else if (starts(a, "fill")) {
		register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x16 __asm__("x16") = 42;
		__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
		g_pipe[0] = (int)x0, g_pipe[1] = (int)x1;
		g_turn = 1;
		for (int i = NT - 1; i >= 0; i--)
			start(i, fill);
		for (int i = 0; i < NT - 1; i++)
			join(i);
		SYS(4, g_pipe[1], "x", 1, 0, 0, 0);
		join(NT - 1);
		check("code cache filled, all sums right", g_fail == 0);
		out(bad ? "JIT FAIL\n" : "JIT PASS\n");
		leave(bad != 0);
	} else {
		simple();
		threads();
		out(bad ? "JIT FAIL\n" : "JIT PASS\n");
		leave(bad != 0);
	}
	out("not stopped BAD\n");
	leave(3);
}

__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
