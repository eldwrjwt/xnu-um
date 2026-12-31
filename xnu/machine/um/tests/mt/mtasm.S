/* SPDX-License-Identifier: BSD-2-Clause-Patent */
	.text
/* u64 mt_xmm_across_fault(volatile u8 *page, u64 val): xmm0 = val; *page = 1 (may fault); return xmm0 */
	.globl _mt_xmm_across_fault
_mt_xmm_across_fault:
	movq %rsi, %xmm0
	movb $1, (%rdi)
	movq %xmm0, %rax
	ret
/* u64 mt_xmm_across_syscall(u64 val): xmm0 = val; getpid(); return xmm0 */
	.globl _mt_xmm_across_syscall
_mt_xmm_across_syscall:
	movq %rdi, %xmm0
	movl $0x2000014, %eax
	syscall
	movq %xmm0, %rax
	ret

/* void mt_sig_regs(volatile u8 *ro, u64 out[3]): known GPRs + xmm0, then a store that faults; the
   handler skips the store (3 bytes), sets rax and xmm0 in the mcontext. out[0] = rax, out[1] = xmm0,
   out[2] = 0 if rbx/r12-r15 survived. */
	.globl _mt_sig_regs, _mt_sig_fault_insn
_mt_sig_regs:
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	pushq %rsi
	movabsq $0x1111111111111111, %rbx
	movabsq $0x2222222222222222, %r12
	movabsq $0x3333333333333333, %r13
	movabsq $0x4444444444444444, %r14
	movabsq $0x5555555555555555, %r15
	movabsq $0x0123456789abcdef, %rax
	movq %rax, %xmm0
	movl $0x5a5a, %eax
_mt_sig_fault_insn:
	movb $1, (%rdi)
	popq %rsi
	movq %rax, 0(%rsi)
	movq %xmm0, 8(%rsi)
	movabsq $0x1111111111111111, %rcx
	xorq %rcx, %rbx
	movabsq $0x2222222222222222, %rcx
	xorq %rcx, %r12
	orq %r12, %rbx
	movabsq $0x3333333333333333, %rcx
	xorq %rcx, %r13
	orq %r13, %rbx
	movabsq $0x4444444444444444, %rcx
	xorq %rcx, %r14
	orq %r14, %rbx
	movabsq $0x5555555555555555, %rcx
	xorq %rcx, %r15
	orq %r15, %rbx
	movq %rbx, 16(%rsi)
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	ret

/* thread_get/set_state target: called as func(arg) by um_thread_start on a bsdthread. Publishes its
   thread port in *arg, loads rbx / xmm1, then spins at _mt_spin_insn until redirected. */
	.globl _mt_spin, _mt_spin_insn, _mt_spin_exit
_mt_spin:
	movq %rdi, %r12
	movl $0x100001b, %eax          /* thread_self_trap = 27 */
	syscall
	movq %rax, (%r12)
	movabsq $0x7777777777777777, %rbx
	movabsq $0x0badc0de0badc0de, %rax
	movq %rax, %xmm1
_mt_spin_insn:
	pause
	jmp _mt_spin_insn
/* entered via thread_set_state: rdi = out[2], rsi = kport. out[0] = rbx, out[1] = xmm1; terminate. */
_mt_spin_exit:
	movq %rbx, 0(%rdi)
	movq %xmm1, 8(%rdi)
	movq %rsi, %rdx
	xorl %edi, %edi
	xorl %esi, %esi
	xorl %r10d, %r10d
	movl $0x2000169, %eax          /* bsdthread_terminate */
	syscall
	ud2

/* single step: int3, then 5 one-byte nops, ret. */
	.globl _mt_step, _mt_step_after_int3
_mt_step:
	int3
_mt_step_after_int3:
	nop
	nop
	nop
	nop
	nop
	ret
