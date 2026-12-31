/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Milestone 3 test program: fork, vfork, execve and posix_spawn from a translated program. Static, raw calls, no Apple code.
 * p3 all SELF NATIVE_TRUE NATIVE_ENV SCRIPT PLAIN_FILE | p3 wx | p3 inherit FILE | p3 marked SCRIPT | p3 actions SELF (XNU only); "args" and "script" are what "all" starts. */
#include "sv.h"

static int bad;
static void check(const char *name, int ok)
{
	out(name);
	out(ok ? " ok\n" : " BAD\n");
	bad += !ok;
}
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { volatile char *p = d; const char *q = s; while (n--) *p++ = *q++; return d; }

static int equal(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static const char *find(char **env, const char *with)
{
	for (; *env; env++)
		if (starts(*env, with))
			return *env;
	return 0;
}

/* pid in *pid; returns 1 in the child, 0 in the parent, -1 on error */
static int split(int nr, uint64_t *pid)
{
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 9, x16 __asm__("x16") = (uint64_t)nr;
	uint64_t c;
	__asm__ volatile("svc #0x80\n\tcset %2, cs" : "+r"(x0), "+r"(x1), "=&r"(c) : "r"(x16) : "memory", "cc");
	*pid = x0;
	return c ? -1 : (int)x1;
}

static int wait_for(uint64_t pid)	/* exit code, or 1000 + signal */
{
	int32_t st = -1;
	struct ret r;
	do
		r = SYS(7, pid, &st, 0, 0, 0, 0);
	while (r.err && r.v == 4);
	return r.err || r.v != pid ? -1 : st & 0x7f ? 1000 + (st & 0x7f) : st >> 8 & 0xff;
}

/* Code nobody ran before the fork, so the child has to translate it itself. */
__attribute__((noinline)) static int fresh(int n) { int s = 1; for (int i = 0; i < n; i++) s = s * 3 + (i ^ 5); __asm__("" : "+r"(s)); return s; }

static uint64_t expected(int n) { int s = 1; for (int i = 0; i < n; i++) s = s * 3 + (i ^ 5); return (uint64_t)s; }

#define N 4
static struct thr { uint64_t self, tsd[16]; int id; uint32_t done, flags, wrong, gate; uint64_t port; } thr[N], joined;
static _Alignas(16) char stacks[N][0x10000];
static uint32_t enough;
static uint64_t count;
static const char *self;
static _Alignas(16) char joinstack[0x10000];

/* What XNU's bsdthread_create gives a thread; each wrong one is a bit. */
void thread_entry(void);
__asm__(".p2align 2\n_thread_entry:\n\tmov x6, sp\n\tb _thread_start\n");
static uint32_t wrongs(struct thr *t, uint64_t port, uint64_t func, uint64_t arg, uint64_t stack, uint64_t flags, uint64_t sp)
{
	const uint64_t top = (uint64_t)(t == &joined ? joinstack : stacks[t->id]) + 0x10000;
	uint64_t base;
	__asm__("mrs %0, tpidrro_el0" : "=r"(base));
	return (uint32_t)((t->self != (uint64_t)t) | (port == 0 || port == 0xffffffff) << 1 | (func != 0x1111) << 2 | (arg != 0x2222) << 3
		| (stack != top) << 4 | (sp != top) << 5 | (flags != (t->flags | 0x10000000)) << 6 | (base != (uint64_t)t->tsd) << 7
		| (t->tsd[3] != port) << 8 | (t->tsd[2] != 0x3333) << 9);	/* tsd[3] = the slot of mach_thread_self; tsd[2] lies 0x18 above the structure's start */
}

/* Ends as libpthread ends a thread somebody joins: mark the gate, then the kernel wakes the joiner. */
__attribute__((noreturn)) static void joined_thread(struct thr *t, uint64_t port)
{
	for (int i = 0; i < 2000000; i++)	/* let the joiner sleep first */
		__asm__ volatile("");
	__atomic_store_n(&t->gate, 0xffffffff, __ATOMIC_RELEASE);
	SYS(361, 0, 0, port, &t->gate, 0, 0);
	leave(95);
}

/* Threads that hold and take all locks of the translator while another one forks. */
__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port, uint64_t func, uint64_t arg, uint64_t stack, uint64_t flags, uint64_t sp)
{
	t->port = port;
	t->wrong = wrongs(t, port, func, arg, stack, flags, sp);
	if (t == &joined)
		joined_thread(t, port);
	uint64_t fd = t->id ? 0 : SYS(5, self, 0, 0, 0, 0, 0).v;
	while (!__atomic_load_n(&enough, __ATOMIC_ACQUIRE)) {
		struct ret r = t->id ? SYS(197, 0, 0x4000, 3, 0x1002, -1, 0) : SYS(197, 0, 0x4000, 5, 2, fd, 0);
		if (!r.err)
			SYS(73, r.v, 0x4000, 0, 0, 0, 0);
		for (int i = 0; i < 1000; i++)
			__atomic_fetch_add(&count, 1, __ATOMIC_SEQ_CST);
	}
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}

