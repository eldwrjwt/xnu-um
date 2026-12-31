/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * pf: exact guest registers at a faulting load or store in the middle of a translated block (arm64 Darwin, under a64run).
 * Each case is one straight run of instructions: registers are written before the access, some of them again after it.
 * The signal handler must see the values from before the access, the pc of the access and the flags set before it (read
 * after the access, by a cset: flags that nothing reads may be left out, as an engine that drops dead flags does). */
#pragma clang diagnostic ignored "-Wunused-function"	/* rt.h helpers that only bench.c uses */
#include "rt.h"

static inline long sys6(long nr, long a, long b, long c, long d, long e, long f)
{
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e, x5 __asm__("x5") = f, x16 __asm__("x16") = nr;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc");
	return x0;
}

struct act { void *handler, *tramp; uint32_t mask; int flags; };
struct sinfo { int signo, err, code, pid, uid, status; void *addr; };
struct mctx { uint64_t far; uint32_t esr, exc; uint64_t x[31], sp, pc; uint32_t cpsr, flags; };
struct uctx { int onstack; uint32_t mask; uint64_t ss_sp, ss_size; int ss_flags, pad; uint64_t link, mcsize; struct mctx *mc; };
typedef void handler_t(int, struct sinfo *, struct uctx *);

static volatile uint64_t g_x[31], g_pc, g_nzcv, g_far;
static volatile int g_sig, g_mode;	/* mode 1: make the page writable, the access runs again; mode 2: step over it */
static volatile uint64_t g_page;
static int g_bad;
/* a page of its own for case 9 (no access at all), reached by adrp */
uint8_t g_np[0x8000] __attribute__((aligned(0x4000), used));

__attribute__((noreturn, used)) static void tramp(handler_t *h, int style, int sig, struct sinfo *si, struct uctx *uc, uint64_t token)
{
	(void)style;
	h(sig, si, uc);
	sys6(184, (long)uc, 0x1e, (long)token, 0, 0, 0);
	rt_exit(96);
}

static void on_fault(int sig, struct sinfo *si, struct uctx *uc)
{
	(void)si;
	g_sig = sig;
	for (int i = 0; i < 31; i++)
		g_x[i] = uc->mc->x[i];
	g_pc = uc->mc->pc;
	g_nzcv = uc->mc->cpsr >> 28;
	g_far = uc->mc->far;
	if (g_mode == 1)
		sys6(74, (long)g_page, 0x4000, 3, 0, 0, 0);
	else
		uc->mc->pc += 4;
}

static void check(const char *what, int ok)
{
	rt_puts(what);
	rt_puts(ok ? " ok\n" : " BAD\n");
	g_bad |= !ok;
}

