/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Instruction self-check. Each case runs one instruction on fixed inputs and prints "name hash".
 * The lines must be identical under a64run (Darwin build) and qemu-aarch64 (Linux build).
 * Checks with a known right answer (exclusives, threads, PAC round trip) print ok/BAD and set the exit code. */
#include "os.h"

static int bad;

static void line(const char *name, uint64_t h)
{
	char b[80];
	int n = 0;
	while (*name && n < 50)
		b[n++] = *name++;
	b[n++] = ' ';
	for (int i = 60; i >= 0; i -= 4)
		b[n++] = "0123456789abcdef"[(h >> i) & 15];
	b[n++] = '\n';
	b[n] = 0;
	os_puts(b);
}

static void check(const char *name, int ok)
{
	os_puts(name);
	os_puts(ok ? " ok\n" : " BAD\n");
	if (!ok)
		bad = 1;
}

static uint64_t mix(uint64_t h, uint64_t v)
{
	for (int i = 0; i < 8; i++, v >>= 8)
		h = (h ^ (v & 255)) * 0x100000001b3ull;
	return h;
}
#define H0 0xcbf29ce484222325ull

static const uint64_t in[] = {
	0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000ull, 0xffffffffull,
	0x7fffffffffffffffull, 0x8000000000000000ull, 0xffffffffffffffffull, 0x0123456789abcdefull,
	0x3ff0000000000000ull, 0xc008000000000000ull, 0x7ff0000000000000ull, 0x7ff8000000000000ull,
	0x3f800000c0400000ull, 0x7f8000003f000000ull, 0x3c00c2007c004248ull, 0x41e0000000200000ull,
};
#define N ((int)(sizeof in / sizeof in[0]))

/* General registers: x0, x1 in, x0 and flags out. */
#define G(fn, insn) static uint64_t fn(uint64_t a, uint64_t b, uint64_t h) { \
	register uint64_t x0 __asm__("x0") = a; register uint64_t x1 __asm__("x1") = b; uint64_t f; \
	__asm__ volatile("msr nzcv, xzr\n\t" insn "\n\tmrs %2, nzcv" : "+r"(x0), "+r"(x1), "=r"(f) : : "x2", "x3", "cc"); \
	return mix(mix(h, x0), f); }
/* Memory: x1 -> 16 aligned bytes, x0 operand, x2 compare value; x0, x2 and memory out. */
#define M(fn, insn) static uint64_t fn(uint64_t a, uint64_t b, uint64_t h) { \
	_Alignas(16) uint64_t m[2] = { b, ~b }; \
	register uint64_t x0 __asm__("x0") = a; register uint64_t *x1 __asm__("x1") = m; \
	register uint64_t x2 __asm__("x2") = b; register uint64_t x3 __asm__("x3") = ~b; \
	register uint64_t x4 __asm__("x4") = a; register uint64_t x5 __asm__("x5") = ~a; \
	__asm__ volatile(insn : "+r"(x0), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5) : "r"(x1) : "memory", "cc"); \
	return mix(mix(mix(mix(mix(h, x0), x2), x3), m[0]), m[1]); }
/* Vectors: v0 (accumulator), v1, v2 in; v0 out. Default NaN on, so NaN payload rules do not matter here. */
#define V(fn, insn) static uint64_t fn(uint64_t a, uint64_t b, uint64_t h) { \
	_Alignas(16) uint64_t m[6] = { a ^ b, a, a, b, b, a }; \
	__asm__ volatile("mov x3, #0x2000000\n\tmsr fpcr, x3\n\tldp q0, q1, [%0]\n\tldr q2, [%0, #32]\n\t" insn \
	"\n\tstr q0, [%0]\n\tmsr fpcr, xzr" : : "r"(m) : "x3", "v0", "v1", "v2", "v3", "memory", "cc"); \
	return mix(mix(h, m[0]), m[1]); }

#include "cases.inc"
#undef G
#undef M
#undef V

