/* ipload.c on x86_64: the entry point and a raw system call, before relocation. Copyright (c) 2026 xnu-um contributors.
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_IPSTART_H
#define UM_IPSTART_H
__asm__(".text\n.globl um_ip_start\num_ip_start:\n\txor %ebp, %ebp\n\tmov %rsp, %rdi\n\tmov %rdx, %r12\n\tmov %rsp, %rbx\n"
	"\tand $-16, %rsp\n\tcall um_ip_place\n\tmov %rbx, %rsp\n\tmov %r12, %rdx\n\tjmp *%rax\n");
static inline __attribute__((always_inline)) long sc6(long n, long a, long b, long c, long d, long e, long f)
{
	long r;
	register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return r;
}
#endif