static void nap(void) { for (int i = 0; i < 30000000; i++) __asm__ volatile(""); }

static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
static void reg(void (*wq)(void), size_t size)
{
	rd = (struct regdata){ .version = sizeof rd, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
	check("threads: registered", !SYS(366, thread_entry, wq, size, &rd, sizeof rd, 0).err);
}

/* A thread made with the suspended flag: named and in its slot at once, runs only after thread_resume (message 3606 to its port). */
static int suspended(void)
{
	static _Alignas(8) uint32_t m[40];
	reg(0, sizeof(struct thr));
	joined.self = (uint64_t)&joined;
	joined.flags = 0x01000000;	/* the kernel takes the suspended flag out */
	joined.tsd[2] = 0x3333;
	struct ret q = SYS(360, 0x1111, 0x2222, joinstack + sizeof joinstack, &joined, 0x21000000, 0);
	if (q.err)
		return 3;
	uint32_t port = *(volatile uint32_t *)&joined.tsd[3], reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v;
	check("suspended: port in its slot", port != 0);
	nap();
	check("suspended: has not run", !__atomic_load_n(&joined.gate, __ATOMIC_ACQUIRE) && !joined.port);
	m[0] = 0x1513, m[1] = 24, m[2] = port, m[3] = reply, m[5] = 3606;
	q = SYS8(-47, m, 0x200000003, m[0] | (uint64_t)24 << 32, port | (uint64_t)reply << 32, (uint64_t)3606 << 32, (uint64_t)reply << 32, 160, 0);
	check("suspended: thread_resume", !q.v && !m[8]);
	if (bad)
		return 1;
	uint32_t g;
	while ((g = __atomic_load_n(&joined.gate, __ATOMIC_ACQUIRE)) != 0xffffffff)
		if (!g)
			nap();
	check("suspended: ran with the right values", !joined.wrong && joined.port == port);
	return bad != 0;
}

/* Workqueue threads: made, woken and parked by the kernel. The program's structure lies above the stack the kernel (here: a64run) made. */
static uint32_t wq_runs, wq_wrong, wq_first, wq_reused, wq_ended;
void wq_entry(void);
__asm__(".p2align 2\n_wq_entry:\n\tmov x6, sp\n\tb _wq_start\n");
__attribute__((noreturn, used)) static void wq_start(struct thr *t, uint64_t port, uint64_t bottom, uint64_t list, uint64_t flags, uint64_t count, uint64_t sp)
{
	uint64_t base;
	__asm__("mrs %0, tpidrro_el0" : "=r"(base));
	if ((int)count == -1) {		/* the kernel wants this thread to end */
		__atomic_fetch_add(&wq_ended, 1, __ATOMIC_SEQ_CST);
		SYS(361, 0, 0, 0, 0, 0, 0);
		leave(93);
	}
	/* the class asked for below, one of: first use with its TSD base set, or used again with what it left behind */
	uint32_t w = (uint32_t)((base != (uint64_t)t->tsd) | (port == 0) << 1 | (sp != (uint64_t)t) << 2 | (bottom >= sp || sp - bottom != 0x80000 + 0x3000) << 3
		| (list != 0) << 4 | (count != 0) << 5 | ((flags & 0xff) != 4) << 6 | (!(flags & 0x200000) == !(flags & 0x20000)) << 7);
	if (flags & 0x200000) {
		w |= (uint32_t)(t->self != 0) << 8;	/* fresh memory */
		t->self = port;
		__atomic_fetch_add(&wq_first, 1, __ATOMIC_SEQ_CST);
	} else {
		w |= (uint32_t)(t->self != port) << 9;
		__atomic_fetch_add(&wq_reused, 1, __ATOMIC_SEQ_CST);
	}
	*(volatile char *)(bottom + 64) = 1;	/* the whole stack is there */
	__atomic_fetch_or(&wq_wrong, w, __ATOMIC_SEQ_CST);
	__atomic_fetch_add(&wq_runs, 1, __ATOMIC_SEQ_CST);
	SYS(368, 4, 0, 0, 0, 0, 0);	/* WQOPS_THREAD_RETURN: does not come back */
	leave(92);
}

static int workqueue(void)
{
	static struct { uint32_t version, flags; uint64_t serialno, label; } c = { 2, 0, 0, 0 };
	reg(wq_entry, sizeof(struct thr));
	check("workqueue: request before the setup refused", SYS(368, 0x20, 0, 1, 0x8ff, 0, 0).err);
	if (SYS(368, 0x400, &c, sizeof c, 0, 0, 0).err || SYS(367, 0, 0, 0, 0, 0, 0).err)
		return 3;
	uint32_t want = 0;
	for (int i = 0; i < 20; i++) {
		check("workqueue: request", !SYS(368, 0x20, 0, 2, 0x8ff, 0, 0).err);	/* WQOPS_QUEUE_REQTHREADS: 2 threads, default class */
		want += 2;
		for (int k = 0; k < 400 && __atomic_load_n(&wq_runs, __ATOMIC_SEQ_CST) < want; k++)
			nap();
	}
	check("workqueue: every request ran", wq_runs == want);
	check("workqueue: registers, stack, flags, TSD base", !wq_wrong);
	check("workqueue: threads were used again", wq_reused > 0 && wq_first > 0 && wq_first + wq_reused == want);
	if (wq_wrong) {
		char h[13] = "wrong 0x000\n";
		for (int i = 0; i < 3; i++)
			h[8 + i] = "0123456789abcdef"[wq_wrong >> (8 - 4 * i) & 15];
		SYS(4, 1, h, 12, 0, 0, 0);
	}
	return bad != 0;
}

static void forks(void)
{
	uint64_t pid, me = SYS(20, 0, 0, 0, 0, 0, 0).v;
	int k = split(2, &pid);
	if (k == 1)
		leave(pid != me && pid == SYS(20, 0, 0, 0, 0, 0, 0).v && (uint32_t)fresh(9) == (uint32_t)expected(9) ? 7 : 8);
	check("fork: child has its own number and runs new code", k == 0 && pid != me && wait_for(pid) == 7);
	k = split(66, &pid);
	if (k == 1)
		leave(9);
	check("vfork", k == 0 && wait_for(pid) == 9);

	struct ret p = { 0, 0 };
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x16 __asm__("x16") = 42;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
	uint64_t rd = x0, wr = x1;
	char b[4] = { 0 };
	k = split(2, &pid);
	if (k == 1) {
		SYS(6, rd, 0, 0, 0, 0, 0);
		SYS(90, wr, 1, 0, 0, 0, 0);
		SYS(6, wr, 0, 0, 0, 0, 0);
		out("abc");
		leave(0);
	}
	SYS(6, wr, 0, 0, 0, 0, 0);
	p = SYS(3, rd, b, 4, 0, 0, 0);
	SYS(6, rd, 0, 0, 0, 0, 0);
	check("fork: pipe from the child", !p.err && p.v == 3 && equal(b, "abc") && wait_for(pid) == 0);

	struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; }
		d = { .version = 8, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
	struct ret q = SYS(366, thread_entry, 0, sizeof(struct thr), &d, sizeof d, 0);
	check("threads: wrong size in the data refused", q.err && q.v == 22);
	d.version = sizeof d;
	q = SYS(366, thread_entry, 0, sizeof(struct thr), &d, sizeof d, 0);
	check("threads: registered, features", !q.err && (q.v & 0x4000001e) == 0x4000001e);
	check("threads: size and main priority given back", d.version == sizeof d && d.qos && d.self == 0x18);
	check("threads: second registration refused", SYS(366, thread_entry, 0, sizeof(struct thr), &d, sizeof d, 0).err);
	/* no scheduling given; default class as libpthread asks for it; utility, 3 below; policy OTHER with importance 31 */
	static const uint32_t flags[N] = { 0x01000000, 0x090008ff, 0x090004fc, 0x0301001f };
	int slots = 0, wrong = 0;
	for (int i = 0; i < N; i++) {
		thr[i].self = (uint64_t)&thr[i];
		thr[i].id = i;
		thr[i].flags = flags[i];
		thr[i].tsd[2] = 0x3333;
		q = SYS(360, 0x1111, 0x2222, stacks[i] + sizeof stacks[i], &thr[i], flags[i], 0);
		if (q.err)
			leave(98);
		slots += q.v == (uint64_t)&thr[i] && *(volatile uint64_t *)&thr[i].tsd[3] != 0;
	}
	check("threads: port in its slot when the call returns", slots == N);
	q = SYS(360, 0x1111, 0x2222, joinstack + sizeof joinstack, &joined, 0x090000ff, 0);
	check("threads: priority without a class refused", q.err && q.v == 22);
	joined.self = (uint64_t)&joined;
	joined.flags = 0x090008ff;
	joined.tsd[2] = 0x3333;
	q = SYS(360, 0x1111, 0x2222, joinstack + sizeof joinstack, &joined, joined.flags, 0);
	if (q.err)
		leave(94);
	uint32_t gate = 0;
	if (__atomic_compare_exchange_n(&joined.gate, &gate, (uint32_t)joined.tsd[3], 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
		while ((gate = __atomic_load_n(&joined.gate, __ATOMIC_ACQUIRE)) != 0xffffffff)
			SYS(515, 0x1000002, &joined.gate, gate, 0, 0, 0);
	check("threads: joined", !joined.wrong && joined.port == joined.tsd[3]);
	while (__atomic_load_n(&count, __ATOMIC_SEQ_CST) < 10000)
		;
	int good = 0;
	for (int i = 0; i < 100; i++) {
		k = split(2, &pid);
		if (k == 1) {
			uint64_t fd = SYS(5, self, 0, 0, 0, 0, 0).v;
			struct ret a = SYS(197, 0, 0x4000, 3, 0x1002, -1, 0), c = SYS(197, 0, 0x4000, 5, 2, fd, 0);
			int ok = !a.err && !c.err;
			if (ok)
				*(volatile int *)a.v = fresh(i);
			ok = ok && *(volatile int *)a.v == (int)expected(i) && !SYS(73, c.v, 0x4000, 0, 0, 0, 0).err;
			leave(ok ? 3 : 4);
		}
		good += k == 0 && wait_for(pid) == 3;
	}
	__atomic_store_n(&enough, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < N; i++)
		while (!__atomic_load_n(&thr[i].done, __ATOMIC_ACQUIRE))
			;
	check("fork: 100 children beside 4 busy threads", good == 100);
	for (int i = 0; i < N; i++)
		wrong += thr[i].wrong != 0 || thr[i].port != thr[i].tsd[3];
	check("threads: registers, stack, flags, TSD base and port slot as from XNU", !wrong);
}

static int launch(const char *path, char **argv, char **envp)	/* fork, exec, exit code; 200 + error when exec came back */
{
	uint64_t pid;
	if (split(2, &pid) == 1)
		leave(200 + (int)SYS(59, path, argv, envp, 0, 0, 0).v);
	return wait_for(pid);
}

static int spawn(const char *path, char **argv, char **envp, int32_t cpu)	/* exit code, or -error */
{
	static int32_t attr[64];
	uint64_t d[18] = { 0 };
	int32_t pid = 0;
	attr[4] = cpu;
	if (cpu) {
		d[0] = 256;
		d[1] = (uint64_t)attr;
	}
	struct ret r = SYS(244, &pid, path, cpu ? d : 0, argv, envp, 0);
	return r.err ? -(int)r.v : attr[4] != cpu ? -1000 : wait_for((uint64_t)pid);
}

/* spawn with file actions: the pipe's end becomes descriptor 1, both old ones are closed (spawn_internal.h: 1040 bytes each) */
static int actions(char *file, char **env)
{
	static struct { int32_t room, n; struct { int32_t kind, fd, to; char rest[1028]; } a[3]; } fa = { 3, 3, { { 2, 0, 1, { 0 } }, { 1, 0, 0, { 0 } }, { 1, 0, 0, { 0 } } } };
	char *argv[] = { "x", "say", 0 }, b[4] = { 0 };
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x16 __asm__("x16") = 42;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
	uint64_t rd = x0, wr = x1, d[18] = { 0, 0, sizeof fa, (uint64_t)&fa };
	int32_t pid = 0;
	fa.a[0].fd = fa.a[1].fd = (int32_t)wr;
	fa.a[2].fd = (int32_t)rd;
	struct ret r = SYS(244, &pid, file, d, argv, env, 0);
	SYS(6, wr, 0, 0, 0, 0, 0);
	if (r.err)
		return 1;
	struct ret g = SYS(3, rd, b, 4, 0, 0, 0);
	return !(wait_for((uint64_t)pid) == 0 && !g.err && g.v == 3 && equal(b, "abc"));
}

static int all(char **v)
{
	char *args[] = { "other name", "args", "", "two words", 0 }, *none[] = { "x", 0 };
	char *env[] = { "A=1", "DYLD_FOO=bar", "DYLD_SHARED_REGION=private", 0 };
	struct { uint64_t handler, tramp; uint32_t mask; int32_t flags; } ign = { 1, 0, 0, 0 };
	self = v[2];
	forks();
	check("signal ignored", !SYS(46, 30, &ign, 0, 0, 0, 0).err);
	check("exec: arm64 program", launch(self, args, env) == 42);
	check("spawn: arm64 program", spawn(self, args, env, 0) == 42);
	check("spawn: arm64 asked for", spawn(self, args, env, 0x0100000c) == 42);
	check("spawn: x86_64 asked for, not there", spawn(self, args, env, 0x01000007) < 0);
	check("exec: native program", launch(v[3], none, env) == 0);
	check("spawn: native program", spawn(v[3], none, env, 0) == 0);
	out("native environment:\n");
	check("exec: native environment", launch(v[4], none, env) == 0);
	char *more[] = { "script", "last", 0 };
	check("exec: script with an arm64 interpreter", launch(v[5], more, env) == 43);
	check("spawn: script with an arm64 interpreter", spawn(v[5], more, env, 0) == 43);
	check("exec: no such file", launch("/nothing", none, env) == 202);
	check("exec: directory", launch("/", none, env) == 213);
	check("exec: arm64 file without the right to start it", launch(v[6], none, env) == 213);
	check("exec: bad address", SYS(59, 8, none, env, 0, 0, 0).v == 14);
	return bad;
}

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	int argc = (int)sp[0];
	char **v = (char **)(sp + 1), **env = v + argc + 1;
	uint64_t pid;
	if (argc == 4 && equal(v[1], "args")) {
		struct { uint64_t handler; uint32_t mask, flags; } o = { 0, 0, 0 };
		SYS(46, 30, 0, &o, 0, 0, 0);
		leave(equal(v[0], "other name") && !*v[2] && equal(v[3], "two words") && env[0] && equal(env[0], "A=1") && find(env, "DYLD_FOO=bar")
			&& !find(env, "A64RUN_") && o.handler == 1 ? 42 : 41);
	}
	if (argc == 6 && equal(v[1], "script"))
		leave(equal(v[2], "one") && equal(v[3], "two") && v[4][0] == '/' && equal(v[5], "last") ? 43 : 40);
	if (argc == 2 && equal(v[1], "wx")) {
		if (split(2, &pid) == 1) {
			SYS(197, 0, 0x4000, 7, 0x1002, -1, 0);
			leave(5);
		}
		leave(wait_for(pid) == 126 ? 0 : 1);
	}
	if (argc == 2 && equal(v[1], "suspended"))
		leave(suspended());
	if (argc == 2 && equal(v[1], "workqueue"))
		leave(workqueue());
	if (argc == 2 && equal(v[1], "workloop")) {	/* before the setup: a64run stops, by name */
		SYS(375, 1, 0, 0, 0, 0, 0);
		leave(1);
	}
	if (argc == 2 && equal(v[1], "workevents")) {
		register uint64_t x7 __asm__("x7") = 0x20;
		register uint64_t x0 __asm__("x0") = (uint64_t)-1, x1 __asm__("x1") = 0, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0, x4 __asm__("x4") = 0,
			x5 __asm__("x5") = 0, x6 __asm__("x6") = 0, x16 __asm__("x16") = 374;
		__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7), "r"(x16) : "memory", "cc");
		leave(1);
	}
	if (argc == 2 && equal(v[1], "say")) {
		out("abc");
		leave(0);
	}
	if (argc == 3 && equal(v[1], "marked")) {	/* a script marked as downloaded */
		char *a[] = { v[2], 0 };
		leave(launch(v[2], a, env) == 201 ? 0 : 1);
	}
	if (argc == 3 && equal(v[1], "actions")) {
		check("spawn: file actions", !actions(v[2], env));
		leave(bad);
	}
	if (argc == 3 && equal(v[1], "inherit")) {	/* a descriptor for writing, open across exec of the same file */
		char *a[] = { v[2], "args", 0 };
		if (SYS(5, v[2], 2, 0, 0, 0, 0).err)
			leave(2);
		leave(launch(v[2], a, env) == 126 ? 0 : 1);
	}
	if (argc == 7 && equal(v[1], "all")) {
		all(v);
		out(bad ? "P3 FAIL\n" : "P3 PASS\n");
		leave(bad != 0);
	}
	leave(64);
}

__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tmov x29, #0\n\tmov x30, #0\n\tb _cmain\n");