static void want(const char *what, uint64_t got, uint64_t exp)
{
	if (got == exp) {
		check(what, 1);
		return;
	}
	rt_puts(what);
	rt_puts(": got ");
	rt_puthex(got);
	rt_puts(" expected ");
	rt_puthex(exp);
	rt_puts(" BAD\n");
	g_bad = 1;
}

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	struct act a = { (void *)on_fault, (void *)tramp, 0, 0x440 };
	check("sigaction 11", sys6(46, 11, (long)&a, 0, 0, 0, 0) == 0);
	check("sigaction 10", sys6(46, 10, (long)&a, 0, 0, 0, 0) == 0);
	g_page = (uint64_t)sys6(197, 0, 0x4000, 1, 0x1002, -1, 0);	/* read only */
	check("mmap", g_page && !(g_page & 0x3fff));

	/* 1: a store to a read-only page; x9 written twice before it, x9 and x11 again after it; flags from subs */
	uint64_t at, after9, after11;
	g_mode = 1;
	__asm__ volatile(
		"mov x9, #1\n\tmov x10, #2\n\tadd x9, x9, #10\n\tmov x11, #5\n\tsubs x12, x11, #6\n\t"
		"adr %0, 1f\n"
		"1:\tstr x10, [%3, #16]\n\tcset x7, mi\n\t"
		"mov x9, #99\n\tmov x11, #98\n\tadds x12, x11, x11\n\t"
		"mov %1, x9\n\tmov %2, x11"
		: "=&r"(at), "=&r"(after9), "=&r"(after11) : "r"(g_page) : "x9", "x10", "x11", "x12", "x7", "cc", "memory");
	check("store fault taken", g_sig == 11 || g_sig == 10);
	want("store: x9 written twice before", g_x[9], 11);
	want("store: x10", g_x[10], 2);
	want("store: x11 before its later write", g_x[11], 5);
	want("store: x12", g_x[12], (uint64_t)-1);
	want("store: pc at the store", g_pc, at);
	want("store: flags from subs (N)", g_nzcv, 8);
	want("store: fault address", g_far, g_page + 16);
	want("store: ran again after the repair", ((volatile uint64_t *)g_page)[2], 2);
	want("store: x9 after", after9, 99);
	want("store: x11 after", after11, 98);

	/* 2: a load from an unmapped address, stepped over; x13 and x14 written before and after; flags Z and C from cmp */
	uint64_t at2, after13;
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		"mov x13, #7\n\tmov x14, #0x1234\n\tmov x15, #3\n\tlsl x13, x13, #4\n\tcmp x15, #3\n\t"
		"adr %0, 1f\n"
		"1:\tldr x15, [%2]\n\tcset x7, eq\n\t"
		"mov x13, #8\n\tmov x14, #9\n\tcmn x13, #1\n\t"
		"mov %1, x13"
		: "=&r"(at2), "=&r"(after13) : "r"(16ull) : "x13", "x14", "x15", "x7", "cc", "memory");
	check("load fault taken", g_sig == 11 || g_sig == 10);
	want("load: x13 written twice before", g_x[13], 0x70);
	want("load: x14 before its later write", g_x[14], 0x1234);
	want("load: x15 not yet loaded", g_x[15], 3);
	want("load: pc at the load", g_pc, at2);
	want("load: flags from cmp (Z, C)", g_nzcv, 6);
	want("load: x13 after", after13, 8);

	/* 3: a load pair with writeback through a register that is also changed just before */
	uint64_t at3;
	g_sig = 0;
	__asm__ volatile(
		"mov x16, #16\n\tadd x16, x16, #8\n\tmov x17, #0x55\n\t"
		"adr %0, 1f\n"
		"1:\tldp x17, x7, [x16, #8]!\n\t"
		"mov x16, #0\n\tmov x17, #0"
		: "=&r"(at3) : : "x7", "x16", "x17", "cc", "memory");
	check("pair fault taken", g_sig == 11 || g_sig == 10);
	want("pair: base not written back", g_x[16], 24);
	want("pair: x17 not loaded", g_x[17], 0x55);
	want("pair: pc", g_pc, at3);

	/* 4: LSE ldadd to the page made read-only again (one locked add); the destination keeps its old value */
	uint64_t at4, old4;
	check("mprotect ro", sys6(74, (long)g_page, 0x4000, 1, 0, 0, 0) == 0);
	g_mode = 1;
	g_sig = 0;
	__asm__ volatile(
		".arch_extension lse\n\t"
		"mov x9, #3\n\tmov x10, #40\n\tadd x9, x9, #4\n\tmov x11, #5\n\tadd x8, %2, #32\n\tsubs x12, x11, #6\n\t"
		"adr %0, 1f\n"
		"1:\tldaddal x10, x11, [x8]\n\tcset x7, mi\n\t"
		"mov %1, x11\n\tmov x9, #99\n\tmov x11, #98\n\tadds x12, x11, x11"
		: "=&r"(at4), "=&r"(old4) : "r"(g_page) : "x8", "x9", "x10", "x11", "x12", "x7", "cc", "memory");
	check("ldadd fault taken", g_sig == 11 || g_sig == 10);
	want("ldadd: x9", g_x[9], 7);
	want("ldadd: x10 operand", g_x[10], 40);
	want("ldadd: x11 not yet written", g_x[11], 5);
	want("ldadd: pc", g_pc, at4);
	want("ldadd: flags from subs (N)", g_nzcv, 8);
	want("ldadd: fault address", g_far, g_page + 32);
	want("ldadd: old value after the repair", old4, 0);
	want("ldadd: memory after the repair", ((volatile uint64_t *)g_page)[4], 40);

	/* 5: LSE ldset (compare-exchange loop: the load works, the locked write faults) on the read-only page */
	uint64_t at5, old5;
	check("mprotect ro 2", sys6(74, (long)g_page, 0x4000, 1, 0, 0, 0) == 0);
	g_sig = 0;
	__asm__ volatile(
		".arch_extension lse\n\t"
		"mov x13, #6\n\tmov x14, #0x300\n\tadd x8, %2, #48\n\tmov x15, #1\n\tcmp x15, #1\n\t"
		"adr %0, 1f\n"
		"1:\tldsetal w14, w15, [x8]\n\tcset x7, eq\n\t"
		"mov %1, x15\n\tmov x13, #0\n\tmov x15, #0"
		: "=&r"(at5), "=&r"(old5) : "r"(g_page) : "x8", "x13", "x14", "x15", "x7", "cc", "memory");
	check("ldset fault taken", g_sig == 11 || g_sig == 10);
	want("ldset: x13", g_x[13], 6);
	want("ldset: x14 operand", g_x[14], 0x300);
	want("ldset: x15 not yet written", g_x[15], 1);
	want("ldset: pc", g_pc, at5);
	want("ldset: flags from cmp (Z, C)", g_nzcv, 6);
	want("ldset: old value after the repair", old5, 0);
	want("ldset: memory after the repair", ((volatile uint32_t *)g_page)[12], 0x300);

	/* 6: LSE casal on an unmapped address, stepped over: the compare register is not written */
	uint64_t at6;
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		".arch_extension lse\n\t"
		"mov x13, #0x77\n\tmov x14, #0x88\n\tmov x8, #32\n\tcmn x13, #1\n\t"
		"adr %0, 1f\n"
		"1:\tcasal x13, x14, [x8]\n\tcset x7, ne\n\t"
		"mov x13, #0\n\tmov x14, #0"
		: "=&r"(at6) : : "x8", "x13", "x14", "x7", "cc", "memory");
	check("cas fault taken", g_sig == 11 || g_sig == 10);
	want("cas: x13 compare value", g_x[13], 0x77);
	want("cas: x14", g_x[14], 0x88);
	want("cas: pc", g_pc, at6);
	want("cas: flags from cmn", g_nzcv, 0);

	/* 7: loads and a store through a tagged pointer (top byte ignored) work, with no signal */
	uint64_t v7, v7b;
	g_sig = 0;
	((volatile uint64_t *)g_page)[8] = 0x1122334455667788ull;
	__asm__ volatile(
		"mov x8, #0x5a00000000000000\n\torr x8, x8, %2\n\t"
		"ldr %0, [x8, #64]\n\tmov x9, #0x66\n\tstr x9, [x8, #72]\n\tldrb w9, [x8, #72]\n\tmov %1, x9"
		: "=&r"(v7), "=&r"(v7b) : "r"(g_page) : "x8", "x9", "memory");
	want("tagged: no signal", g_sig, 0);
	want("tagged: load", v7, 0x1122334455667788ull);
	want("tagged: store and load back", v7b, 0x66);

	/* 8: a load above the 47-bit user range (non-canonical on x86_64), stepped over */
	uint64_t at8;
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		"mov x13, #0x31\n\tmov x14, #0x800000000000\n\tadd x14, x14, #8\n\tcmp x13, #0x40\n\t"
		"adr %0, 1f\n"
		"1:\tldr x13, [x14]\n\tcset x7, mi\n\t"
		"mov x13, #0\n\tmov x14, #0"
		: "=&r"(at8) : : "x13", "x14", "x7", "cc", "memory");
	check("high fault taken", g_sig == 11 || g_sig == 10);
	want("high: x13 not loaded", g_x[13], 0x31);
	want("high: x14 address", g_x[14], 0x800000000008ull);
	want("high: pc", g_pc, at8);
	want("high: flags from cmp (N)", g_nzcv, 8);

	/* 9: a refused load into its own address register: ldr x0, [x0], the address written just before (mov, then adrp) */
	uint64_t at9, at9b;
	check("mprotect none", sys6(74, (long)g_np, 0x4000, 0, 0, 0, 0) == 0);
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		"mov x0, %1\n\tadd x0, x0, #8\n\t"
		"adr %0, 1f\n"
		"1:\tldr x0, [x0]\n\t"
		"mov x0, #0"
		: "=&r"(at9) : "r"(g_np) : "x0", "cc", "memory");
	check("own register fault taken", g_sig == 11 || g_sig == 10);
	want("own register: x0 is the address", g_x[0], (uint64_t)g_np + 8);
	want("own register: pc", g_pc, at9);
	g_sig = 0;
	__asm__ volatile(
		"adrp x0, _g_np@PAGE\n\t"
		"adr %0, 1f\n"
		"1:\tldr x0, [x0, _g_np@PAGEOFF]\n\t"
		"mov x0, #0"
		: "=&r"(at9b) : : "x0", "cc", "memory");
	check("adrp fault taken", g_sig == 11 || g_sig == 10);
	want("adrp: x0 is the page address", g_x[0], (uint64_t)g_np);
	want("adrp: pc", g_pc, at9b);

	/* 10: FPSR read between two FP operations in one block sees the first one's flags (inexact, then overflow) */
	uint64_t fs1, fs2;
	double d10 = 1.0, e10 = 1e-30, big = 1e308;
	__asm__ volatile(
		"msr fpsr, xzr\n\t"
		"fadd d2, %d2, %d3\n\t"
		"mrs %0, fpsr\n\t"
		"fmul d3, %d4, %d4\n\t"
		"mrs %1, fpsr\n\t"
		"msr fpsr, xzr"
		: "=&r"(fs1), "=&r"(fs2) : "w"(d10), "w"(e10), "w"(big) : "d2", "d3", "memory");
	want("fpsr: after fadd (IXC)", fs1 & 0x1f, 0x10);
	want("fpsr: after fmul (IXC, OFC)", fs2 & 0x1f, 0x14);

	/* 12: atomics whose address register is also the operand (ldadd) or the compare register (cas), refused */
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		".arch_extension lse\n\t"
		"mov x1, %0\n\t"
		"ldaddal x1, x1, [x1]\n\t"
		"mov x2, %0\n\tmov x3, #5\n\t"
		"casal x2, x3, [x2]\n\t"
		"mov x1, #0\n\tmov x2, #0"
		: : "r"(g_np) : "x1", "x2", "x3", "cc", "memory");
	check("same register atomics: two faults taken", g_sig == 11 || g_sig == 10);
	want("same register cas: x2 is the address", g_x[2], (uint64_t)g_np);
	want("same register cas: x3", g_x[3], 5);
	g_sig = 0;
	uint64_t at12;
	__asm__ volatile(
		".arch_extension lse\n\t"
		"mov x1, %1\n\t"
		"adr %0, 1f\n"
		"1:\tldaddal x1, x1, [x1]\n\t"
		"mov x1, #0"
		: "=&r"(at12) : "r"(g_np) : "x1", "cc", "memory");
	check("same register ldadd: fault taken", g_sig == 11 || g_sig == 10);
	want("same register ldadd: x1 is the address", g_x[1], (uint64_t)g_np);
	want("same register ldadd: pc", g_pc, at12);

	/* 13: a scalar FP conversion right after a q load looks at element 0 only: the other elements are signalling NaNs,
	 * which must not raise the invalid flag (the merged engine with d1 hands over the load's register) */
	static const uint32_t q13s[4] __attribute__((aligned(16))) = {0x3f800000, 0x7f800001, 0x7f800001, 0x7f800001};
	static const uint16_t q13h[8] __attribute__((aligned(16))) = {0x3c00, 0x7c01, 0x7c01, 0x7c01, 0x7c01, 0x7c01, 0x7c01, 0x7c01};
	uint64_t f13a, f13b, f13c;
	__asm__ volatile(
		"msr fpsr, xzr\n\t"
		"ldr q0, [%3]\n\t"
		"fcvt h1, s0\n\t"
		"mrs %0, fpsr\n\t"
		"msr fpsr, xzr\n\t"
		"ldr q0, [%4]\n\t"
		"fcvt s1, h0\n\t"
		"mrs %1, fpsr\n\t"
		"msr fpsr, xzr\n\t"
		"ldr q0, [%4]\n\t"
		"fcvt d1, h0\n\t"
		"mrs %2, fpsr\n\t"
		"msr fpsr, xzr"
		: "=&r"(f13a), "=&r"(f13b), "=&r"(f13c) : "r"(q13s), "r"(q13h) : "v0", "v1", "memory");
	want("fcvt h, s after a q load: fpsr", f13a & 0x9f, 0);
	want("fcvt s, h after a q load: fpsr", f13b & 0x9f, 0);
	want("fcvt d, h after a q load: fpsr", f13c & 0x9f, 0);

	/* 14: a casp_miss block, mirrored instruction for instruction (sp-based, as compiled), in 7 variants with 0..6 more
	 * values live across the CASP (x13..x17, x19, x20: read before it, mixed in after it), so that one register pick cannot hide
	 * it. x0's value is also x4's; CASP's slow path may spill it; CASP writes x4; x0 is then used again
	 * under register pressure. The merged engine let a spilled value keep x4 as its home and later read x4's new value for x0.
	 * sp first goes down 256 bytes, clear of the red zone. FNV-1a over x0, x2, x3, the two memory words, then the extras. */
