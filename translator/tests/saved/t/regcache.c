/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * In the place of the dynamic linker: asks for the shared region (the stand-in of host_linux.c, A64SR_FAKE=cache) and calls two pieces of code in it. No Apple code. */
#include "sv.h"
#define BASE 0x180000000ull
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static uint32_t call(uint64_t at, uint64_t a)
{
	register uint64_t x0 __asm__("x0") = a;
	__asm__ volatile("blr %1" : "+r"(x0) : "r"(at) : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "cc", "memory");
	return (uint32_t)x0;
}
__attribute__((noreturn, used)) static void cmain(void)
{
	uint64_t s = 0;
	uint32_t one = 1;
	struct ret r = SYS(294, &s, 0, 0, 0, 0, 0);
	int ok = !r.err && s == BASE && call(BASE + 0x1000, 0) == 42 && call(BASE + 0x1008, (uint64_t)&one) == 43;
	out(ok ? "REGCACHE PASS\n" : "REGCACHE FAIL\n");
	SYS(1, !ok, 0, 0, 0, 0, 0);
	__builtin_trap();
}
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
