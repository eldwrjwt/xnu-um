/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc: host -> Darwin user code -> host inside one guest process (see inproc.c). struct ipthr sits at the base of the
 * thread's 64 KiB aligned alternate signal stack: 0 host %fs, 8 saved %rsp, 16 in_user, 24 kick flag pointer, 32 user %fs. */
#define H_FS    0
#define H_KSP   8
#define H_INU   16
#define H_KICK  24
#define H_UFS   32
#define H_UPG   40
#define H_FPIMG 64
#define H_TS    72
#define H_XT    96
#define H_TRF   100
#define H_FAST  108
.macro STAMP n
	cmpl $0, H_XT(%rdi)
	je 77f
	rdtsc
	shlq $32, %rdx
	orq %rdx, %rax
	movq %rax, H_TS+8*\n(%rdi)
77:
.endm
.macro STAMP2 n
	cmpl $0, H_XT(%rdi)
	je 78f
	movl %eax, %r8d
	movl %edx, %r9d
	rdtsc
	shlq $32, %rdx
	orq %rdx, %rax
	movq %rax, H_TS+8*\n(%rdi)
	movl %r8d, %eax
	movl %r9d, %edx
78:
.endm
	.text
/* every signal of a guest process. rdi sig, rsi siginfo, rdx ucontext (gregs[RIP] at 168) */
	.p2align 4
	.globl um_ip_sigentry_pk
um_ip_sigentry_pk:                     /* with protection keys: Linux starts a handler with our key closed */
	movq %rdx, %r8
	xorl %eax, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	wrpkru
	movq %r8, %rdx
	.globl um_ip_sigentry
um_ip_sigentry:
	movq 168(%rdx), %rax
	leaq um_ip_sigentry_pk(%rip), %r8
	cmpq %r8, %rax
	jb 3f
	leaq um_ip_sigentry_end(%rip), %r8
	cmpq %r8, %rax
	jae 3f
	ret                            /* a kick inside this window: its flag is set, the outer signal goes on */
3:	cmpl $23, %edi                 /* SIGURG while the trampoline saves the registers: the same */
	jne 1f
	leaq um_ip_tr_lo(%rip), %r8
	cmpq %r8, %rax
	jb 4f
	leaq um_ip_tr_hi(%rip), %r8
	cmpq %r8, %rax
	jae 4f
	ret
4:	cmpl $0, um_ip_rw(%rip)        /* B5: in a site's own trampoline (RWL_TRAMP, RWL_TPG pages): the same */
	je 1f
	movabsq $0x7ff7fffe0000, %r8
	subq %r8, %rax
	cmpq $0x4000, %rax
	jae 1f
	ret
1:	movq %rsp, %rcx
	andq $-65536, %rcx
	movl H_INU(%rcx), %r8d
	movl $0, H_INU(%rcx)
um_ip_sigentry_end:
	testl %r8d, %r8d
	jz 2f
	rdfsbase %rax
	movq %rax, H_UFS(%rcx)
	movq H_FS(%rcx), %rax
	wrfsbase %rax
2:	subq $8, %rsp
	call um_ip_sigc
	addq $8, %rsp
	ret
	.globl um_ip_sigrestore
um_ip_sigrestore:
	movl $15, %eax
	syscall
	ud2

/* int um_ip_enter(struct ipthr *h, const struct um_uregs *u, const void *xsave, uint64_t rfbm)
   1: a kick was pending, user code did not run. Else it returns through um_ip_leave. */
	.p2align 4
	.globl um_ip_enter
