/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A signal that is blocked and only let through by the mask of sigsuspend or pselect, as /usr/bin/time and every shell wait for a child. The handler must
 * run once, see the wait's mask, and the old mask must be back afterwards. Takes the place of the dynamic linker, as reg.c. No Apple code. Last line SIGW PASS. */
#include "sv.h"
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad, right_order;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }
#define BIT(s) (1u << ((s) - 1))
enum { CHLD = 20, USR1 = 30, USR2 = 31 };

void tramp(void);
__asm__(".globl _tramp\n.p2align 2\n_tramp:\n\tmov x19, x4\n\tmov x20, x5\n\tmov x9, x0\n\tmov w0, w2\n\tmov x1, x3\n\tmov x2, x4\n\tblr x9\n"
	"\tmov x0, x19\n\tmov w1, #0x1e\n\tmov x2, x20\n\tmov x16, #184\n\tsvc #0x80\n\tbrk #1\n");
static volatile uint32_t came[32], inside[32], turn[32], turns_so_far;
static uint32_t mask(void) { uint32_t m = 0; SYS(48, 1, 0, &m, 0, 0, 0); return m; }
static void setmask(uint32_t m) { SYS(48, 3, &m, 0, 0, 0, 0); }
__attribute__((used)) static void on(int s, uint64_t *info, uint64_t *uc) { (void)info, (void)uc; came[s]++; inside[s] = mask(); turn[s] = ++turns_so_far; }
static int handler(int sig)
{
	uint64_t h, t;		/* in code, not as constants: nobody relocates this file */
	__asm__("adrp %0, _on@PAGE\n\tadd %0, %0, _on@PAGEOFF\n\tadrp %1, _tramp@PAGE\n\tadd %1, %1, _tramp@PAGEOFF" : "=&r"(h), "=&r"(t));
	struct { uint64_t handler, tramp; uint32_t mask, flags; } a = { h, t, 0, 0x40 };
	return !SYS(46, sig, &a, 0, 0, 0, 0).err;
}
static void clear(void) { for (int i = 0; i < 32; i++) came[i] = inside[i] = turn[i] = 0; turns_so_far = 0; }
static int intr(struct ret r) { return r.err && r.v == 4; }

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	(void)sp;
	uint64_t pid = SYS(20, 0, 0, 0, 0, 0, 0).v;
	struct { int64_t s, ns; } now = { 0, 0 }, soon = { 0, 20000000 }, brief = { 0, 2000000 };
	uint32_t some = BIT(15);
	check("handlers", handler(USR1) && handler(USR2) && handler(CHLD));

	setmask(BIT(USR1));
	SYS(37, pid, USR1, 1, 0, 0, 0);
	check("blocked: not yet", !came[USR1]);
	check("sigsuspend: ends with error 4", intr(SYS(111, 0, 0, 0, 0, 0, 0)));
	check("sigsuspend: the handler ran once", came[USR1] == 1);
	check("sigsuspend: mask in the handler", inside[USR1] == BIT(USR1));
	check("sigsuspend: old mask is back", mask() == BIT(USR1));

	clear();
	SYS(37, pid, USR1, 1, 0, 0, 0);
	check("other mask: ends, handler ran", intr(SYS(111, some, 0, 0, 0, 0, 0)) && came[USR1] == 1);
	check("other mask: seen in the handler, gone afterwards", inside[USR1] == (BIT(USR1) | some) && mask() == BIT(USR1));

	clear();
	setmask(BIT(USR1) | BIT(USR2) | some);
	SYS(37, pid, USR1, 1, 0, 0, 0);
	SYS(37, pid, USR2, 1, 0, 0, 0);
	check("two signals: ends", intr(SYS(111, 0, 0, 0, 0, 0, 0)));
	check("two signals: both handlers ran", came[USR1] == 1 && came[USR2] == 1);
	check("two signals: old mask is back", mask() == (BIT(USR1) | BIT(USR2) | some));

	/* the wait's mask blocks USR1 and lets USR2 in, the old one the other way round: USR2 ends the wait, USR1 comes when the old mask is back */
	int order = 0;
	for (int i = 0; i < 50; i++) {
		clear();
		setmask(BIT(USR2) | BIT(CHLD));
		register uint64_t f0 __asm__("x0") = 0, f1 __asm__("x1") = 0, f16 __asm__("x16") = 2;
		__asm__ volatile("svc #0x80" : "+r"(f0), "+r"(f1) : "r"(f16) : "memory", "cc");
		if (f1) {
			SYS(394, 0, 0, 0, 0, &brief, 0);	/* the parent waits by then, mostly */
			SYS(37, pid, USR1, 1, 0, 0, 0);
			SYS(37, pid, USR2, 1, 0, 0, 0);
			leave(0);
		}
		uint64_t child = f0;
		int st = 0;
		for (int k = 0; k < 100 && !came[USR2]; k++)
			SYS(111, BIT(USR1) | BIT(CHLD), 0, 0, 0, 0, 0);
		SYS(7, child, &st, 0, 0, 0, 0);
		/* a child that was early gave USR1 before the wait: then it came first */
		order += came[USR1] == 1 && came[USR2] == 1 && inside[USR2] == (BIT(USR1) | BIT(USR2) | BIT(CHLD)) && inside[USR1] == (BIT(USR1) | BIT(USR2) | BIT(CHLD)) &&
			mask() == (BIT(USR2) | BIT(CHLD));
		right_order += turn[USR2] == 1 && turn[USR1] == 2;
	}
	check("crossed masks: both handlers, masks right", order == 50);
	check("crossed masks: the wait's signal first", right_order >= 25);

	clear();
	setmask(BIT(CHLD));
	int right = 0, turns = 0;
	for (int i = 0; i < 50; i++) {
		register uint64_t f0 __asm__("x0") = 0, f1 __asm__("x1") = 0, f16 __asm__("x16") = 2;
		__asm__ volatile("svc #0x80" : "+r"(f0), "+r"(f1) : "r"(f16) : "memory", "cc");
		if (f1)
			leave(5);
		uint64_t child = f0;
		uint32_t had = came[CHLD];
		int st = 0;
		for (int k = 0; k < 100 && came[CHLD] == had; k++, turns++)
			SYS(111, 0, 0, 0, 0, 0, 0);
		right += came[CHLD] == had + 1 && SYS(7, child, &st, 0, 0, 0, 0).v == child && st == 5 << 8;
	}
	check("children: each one's signal ends the wait", right == 50 && turns == 50);

	clear();
	setmask(BIT(USR1));
	uint32_t none = 0;
	check("pselect: time over, no error", !SYS(394, 0, 0, 0, 0, &soon, &none).err && soon.ns == 20000000 && !came[USR1] && mask() == BIT(USR1));
	SYS(37, pid, USR1, 1, 0, 0, 0);
	check("pselect: without a mask the signal waits", !SYS(394, 0, 0, 0, 0, &soon, 0).err && !came[USR1]);
	check("pselect: ends with error 4", intr(SYS(394, 0, 0, 0, 0, 0, &none)));
	check("pselect: the handler ran once, masks right", came[USR1] == 1 && inside[USR1] == BIT(USR1) && mask() == BIT(USR1));
	(void)now;
	setmask(0);
	SYS(37, pid, USR1, 1, 0, 0, 0);
	check("not blocked: at once", came[USR1] == 2 && inside[USR1] == BIT(USR1) && !mask());
	out(bad ? "SIGW FAIL\n" : "SIGW PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
