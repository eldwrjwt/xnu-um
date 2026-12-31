/*
 * xnu-um SKAS stub blob (x86_64). Copied by the host into a memfd and mapped R-X at STUB_BASE in
 * every stub process. Position independent, uses NO stack and NO writable memory except the result
 * page: Darwin threads share the address space and could corrupt anything writable.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "stub_layout.h"
#define STUB_KICK_SIG 23		/* SIGURG = KICK_SIG (skas_x86_64.c asserts it) */

#define NR_write    1
#define NR_close    3
#define NR_rt_sigaction 13
#define NR_dup2     33
#define NR_getpid   39
#define NR_recvmsg  47
#define NR_getppid  110
#define NR_prctl    157
#define NR_mmap     9
#define NR_munmap   11
#define NR_clone    56
#define NR_exit     60
#define NR_futex    202
#define NR_exit_group 231
#define NR_seccomp  317
#define NR_rt_sigreturn 15
#define NR_sigaltstack  131

	.section .rodata.um_skas_stub,"a"
	.balign 4096
	.globl um_skas_stub_start
um_skas_stub_start:
.Lbase:

/* Entered once by the freshly cloned stub process (mm thread), on a stack that is about to vanish. */
	.globl um_skas_stub_entry
um_skas_stub_entry:
	/* munmap(0, STUB_BASE): drops the copied host image, vdso, vvar, stacks below the window */
	xor	%edi, %edi
	lea	.Lbase(%rip), %rsi
	mov	$NR_munmap, %eax
	syscall
	/* munmap(STUB_END, STUB_TOP - STUB_END) */
	lea	.Lbase+STUB_END_OFF(%rip), %rdi
	mov	$STUB_TOP, %rsi
	sub	%rdi, %rsi
	mov	$NR_munmap, %eax
	syscall
	/* seccomp(SECCOMP_SET_MODE_FILTER, 0, &mm_fprog) */
	mov	$1, %edi
	xor	%esi, %esi
	lea	.Lbase+STUB_MM_FPROG_OFF(%rip), %rdx
	mov	$NR_seccomp, %eax
	syscall
	test	%rax, %rax
	jnz	stub_die
	lea	.Lbase+STUB_REQ_OFF(%rip), %r12
	lea	.Lbase+STUB_REP_OFF(%rip), %r13
	xor	%r14d, %r14d		/* last seq handled */

	.globl um_skas_stub_mm_wait
um_skas_stub_mm_wait:
	mov	MB_SEQ(%r12), %eax
	cmp	%eax, %r14d
	jne	mm_have
	/* Adaptive spin (MB_SPIN pause iterations, host-set, read-only here; 0 = always block). Batches of a faulting
	   task often follow each other within microseconds: spin on MB_SEQ first. After MM_MISS_MAX spins in a row ran
	   out, block without spinning (an idle task costs no CPU), until a sleep ends within two spin lengths. */
	mov	MB_SPIN(%r12), %ecx
	test	%ecx, %ecx
	jz	mm_block
	cmpl	$MM_MISS_MAX, MR_MMISS(%r13)
	jae	mm_block_t
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, %r15			/* spin start (r15, rbx, rbp are free until mm_have) */
4:	pause
	mov	MB_SEQ(%r12), %eax
	cmp	%eax, %r14d
	jne	6f
	dec	%ecx
	jnz	4b
	incl	MR_MMISS(%r13)			/* ran out */
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	sub	%r15, %rax
	mov	%rax, MR_MSPC(%r13)
	jmp	mm_block_t
6:	movl	$0, MR_MMISS(%r13)		/* caught one */
	jmp	mm_have
