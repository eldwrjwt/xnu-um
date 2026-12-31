/*
 * xnu-um tests/userland shim: entry point, raw Darwin x86_64 syscall / Mach trap stubs, signal
 * trampoline and bsdthread start routine. No libSystem, no dyld (static MH_EXECUTE, LC_UNIXTHREAD).
 * Syscall classes (osfmk/mach/i386/syscall_sw.h): UNIX = 0x2000000 | n (CF set: rax = errno),
 * MACH = 0x1000000 | n (rax = kern_return_t / port name). Args: rdi rsi rdx r10 r8 r9; a Mach trap's
 * 7th argument is read from the user stack at rsp + 8 (mach_call_munger64).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text

/* static executable entry: rsp -> argc, argv[], NULL, envp[], NULL, apple[] (no mach_header: no dyld) */
	.globl _start
_start:
	movq %rsp, %rdi
	andq $-16, %rsp
	callq _um_start_c
	ud2

/* long um_syscall(long n, a, b, c, d, e, f): -errno on error; rdx of the reply in um_last_rdx */
	.globl _um_syscall
_um_syscall:
	movq %rdi, %rax
	orq $0x2000000, %rax
	movq %rsi, %rdi
	movq %rdx, %rsi
	movq %rcx, %rdx
	movq %r8, %r10
	movq %r9, %r8
	movq 8(%rsp), %r9
	syscall
	movq %rdx, _um_last_rdx(%rip)
	jnc 1f
	negq %rax
1:	ret

/* long um_mach_trap(long n, a, b, c, d, e): raw Mach trap, up to 6 arguments */
	.globl _um_mach_trap
_um_mach_trap:
	movq %rdi, %rax
	orq $0x1000000, %rax
	movq %rsi, %rdi
	movq %rdx, %rsi
	movq %rcx, %rdx
	movq %r8, %r10
	movq %r9, %r8
	syscall
	ret

/* kern_return_t um_mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify):
   called from C, so the 7th argument already sits at rsp + 8 */
	.globl _um_mach_msg_trap
_um_mach_msg_trap:
	movq %rcx, %r10
	movl $0x100001f, %eax           /* mach_msg_trap = 31 */
	syscall
	ret

/* sa_tramp for sigaction: the kernel enters with rdi = catcher, rsi = infostyle, rdx = sig,
   rcx = siginfo, r8 = ucontext, r9 = sigreturn token (bsd/dev/i386/unix_signal.c sendsig) */
	.globl _um_sigtramp
_um_sigtramp:
	movq %rdi, %rax
	movq %rsi, %rbx                 /* callee-saved across the handler; sigreturn restores all */
	movq %r8, %r12
	movq %r9, %r13
	movl %edx, %edi
	movq %rcx, %rsi
	movq %r8, %rdx
	andq $-16, %rsp
	callq *%rax                     /* handler(sig, siginfo, ucontext) */
	movq %r12, %rdi                 /* sigreturn(uctx, infostyle, token) */
	movl %ebx, %esi
	movq %r13, %rdx
	movl $0x20000b8, %eax           /* SYS_sigreturn = 184 */
	syscall
	ud2

/* bsdthread_register threadstart: rdi = pthread, rsi = kernel thread port, rdx = func, rcx = arg,
   r8 = stack, r9 = flags. Runs func(arg), then bsdthread_terminate(0, 0, kport, 0). */
	.globl _um_thread_start
_um_thread_start:
	andq $-16, %rsp
	movq %rsi, %rbx
	movq %rcx, %rdi
	callq *%rdx
	xorl %edi, %edi
	xorl %esi, %esi
	movq %rbx, %rdx
	xorl %r10d, %r10d
	movl $0x2000169, %eax           /* SYS_bsdthread_terminate = 361 */
	syscall
	ud2

	.globl _um_wqthread_start
_um_wqthread_start:
	ud2

/* uint64_t um_rdtsc(void) */
	.globl _um_rdtsc
_um_rdtsc:
	lfence
	rdtsc
	lfence
	shlq $32, %rdx
	orq %rdx, %rax
	ret

/* int um_int3_rbx(void): rbx = 0, int3, return rbx (a SIGTRAP handler rewrites the saved rbx) */
	.globl _um_int3_rbx
_um_int3_rbx:
	pushq %rbx
	xorl %ebx, %ebx
	int3
	movl %ebx, %eax
	popq %rbx
	ret

	.data
	.globl _um_last_rdx
	.p2align 3
_um_last_rdx:
	.quad 0
