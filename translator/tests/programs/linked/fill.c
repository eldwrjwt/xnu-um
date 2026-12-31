/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * More code than the translator's code memory holds: it must be emptied and used again, many times, with several threads inside.
 * Takes the place of the dynamic linker, as reg.c. No Apple code.
 * run | one | fork: four threads, one thread, parent and child at once; long: 240000 instructions without a branch; heavy: long blocks of the largest loads and stores;
 * unmap | protect | over | free | rights: a call on the code memory itself (only with the kernel's region): must be stopped by a64run. */
#include "sv.h"
#define FAKE_CODE_AT 0x2000000000ull	/* host_linux.c */
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

/* many(p): 60000 times  x += p[0]; x ^= 5; p[1] = x  with a branch each, so 60000 blocks; long_(p): the same without a branch */
#define N 60000
__asm__(".text\n.p2align 2\n_many:\n\tmov x1, #0\n"
	".rept 60000\n\tldr x2, [x0]\n\tadd x1, x1, x2\n\teor x1, x1, #4\n\tstr x1, [x0, #8]\n\tcbz x2, 1f\n1:\n.endr\n\tmov x0, x1\n\tret\n"
	"_long_:\n\tmov x1, #0\n"
	".rept 60000\n\tldr x2, [x0]\n\tadd x1, x1, x2\n\teor x1, x1, #4\n\tstr x1, [x0, #8]\n.endr\n\tmov x0, x1\n\tret\n"
	"_heavy:\n"
	".rept 8192\n\tld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0]\n\tst4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0]\n.endr\n\tret\n");
uint64_t many(uint64_t *), long_(uint64_t *);
void heavy(uint64_t *);

static uint64_t want(uint64_t a) { uint64_t x = 0; for (int i = 0; i < N; i++) x = (x + a) ^ 4; return x; }

#define THREADS 4
#define ROUNDS 4
static struct thr { uint64_t self; uint64_t tsd[16]; uint64_t p[2]; uint32_t state; } thr[THREADS];
static _Alignas(16) char stack[THREADS][0x8000];

static int rounds(uint64_t *p, uint64_t a)
{
	int ok = 1;
	for (int i = 0; i < ROUNDS; i++) {
		p[0] = a + (uint64_t)i;
		uint64_t w = want(p[0]);
		ok &= many(p) == w && p[1] == w;
	}
	return ok;
}

__attribute__((noreturn, used)) static void entry(struct thr *t, uint64_t port)
{
	SET(t->state, rounds(t->p, 1000 * (uint64_t)(t - thr + 1)) ? 1 : 2);
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	if (sp[0] > 100)
		sp++;
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "run";
	static uint64_t p[8];
	if (starts(a, "run")) {
		static struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } d;
		d.version = sizeof d, d.tsd = offsetof(struct thr, tsd);
		check("register", !SYS(366, entry, 0, sizeof(struct thr), &d, sizeof d, 0).err);
		for (int i = 0; i < THREADS; i++) {
			thr[i].self = (uint64_t)&thr[i];
			check("thread", !SYS(360, entry, 0, stack[i] + sizeof stack[i], &thr[i], 0x01000000, 0).err);
		}
		check("first thread", rounds(p, 7));
		for (int i = 0; i < THREADS; i++) {
			while (!GET(thr[i].state))
				;
			check("other thread", GET(thr[i].state) == 1);
		}
	} else if (starts(a, "one")) {
		check("one thread", rounds(p, 7));
	} else if (starts(a, "fork")) {
		check("before the fork", rounds(p, 7));
		register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 9, x16 __asm__("x16") = 2;
		uint64_t err;
		__asm__ volatile("svc #0x80\n\tcset %2, cs" : "+r"(x0), "+r"(x1), "=&r"(err) : "r"(x16) : "memory", "cc");
		uint64_t pid = x0, child = x1;
		if (!err && child == 1)
			leave(rounds(p, 77) ? 5 : 6);
		int ok = rounds(p, 777), status = -1;
		check("parent", !err && ok);
		struct ret r;
		do
			r = SYS(7, pid, &status, 0, 0, 0, 0);
		while (r.err && r.v == 4);
		check("child", !r.err && r.v == pid && status == 5 << 8);
	} else if (starts(a, "long")) {
		for (int i = 0; i < 3; i++) {
			p[0] = 9 + (uint64_t)i;
			uint64_t w = want(p[0]);
			check("without a branch", long_(p) == w && p[1] == w);
		}
	} else if (starts(a, "heavy")) {
		for (int i = 0; i < 8; i++)
			p[i] = 0x0123456789abcdefull * (uint64_t)(i + 1);
		heavy(p);
		int ok = 1;
		for (int i = 0; i < 8; i++)
			ok &= p[i] == 0x0123456789abcdefull * (uint64_t)(i + 1);
		check("largest loads and stores", ok);
	} else {
		uint64_t at = FAKE_CODE_AT + 0x100000, task = SYS(-28, 0, 0, 0, 0, 0, 0).v;
		if (starts(a, "unmap"))
			SYS(73, at, 0x4000, 0, 0, 0, 0);
		else if (starts(a, "protect"))
			SYS(74, at, 0x4000, 1, 0, 0, 0);
		else if (starts(a, "over"))
			SYS(197, at, 0x4000, 3, 0x1012, -1, 0);
		else if (starts(a, "free"))		/* mach_vm_deallocate */
			SYS(-12, task, at, 0x4000, 0, 0, 0);
		else if (starts(a, "rights"))		/* mach_vm_protect */
			SYS(-14, task, at, 0x4000, 0, 1, 0);
		out("not stopped BAD\n");
		leave(3);
	}
	out(bad ? "FILL FAIL\n" : "FILL PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