um_ip_enter:
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movq %rsp, H_KSP(%rdi)
	movq %rdx, %r8
	movl %ecx, %eax
	movq %rcx, %rdx
	shrq $32, %rdx
	xrstor64 (%r8)
	STAMP 0
	/* what is read after the key is closed goes through the thread's user page: rax rcx rdx, then the iretq frame */
	movq H_UPG(%rdi), %r8
	movq 0(%rsi), %rax
	movq %rax, 0(%r8)
	movq 16(%rsi), %rax
	movq %rax, 8(%r8)
	movq 24(%rsi), %rax
	movq %rax, 16(%r8)
	movq 128(%rsi), %rax           /* rip */
	movq %rax, 24(%r8)
	movq $0x33, 32(%r8)
	movq 136(%rsi), %rax           /* rflags */
	movq %rax, 40(%r8)
	movq 56(%rsi), %rax            /* rsp */
	movq %rax, 48(%r8)
	movq $0x2b, 56(%r8)
	movq H_KICK(%rdi), %r9
	.globl um_ip_exit_lo
um_ip_exit_lo:
	movl $1, H_INU(%rdi)
	cmpl $0, (%r9)
	jne 9f
	cmpl $0, H_FAST(%rdi)
	jne 5f
	movq 168(%rsi), %rax
	testq %rax, %rax               /* user %fs 0 (always, in Darwin): the thread's page is there for the trampoline */
	cmovzq H_UPG(%rdi), %rax
	wrfsbase %rax
	movq 176(%rsi), %rax
	wrgsbase %rax
	movq %r8, %rsp
	movq 8(%rsi), %rbx
	movq 32(%rsi), %rdi
	movq 48(%rsi), %rbp
	movq 64(%rsi), %r8
	movq 72(%rsi), %r9
	movq 80(%rsi), %r10
	movq 88(%rsi), %r11
	movq 96(%rsi), %r12
	movq 104(%rsi), %r13
	movq 112(%rsi), %r14
	movq 120(%rsi), %r15
	movq 40(%rsi), %rsi
	movl um_ip_upkru(%rip), %eax
	testl %eax, %eax
	jz 1f
	xorl %ecx, %ecx
	xorl %edx, %edx
	wrpkru
1:	popq %rax
	popq %rcx
	popq %rdx
	iretq
	/* the same without iretq, for a return from a trampoline call: rcx = rip as after a syscall, plain flags */
5:	movzbl 136(%rsi), %eax
	shll $8, %eax
	movl %eax, 64(%r8)
	movq H_UPG(%rdi), %rax
	wrfsbase %rax
	movq 176(%rsi), %rax
	wrgsbase %rax
	movq 56(%rsi), %rsp
	movq 8(%rsi), %rbx
	movq 32(%rsi), %rdi
	movq 48(%rsi), %rbp
	movq 64(%rsi), %r8
	movq 72(%rsi), %r9
	movq 80(%rsi), %r10
	movq 88(%rsi), %r11
	movq 96(%rsi), %r12
	movq 104(%rsi), %r13
	movq 112(%rsi), %r14
	movq 120(%rsi), %r15
	movq 40(%rsi), %rsi
	movl um_ip_upkru(%rip), %eax
	testl %eax, %eax
	jz 1f
	xorl %ecx, %ecx
	xorl %edx, %edx
	wrpkru
1:	movl %fs:64, %eax
	sahf
	movq %fs:0, %rax
	movq %fs:16, %rdx
	movq %fs:24, %rcx
	jmpq *%rcx
9:	movl $0, H_INU(%rdi)
	.globl um_ip_exit_hi
um_ip_exit_hi:
	fninit
	pushq $0x1f80
	ldmxcsr (%rsp)
	addq $8, %rsp
	movl $1, %eax
	jmp 8f

/* void um_ip_leave(struct ipthr *h, int rc): from the signal handler, back to um_ip_enter's caller */
	.p2align 4
	.globl um_ip_leave
um_ip_leave:
	movq H_KSP(%rdi), %rsp
	xorl %eax, %eax
	wrgsbase %rax                  /* the caller runs unbound: %gs 0 */
	pushq $2
	popfq
	movl %esi, %eax
8:	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
	ret

/* Trampoline entry: rcx = {address of the syscall instruction, number}, r10 = argument 4, rax and r11 free, no stack,
   no vector use, %fs = this thread's user page. Registers go to the page (struct um_uregs layout at 512), then the key
   is opened and the thread record is found from the page's address, range checked. Kicks before um_ip_tr_hi are
   ignored (um_ip_sigentry): their flag is seen before the next user run. Goes on in um_ip_trampc. */
