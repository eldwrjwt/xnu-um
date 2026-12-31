/*
 * x86_64 SKAS stub window layout (shared by stub.S and skas_x86_64.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Darwin x86_64 user VA ends at 0x7fffffe00000 (commpage at 0x7fffffe00000, 2 pages, mapped by
 * the kernel via as_map). The stub owns [STUB_BASE, STUB_END) inside the Linux 47-bit user range.
 */
#ifndef UM_SKAS_STUB_LAYOUT_H
#define UM_SKAS_STUB_LAYOUT_H

#define STUB_BASE        0x7fffffe02000
#define STUB_TOP         0x7ffffffff000   /* Linux TASK_SIZE (47-bit) */
#define STUB_CODE_OFF    0x0000           /* RX, engine-wide code memfd page 0: code */
#define STUB_DATA_OFF    0x1000           /* RX (read-only data), code memfd page 1: BPF programs */
#define STUB_CODE_SIZE   0x2000
#define STUB_REQ_OFF     0x2000           /* per-AS mailbox page 0: host RW, stub RO (requests) */
#define STUB_REP_OFF     0x3000           /* per-AS mailbox page 1: host RW, stub RW (results)  */
#define STUB_SCRATCH_OFF 0x4000           /* anon RW: per-slot signal scratch stacks */
#define STUB_SLOT_SIZE   0x4000
#define STUB_NSLOTS      64
/* P-S7 ring mode: one slot per uthread (header + alternate signal stack) in the per-AS mailbox memfd at
   MB_RING_FOFF, mapped RW at STUB_RING_OFF in the stub and RW in the host. Mapped in every mode. */
#define STUB_RING_OFF    (STUB_SCRATCH_OFF + STUB_NSLOTS * STUB_SLOT_SIZE)
#define RING_SLOT_SIZE   0x2000           /* power of two: the handler finds its slot as rsp & -size */
#define RING_NSLOTS      124
#define STUB_END_OFF     (STUB_RING_OFF + RING_NSLOTS * RING_SLOT_SIZE)
#define MB_RING_FOFF     0x2000           /* file offset of slot 0 in the mailbox memfd */
#define MB_FILE_SIZE     (MB_RING_FOFF + RING_NSLOTS * RING_SLOT_SIZE)

/* ring slot header (the rest of the slot is the thread's sigaltstack; the kernel puts the sigframe there) */
#define RS_EV      0x00  /* u32 futex: the stub bumps it after each event (host waits on it) */
#define RS_RUN     0x04  /* u32 futex: the host bumps it to resume the thread (stub waits on it) */
#define RS_HSLEEP  0x08  /* u32: host is (about to be) in FUTEX_WAIT on RS_EV */
#define RS_SSLEEP  0x0c  /* u32: stub is (about to be) in FUTEX_WAIT on RS_RUN */
#define RS_SIG     0x10  /* u32 signal number of the event */
#define RS_CMD     0x14  /* u32 P-PERF3: 0, or the mailbox seq of an as op batch the host posted with this resume: the
                            handler waits (spin, then timed futex waits) until RS_MMD reaches it before it returns
                            to the task.
                            Ring threads never exit on their own: a destroyed uthread's thread stays parked in its
                            handler and is reused by the next uthread_create of the task */
#define RS_INFO    0x18  /* u64 siginfo address (stub VA) */
#define RS_UC      0x20  /* u64 ucontext address (stub VA) */
#define RS_FSB     0x28  /* u64 fs_base: stored by the stub at the event, loaded by it at resume */
#define RS_GSB     0x30  /* u64 gs_base: same */
#define RS_SPIN    0x38  /* u32 stub spin iterations before FUTEX_WAIT (host-set) */
#define RS_TID     0x3c  /* u32 CLONE_CHILD_SETTID / CLONE_CHILD_CLEARTID word */
#define RS_SS      0x40  /* stack_t for sigaltstack(): sp, flags, size (host-set before clone) */
#define RS_MSPIN   0x5c  /* u32 host: pause iterations on RS_MMD before the futex wait; 0 = 0x4000 (XNU_UM_SKAS_FAULT_SPIN) */
#define RS_MMD     0x60  /* u32 futex P-PERF3: seq of the last as op batch the mm thread finished for this slot */
#define RS_MSLEEP  0x64  /* u32: the handler is (about to be) in FUTEX_WAIT on RS_MMD */
#define RS_NAP     0x68  /* u32: host hint "XNU takes long for this event: stop spinning, FUTEX_WAIT now" (the
                            host zeroes it before each resume; a forged value only makes the thread sleep early) */
/* B5 syscall rewrite (sysrw_tramp.S, sysrw.h); all zero while it is off */
#define RS_KIND    0x6c  /* u32: the event's registers are in 0 = the signal frame, 1 = the TB_ block */
#define RS_SLOW    0x70  /* u32 host: 1 = leave the trampoline through a trap, so that there is a signal frame; 2 = XSAVE the vector state to
                            RS_ALT (components RS_XMASK, header cleared by the host), store 3 here and post again */