#define PF14_MIX(x, w) \
	"and x12, " x ", #0xff\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" PF14_REST(x, w)
#define PF14_REST(x, w) \
	"ubfx x12, " x ", #8, #8\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"ubfx x12, " x ", #16, #8\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"lsr w12, " w ", #24\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"ubfx x12, " x ", #32, #8\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"ubfx x12, " x ", #40, #8\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"ubfx x12, " x ", #48, #8\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t" \
	"lsr x12, " x ", #56\n\teor x9, x9, x12\n\tmul x9, x9, x8\n\t"
#define PF14(N) do { \
	const uint64_t a = 0x0123456789abcdefull, b = 0x5a5a00001234f00dull, h0 = 0xcbf29ce484222325ull; \
	uint64_t r = 0, e = h0; \
	const uint64_t v[12] = {a, b, ~b, b, ~b, a + 17, a + 18, a + 19, a + 20, a + 21, a + 22, a + 23}; \
	for (int k = 0; k < 5 + (N); k++) \
		for (int i = 0; i < 8; i++) \
			e = (e ^ ((v[k] >> (8 * i)) & 0xff)) * 0x100000001b3ull; \
	__asm__ volatile( \
		".arch_extension lse\n\t" \
		".set pf14n, " #N "\n\t" \
		"mov x0, %1\n\tmov x1, %2\n\tmov x2, %3\n\t" \
		"add x13, x0, #1\n\tadd x14, x0, #2\n\tadd x15, x0, #3\n\tadd x16, x0, #4\n\t" \
		"add x17, x0, #5\n\tadd x19, x0, #6\n\tadd x20, x0, #7\n\t" \
		"sub sp, sp, #256\n\t" \
		"b 1f\n" \
		"1:\tmov x8, x2\n\t" \
		"mov x2, x1\n\t" \
		"mov x4, x0\n\t" \
		"mvn x3, x2\n\t" \
		".if pf14n > 0\n\tadd x13, x13, #16\n\t.endif\n\t" \
		".if pf14n > 1\n\tadd x14, x14, #16\n\t.endif\n\t" \
		".if pf14n > 2\n\tadd x15, x15, #16\n\t.endif\n\t" \
		".if pf14n > 3\n\tadd x16, x16, #16\n\t.endif\n\t" \
		".if pf14n > 4\n\tadd x17, x17, #16\n\t.endif\n\t" \
		".if pf14n > 5\n\tadd x19, x19, #16\n\t.endif\n\t" \
		"stp x2, x3, [sp, #-16]!\n\t" \
		"mov x1, sp\n\t" \
		"mvn x5, x4\n\t" \
		"casp x4, x5, x2, x3, [x1]\n\t" \
		"and x9, x0, #0xff\n\t" \
		"eor x9, x9, x8\n\t" \
		"mov x8, #0x1b3\n\tmovk x8, #0x100, lsl #32\n\t" \
		"mul x9, x9, x8\n\t" \
		PF14_REST("x0", "w0") \
		PF14_MIX("x2", "w2") \
		PF14_MIX("x3", "w3") \
		"ldr x11, [sp, #8]\n\t" \
		"ldr x10, [sp]\n\t" \
		"add sp, sp, #16\n\t" \
		PF14_MIX("x10", "w10") \
		PF14_MIX("x11", "w11") \
		".if pf14n > 0\n\t" PF14_MIX("x13", "w13") ".endif\n\t" \
		".if pf14n > 1\n\t" PF14_MIX("x14", "w14") ".endif\n\t" \
		".if pf14n > 2\n\t" PF14_MIX("x15", "w15") ".endif\n\t" \
		".if pf14n > 3\n\t" PF14_MIX("x16", "w16") ".endif\n\t" \
		".if pf14n > 4\n\t" PF14_MIX("x17", "w17") ".endif\n\t" \
		".if pf14n > 5\n\t" PF14_MIX("x19", "w19") ".endif\n\t" \
		"add sp, sp, #256\n\t" \
		"mov %0, x9" \
		: "=r"(r) : "r"(a), "r"(b), "r"(h0) \
		: "x0", "x1", "x2", "x3", "x4", "x5", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", \
		  "x19", "x20", "cc", "memory"); \
	want("casp miss, x0 used after, " #N " more live: hash", r, e); } while (0)
	PF14(0); PF14(1); PF14(2); PF14(3); PF14(4); PF14(5); PF14(6);

	/* 15: a compare, then a load or store (8 to 64 bits) that goes to the slow path and works, then two csets on the compare's
	 * flags (the abort check after a slow-path access tests the halt word and must not leave its own flags behind).
	 * Two ways to the slow path: the page faults once and the handler repairs it (made readable and writable, the access runs
	 * again), and a tagged address (top byte ignored), which the inline range check sends to the callbacks with no signal.
	 * Case 1 checks the flags only at the fault. Each runs after cmp 3,3 (eq, hs, pl) and after cmp 3,4 (ne, lo, mi): the halt test
 * leaves ZF=1 CF=0 SF=0, which matches eq/hs/pl by chance, so only the second compare shows flags that were lost. */
	g_mode = 1;
#define PF15(name, insn, load, want_val, tag, fault) do { PF15K(name, insn, load, want_val, tag, fault, 3); \
	PF15K(name " (cmp 3,4)", insn, load, want_val, tag, fault, 4); } while (0)