mm_block_t:
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, MR_MT(%r13)
mm_block:
	mov	%r12, %rdi
	xor	%esi, %esi		/* FUTEX_WAIT (shared: page is a memfd page) */
	mov	%r14d, %edx
	xor	%r10d, %r10d
	mov	$NR_futex, %eax
	syscall
	cmpl	$0, MB_SPIN(%r12)
	je	um_skas_stub_mm_wait
	cmpl	$MM_MISS_MAX, MR_MMISS(%r13)
	jb	um_skas_stub_mm_wait
	rdtsc					/* backed off: was this sleep shorter than two spins? then try spinning again */
	shl	$32, %rdx
	or	%rdx, %rax
	sub	MR_MT(%r13), %rax
	mov	MR_MSPC(%r13), %rdx
	add	%rdx, %rdx
	cmp	%rdx, %rax
	jae	um_skas_stub_mm_wait
	movl	$MM_MISS_MAX - 1, MR_MMISS(%r13)
	jmp	um_skas_stub_mm_wait
mm_have:
	mov	%eax, %r14d
	cmpl	$0, MR_PROF(%r13)		/* profile (XNU_UM_SKAS_STATS): TSC stamps of the batch and of each op */
	je	7f
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, MR_T0(%r13)
7:	mov	MB_N(%r12), %r15d
	cmp	$MB_MAXOPS, %r15d
	jbe	1f
	mov	$MB_MAXOPS, %r15d
1:	xor	%ebx, %ebx
mm_op:
	cmp	%r15d, %ebx
	jae	mm_done
	cmpl	$0, MR_PROF(%r13)
	je	8f
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, MR_OPC(%r13,%rbx,8)
8:	imul	$MB_OPSZ, %rbx, %rcx
	lea	MB_OPS(%r12,%rcx), %rcx
	mov	8(%rcx), %rdi
	mov	16(%rcx), %rsi
	mov	24(%rcx), %rdx
	mov	32(%rcx), %r10
	mov	40(%rcx), %r8
	mov	48(%rcx), %r9
	mov	0(%rcx), %rax
	mov	%rax, %rbp
	.globl um_skas_stub_mm_syscall
um_skas_stub_mm_syscall:
	syscall
	cmp	$NR_clone, %rbp
	jne	2f
	test	%rax, %rax
	jz	um_skas_stub_thread_entry	/* we are the new thread */
2:	mov	%rax, MR_RES(%r13,%rbx,8)
	cmp	$-4095, %rax
	jb	.Lmm_resok
	bts	$32, %r14		/* P-BF1: this batch has a failed op (r14's upper half; mm_have clears it) */
.Lmm_resok:
	cmpl	$0, MR_PROF(%r13)
	je	9f
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	sub	MR_OPC(%r13,%rbx,8), %rax
	mov	%rax, MR_OPC(%r13,%rbx,8)	/* cycles of this op's syscall */
9:	inc	%ebx
	jmp	mm_op			/* errors do not stop the batch: a later unmap must never be dropped */
mm_done:
	cmpl	$0, MR_PROF(%r13)
	je	.Lmm_noprof
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, MR_T1(%r13)
.Lmm_noprof:
	mov	%ebx, MR_NEXEC(%r13)
	bt	$32, %r14
	jnc	.Lmm_nofail
	mov	%r14d, MR_FSEQ(%r13)		/* P-BF1: before MR_DONE and the RS_MMD xchg (TSO: stores in order) */
.Lmm_nofail:
	mov	%r14d, MR_DONE(%r13)
	/* P-PERF3: a batch sent with the resume of a stopped ring thread, which waits for it in its handler: tell it
	   (RS_MMD = this seq; wake it if it sleeps) */
	mov	MB_CHAIN(%r12), %eax
	test	%eax, %eax
	jz	3f
	dec	%eax
	cmp	$RING_NSLOTS, %eax
	jae	3f
	imul	$RING_SLOT_SIZE, %rax, %rax
	lea	.Lbase+STUB_RING_OFF(%rip), %rdi
	add	%rax, %rdi
	mov	%r14d, %eax
	xchg	%eax, RS_MMD(%rdi)		/* full barrier, then the sleep flag (the handler: flag, mfence, check) */
	cmpl	$0, RS_MSLEEP(%rdi)
	je	3f
	add	$RS_MMD, %rdi
	mov	$1, %esi			/* FUTEX_WAKE, shared */
	mov	$1, %edx
	mov	$NR_futex, %eax
	syscall