/* An arm64e program calls only signed pointers. Those in our tables are not signed: a static image has nobody to do it. */
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#define TABLE_FN(f) ((__typeof__(f))__builtin_ptrauth_sign_unauthenticated((void *)(f), 0, 0))
#endif
#endif
#ifndef TABLE_FN
#define TABLE_FN(f) (f)
#endif
struct tcase { const char *name; uint64_t (*fn)(uint64_t, uint64_t, uint64_t); };
static const struct tcase cases[] = {
#define G(fn, insn) { #fn, fn },
#define M(fn, insn) { #fn, fn },
#define V(fn, insn) { #fn, fn },
#include "cases.inc"
};

/* ---- edge values: every pair of them, in four rounding modes, with FZ16 and default NaN on and off ---- */
static const uint16_t eh[32] = {
	0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x83ff, 0x0400, 0x8400, 0x3c00, 0xbc00, 0x3c01, 0x3bff, 0x3800, 0xb800, 0x3e00, 0xc100,
	0x7bff, 0xfbff, 0x77ff, 0x7c00, 0xfc00, 0x7e00, 0xfe01, 0x7c01, 0xfd55, 0x5bff, 0x7800, 0x1400, 0x9401, 0x3555, 0x4900, 0xc8ff,
};
static const uint32_t es[32] = {
	0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x00800000, 0x3f800000, 0xbf800000, 0x3f7fffff, 0x7f7fffff, 0xff7fffff, 0x7f800000,
	0xff800000, 0x7fc00000, 0xffc00001, 0x7f800001, 0xffa00000, 0x33800000, 0xb3800001, 0x477fe000, 0xc77fe000, 0x38800000, 0x40490fdb,
	0x4f7fc010, 0xcf7fc010, 0x33000000, 0xb3000000, 0x3f000000, 0xc0200000, 0x4b800001, 0x3eaaaaab, 0x7e967699, 0xfe967699,
};
static const uint32_t ei[32] = {
	0, 1, 0xffffffff, 2, 0x7fff, 0x8000, 0xffff8000, 0x7fffffff, 0x80000000, 0x80000001, 0x7ffffffe, 0x40000000, 0xc0000000, 0x3fffffff,
	0x00010000, 0x80008000, 0x7fff7fff, 0x80007fff, 0x7fff8000, 0x40004000, 0xc000c000, 0x00018001, 0x12345678, 0xedcba988, 0x55555555,
	0xaaaaaaaa, 0x0000ffff, 0xffff0000, 0x20002000, 0x5a827999, 0xa57d8667, 0x80010001,
};
typedef uint64_t (*edge_fn)(uint64_t *, uint64_t);
#define E(kind, fn, insn) static uint64_t fn(uint64_t *m, uint64_t cr) { \
	uint64_t f; \
	__asm__ volatile("msr fpcr, %2\n\tmsr fpsr, xzr\n\tldp q0, q1, [%1]\n\tldr q2, [%1, #32]\n\t" insn \
	"\n\tstr q0, [%1]\n\tmrs %0, fpsr\n\tmsr fpcr, xzr" : "=&r"(f) : "r"(m), "r"(cr) : "x9", "v0", "v1", "v2", "memory", "cc"); \
	return f; }
#include "edges.inc"
#undef E
#define E(kind, fn, insn) { #fn, fn, #kind },
static const struct { const char *name; edge_fn fn; const char *kind; } edge[] = {
#include "edges.inc"
};
#undef E

const char *edge_only;
static int same(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}
static char *hex(char *p, uint64_t v, int digits)
{
	while (digits--)
		*p++ = "0123456789abcdef"[v >> digits * 4 & 15];
	*p++ = ' ';
	return p;
}
static void dump(uint64_t cr, const uint64_t in[6], const uint64_t out[2], uint64_t f)
{
	char b[180], *p = hex(b, cr, 8);
	for (int i = 0; i < 6; i++)
		p = hex(p, in[i ^ 1], 16);
	*p++ = '>';
	*p++ = ' ';
	p = hex(hex(hex(p, out[1], 16), out[0], 16), f, 8);
	p[-1] = '\n';
	*p = 0;
	os_puts(b);
}