#define RS_KPEND   0x74  /* u32: a kick arrived while the trampoline waited */
#define RS_SRW     0x78  /* u32 host: 1 = the rewrite is on */
#define RS_SRWLO   0x80  /* u64 host: VA range of the per-site trampolines */
#define RS_SRWHI   0x88
#define RS_FULL    0x90  /* u32 host: leave the trampoline with a whole new state: 1 = TB_ block + RS_IRET by iretq, | 2 = XRSTOR RS_ALT first */
#define TB_R8     0x100
#define TB_R9     0x108
#define TB_R10    0x110
#define TB_R12    0x118
#define TB_R13    0x120
#define TB_R14    0x128
#define TB_R15    0x130
#define TB_RDI    0x138
#define TB_RSI    0x140
#define TB_RBP    0x148
#define TB_RBX    0x150
#define TB_RDX    0x158
#define TB_RSP    0x160
#define TB_RAX    0x168
#define TB_FL     0x170
#define TB_REC    0x178
#define TB_RET    0x180
#define TB_R11    0x188
#define TB_EFL    0x190
#define RS_XMASK  0x198  /* u64: the state components of that XRSTOR */
#define TB_RCX    0x1a0
#define RS_IRET   0x1c0  /* rip cs rflags rsp ss; the 8 bytes below are the stub's. Outside the altstack: a kick there must start a new frame */
#define UC_RIP     168   /* ucontext: gregs[REG_RIP] */
#define SYSRW_KICK_SIG 23 /* SIGURG */
#define RS_ALT     0x200 /* alternate signal stack: [RS_ALT, RING_SLOT_SIZE) */

/* offsets inside the data page (filled by the host at install time) */
#define STUB_MM_FPROG_OFF  (STUB_DATA_OFF + 0x000)
#define STUB_DW_FPROG_OFF  (STUB_DATA_OFF + 0x010)
#define STUB_MM_FILTER_OFF (STUB_DATA_OFF + 0x100)
#define STUB_DW_FILTER_OFF (STUB_DATA_OFF + 0x800)
#define STUB_DWR_FPROG_OFF  (STUB_DATA_OFF + 0x020)  /* P-S7: Darwin filter of ring threads */
#define STUB_DWR_FILTER_OFF (STUB_DATA_OFF + 0x400)

/* mailbox request page */
#define MB_SEQ     0     /* u32, futex: host bumps it */
#define MB_N       4     /* u32 number of ops */
#define MB_CHAIN   8     /* u32 P-PERF3: ring slot + 1 to notify (RS_MMD = this batch's seq) after the batch; 0 = none */
#define MB_SPIN    12    /* u32 mm thread spin (pause iterations) on MB_SEQ before FUTEX_WAIT; host-set, 0 = none */
#define MB_OPS     16    /* ops[]: {nr, a0..a5} u64 each, 56 bytes */
#define MB_OPSZ    56
#define MB_MAXOPS  72
#define MB_PATH    0xfd0 /* P-S4: path for an openat op (48 bytes after the last op slot) */
/* result page */
#define MR_DONE    0     /* u32 seq of the last completed batch (advisory; completion = pipe byte) */
#define MR_NEXEC   4     /* u32 ops executed (stops after first error) */
#define MR_RES     16    /* i64 res[MB_MAXOPS] */
/* profile mode (XNU_UM_SKAS_STATS): the host sets MR_PROF; the mm thread then stamps each batch and op (TSC). In the
   task-writable page: a forged value only falsifies this task's own statistics */
#define MR_PROF    0x2f0 /* u32 host: 1 = stamp */
#define MR_T0      0x2f8 /* u64 TSC when the mm thread took the batch */
#define MR_T1      0x300 /* u64 TSC when it finished it */
#define MR_OPC     0x308 /* u64 cycles[MB_MAXOPS]: each op's syscall (up to 0x548) */
#define MR_PARKED  0xf00 /* u32, futex: bumped by each new thread right before it parks */
/* mm thread adaptive spin state (stub-private, in the task-writable page: a forged value only changes how this
   task's own mm thread waits, and each spin stays bounded by the host's MB_SPIN) */
#define MR_MMISS   0xf08 /* u32 spins in a row that ran out; at MM_MISS_MAX the mm thread blocks without spinning */
#define MR_MSPC    0xf10 /* u64 TSC cycles the last full spin took */
#define MR_MT      0xf18 /* u64 TSC at the last FUTEX_WAIT */
/* P-BF1: seq of the last batch with a failed op (written before MR_DONE and RS_MMD). The ring handler of a thread
   resumed with that batch (RS_CMD == it) then posts an interrupt event instead of returning to user code. The host
   decides from the completion byte (2 = an op failed), never from this word, which only gates the handler: no user
   code of the task runs between its store and the handler's load (non-additive ops are queued only while no
   uthread is in user mode), so clearing it can only be done by code that is not running */
#define MR_FSEQ    0xf20
#define MM_MISS_MAX 4

/* zygote private data page (at STUB_REP_OFF in the zygote only) */
#define ZY_PID     0x70  /* u64 zygote pid */
#define ZY_IOV     0x40  /* struct iovec */
#define ZY_BUF     0x60  /* u64 payload / reply */
#define ZY_CMSG    0x80  /* control buffer, 64 bytes */

/* fds inside the stub */
#define STUB_FD_PHYSMEM 3
#define STUB_FD_DONE    4   /* write end of the completion pipe */
#define ZY_CTL_FD       5   /* zygote only: control socket */
#define STUB_FD_GPU     6   /* P-G8: the GPU-window memfd (only when um_skas_set_gpu gave one) */
#define STUB_FD_NAT     7   /* P-G1: the native-window memfd (only when um_skas_set_native gave one) */
#define STUB_FD_PCI     8   /* the PCI slot device's memfd (only when um_skas_set_pcimem gave one) */

#endif