3:
	mov	$STUB_FD_DONE, %edi	/* write(done_fd, &one, 1): authentic completion signal */
	lea	stub_one(%rip), %rsi
	bt	$32, %r14
	jnc	.Lmm_wr
	lea	stub_two(%rip), %rsi		/* P-BF1: byte 2 = an op of this batch failed (the host's own copy) */
.Lmm_wr:
	mov	$1, %edx
	mov	$NR_write, %eax
	syscall
	jmp	um_skas_stub_mm_wait

/* New Darwin thread (clone child). Install the per-thread Darwin filter, then park until the host
   tracer has seized it and replaces all registers. */
	.globl um_skas_stub_thread_entry
um_skas_stub_thread_entry:
	/* ring mode (P-S7): the clone op passed ctid = &slot[RS_TID] (kept in r10 across syscalls) */
	test	%r10, %r10
	jz	1f
	lea	RS_SS-RS_TID(%r10), %rdi	/* sigaltstack(&slot[RS_SS], NULL): the slot's own stack */
	xor	%esi, %esi
	mov	$NR_sigaltstack, %eax
	syscall
	test	%rax, %rax
	jnz	um_skas_stub_exit
	lea	.Lbase+STUB_DWR_FPROG_OFF(%rip), %rdx	/* ring threads: their own Darwin filter */
	jmp	2f
1:	lea	.Lbase+STUB_DW_FPROG_OFF(%rip), %rdx
2:	mov	$1, %edi
	xor	%esi, %esi
	mov	$NR_seccomp, %eax
	syscall
	test	%rax, %rax
	jnz	um_skas_stub_exit
	test	%r10, %r10
	jz	um_skas_stub_ready
	/* ring thread: the first event. The host checks rip == here, then replaces all registers. */
	.globl um_skas_stub_ring_boot
um_skas_stub_ring_boot:
	ud2
	ud2
	/* tell the host tracer (futex-waiting on the result page) that a new thread is about to park */
	.globl um_skas_stub_ready
um_skas_stub_ready:
	lea	.Lbase+STUB_REP_OFF+MR_PARKED(%rip), %rdi
	lock incl (%rdi)
	mov	$1, %esi		/* FUTEX_WAKE, shared (memfd page) */
	mov	$0x7fffffff, %edx
	mov	$NR_futex, %eax
	.globl um_skas_stub_ready_syscall
um_skas_stub_ready_syscall:
	syscall
	.globl um_skas_stub_park
um_skas_stub_park:
	lea	stub_zero(%rip), %rdi
	mov	$128, %esi		/* FUTEX_WAIT_PRIVATE on a word that is always 0 */
	xor	%edx, %edx
	xor	%r10d, %r10d
	mov	$NR_futex, %eax
	.globl um_skas_stub_park_syscall
um_skas_stub_park_syscall:
	syscall
	jmp	um_skas_stub_park
	.globl um_skas_stub_park_end
um_skas_stub_park_end:

/* Thread exit gadget (uthread_destroy points rip here and PTRACE_CONTs). */
	.globl um_skas_stub_exit
um_skas_stub_exit:
	xor	%edi, %edi
	mov	$NR_exit, %eax
	.globl um_skas_stub_exit_syscall
um_skas_stub_exit_syscall:
	syscall
	ud2

stub_die:
	mov	$127, %edi
	mov	$NR_exit_group, %eax
	syscall
	ud2