static void edges(void)
{
	for (unsigned c = 0; c < sizeof edge / sizeof edge[0]; c++) {
		if (edge_only && !same(edge_only, edge[c].name))
			continue;
		uint64_t h = H0, hf = H0;
		char b[40];
		int n = 0;
		for (int mode = 0; mode < 16; mode++) {
			uint64_t cr = (uint64_t)(mode & 3) << 22 | (uint64_t)(mode >> 2 & 1) << 19 | (uint64_t)(mode >> 3) << 25;
			for (int i = 0; i < 32; i++)
				for (int k = 0; k < 32; k++) {
					union { uint64_t d[6]; uint32_t s[12]; uint16_t h[24]; } m __attribute__((aligned(16)));
					for (int e = 0; e < 8; e++) {
						if (edge[c].kind[0] != 'I') {
							m.h[8 + e] = eh[(i + e) & 31];
							m.h[16 + e] = eh[(i + e + k) & 31];
						}
						if (edge[c].kind[0] == 'H')
							m.h[e] = eh[(i * 3 + e * 5 + k) & 31];
					}
					for (int e = 0; e < 4; e++) {
						if (edge[c].kind[0] == 'I') {
							m.s[4 + e] = ei[(i + e) & 31];
							m.s[8 + e] = ei[(i + e + k) & 31];
						}
						if (edge[c].kind[0] != 'H')
							m.s[e] = (edge[c].kind[0] == 'I' ? ei : es)[(i * 3 + e * 5 + k) & 31];
					}
					uint64_t in[6];
					for (int e = 0; e < 6; e++)
						in[e] = m.d[e];
					uint64_t f = TABLE_FN(edge[c].fn)(m.d, cr);
					if (edge_only)
						dump(cr, in, m.d, f);
					hf = mix(hf, f);
					h = mix(mix(h, m.d[0]), m.d[1]);
				}
		}
		line(edge[c].name, h);
		for (const char *s = edge[c].name; *s && n < 36; s++)
			b[n++] = *s;
		b[n++] = '.';
		b[n++] = 'f';
		b[n] = 0;
		line(b, hf);
	}
}

/* ---- several threads ---- */
#define T 4
#define ROUNDS 200000
static _Alignas(64) uint64_t c_llsc, c_lse, c_cas, lock, c_lock;
static _Alignas(16) uint64_t pair[2];
static _Alignas(64) uint64_t aba_word, aba_bad;

static void worker(int id)
{
	(void)id;
	for (int i = 0; i < ROUNDS; i++) {
		uint64_t t, u;
		uint32_t s;
		__asm__ volatile("1: ldaxr %0, [%2]\n\tadd %0, %0, #1\n\tstlxr %w1, %0, [%2]\n\tcbnz %w1, 1b"
			: "=&r"(t), "=&r"(s) : "r"(&c_llsc) : "memory");
		__asm__ volatile("ldadd %0, xzr, [%1]" : : "r"(1ull), "r"(&c_lse) : "memory");
		do {
			t = u = __atomic_load_n(&c_cas, __ATOMIC_RELAXED);
			__asm__ volatile("casal %0, %1, [%2]" : "+r"(t) : "r"(u + 1), "r"(&c_cas) : "memory");
		} while (t != u);
		/* a 128-bit pair whose halves must always move together */
		__asm__ volatile("1: ldaxp %0, %1, [%3]\n\tadd %0, %0, #1\n\tsub %1, %1, #1\n\t"
			"stlxp %w2, %0, %1, [%3]\n\tcbnz %w2, 1b" : "=&r"(t), "=&r"(u), "=&r"(s) : "r"(pair) : "memory");
		if (t + u != 0)
			__atomic_store_n(&aba_bad, 1, __ATOMIC_RELAXED);
		/* lock with acquire/release, plain counter inside */
		do {
			__asm__ volatile("swpa %1, %0, [%2]" : "=r"(t) : "r"(1ull), "r"(&lock) : "memory");
		} while (t);
		c_lock++;
		__asm__ volatile("stlr xzr, [%0]" : : "r"(&lock) : "memory");
	}
}

/* A store of the SAME value by another thread between ldxr and stxr must make stxr fail on hardware. An engine built on
 * compare-and-swap cannot see it. Reported as information, not as an error: it tells how exact the monitor is. */
