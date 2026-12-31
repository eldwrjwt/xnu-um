/* ipload.c on arm64: the entry point and a raw system call, before relocation. Copyright (c) 2026 xnu-um contributors.
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_IPSTART_H
#define UM_IPSTART_H
/* x0 at entry is what _start wants from the loader (0 in a static program); sp is the argument block */
__asm__(".text\n.globl um_ip_start\n.type um_ip_start, %function\num_ip_start:\n\thint #34\n\tmov x29, #0\n\tmov x30, #0\n\tmov x19, x0\n\tmov x0, sp\n"
	"\tbl um_ip_place\n\tmov x16, x0\n\tmov x0, x19\n\tmov x29, #0\n\tmov x30, #0\n\tbr x16\n");
static inline __attribute__((always_inline)) long sc6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
		x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
	return x0;
}
#endif