#define TR 512
#define IP_UPG_ 0x1b800000000
#define NTLS_ 16384
.macro TRAMP name pk
	.p2align 6
	.globl \name
\name:
	lahf
	seto %al
	rdfsbase %r11                  /* not one of our pages (the user changed %fs): the site's own syscall instruction */
	testl $4095, %r11d
	jnz 8f
	shrq $12, %r11
	subq $(IP_UPG_ >> 12), %r11
	cmpq $NTLS_, %r11
	jae 8f
	movq %rax, %fs:TR+144
	movq %rbx, %fs:TR+8
	movq %rdx, %fs:TR+24
	movq %rdi, %fs:TR+32
	movq %rsi, %fs:TR+40
	movq %rbp, %fs:TR+48
	movq %rsp, %fs:TR+56
	movq %r8, %fs:TR+64
	movq %r9, %fs:TR+72
	movq %r10, %fs:TR+80
	movq %r12, %fs:TR+96
	movq %r13, %fs:TR+104
	movq %r14, %fs:TR+112
	movq %r15, %fs:TR+120
	movq 0(%rcx), %r11
	movq %r11, %fs:TR+128
	movq 8(%rcx), %r11
	movq %r11, %fs:TR+0
	rdgsbase %r11
	movq %r11, %fs:TR+176
	rdfsbase %rbx
	.if \pk
	xorl %eax, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	wrpkru
	.endif
	movq %rbx, %rax
	movabsq $IP_UPG_, %rcx
	subq %rcx, %rax
	testl $4095, %eax
	jnz 9f
	shrq $12, %rax
	cmpq $NTLS_, %rax
	jae 9f
	leaq um_ip_hs(%rip), %rcx
	movq (%rcx,%rax,8), %rdi
	testq %rdi, %rdi
	jz 9f
	movq H_FS(%rdi), %rax
	wrfsbase %rax
	movl $0, H_INU(%rdi)
	jmp um_ip_tr_hi
9:	ud2
8:	movq 0(%rcx), %r11
	addb $0x7f, %al
	sahf
	movl 8(%rcx), %eax
	movq %r10, %rcx
	jmpq *%r11
.endm
	.globl um_ip_tr_lo
um_ip_tr_lo:
	TRAMP um_ip_tramp 0
	TRAMP um_ip_tramp_pk 1
	.globl um_ip_tr_hi
um_ip_tr_hi:
	movq H_KSP(%rdi), %rsp
	xorl %eax, %eax
	wrgsbase %rax
	movq H_FPIMG(%rdi), %rcx
	movl um_ip_rfbm(%rip), %eax
	movl um_ip_rfbm+4(%rip), %edx
	STAMP2 1
	testl $1, H_TRF(%rdi)
	jnz 4f
	xsave64 (%rcx)
	fninit
	jmp 6f
	/* the image is the one the last XRSTOR loaded: parts in their initial state or unchanged are not written */
4:	xsaveopt64 (%rcx)
	testl $1, 512(%rcx)
	jz 5f
	fninit
5:	vzeroupper
6:	STAMP 2
	pushq $0x1f80
	ldmxcsr (%rsp)
	addq $8, %rsp
	cld
	andq $-16, %rsp
	call um_ip_trampc
	ud2

/* long um_ip_clone(long flags, void *sp, void (*fn)(void *), void *arg, void *tls, int *ctid, int *pfd) */
	.p2align 4
	.globl um_ip_clone
um_ip_clone:
	pushq %r12
	pushq %r13
	movq %rdx, %r12
	movq %rcx, %r13
	movq 24(%rsp), %rdx
	movq %r9, %r10
	movl $56, %eax
	syscall
	testq %rax, %rax
	jz 1f
	popq %r13
	popq %r12
	ret
1:	xorl %ebp, %ebp
	andq $-16, %rsp
	movq %r13, %rdi
	call *%r12
	ud2
	.section .note.GNU-stack,"",@progbits
