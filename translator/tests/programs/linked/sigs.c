/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * How often does a data pointer signed with one modifier pass the check with another? 65536 pairs. Three counts: checks that gave the plain pointer back; pairs whose
 * two signatures are the same; pairs where one is so and the other is not. And each signature with one of its bits turned over: none may pass. */
#include "sv.h"
static void num(const char *t, uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do b[--i] = (char)('0' + v % 10); while (v /= 10);
	out(t);
	out(b + i);
	out("\n");
}
__attribute__((noreturn, used)) static void cmain(void)
{
	static uint64_t place[512];
	uint64_t passed = 0, same = 0, differ = 0, forged = 0, lost = 0, bits = 0;
	for (uint64_t i = 0; i < 65536; i++) {
		const uint64_t p = (uint64_t)&place[i & 511];
		uint64_t a = p, b = p, c, d;
		__asm__ volatile("pacda %0, %1" : "+r"(a) : "r"(2 * i + 1));
		__asm__ volatile("pacda %0, %1" : "+r"(b) : "r"(2 * i + 2));
		c = a;
		__asm__ volatile("autda %0, %1" : "+r"(c) : "r"(2 * i + 2));
		passed += c == p;
		same += a == b;
		differ += (c == p) != (a == b);
		bits |= a ^ p;
		d = a ^ 1ull << (47 + (i & 7));
		__asm__ volatile("autda %0, %1" : "+r"(d) : "r"(2 * i + 1));
		forged += d == p;
		__asm__ volatile("autda %0, %1" : "+r"(a) : "r"(2 * i + 1));
		lost += a != p;
	}
	num("passed ", passed);
	num("same ", same);
	num("differ ", differ);
	num("forged ", forged);
	num("lost ", lost);
	num("bits ", bits >> 47);
	SYS(1, 0, 0, 0, 0, 0, 0);
	__builtin_trap();
}
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