/* Zygote (UM_SKAS_SPAWN_ZYGOTE). A stub-like process created once at install time, whose address space
   is only the stub window, so forking it is cheap no matter how big the host is. fd 3 = physmem,
   fd ZY_CTL_FD = control socket (SOCK_SEQPACKET). Each request is a 1-byte message that carries
   SCM_RIGHTS {mailbox memfd, done-pipe write end}. The zygote forks (exit signal SIGCHLD, which it
   ignores, so children are auto-reaped), replies with the child pid (8 bytes) and closes its copies.
   The child maps its mailbox, keeps the done pipe as fd 4 and becomes a normal stub
   (um_skas_stub_entry). Data lives in the zygote's private RW page at STUB_REP_OFF; the child replaces
   that page with its mailbox. */
	.globl um_skas_stub_zygote
um_skas_stub_zygote:
	xor	%edi, %edi
	lea	.Lbase(%rip), %rsi
	mov	$NR_munmap, %eax
	syscall
	lea	.Lbase+STUB_RING_OFF(%rip), %rdi	/* the zygote has no ring: unmap it too */
	mov	$STUB_TOP, %rsi
	sub	%rdi, %rsi
	mov	$NR_munmap, %eax
	syscall
	lea	.Lbase+STUB_REP_OFF(%rip), %rbx
	mov	$NR_getpid, %eax
	syscall
	mov	%rax, ZY_PID(%rbx)
zy_loop:
	xor	%eax, %eax
	mov	%rax, 0(%rbx)		/* msg_name */
	mov	%rax, 8(%rbx)		/* msg_namelen */
	lea	ZY_IOV(%rbx), %rcx
	mov	%rcx, 16(%rbx)		/* msg_iov */
	movq	$1, 24(%rbx)		/* msg_iovlen */
	lea	ZY_CMSG(%rbx), %rcx
	mov	%rcx, 32(%rbx)		/* msg_control */
	movq	$64, 40(%rbx)		/* msg_controllen */
	mov	%rax, 48(%rbx)		/* msg_flags */
	lea	ZY_BUF(%rbx), %rcx
	mov	%rcx, ZY_IOV(%rbx)
	movq	$8, ZY_IOV+8(%rbx)
	mov	%rax, ZY_CMSG(%rbx)
	mov	$ZY_CTL_FD, %edi
	mov	%rbx, %rsi
	xor	%edx, %edx
	mov	$NR_recvmsg, %eax
	syscall
	cmp	$-4, %rax		/* -EINTR */
	je	zy_loop
	test	%rax, %rax
	jle	zy_exit			/* EOF or error: host is gone */
	cmpq	$24, ZY_CMSG(%rbx)	/* CMSG_LEN(2 * sizeof(int)) */
	jne	zy_bad
	mov	ZY_CMSG+8(%rbx), %rax	/* cmsg_level = SOL_SOCKET (1), cmsg_type = SCM_RIGHTS (1) */
	mov	$0x100000001, %rcx
	cmp	%rcx, %rax
	jne	zy_bad
	movl	ZY_CMSG+16(%rbx), %r12d	/* mailbox memfd */
	movl	ZY_CMSG+20(%rbx), %r13d	/* done pipe, write end */
	mov	$17, %edi		/* SIGCHLD: plain fork */
	xor	%esi, %esi
	xor	%edx, %edx
	xor	%r10d, %r10d
	xor	%r8d, %r8d
	mov	$NR_clone, %eax
	syscall
	test	%rax, %rax
	jz	zy_child
	mov	%rax, ZY_BUF(%rbx)	/* pid or -errno */
	mov	$ZY_CTL_FD, %edi
	lea	ZY_BUF(%rbx), %rsi
	mov	$8, %edx
	mov	$NR_write, %eax
	syscall
	mov	%r12d, %edi
	mov	$NR_close, %eax
	syscall
	mov	%r13d, %edi
	mov	$NR_close, %eax
	syscall
	jmp	zy_loop
zy_bad:
	mov	$125, %edi
	mov	$NR_exit_group, %eax
	syscall
	ud2
zy_exit:
	xor	%edi, %edi
	mov	$NR_exit_group, %eax
	syscall
	ud2