static uint32_t aba_turn;
static uint64_t aba_success;
static void aba(int id)
{
	for (int i = 0; i < 1000; i++) {
		if (id == 0) {
			uint64_t t;
			uint32_t s;
			while (__atomic_load_n(&aba_turn, __ATOMIC_ACQUIRE) != 0)
				;
			__asm__ volatile("ldaxr %0, [%2]\n\tmov w3, #1\n\tstlr w3, [%3]\n"
				"1:\tldar w3, [%3]\n\tcmp w3, #2\n\tb.ne 1b\n\tstlxr %w1, %0, [%2]"
				: "=&r"(t), "=&r"(s) : "r"(&aba_word), "r"(&aba_turn) : "w3", "cc", "memory");
			if (s == 0)
				aba_success++;
			__atomic_store_n(&aba_turn, 0, __ATOMIC_RELEASE);
		} else {
			while (__atomic_load_n(&aba_turn, __ATOMIC_ACQUIRE) != 1)
				;
			__atomic_store_n(&aba_word, 0, __ATOMIC_SEQ_CST);
			__atomic_store_n(&aba_turn, 2, __ATOMIC_RELEASE);
		}
	}
}

static void single_exclusive(void)
{
	static _Alignas(64) uint64_t w[16];
	uint64_t t;
	uint32_t s;
	w[0] = 5;
	__asm__ volatile("ldxr %0, [%2]\n\tstxr %w1, %0, [%2]" : "=&r"(t), "=&r"(s) : "r"(w) : "memory");
	check("stxr after ldxr", s == 0 && t == 5);
	__asm__ volatile("ldxr %0, [%2]\n\tclrex\n\tstxr %w1, xzr, [%2]" : "=&r"(t), "=&r"(s) : "r"(w) : "memory");
	check("stxr after clrex fails", s == 1 && w[0] == 5);
	__asm__ volatile("clrex\n\tstxr %w0, xzr, [%1]" : "=&r"(s) : "r"(w) : "memory");
	check("stxr alone fails", s == 1 && w[0] == 5);
	__asm__ volatile("ldxr %0, [%2]\n\tstxr %w1, xzr, [%2]\n\tstxr %w1, xzr, [%2]" : "=&r"(t), "=&r"(s) : "r"(w) : "memory");
	check("second stxr fails", s == 1);
}

static void pac(void)
{
	/* The signature itself differs between implementations, so only its properties are checked. */
	uint64_t p = (uint64_t)(uintptr_t)&bad, a, b, c, d, e;
	int differs = 0;
	for (uint64_t m = 1; m < 33; m++) {
		__asm__ volatile("mov %0, %5\n\tpacda %0, %6\n\tmov %1, %0\n\tautda %1, %6\n\tmov %2, %0\n\txpacd %2\n\t"
			"mov %3, %5\n\tpacdb %3, %6\n\tpacga %4, %5, %6"
			: "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d), "=&r"(e) : "r"(p), "r"(m));
		if (b != p || c != p || (e & 0xffffffffull)) {
			check("pac round trip", 0);
			return;
		}
		differs += (a != p) + (a != d);
	}
	check("pac round trip", 1);
	check("pac really signs", differs > 48);
}

int selfcheck(void)
{
	if (edge_only) {
		edges();
		return 0;
	}
	for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++) {
		uint64_t h = H0;
		for (int i = 0; i < N; i++)
			for (int j = 0; j < N; j++)
				h = TABLE_FN(cases[c].fn)(in[i], in[j], h);
		line(cases[c].name, h);
	}
	single_exclusive();
	pac();
	edges();
	os_threads(T, worker);
	check("threads ldaxr/stlxr", c_llsc == (uint64_t)T * ROUNDS);
	check("threads ldadd", c_lse == (uint64_t)T * ROUNDS);
	check("threads casal", c_cas == (uint64_t)T * ROUNDS);
	check("threads ldaxp/stlxp", pair[0] == (uint64_t)T * ROUNDS && !aba_bad);
	check("threads swpa lock", c_lock == (uint64_t)T * ROUNDS);
	os_threads(2, aba);
	os_puts(aba_success ? "info: stxr can succeed after a same-value store\n" : "info: monitor sees same-value stores\n");
	os_puts(bad ? "SELFCHECK BAD\n" : "SELFCHECK PASS\n");
	return bad;
}
