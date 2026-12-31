// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test input for tools/kc/scan_x86_64.py: one function per privileged-instruction family.
	.text
	.globl _f_irq
_f_irq:	cli
	sti
	pushfq
	popfq
	hlt
	ret
	.globl _f_msr
_f_msr:	movl $0xc0000101, %ecx
	rdmsr
	movl $0x1b, %ecx
	wrmsr
	ret
	.globl _f_cr
_f_cr:	movq %cr3, %rax
	movq %rax, %cr3
	movq %cr0, %rax
	movq %dr7, %rax
	invlpg (%rdi)
	ret
	.globl _f_io
_f_io:	inb $0x80, %al
	outb %al, $0x80
	inl %dx, %eax
	ret
	.globl _f_seg
_f_seg:	swapgs
	lgdt (%rdi)
	lidt (%rdi)
	sgdt (%rdi)
	ltr %ax
	wbinvd
	xsetbv
	rdpmc
	stac
	clac
	ret
	.globl _f_user_ok
_f_user_ok:
	cpuid
	rdtsc
	ud2
	int3
	movq %gs:0x10, %rax
	movq 0x10(%rip), %rax
	ret
	.globl _f_abs
_f_abs:	movq 0xffffffff80001000, %rax
	ret