zy_child:
	mov	$1, %edi		/* PR_SET_PDEATHSIG, SIGKILL */
	mov	$9, %esi
	mov	$NR_prctl, %eax
	syscall
	mov	$NR_getppid, %eax	/* zygote already gone? */
	syscall
	cmp	ZY_PID(%rbx), %rax
	jne	stub_die
	mov	%r13d, %edi
	mov	$STUB_FD_DONE, %esi
	mov	$NR_dup2, %eax
	syscall
	cmp	$STUB_FD_DONE, %rax
	jne	stub_die
	mov	$ZY_CTL_FD, %edi
	mov	$NR_close, %eax
	syscall
	lea	.Lbase+STUB_REQ_OFF(%rip), %rdi
	mov	$0x1000, %esi
	mov	$1, %edx		/* PROT_READ */
	mov	$0x11, %r10d		/* MAP_SHARED | MAP_FIXED */
	mov	%r12, %r8
	xor	%r9d, %r9d
	mov	$NR_mmap, %eax
	syscall
	cmp	$-4095, %rax
	jae	stub_die
	lea	.Lbase+STUB_REP_OFF(%rip), %rdi
	mov	$0x1000, %esi
	mov	$3, %edx		/* PROT_READ | PROT_WRITE */
	mov	$0x11, %r10d
	mov	%r12, %r8
	mov	$0x1000, %r9d
	mov	$NR_mmap, %eax
	syscall
	cmp	$-4095, %rax
	jae	stub_die
	lea	.Lbase+STUB_RING_OFF(%rip), %rdi	/* ring slots (P-S7): RW, shared with the host */
	mov	$RING_NSLOTS*RING_SLOT_SIZE, %esi
	mov	$3, %edx
	mov	$0x11, %r10d
	mov	%r12, %r8
	mov	$MB_RING_FOFF, %r9d
	mov	$NR_mmap, %eax
	syscall
	cmp	$-4095, %rax
	jae	stub_die
	mov	%r12d, %edi
	mov	$NR_close, %eax
	syscall
	cmp	$STUB_FD_DONE, %r13d
	je	1f
	mov	%r13d, %edi
	mov	$NR_close, %eax
	syscall
1:	mov	$17, %edi		/* SIGCHLD back to SIG_DFL */
	lea	stub_sa_dfl(%rip), %rsi
	xor	%edx, %edx
	mov	$8, %r10d
	mov	$NR_rt_sigaction, %eax
	syscall
	jmp	um_skas_stub_entry

/* SIGSEGV handler (precise fault mode). The tracer resumes the faulting thread with SIGSEGV and
   rsp pointed at a scratch slot; the kernel builds the sigframe there (uc_mcontext.err/trapno/cr2)
   and enters here; the `syscall` is a SYSEMU stop and is never executed. */
	.globl um_skas_stub_segv
um_skas_stub_segv:
	.globl um_skas_stub_segv_syscall
um_skas_stub_segv_syscall:
	syscall
	ud2
	.globl um_skas_stub_restorer
um_skas_stub_restorer:
	ud2

/* Ring mode (P-S7): handler of SIGSYS (seccomp RET_TRAP of every syscall outside the stub), SIGSEGV, SIGBUS,
   SIGILL, SIGFPE, SIGTRAP and the kick signal. Runs on the thread's sigaltstack inside its ring slot, so the
   sigframe (all registers, the XSAVE image, siginfo, the page-fault error code and cr2) is in memory the host
   maps: the host reads and writes the frame in place. No ptrace stop and no tracer thread are involved; the
   vCPU thread itself waits for the event and resumes the thread. Uses no stack beyond the frame.
   Not a ring thread (rsp outside the ring): a ptrace-mode thread, where only the tracer-injected precise-fault
   SIGSEGV can get here (handled as before), or a stray signal (ignored). */
	.globl um_skas_stub_sig
