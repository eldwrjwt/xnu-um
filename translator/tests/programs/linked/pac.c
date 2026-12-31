/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Every form of the pointer signing instructions, with signing off (a64run's default) or on (-K, argument "on"). Our own arm64e program, no libraries.
 * off: signing and checking leave the pointer, also with a wrong modifier; on: right modifiers work, wrong ones do not. xpac and pacga in both. */
#include "sv.h"
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad, on;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
static void hex(uint64_t v) { char b[18]; for (int i = 0; i < 16; i++) b[i] = "0123456789abcdef"[v >> (60 - 4 * i) & 15]; b[16] = '\n', b[17] = 0; out(b); }
static uint64_t g_word[70];

/* p signed with each of eight modifiers, then checked with the right and with a wrong one. A data pointer has 8 signature bits: one try in 256 shows nothing. */
#define PAIR(name, S, A, m, w) do { \
	int right = 0, marked = 0, refused = 0; \
	for (uint64_t i = 0; i < 8; i++) { \
		uint64_t s = P, r, x; \
		__asm__(S " %0" m : "+r"(s) : "r"(M + 16 * i)); r = x = s; \
		__asm__(A " %0" m : "+r"(r) : "r"(M + 16 * i)); __asm__(A " %0" w : "+r"(x) : "r"(M + 16 * i + 1)); \
		right += r == P, marked += s != P, refused += x != P; } \
	check(name, right == 8 && !marked == !on && !refused == !on); } while (0)
/* a call or jump through a signed pointer to "1:", x0 = 7 when it arrived */
#define GO(name, S, B, rest) do { \
	uint64_t ok; \
	__asm__ volatile("adr x9, 1f\n\tmov x10, #0x77\n\tmov %0, #0\n\t" S "\n\t" B "\n\tb 2f\n1:\n\tmov %0, #7\n2:\n\t" rest : "=&r"(ok) : : "x9", "x10", "x11", "x30", "memory"); \
	check(name, ok == 7); } while (0)

__attribute__((noinline)) static uint64_t back(int b)	/* pac*sp with reta* and with aut*sp */
{
	uint64_t v;
	__asm__ volatile("mov x11, x30\n\tbl 3f\n\tb 9f\n"
		"3:\n\ttbnz %w1, #0, 4f\n\tpaciasp\n\tstp x29, x30, [sp, #-16]!\n\tmov %0, #5\n\tldp x29, x30, [sp], #16\n\tretaa\n"
		"4:\n\ttbnz %w1, #1, 5f\n\tpacibsp\n\tmov %0, #5\n\tretab\n"
		"5:\n\tpaciasp\n\tautiasp\n\tpacibsp\n\tautibsp\n\tpaciaz\n\tautiaz\n\tpacibz\n\tautibz\n\tmov %0, #5\n\tret\n"
		"9:\n\tmov x30, x11" : "=&r"(v) : "r"(b) : "x11", "x30", "memory");
	return v;
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	const uint64_t P = (uint64_t)&g_word[2], M = 0x5a5a000012345678;
	on = sp[0] > 1 && starts((const char *)sp[2], "on");
	uint64_t *e = sp + sp[0] + 2, *k;	/* the strings lie as XNU puts them: path, then from the next multiple of 8 arguments and environment, each right behind the one before */
	for (k = e; *k; k++)
		;
	check("start strings upwards", sp[0] == 2 && k[1] < sp[1] && ((k[1] + len((char *)k[1]) + 8) & ~7ull) == sp[1] && sp[1] + len((char *)sp[1]) + 1 == sp[2]
		&& (e == k || e[0] == sp[2] + len((char *)sp[2]) + 1));
	PAIR("pacia autia", "pacia", "autia", ", %1", ", %1");
	PAIR("pacib autib", "pacib", "autib", ", %1", ", %1");
	PAIR("pacda autda", "pacda", "autda", ", %1", ", %1");
	PAIR("pacdb autdb", "pacdb", "autdb", ", %1", ", %1");
	uint64_t s, t, u;
#define ZERO(k) do { int right = 0, marked = 0; for (uint64_t i = 0; i < 8; i++) { const uint64_t p = P + 8 * i; \
	s = p; __asm__("paciz" k " %0\n\tmov %1, %0\n\tautiz" k " %1" : "+r"(s), "=&r"(t)); u = p; \
	__asm__("pacdz" k " %0\n\tautdz" k " %0" : "+r"(u)); right += t == p && u == p, marked += s != p; } \
	check("z forms " k, right == 8 && !marked == !on); } while (0)
	ZERO("a"); ZERO("b");
	GO("blraaz", "paciza x9", "blraaz x9", ""); GO("blrabz", "pacizb x9", "blrabz x9", "");
	GO("braaz", "paciza x9", "braaz x9", ""); GO("brabz", "pacizb x9", "brabz x9", "");
	GO("blraa", "pacia x9, x10", "blraa x9, x10", ""); GO("blrab", "pacib x9, x10", "blrab x9, x10", "");
	GO("braa", "pacia x9, x10", "braa x9, x10", ""); GO("brab", "pacib x9, x10", "brab x9, x10", "");
	if (!on) {	/* a wrong modifier: the branch goes there as if it were plain */
		GO("blraa, other modifier", "pacia x9, x10", "blraa x9, sp", "");
		GO("braa, never signed", "nop", "braa x9, x10", "");
	}
	check("retaa", back(0) == 5); check("retab", back(1) == 5); check("sp and z hints", back(3) == 5);
	for (int i = 0; i < 70; i++)
		g_word[i] = 1000 + (uint64_t)i;
	uint64_t b = P;
	__asm__ volatile("pacdza %0\n\tldraa %1, [%0, #16]" : "+r"(b), "=&r"(t));
	check("ldraa", t == 1004);
	b = P + 512;
	__asm__ volatile("pacdzb %0\n\tldrab %1, [%0, #-512]!" : "+r"(b), "=&r"(t));
	check("ldrab, write back", t == 1002 && b == P);
	s = 0x5a7f000000000000 | P, t = 0x5aff000000000000 | P;	/* xpac: bit 55 picks the half; a data pointer keeps its top byte */
	u = s;
	__asm__("xpaci %0" : "+r"(u));
	check("xpaci, low half", u == P);
	u = t;
	__asm__("xpaci %0" : "+r"(u));
	check("xpaci, high half", u == (0xffff800000000000 | P));
	u = s;
	__asm__("xpacd %0" : "+r"(u));
	check("xpacd, low half", u == (0x5a00000000000000 | P));
	u = t;
	__asm__("xpacd %0" : "+r"(u));
	check("xpacd, high half", u == (0x5aff800000000000 | P));
	__asm__ volatile("mov x11, x30\n\tmov x30, %1\n\txpaclri\n\tmov %0, x30\n\tmov x30, x11" : "=&r"(u) : "r"(s) : "x11", "x30");
	check("xpaclri", u == P);
	__asm__("pacga %0, %2, %3\n\tpacga %1, %2, %3" : "=&r"(t), "=&r"(u) : "r"(0x1122334455667788ull), "r"(M));
	check("pacga: twice the same, low half 0", t == u && !(uint32_t)t && t);
	out("pacga ");
	hex(t);
	out(bad ? "PAC FAIL\n" : on ? "PAC PASS on\n" : "PAC PASS off\n");
	SYS(1, bad != 0, 0, 0, 0, 0, 0);
	__builtin_trap();
}
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