#define PF15K(name, insn, load, want_val, tag, fault, K) do { \
	uint64_t eq = 0, hs = 0, mi = 0, got = 0; \
	sys6(74, (long)g_page, 0x4000, 3, 0, 0, 0); \
	((volatile uint64_t *)g_page)[3] = 0x8877665544332211ull; \
	((volatile uint64_t *)g_page)[4] = 0; \
	if (fault) \
		sys6(74, (long)g_page, 0x4000, 0, 0, 0, 0); \
	g_sig = 0; \
	__asm__ volatile( \
		"mov x15, #3\n\tmov x10, %4\n\tmov x8, %5\n\tmov x9, #0\n\tcmp x15, #" #K "\n\t" \
		insn "\n\t" \
		"cset x7, eq\n\tcset x6, hs\n\tcset x5, mi\n\t" \
		"mov %0, x7\n\tmov %1, x6\n\tmov %2, x5\n\tmov %3, x9" \
		: "=&r"(eq), "=&r"(hs), "=&r"(mi), "=&r"(got) : "r"(0xa1b2c3d4e5f60718ull), "r"(g_page | (tag)) \
		: "x5", "x6", "x7", "x8", "x9", "x10", "x15", "cc", "memory"); \
	if (fault) \
		check(name ": fault taken, then it ran", g_sig == 11 || g_sig == 10); \
	else \
		want(name ": no signal", g_sig, 0); \
	want(name ": eq after the access", eq, (K) == 3); \
	want(name ": hs after the access", hs, (K) == 3); \
	want(name ": mi after the access", mi, (K) == 4); \
	want(name ": value", (load) ? got : ((volatile uint64_t *)g_page)[4], want_val); } while (0)