um_skas_stub_sig:
	mov	%rsp, %rax
	and	$-RING_SLOT_SIZE, %rax
	lea	.Lbase+STUB_RING_OFF(%rip), %rcx
	cmp	%rcx, %rax
	jb	sig_not_ring
	lea	.Lbase+STUB_END_OFF(%rip), %rcx
	cmp	%rcx, %rax
	jae	sig_not_ring
	mov	%rax, %rbx			/* slot */
	cmpl	$0, RS_SRW(%rbx)		/* B5: a trampoline may have been interrupted */
	jne	sysrw_hook
sysrw_hook_back:
	movl	$0, RS_KIND(%rbx)
	mov	%edi, RS_SIG(%rbx)
	mov	%rsi, RS_INFO(%rbx)
	mov	%rdx, RS_UC(%rbx)
	rdfsbase %rax
	mov	%rax, RS_FSB(%rbx)
	rdgsbase %rax
	mov	%rax, RS_GSB(%rbx)
sysrw_post:					/* B5: the trampoline joins here (rbx = slot, RS_KIND 1) */
ring_repost:
	mov	RS_RUN(%rbx), %r12d		/* resume sequence before the event is posted */
	lock incl RS_EV(%rbx)			/* post the event (full barrier) */
sysrw_posted:
	cmpl	$0, RS_HSLEEP(%rbx)
	je	ring_wait
	lea	RS_EV(%rbx), %rdi
	mov	$1, %esi			/* FUTEX_WAKE, shared (memfd page) */
	mov	$1, %edx
	mov	$NR_futex, %eax
	.globl um_skas_stub_ring_wake_syscall
um_skas_stub_ring_wake_syscall:
	syscall
ring_wait:
	mov	RS_SPIN(%rbx), %ecx
	test	%ecx, %ecx
	jz	ring_sleep
1:	cmp	RS_RUN(%rbx), %r12d
	jne	ring_go
	cmpl	$0, RS_NAP(%rbx)		/* the host expects a long wait: sleep now */
	jne	ring_sleep
	pause
	dec	%ecx
	jnz	1b
ring_sleep:
	movl	$1, RS_SSLEEP(%rbx)
	mfence
	cmp	RS_RUN(%rbx), %r12d
	jne	ring_awake
	lea	RS_RUN(%rbx), %rdi
	xor	%esi, %esi			/* FUTEX_WAIT, shared */
	mov	%r12d, %edx
	xor	%r10d, %r10d
	mov	$NR_futex, %eax
	.globl um_skas_stub_ring_wait_syscall
um_skas_stub_ring_wait_syscall:
	syscall
	jmp	ring_sleep
ring_awake:
	movl	$0, RS_SSLEEP(%rbx)
ring_go:
	/* P-PERF3: as ops posted with this resume run on the mm thread at the same time; wait until it reports them
	   in RS_MMD: spin, then 1 ms futex waits, about 5 s at most. Row C (26 Dec): the batch may hold teardown ops
	   the kernel already counts as done, and a stub can be off its CPU for seconds on a loaded host, so user code
	   never runs before RS_MMD says the batch is done. A wait that runs out (or, B5, a kick held back meanwhile)
	   posts an interrupt event instead, and the host collects the batch's completion byte before any later
	   resume. The words are task-writable: a forged value only delays this thread or turns its resume into an
	   interrupt; the bound keeps a vCPU from waiting forever. */
	mov	RS_CMD(%rbx), %ecx
	test	%ecx, %ecx
	jz	5f
	mov	RS_MSPIN(%rbx), %r8d
	test	%r8d, %r8d
	jnz	4f
	mov	$0x4000, %r8d
4:	mov	RS_MMD(%rbx), %eax
	sub	%ecx, %eax
	jns	7f				/* done: P-BF1 check at 7 */
	pause
	dec	%r8d
	jnz	4b
	mov	$5000, %r9d
6:	movl	$1, RS_MSLEEP(%rbx)
	mfence
	mov	RS_CMD(%rbx), %ecx
	mov	RS_MMD(%rbx), %edx
	mov	%edx, %eax
	sub	%ecx, %eax
	jns	7f
