/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Test of -R with the Linux stand-in (host_linux.c, A64SR_FAKE). Takes the place of the dynamic linker: a64run -R -d reg program TEST.
 * run | second | leave | mainend | facts | again | box: pass; over: must be stopped by a64run. No Apple code. */
#include "sv.h"
#define BASE 0x180000000ull
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
static int region(uint64_t *start) { struct ret r = SYS(294, start, 0, 0, 0, 0, 0); return r.err ? (int)r.v : 0; }

/* plain blr: also as arm64e the region's address is a number, not a signed pointer */
static uint32_t call(uint64_t at, uint64_t a)
{
	register uint64_t x0 __asm__("x0") = a;
	__asm__ volatile("blr %1" : "+r"(x0) : "r"(at) : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory");
	return (uint32_t)x0;
}

static struct thr { uint64_t self; uint64_t tsd[16]; } thr;
static _Alignas(16) char stack[0x20000];
static uint32_t go, here, seen;
__attribute__((noreturn, used)) static void entry(struct thr *t, uint64_t port)
{
	(void)t;
	if (GET(here) == 2) {		/* mainend: the first thread goes, this one goes on and ends the process */
		SET(here, 3);
		for (volatile uint32_t i = 0; i < 30000000; i++)
			;
		struct ret r = SYS(197, 0, 0x4000, 3, 0x1002, -1, 0);
		check("the process goes on without its first thread", !r.err && r.v);
		out(bad ? "REG FAIL\n" : "REG PASS\n");
		leave(bad ? 1 : 7);
	}
	SET(here, 1);
	SET(seen, call(BASE + 8, (uint64_t)&go));
	SYS(361, 0, 0, port, 0, 0, 0);
	leave(97);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	if (sp[0] > 100)	/* as the dynamic linker: the program's header comes first; as a program of its own: not */
		sp++;
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "run";
	uint64_t s = 0;
	if (starts(a, "over")) {	/* a page of our own over the region's code, before the kernel's list is asked for */
		struct ret r = SYS(197, BASE, 0x4000, 3, 0x1012, -1, 0);
		check("own page over the region", !r.err && r.v == BASE);
		*(volatile uint32_t *)BASE = 0x52800120;	/* mov w0, #9 */
		*(volatile uint32_t *)(BASE + 4) = 0xd65f03c0;
		check("read only", !SYS(74, BASE, 0x4000, 1, 0, 0, 0).err);
		check("294", !region(&s));
		call(BASE, 0);
		out("not stopped BAD\n");
		leave(3);
	}
	if (starts(a, "none")) {	/* a kernel without the region: as before -R */
		check("294 finds nothing", region(&s) == 22);
		out(bad ? "REG FAIL\n" : "REG PASS\n");
		leave(bad != 0);
	}
	if (starts(a, "facts")) {	/* the stand-in's numbers for the exec form, which no real machine here has */
		struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } d = { .version = sizeof d };
		check("CPUs", *(volatile uint8_t *)0xFFFFFC034 == 5 && *(volatile uint8_t *)0xFFFFFC036 == 5);
		check("memory", *(volatile uint64_t *)0xFFFFFC038 == 7ull << 30);
		check("start of the system", *(volatile uint64_t *)0xFFFFFC0A0 == 1700000000000000);
		check("register", !SYS(366, entry, 0, sizeof thr, &d, sizeof d, 0).err);
		check("mutex policy", d.pol == 3);
	}
	if (starts(a, "again")) {	/* after call 536 the kernel is asked, no longer exec's page */
		check("294: start", !region(&s) && s == BASE);
		check("536", !SYS(536, 0, 0, 0, 0, 0, 0).err);
	}
	check("294: start", !region(&s) && s == BASE);
	check("region code runs", call(BASE, 0) == 42);
	if (starts(a, "second") || starts(a, "mainend")) {
		static struct __attribute__((packed)) { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } d;
		d.version = sizeof d, d.tsd = offsetof(struct thr, tsd);
		check("register", !SYS(366, entry, 0, sizeof thr, &d, sizeof d, 0).err);
		thr.self = (uint64_t)&thr;
		if (starts(a, "mainend"))
			SET(here, 2);
		check("thread", !SYS(360, entry, 0, stack + sizeof stack, &thr, 0x01000000, 0).err);
		while (!GET(here) || GET(here) == 2)
			;
		if (GET(here) == 3) {	/* bsdthread_terminate, nothing to unmap, nobody waits */
			SYS(361, 0, 0, 0, 0, 0, 0);
			leave(96);
		}
		int e = 0;
		for (int i = 0; i < 2000; i++)
			e |= region(&s);
		SET(go, 1);
		while (!GET(seen))
			;
		check("294 again while a thread runs region code", !e && s == BASE && GET(seen) == 43);
	}
	if (starts(a, "box")) {		/* the kernel refuses every question: exec's answer stays, the program's own calls get the kernel's error */
		check("294 with null is refused", region(0) == 1);
		check("294 again", !region(&s) && s == BASE && call(BASE, 0) == 42);
		struct ret r = SYS(536, 0, 0, 0, 0, 0, 0);
		check("536 is refused", r.err && r.v == 1);
		check("then 294 finds nothing", region(&s) == 22);
	}
	if (starts(a, "leave")) {
		check("294 with null", !region(0));
		struct ret r = SYS(197, BASE, 0x4000, 3, 0x1002, -1, 0);
		check("the addresses stay free of others", !r.err && r.v != BASE);
		r = SYS(197, BASE, 0x4000, 3, 0x1012, -1, 0);
		check("the program itself can map there", !r.err && r.v == BASE);
		check("294 then finds nothing", region(&s) == 22);
	}
	out(bad ? "REG FAIL\n" : "REG PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