#define PF15_ALL(how, tag, fault) do { \
	PF15("ldrb " how, "ldrb w9, [x8, #24]", 1, 0x11, tag, fault); \
	PF15("ldrh " how, "ldrh w9, [x8, #24]", 1, 0x2211, tag, fault); \
	PF15("ldr w " how, "ldr w9, [x8, #24]", 1, 0x44332211, tag, fault); \
	PF15("ldr x " how, "ldr x9, [x8, #24]", 1, 0x8877665544332211ull, tag, fault); \
	PF15("strb " how, "strb w10, [x8, #32]", 0, 0x18, tag, fault); \
	PF15("strh " how, "strh w10, [x8, #32]", 0, 0x0718, tag, fault); \
	PF15("str w " how, "str w10, [x8, #32]", 0, 0xe5f60718, tag, fault); \
	PF15("str x " how, "str x10, [x8, #32]", 0, 0xa1b2c3d4e5f60718ull, tag, fault); } while (0)
	PF15_ALL("once faulting", 0, 1);
	PF15_ALL("tagged", 0x5a00000000000000ull, 0);
	sys6(74, (long)g_page, 0x4000, 3, 0, 0, 0);

	/* 11: flags that nothing reads before they are set again (dead): a known difference (docs/README.md), reported only */
	g_mode = 2;
	g_sig = 0;
	__asm__ volatile(
		"mov x11, #5\n\tsubs x12, x11, #6\n\t"
		"1:\tldr x13, [%0]\n\t"
		"adds x12, x11, x11"
		: : "r"(16ull) : "x11", "x12", "x13", "cc", "memory");
	check("dead flags fault taken", g_sig == 11 || g_sig == 10);
	rt_puts("note: dead flags at the fault: NZCV ");
	rt_puthex(g_nzcv);
	rt_puts(g_nzcv == 8 ? " (as arm64)\n" : " (arm64: 8; known difference, not counted)\n");

	rt_puts(g_bad ? "PF FAIL\n" : "PF PASS\n");
	rt_exit(g_bad);
}

RT_START;