#ifdef RS_KPEND
	cmpl	$0, RS_KPEND(%rbx)		/* B5: a kick came in and was held back: hand it to the host now */
	jne	8f
#endif
	lea	RS_MMD(%rbx), %rdi
	xor	%esi, %esi			/* FUTEX_WAIT, shared; edx = the value seen */
	lea	stub_ms1(%rip), %r10
	mov	$NR_futex, %eax
	.globl um_skas_stub_ring_mwait_syscall
um_skas_stub_ring_mwait_syscall:
	syscall
	dec	%r9d
	jnz	6b
8:	movl	$0, RS_MSLEEP(%rbx)		/* not done: no user code; an interrupt event, with the frame as resumed */
#ifdef RS_KIND
	cmpl	$0, RS_KIND(%rbx)
	je	9f
	movl	$1, RS_KPEND(%rbx)		/* B5 trampoline: its kick exit (sysrw_done -> ud2 at um_sysrw_kick) */
	jmp	sysrw_done
9:
#endif
	movl	$STUB_KICK_SIG, RS_SIG(%rbx)	/* signal frame: post it again as a kick (RS_FSB / RS_GSB hold the */
	jmp	ring_repost			/* resumed state, which is what the host reads back) */
7:	movl	$0, RS_MSLEEP(%rbx)
	/* P-BF1: an op of this batch failed (MR_FSEQ = its seq, stored before RS_MMD; loads are not reordered with
	   loads): no user code, an interrupt event instead; the host reads the failure from the completion byte at the
	   next resume and kills the task. MR_FSEQ cannot change meanwhile: any later batch first collects this one */
	cmp	.Lbase+STUB_REP_OFF+MR_FSEQ(%rip), %ecx
	je	8b
5:
	cmpl	$0, RS_KIND(%rbx)
	jne	sysrw_done
sysrw_cont_end:
	mov	RS_FSB(%rbx), %rax		/* the bases are not part of the sigframe: load them here */
	mov	%rax, %rcx			/* (a non-canonical value would #GP: leave the base alone) */
	shl	$16, %rcx
	sar	$16, %rcx
	cmp	%rax, %rcx
	jne	1f
	wrfsbase %rax
1:	mov	RS_GSB(%rbx), %rax
	mov	%rax, %rcx
	shl	$16, %rcx
	sar	$16, %rcx
	cmp	%rax, %rcx
	jne	sig_ret
	wrgsbase %rax
sig_ret:
	ret					/* -> sa_restorer (pretcode) */
sig_not_ring:
	cmp	$11, %edi			/* SIGSEGV: tracer-injected precise-fault delivery */
	je	um_skas_stub_segv
	ret					/* stray signal: ignore */
	.globl um_skas_stub_ring_restorer
um_skas_stub_ring_restorer:
	mov	$NR_rt_sigreturn, %eax
	.globl um_skas_stub_ring_sigret_syscall
um_skas_stub_ring_sigret_syscall:
	syscall
	ud2

/* ptrace injection gadgets (UM_SKAS_MM_PTRACE). */
	.globl um_skas_stub_inj
um_skas_stub_inj:
	syscall
	int3
	.globl um_skas_stub_inj_clone
um_skas_stub_inj_clone:
	syscall
	test	%rax, %rax
	jz	um_skas_stub_thread_entry
	int3

	.balign 8
stub_sa_dfl:	.quad 0, 0, 0, 0	/* struct kernel_sigaction: SIG_DFL, no flags, no mask */
stub_zero:	.long 0
stub_one:	.byte 1
stub_two:	.byte 2
	.balign 8
stub_ms1:	.quad 0, 1000000	/* struct timespec: 1 ms (P-PERF3 wait) */
#include "sysrw_tramp.S"
	.globl um_skas_stub_end
um_skas_stub_end:
	.section .note.GNU-stack,"",@progbits
