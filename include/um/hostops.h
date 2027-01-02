/*
 * xnu-um host-ops ABI: the ONLY interface between the XNU kernel image (arm64/arm64e
 * Mach-O, built with the Apple-target toolchain) and the Linux ELF host runtime.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Rules (both sides compile this header; it must mean the same thing on both):
 *  - No varargs and no va_list across the boundary (Darwin and AAPCS64 Linux differ there).
 *  - Only fixed-width scalars, pointers and the plain structs below. No struct passed by value.
 *  - Return convention for int64_t results: >= 0 success, < 0 is -(DARWIN errno). The host translates
 *    Linux errno -> Darwin errno before returning (see um_errno_linux_to_darwin in host/core).
 *  - Context: the tag beside each entry, [..], names the WIDEST context the kernel may call it from:
 *      IRQ     from an interrupt, with interrupts masked and spin locks held. Short; waits for no guest thread.
 *      SPIN    with a spin lock held and interrupts masked, not from an interrupt. A Linux call that can take
 *              microseconds or wait for a lock of the host.
 *      SLEEP   only from a thread that may block: interrupts on, no spin lock held.
 *      BOOT    once, while the kernel starts.
 *      IDLE    only from the CPU's idle loop.   POLL  not from an interrupt, no spin lock held: it runs irq_entry, which
 *              may switch threads.   ANY  anywhere; does not return.
 *    The tags come from reading both sides; nothing checks them. docs/interface.md lists the entries by subject.
 *  - The host calls the kernel only through the entries it registered (set_*_entry, set_preempt_trampoline, cpu_start,
 *    kb_thread_create*).
 *  - x18: the kernel image is built not to rely on x18 across host calls (Darwin reserves it, Linux
 *    code may clobber it).
 *  - Versioned: bump UM_HOSTOPS_VERSION on any layout change; the kernel refuses a mismatch.
 */
#ifndef UM_HOSTOPS_H
#define UM_HOSTOPS_H

#include <stdint.h>
#include <stddef.h>

/* How both sides call each other. Empty where the host's C compiler already follows the kernel's rules; a host whose
   compiler does not defines it when it is built. Every pointer to a function that crosses the boundary has it. */
#ifndef UM_HCALL
#define UM_HCALL
#endif

#define UM_HOSTOPS_VERSION 6u
/* Oldest version the other side may report. v6 only filled reserved slots with optional entries (NULL, or
   ops->version < 6, = absent), so a v5 host still boots a v6 kernel and vice versa. Kernels accept
   [UM_HOSTOPS_MIN_VERSION, UM_HOSTOPS_VERSION]. */
#define UM_HOSTOPS_MIN_VERSION 5u
/* Kernel VA window (x86_64 and arm64): the kernel image is mapped at its link address UM_KIMAGE_BASE
   (never slid: XNU pointer packing constants assume it) and all kmem_reserve VAs come from this 512 GiB window. Same
   values on both arches; the window ends below 2^41, so an aarch64 host needs a user VA of at least 41 bits (39-bit
   VA kernels are not supported). The xnu side mirrors it in osfmk/mach/{i386,arm}/vm_param.h (XNU_UM). */
#define UM_KWIN_BASE 0x00ff80000000ull  /* [UM_KWIN_BASE, UM_KIMAGE_BASE) = 2 GiB x86_64 kext basement (kexts are
                                           rel32-linked within +-2 GiB of kernel text). kmem_reserve is first-fit from
                                           UM_KWIN_BASE so the kernel's first reservation lands in the basement. On
                                           arm64 it is plain kernel VA (no rel32 limit; the kernel still reserves it
                                           first, so later first-fit reservations go above the image). */
#define UM_KIMAGE_BASE 0x010000000000ull /* kernel image link address (never slid) */
#define UM_KWIN_END  0x018000000000ull
#define UM_MAX_CPUS 64u
/* arm64: byte offset above TPIDR_EL0 (glibc's thread pointer) of the vCPU host thread's static-TLS slot
   that holds the kernel's current thread (XNU current_thread(); the machine layer stores it, interrupts masked).
   The host defines the slot as a local-exec __thread and checks this offset at startup (16 = the first static-TLS byte
   after the 16-byte aarch64 TCB). A multiple of 8 below 32768 (ldr scaled imm12). Kernel-text pcs interrupted on
   `ldr Xd, [Xd, #UM_A64_TLS_KTHREAD]` right after `mrs Xd, TPIDR_EL0` (same d) are rewound to the mrs before the host
   saves the context. x86_64: unused. */
#define UM_A64_TLS_KTHREAD 16   /* no 'u' suffix: also used as an assembler immediate */

struct um_as_op;
struct um_hfs_attr;
struct um_hfs_statfs;
struct um_dev_info;

/* ---------- handles ---------- */
typedef uint64_t um_as_t;      /* user address space (one host stub process) */
typedef uint64_t um_uthread_t; /* user thread (one host thread inside a stub process) */
typedef int64_t  um_hfd_t;     /* host file/dir handle (hostfs) */

/* ---------- Darwin user register state ----------
 * PRIMARY target: x86_64 (macOS 26 Intel userspace on a Linux x86_64 host).
 * SECONDARY target: arm64 (macOS arm64e userspace on a Linux aarch64 host).
 */
#if defined(__x86_64__)
/* GPR part == x86_thread_state64_t field order; FP part = raw XSAVE area (host-native format,
   XSAVE layout as reported by CPUID leaf 0xD; standard 512-byte legacy region first). */
#define UM_XSAVE_MAX 4096u
struct um_uregs {
	uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
	uint64_t rip, rflags, cs, fs, gs;   /* rflags.CF (bit 0) = Darwin syscall error flag */
	uint64_t fs_base;                    /* Darwin: unused by libsystem (0) */
	uint64_t gs_base;                    /* Darwin TSD base (thread_fast_set_cthread_self) */
	uint32_t xsave_size;                 /* valid bytes in xsave[] */
	uint32_t flags;                      /* reserved, 0 */
	uint8_t  xsave[UM_XSAVE_MAX] __attribute__((aligned(64)));
};
#elif defined(__arm64__) || defined(__aarch64__)
/* layout == arm_thread_state64 + arm_neon_state64 */
struct um_uregs {
	uint64_t x[29];
	uint64_t fp, lr, sp, pc;
	uint32_t cpsr;              /* NZCV in bits 31..28, carry = bit 29 (Darwin syscall error flag) */
	uint32_t flags;             /* reserved, 0 */
	/* user-visible thread registers, Darwin meaning */
	uint64_t tpidrro_el0;       /* Darwin TSD base. Emulated: host stores it in Linux TPIDR_EL0 */
	uint64_t tpidr_el0;         /* Darwin cpu-number/flags word. Emulated by text rewriting */
	/* FP/SIMD */
	__uint128_t v[32];
	uint32_t fpsr, fpcr;
};
#else
#error "xnu-um: unsupported architecture"
#endif

/* ---------- why uthread_run() returned ---------- */
enum um_uevent_kind {
	UM_UEV_SYSCALL   = 1,  /* x86_64: rip after the trapping insn; imm16 = 0 for `syscall` (0f 05), 0x80 for `int $0x80`
	                          (Linux treats int 0x80 from 64-bit code as an ia32 syscall, so PTRACE_SYSEMU stops on it too:
	                          the host MUST read the 2 bytes at rip-2 to tell them apart). `int $0x81/$0x82` are #GP ->
	                          UM_UEV_EXCEPTION (SIGSEGV) with addr = rip of the insn.
	                          arm64: svc executed, pc after the svc, imm16 = svc immediate (0x80 for Darwin) */
	UM_UEV_FAULT     = 2,  /* data/instruction abort: addr, access (UM_PROT_*), not_present */
	UM_UEV_EXCEPTION = 3,  /* other synchronous exception: host signal number + si_code (SIGILL, SIGTRAP/brk, SIGBUS align, SIGFPE) */
	UM_UEV_INTERRUPT = 4,  /* host kicked the thread (irq pending on this vCPU or uthread_kick()). regs are valid, resume later */
	UM_UEV_DEAD      = 5,  /* host thread/process vanished (should not happen; kernel treats as fatal for the task) */
};

struct um_uevent {
	uint32_t kind;          /* enum um_uevent_kind */
	uint32_t imm16;         /* SYSCALL: svc immediate */
	uint64_t addr;          /* FAULT: faulting VA; EXCEPTION: pc of faulting insn */
	uint32_t access;        /* FAULT: UM_PROT_READ/WRITE/EXEC that faulted */
	uint32_t not_present;   /* FAULT: 1 = no mapping, 0 = permission */
	int32_t  host_signo;    /* EXCEPTION */
	int32_t  host_code;     /* EXCEPTION: si_code */
	uint64_t esr;           /* arm64: ESR_EL1 from the stub sigframe esr_context, else 0.
	                           x86_64: (trapno << 32) | page-fault error code, from the stub-side SIGSEGV handler's
	                           uc_mcontext (trapno, err), UML stub_segv_handler style; 0 if unknown */
};

#define UM_PROT_READ  1u
#define UM_PROT_WRITE 2u
#define UM_PROT_EXEC  4u

/* ---------- interrupts ---------- */
/*
 * Per-vCPU shared state. The host owns it, the kernel reads/writes it lock-free.
 * irq_enabled == 0 means "kernel interrupts masked": the host must not call irq_entry; it sets the
 * pending bit and the kernel picks it up when it unmasks (ml_set_interrupts_enabled(TRUE) path calls
 * ops->irq_poll()).
 */
#define UM_IRQ_TIMER   0u   /* per-cpu deadline timer (timer_arm) */
#define UM_IRQ_IPI     1u   /* cross-cpu signal (cpu_kick) */
#define UM_IRQ_DEVICE  2u   /* first device line; device n = UM_IRQ_DEVICE + n, up to 63 */

struct um_cpu_shared {
	volatile uint64_t pending;      /* bit per UM_IRQ_* line */
	volatile uint32_t irq_enabled;  /* kernel's soft interrupt mask */
	volatile uint32_t in_irq;       /* host sets while irq_entry runs */
	uint64_t reserved[6];
};

/* ---------- boot ---------- */
struct um_memregion { uint64_t pa, size; };

struct um_boot_info {
	uint32_t version;              /* UM_HOSTOPS_VERSION */
	uint32_t ncpus;
	uint64_t phys_base;            /* "physical" address of first RAM byte (kernel-chosen view, normally 0x800000000) */
	uint64_t phys_size;
	void    *physmap;              /* host VA where all of RAM is mapped RW in the kernel process (phystokv = physmap + (pa - phys_base)) */
	uint64_t host_page_size;       /* 4096 or 16384 */
	const char *boot_args;         /* NUL terminated, like the boot-args NVRAM string */
	const void *device_tree;       /* flattened Apple DeviceTree (ADT) built by the host, may be NULL in early phases */
	uint64_t device_tree_size;
	struct um_cpu_shared *cpus;    /* [ncpus] */
	uint64_t host_now_ns_at_boot;
	/* --- v3 additions --- */
	uint64_t kernel_va, kernel_pa, kernel_size, kernel_slide, kernel_mh; /* kernel image placement (slide 0 on x86_64) */
	uint64_t phys_free;        /* first RAM pa not used by loaded images */
	uint64_t phys_avail_end;   /* RAM in [phys_free, phys_avail_end) is free for the kernel; above it host-reserved (dev rings) */
	uint32_t nkexts, reserved0;
	uint64_t kext_mh[16];      /* kernel VA of each host-loaded kext's mach header */
};

/* --- Slots for host threads that are not vCPUs, opt-in on both sides (host XNU_UM_SHAPE_B=1, boot-arg um_shape_b=N).
   The kernel has nslots XNU per-CPU contexts (cpu_data, interrupt stack, per-CPU allocations). Slots [0, ncpus) are the
   vCPUs, each owned for life by its vCPU host thread. Slots [ncpus, nslots) are never started as XNU processors: a host
   thread that is not a vCPU borrows one for a kernel entry. boot_info.cpus[] has nslots entries when nslots > ncpus. */
#define UM_HOSTOPS_SLOTS 1u          /* this header has struct um_slot_ops and the um_boot_ext slot fields */
#define UM_SLOT_NOWAIT  1u           /* slot_claim: return UM_SLOT_NONE instead of waiting when all are taken */
#define UM_SLOT_NONE    0xffffffffu
#define UM_SLOT_KIND_TIMER 0u        /* the host timer thread's periodic probe callout */
struct um_slot_ops {                 /* append-only; size says what is present */
	uint32_t size;                   /* sizeof(struct um_slot_ops) as built by the host */
	uint32_t reserved;
	/* Claim a free slot in [ncpus, nslots) for the calling host thread and bind it: from now on cpu_self() returns
	   the slot and kernel faults / traps (kfault, ktrap) on this thread are dispatched for it, as on a vCPU thread.
	   All taken: waits (futex on a generation word) unless UM_SLOT_NOWAIT. Never returns a vCPU slot. */
	uint32_t (UM_HCALL *slot_claim)(uint32_t flags); /* [SLEEP; IRQ with UM_SLOT_NOWAIT] */
	/* Unbind and free the slot; wakes one waiter. Only the thread that claimed it may release it. */
	void     (UM_HCALL *slot_release)(uint32_t slot); /* [SPIN] */
	/* Kernel registers its entry for host-originated slot calls. The host calls it on one of its own non-vCPU
	   threads with the slot already claimed and bound, and releases the slot after it returns. Kernel interrupts
	   are masked in the slot (cpus[slot].irq_enabled = 0) and nothing is ever pending there. The entry must not
	   block. Only UM_SLOT_KIND_TIMER is used (the timer thread, at most every 10 ms). */
	void     (UM_HCALL *set_slot_entry)(void (UM_HCALL *entry)(uint32_t slot, uint32_t kind)); /* [BOOT] */
};

/* Extended boot parameters (see hostops.boot_ext). Append-only; size tells the kernel what is present.
   Neither side may require size >= sizeof(struct um_boot_ext): the base is UM_BOOTEXT_BASE_SIZE, later fields are
   checked one by one.
   Not visible to guest userland (unlike boot-args / kern.bootargs). */
struct um_boot_ext {
	uint32_t size;                 /* sizeof(struct um_boot_ext) as built by the host */
	uint32_t flags;                /* UM_BOOTEXT_* */
	uint64_t kext_info;            /* kernel VA of the kext info table (was boot-arg um_kext_info), 0 = none */
	uint64_t dax_base, dax_size;   /* guest-pa DAX window (was um_dax_base/size), size 0 = off */
	uint64_t slide_base, slide_size; /* guest-pa slide window (was um_slide_base/size), size 0 = off */
	uint64_t gpu_base, gpu_size;   /* guest-pa GPU memory window, own memfd, size 0 = off */
	uint64_t nat_base, nat_size;   /* guest-pa native window (own memfd, physmap-covered), size 0 = off */
	uint64_t reserved[6];
	/* Kernel tunables (um_* diagnostics etc.): NUL-separated "key=value" strings, double-NUL terminated.
	   Kernels look here first, then in boot-args. */
	char     tunables[1024];
	/* --- end of the base (UM_BOOTEXT_BASE_SIZE = 1152) --- */
	/* Slots: present when size >= UM_BOOTEXT_SLOTS_SIZE. A host with slots off keeps size = BASE_SIZE. */
	uint32_t nslots;                 /* 0 = off; else ncpus < nslots <= UM_MAX_CPUS */
	uint32_t allow_cpus;             /* CPUs this VM may use on the host: |sched_getaffinity| capped by
	                                    ceil(cgroup cpu.max), min 1; what the guest's hw.ncpu family reports */
	const struct um_slot_ops *slot_ops;
};
#define UM_BOOTEXT_BASE_SIZE  __builtin_offsetof(struct um_boot_ext, nslots)
#define UM_BOOTEXT_SLOTS_SIZE (__builtin_offsetof(struct um_boot_ext, slot_ops) + sizeof(void *))
#ifndef __cplusplus
_Static_assert(__builtin_offsetof(struct um_boot_ext, nslots) == 1152 &&
    __builtin_offsetof(struct um_boot_ext, slot_ops) == 1160, "um_boot_ext: append-only layout");
#endif
#define UM_BOOTEXT_HAVE_GPU   0x1u
#define UM_BOOTEXT_HAVE_NATIVE 0x2u  /* nat_base/nat_size valid and nat_alloc/nat_free/nat_mincore present */
#define UM_BOOTEXT_AS_ADDITIVE 0x4u  /* as_batch accepts UM_AS_OP_ADDITIVE (absent: the kernel must not set it) */
#define UM_BOOTEXT_STUB_GONE   0x8u  /* When the host reports a task's death (UM_UEV_DEAD, or an op dropped or
                                        failed because the task died) and when as_destroy returns, no thread of that
                                        task's host process can run user code again: its stubs have exited, or they
                                        are parked and never resumed. A host that cannot make sure of this aborts the
                                        VM. Absent: a dead task may still write pages XNU has freed, and the kernel
                                        zeroes every page it hands out. */

/* One generic PCI slot, as pci_slot_info reports it. Fields are only ever appended: the kernel
   reads a field only below out->size. The kernel sets out->size to its buffer size before the call; the host fills
   at most that many bytes and sets out->size to what it filled. Addresses are guest-physical. The host backs [memfd_pa, memfd_pa + memfd_len) with
   the device process's own memfd (never guest RAM), as an ordinary mirrorable phys range like the DAX window. The
   register windows are the BARs flagged UM_PCI_BAR_TRAP: no host page, every access goes through pci_mmio. */
#define UM_PCI_BARS        6u
#define UM_PCI_MAX_VECTORS 64u      /* one bit each in pci_msi_take's mask */
#define UM_PCI_BAR_TRAP    1u       /* registers: kernel accesses trap to pci_mmio; user mappings get EXC_BAD_ACCESS */
#define UM_PCI_BAR_MEMORY  2u       /* backed by the device's memfd at memfd_pa */
#define UM_PCI_BAR_PREF    4u       /* prefetchable */
#define UM_PCI_BAR_64      8u       /* a 64-bit BAR (may lie above 4 GiB) */
#define UM_PCI_BAR_WAIT    16u      /* every write waits for the device's acknowledgement (BAR0) */
struct um_pci_slot_info {
	uint32_t size;                   /* in: the kernel's buffer size; out: bytes the host filled */
	uint32_t flags;                  /* 0 */
	uint64_t mem32_base, mem32_len;  /* the bridge's memory window, below 4 GiB */
	uint64_t pref_base, pref_len;    /* the bridge's prefetchable window, below 16 TiB; it may lie above 4 GiB */
	uint64_t memfd_pa, memfd_len;    /* the memfd-backed BAR's window (inside pref), 0/0 for none */
	uint32_t irq_line;               /* UM_IRQ_DEVICE + n */
	uint32_t vectors;                /* MSI-X vectors, <= UM_PCI_MAX_VECTORS; 0 = one plain MSI vector */
	uint16_t vendor, device;
	uint32_t class_rev;              /* class << 8 | revision */
	uint64_t bar_size[UM_PCI_BARS];  /* 0 = no BAR */
	uint32_t bar_flags[UM_PCI_BARS]; /* UM_PCI_BAR_* */
};
#ifndef __cplusplus
_Static_assert(sizeof(struct um_pci_slot_info) == 144, "um_pci_slot_info has no padding");
#endif

/* ---------- the table ---------- */
struct um_hostops {
	uint32_t version, size;        /* UM_HOSTOPS_VERSION, sizeof(struct um_hostops) */

	/* --- console / panic --- */
	void    (UM_HCALL *console_write)(const char *buf, uint64_t len); /* [SPIN] */
	int64_t (UM_HCALL *console_read)(char *buf, uint64_t len);        /* [SPIN] non-blocking, 0 = nothing */
	void    (UM_HCALL *host_abort)(const char *msg) __attribute__((noreturn)); /* [ANY] */

	/* --- time --- */
	uint64_t (UM_HCALL *now_ns)(void);                                /* [IRQ] CLOCK_MONOTONIC */
	uint64_t (UM_HCALL *wall_ns)(void);                               /* [IRQ] CLOCK_REALTIME */
	void     (UM_HCALL *timer_arm)(uint32_t cpu, uint64_t deadline_ns); /* [IRQ] one-shot, raises UM_IRQ_TIMER on cpu; UINT64_MAX = cancel */

	/* --- CPUs and interrupts --- */
	/* Start secondary vCPU 'cpu': host thread calls entry(cpu, arg) on a fresh host stack. */
	/* [SLEEP] */
	int64_t (UM_HCALL *cpu_start)(uint32_t cpu, void (UM_HCALL *entry)(uint32_t cpu, void *arg), void *arg);
	uint32_t (UM_HCALL *cpu_self)(void);                           /* [IRQ] which vCPU is the calling host thread */
	/* [IRQ] set pending bit, wake/interrupt target */
	void    (UM_HCALL *cpu_kick)(uint32_t cpu, uint32_t irq_line);
	void    (UM_HCALL *cpu_idle)(uint32_t cpu, uint64_t deadline_ns); /* [IDLE] block until any pending bit or deadline (WFI) */
	void    (UM_HCALL *irq_poll)(uint32_t cpu);                       /* [POLL] deliver pending lines now (calls irq_entry synchronously) */
	/* registered by the kernel before enabling interrupts; called by the host on the vCPU thread
	   (from a signal handler on the vCPU's alternate stack, or from irq_poll) with the pending mask it consumed */
	/* irq_entry: called on the vCPU thread in normal (non-signal) context: either from irq_poll, or, when the IRQ
	   signal interrupted kernel text with irq_enabled != 0, on the interrupted kernel thread's own stack (x86_64: 128
	   bytes below the interrupted rsp; arm64: below the 128-byte red zone) after the host saved the complete interrupted
	   state (GPRs, flags, XSAVE / V regs + FPSR/FPCR). irq_enabled = 0 and in_irq = 1 while it runs. irq_entry MAY
	   context-switch kernel threads (resumed later, possibly on another vCPU). An IRQ that hits host text (a hostops
	   call in progress) stays pending and is retried 1 ms later; the kernel should check pending after hostops calls.
	   Return: 0 = plain return, 1 = "preempt" -> the host enters the trampoline (set_preempt_trampoline):
	   x86_64: as if the interrupted insn were `call fn`: [rsp] = interrupted rip, rsp = interrupted rsp - 8 (no
	   alignment guarantee), all other GPRs/rflags/FP equal the interrupted values, irq_enabled = 1, in_irq = 0. Only
	   red-zone-free code (-mkernel) may be preempted this way (return 0 otherwise).
	   arm64: the host calls fn() as a plain AAPCS64 function on the interrupted stack (below the red zone) with
	   irq_enabled = 1, in_irq = 0, then restores the full interrupted state. From irq_poll the return value is ignored. */
	void    (UM_HCALL *set_irq_entry)(int (UM_HCALL *irq_entry)(uint32_t cpu, uint64_t lines)); /* [BOOT] */
	void    (UM_HCALL *set_preempt_trampoline)(void (UM_HCALL *fn)(void)); /* [BOOT] */

	/* --- kernel-side memory helpers (host VA in the kernel process) --- */
	/* reserve VA for kernel_map backing (PROT_NONE). x86_64: every reservation lies inside the fixed kernel window
	   [UM_KWIN_BASE, UM_KWIN_END) */
	void   *(UM_HCALL *kmem_reserve)(uint64_t size, uint64_t align); /* [SLEEP] */
	int64_t (UM_HCALL *kmem_map_phys)(void *va, uint64_t pa, uint64_t size, uint32_t prot); /* [SPIN] alias RAM pages at va */
	int64_t (UM_HCALL *kmem_unmap)(void *va, uint64_t size);           /* [SPIN] back to PROT_NONE reservation */
	int64_t (UM_HCALL *kmem_protect)(void *va, uint64_t size, uint32_t prot); /* [SPIN] */
	void    (UM_HCALL *icache_sync)(void *va, uint64_t size); /* [IRQ] */

	/* --- user address spaces (SKAS stub processes) --- */
	int64_t (UM_HCALL *as_create)(um_as_t *out); /* [SLEEP] */
	int64_t (UM_HCALL *as_destroy)(um_as_t as); /* [SLEEP] */
	/* map 'size' bytes of RAM starting at pa into the stub at user va (MAP_SHARED|MAP_FIXED from the physmem memfd) */
	/* pa may also lie in a range returned by hfs_dax_map (v6, read-only: UM_PROT_WRITE gives -EACCES). */
	int64_t (UM_HCALL *as_map)(um_as_t as, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot); /* [SPIN] */
	int64_t (UM_HCALL *as_unmap)(um_as_t as, uint64_t va, uint64_t size); /* [SPIN] */
	int64_t (UM_HCALL *as_protect)(um_as_t as, uint64_t va, uint64_t size, uint32_t prot); /* [SPIN] */
	/* batched form: n triples of the above, applied in order with one stub round trip */
	int64_t (UM_HCALL *as_batch)(um_as_t as, const struct um_as_op *ops, uint32_t n); /* [SPIN] */

	/* --- user threads --- */
	int64_t (UM_HCALL *uthread_create)(um_as_t as, um_uthread_t *out); /* [SLEEP] */
	int64_t (UM_HCALL *uthread_destroy)(um_uthread_t t); /* [SLEEP] */
	/* Run t on the calling vCPU until a trap. regs in/out. Blocks the vCPU thread; returns
	   UM_UEV_INTERRUPT if an irq became pending for this vCPU (host uses PTRACE_INTERRUPT). */
	/* x86_64 FP: the full XSAVE image travels in regs->xsave both ways; on input xsave_size == 0 means "keep the
	   stub thread's current FP state". The host preserves the calling vCPU thread's own FP state around the call.
	   Output regs: cs reported as Darwin USER64_CS (0x2b); cs/fs/gs selectors ignored on input. For `int $0x80` Linux's
	   ia32 gate truncates rax to its low 32 bits. ev->addr = address of the trapping insn. */
	int64_t (UM_HCALL *uthread_run)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev); /* [SLEEP] */
	void    (UM_HCALL *uthread_kick)(um_uthread_t t);        /* [IRQ] make a running uthread_run return INTERRUPT */

	/* --- hostfs (paths are relative to a host export root; never escape it) --- */
	int64_t (UM_HCALL *hfs_root)(uint32_t export_id, um_hfd_t *out); /* [SLEEP] */
	/* hfs_lookup flags: hosts ignore unknown bits. UM_HFS_LOOKUP_DIRHINT: the caller expects a directory
	   (a listing showed one there, or the name is not the last path component); the host may open it for reading
	   at once. A hint only: handle semantics, attributes, xattrs and errors are the same with or without it. */
	int64_t (UM_HCALL *hfs_lookup)(um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_getattr)(um_hfd_t f, struct um_hfs_attr *attr); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_setattr)(um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_read)(um_hfd_t f, uint64_t off, void *buf, uint64_t len); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_write)(um_hfd_t f, uint64_t off, const void *buf, uint64_t len); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_create)(um_hfd_t dir, const char *name, uint32_t mode, uint32_t type, const char *link_target, um_hfd_t *out, struct um_hfs_attr *attr); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_remove)(um_hfd_t dir, const char *name, uint32_t is_dir); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_rename)(um_hfd_t fromdir, const char *from, um_hfd_t todir, const char *to, uint32_t flags); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_link)(um_hfd_t f, um_hfd_t todir, const char *to); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_readlink)(um_hfd_t f, char *buf, uint64_t len); /* [SLEEP] */
	/* fills buf with packed struct um_hfs_dirent records starting at *cookie; updates *cookie; returns bytes */
	int64_t (UM_HCALL *hfs_readdir)(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_getxattr)(um_hfd_t f, const char *name, void *buf, uint64_t len); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_setxattr)(um_hfd_t f, const char *name, const void *buf, uint64_t len, uint32_t flags); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_listxattr)(um_hfd_t f, char *buf, uint64_t len); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_removexattr)(um_hfd_t f, const char *name); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_fsync)(um_hfd_t f); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_statfs)(um_hfd_t f, struct um_hfs_statfs *st); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_close)(um_hfd_t f); /* [SLEEP] */

	/* --- generic devices: shared-memory rings (block, net, gpu, display, input, audio) --- */
	/* Opens host device 'name' ("block0", "net0", "gpu0", "display0", "input0", ...). The host returns
	   a RAM region (pa,size) it shares with the device backend and an irq line. Protocols live in
	   include/um/dev_*.h. */
	int64_t (UM_HCALL *dev_open)(const char *name, struct um_dev_info *info); /* [SLEEP] */
	void    (UM_HCALL *dev_notify)(uint32_t dev_id, uint32_t queue);   /* [SPIN for net0; else SLEEP] doorbell: kernel -> host backend */
	int64_t (UM_HCALL *dev_close)(uint32_t dev_id); /* [SLEEP] */

	/* --- v3 additions (took reserved slots, no size change) --- */
	/* [ANY] flush console, exit the host process */
	void    (UM_HCALL *host_exit)(int32_t status) __attribute__((noreturn));
	int64_t (UM_HCALL *cpu_set_base)(uint64_t base); /* [IRQ] x86_64: set calling vCPU thread's %gs base; fallback for hosts without
	                                           FSGSBASE (else the kernel may use wrgsbase). arm64: -ENOSYS */
	/* --- v4 additions --- */
	/* Kernel-mode page-fault upcall. When a vCPU thread takes SIGSEGV/SIGBUS while executing kernel image/kext
	   code (not host text) and the fault address is inside [UM_KWIN_BASE, UM_KWIN_END), the host calls kfault in the same
	   context as an irq_entry from a signal (interrupted kernel stack, normal context, full state saved), except
	   irq_enabled is left as it was at the fault. kfault MAY block / context-switch. access = UM_PROT_* from the #PF
	   error code (arm64: ESR). Return 0 = resolved, retry the faulting insn; nonzero = fatal (crash dump). */
	void    (UM_HCALL *set_kfault_entry)(int (UM_HCALL *kfault)(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc)); /* [BOOT] */
	/* --- v5 additions --- */
	/* Kernel-mode synchronous exception other than #PF (SIGILL ud1/ud2, SIGTRAP int3, SIGFPE #DE) on a vCPU
	   thread with pc in kernel code inside [UM_KWIN_BASE, UM_KWIN_END). The host calls ktrap on the faulting stack
	   with the full register file (struct um_uregs layout); trapno = x86 vector (6 #UD, 3 #BP, 0 #DE).
	   Return 0: resume with *regs (the kernel may advance rip); nonzero: not handled, take the crash path.
	   May not block. NULL (default) = crash path. */
	/* [BOOT] */
	void    (UM_HCALL *set_ktrap_entry)(int (UM_HCALL *ktrap)(uint32_t cpu, uint32_t trapno, void *regs));
	/* --- v6 additions (optional: NULL or ops->version < 6 = absent) --- */
	/* The kernel no longer needs RAM [pa, pa+size) (free pages). The host may drop its copy (Linux:
	   fallocate(PUNCH_HOLE|KEEP_SIZE) on the RAM memfd). The range reads as zero afterwards and gets fresh host
	   memory at the next write. pa and size page-aligned, inside RAM. Returns 0, or -EINVAL / -errno. May block for
	   hundreds of microseconds: call from a thread, never with interrupts off or spin locks held. */
	int64_t (UM_HCALL *phys_discard)(uint64_t pa, uint64_t size); /* [SLEEP] */
	/* Map [off, off+size) of the open host file f read-only into the DAX window and return its guest-physical
	   address in *pa (page-aligned; size rounded up to pages, the tail beyond EOF reads zero). The pages are
	   readable through phystokv and may be passed to as_map without UM_PROT_WRITE (as_map with WRITE: -EACCES).
	   Mapping the same range again returns the same pa and takes a reference. -ENOTSUP if the file is not
	   eligible (writable export, not a regular file); then use hfs_read. */
	int64_t (UM_HCALL *hfs_dax_map)(um_hfd_t f, uint64_t off, uint64_t size, uint64_t *pa); /* [SLEEP] */
	/* Drop one reference; the window range is unmapped when the last one goes. The caller must have removed
	   every as_map of it first. */
	int64_t (UM_HCALL *hfs_dax_unmap)(uint64_t pa, uint64_t size); /* [SLEEP] */
	/* Size of the host terminal behind the console: (rows << 16) | cols (both 1..65535), or -ENOTTY (Darwin 25)
	   when neither host fd 0 nor fd 1 is a terminal. Never blocks, takes no locks; callable from any vCPU thread with
	   interrupts disabled. The kernel polls it at most a few times a second. */
	int64_t (UM_HCALL *console_winsize)(void); /* [SPIN] */
	/* Boot milestone notification. UM_BOOT_KEXTS_COPIED: every _PrelinkExecutableSourceAddr /
	   _UMRegionSourceAddr byte and the um_kext_info table have been copied, so the host may drop them. */
	void    (UM_HCALL *boot_phase)(uint32_t phase); /* [BOOT] */
	/* --- v6 extension (lazy kernel mappings): taken from reserved[], so the version stays 6 and the size is
	   unchanged. Older hosts leave these zero, so the kernel must test each one for NULL and fall back to
	   kmem_map_phys. --- */
	/* Like kmem_map_phys, but no page is present: every access to [va, va+size) faults (SIGBUS -> kfault) until
	   kmem_pte_install. One host VMA for the whole range. kmem_protect works on it; kmem_unmap or kmem_map_phys over
	   part of it replace that part. RAM only (not the DAX window). -ENOTSUP: use kmem_map_phys. */
	int64_t (UM_HCALL *kmem_map_lazy)(void *va, uint64_t pa, uint64_t size, uint32_t prot); /* [SPIN] */
	/* Make [va, va+size) of a lazy range present. Contents are kept; holes become zero pages. Pages that are already
	   present are not an error. Never blocks on locks; callable with interrupts off. */
	int64_t (UM_HCALL *kmem_pte_install)(void *va, uint64_t size); /* [SPIN] */
	/* Make [va, va+size) of a lazy range absent again (faults on access). Contents are kept. */
	int64_t (UM_HCALL *kmem_pte_zap)(void *va, uint64_t size); /* [SPIN] */
	/* --- v6 extension: boot parameters that used to travel as um_* boot-args.
	   Returns a host-owned, read-only struct valid for the kernel's lifetime. NULL op (older host) = fall back to the
	   um_* boot-args. Kernels must check ext->size before reading a field (fields are only ever appended). --- */
	const struct um_boot_ext *(UM_HCALL *boot_ext)(void); /* [BOOT] */
	/* --- v6 extension (SMC): taken from reserved[]; version and size unchanged. NULL (also
	   on older hosts, which leave it zero) = the host has no SMC device; the kernel must test it for NULL. --- */
	/* Apple SMC key read (the equivalent of QEMU's isa-applesmc). key = the 4 ASCII characters, the first one in the
	   top byte ('OSK0' = 0x4f534b30). On success copies the key's value (SMC byte order) to buf and returns
	   ((uint64_t)type << 32) | size: type = the key's 4CC data type ('ch8*' = 0x6368382a), size = its length in
	   bytes (1..32). buf == NULL with len == 0 returns the same without copying (key info). Otherwise len must equal
	   size: -EINVAL, nothing copied. Unknown key: -ENOENT. Never blocks, takes no locks; callable from any vCPU
	   thread with interrupts disabled. Values may be secret (OSK0/OSK1): the kernel must not log them or hand them
	   to user space. */
	int64_t (UM_HCALL *smc_read_key)(uint32_t key, void *buf, uint32_t len); /* [IRQ] */
	/* --- v6 extension (readdirplus): taken from reserved[]; version and size unchanged. NULL (also
	   on older hosts) = no readdirplus; the kernel must test it for NULL and fall back to hfs_readdir + hfs_lookup. --- */
	/* hfs_readdir with the attributes of every entry: same cookies, same entries (and hidden ones) as hfs_readdir, but
	   packed struct um_hfs_direntplus records. attr is what hfs_lookup(dir, name) would return; when it cannot be read
	   (entry gone, EXDEV under RESOLVE_NO_XDEV, ...) attr_err holds the negative Darwin errno and attr is zero.
	   "." and ".." carry attr_err = -EINVAL (callers that need them use hfs_lookup). Returns bytes, 0 at the end. */
	int64_t (UM_HCALL *hfs_readdirplus)(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len); /* [SLEEP] */
	/* --- v6 extension (kfault with registers): the last reserved[] slot; version and size unchanged. NULL
	   (older hosts leave it zero) = the host only knows set_kfault_entry. --- */
	/* Like set_kfault_entry, but kfault also gets the faulting context's register file (struct um_uregs GPR part;
	   xsave_size = 0) and may change it. Only the fields before xsave[] (arm64: before v[]) exist: never touch
	   later fields or copy the whole struct. x86_64: a changed rsp is refused (crash path). regs points into the saved state on the interrupted
	   kernel stack and stays valid until kfault returns, also across a block / context switch inside kfault.
	   Return 0 = resume with *regs: an unchanged regs retries the faulting instruction. Nonzero = fatal (crash dump),
	   as before. When both entries are registered the host calls only this one, in-process mode included. Same
	   context rules as set_kfault_entry. */
	void    (UM_HCALL *set_kfault_entry_regs)(int (UM_HCALL *kfault)(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs)); /* [BOOT] */
	/* ===== Appended ops (after reserved[], now used up): the struct grows. RULE: every op from here on is optional on both sides.
	   The kernel reads them only through um_hostop_sz(field), which is NULL when the field lies beyond ops->size; neither
	   side may require size >= sizeof(struct um_hostops) (minimum = offsetof(first appended op)). ===== */
	/* --- Slide share (optional: NULL, or ops->size too small = absent). Shared slid shared-region
	   pages, opt-in only (um_slide_fixed). key = sha256(dyld cache UUID, slide, mapping file offset, size, page size),
	   opaque to the host. Committed files are read-only and shared by every VM of this host user. --- */
	/* Look up a committed run: on success 0 and *pa = a read-only DAX-window range of size bytes holding the slid pages
	   (as hfs_dax_map: phystokv-readable, as_map without UM_PROT_WRITE). -ENOENT: not committed yet. May block (file
	   open + mmap): call from a thread, never with interrupts off or spin locks held. */
	int64_t (UM_HCALL *slide_share)(const uint8_t key[32], uint64_t size, uint64_t *pa); /* [SLEEP] */
	/* Strict variant: runs are made only by the host tool um-slidegen, never from guest memory. Hosts return
	   -EROFS and kernels never call it. (Older hosts, and kernels before slide key v2, still have the publishing path.) */
	int64_t (UM_HCALL *slide_share_commit)(const uint8_t key[32], uint64_t window_pa, uint64_t size, uint64_t *pa); /* [never called] */
	/* --- hfs_setattr2 / hfs_write2 (optional: NULL, or ops->size too small = absent). hfs_setattr / hfs_write that
	   also return the object's attributes right after the change, saving the kernel the hfs_getattr that would follow.
	   Same arguments, results and side effects as hfs_setattr / hfs_write. out must not be NULL. When the op succeeded
	   (setattr2: 0; write2: bytes > 0) *out is what hfs_getattr would return at that point, or all zero (ino 0) if the
	   host could not read it (the op's result is unchanged). Otherwise (error, or write2 of 0 bytes) *out is zero. --- */
	int64_t (UM_HCALL *hfs_setattr2)(um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask, struct um_hfs_attr *out); /* [SLEEP] */
	int64_t (UM_HCALL *hfs_write2)(um_hfd_t f, uint64_t off, const void *buf, uint64_t len, struct um_hfs_attr *out); /* [SLEEP] */
	/* --- hfs_readdirplusx (optional: NULL, or ops->size too small = absent). hfs_readdirplus plus the
	   Finder metadata that getattrlistbulk callers ask for, in struct um_hfs_direntplusx records: same cookies, entries,
	   attr and attr_err as hfs_readdirplus. When attr_err == 0, xflags says which Darwin xattrs the entry has
	   (UM_HFS_X_*), finderinfo is com.apple.FinderInfo when it is exactly 32 bytes (else zero) and rsrc_length is the
	   size of com.apple.ResourceFork (0 if none); all three are what hfs_listxattr / hfs_getxattr on the entry return. --- */
	int64_t (UM_HCALL *hfs_readdirplusx)(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len); /* [SLEEP] */
	/* --- hfs_fsync2 (optional: NULL, or ops->size too small = absent). fsync with Darwin's
	   levels (how = UM_HFS_FSYNC_*). DATA is fsync(2): the data goes to the device, no cache flush; the device is
	   the host kernel, so the host only starts writeback (sync_file_range WRITE; directories: nothing; see
	   host/dev/hostfs/hostfs.c for the XNU_UM_HOSTFS_FSYNC_DATA override). FULL is fcntl F_FULLFSYNC: stable
	   storage (host fsync). BARRIER is F_BARRIERFSYNC: earlier writes are stable before later ones (host
	   fdatasync). 0 or a negative Darwin errno; -EINVAL for an unknown how. hfs_fsync stays FULL. --- */
	int64_t (UM_HCALL *hfs_fsync2)(um_hfd_t f, uint32_t how); /* [SLEEP] */
	/* --- Native window (optional: NULL, ops->size too small, or boot_ext nat_size 0 =
	   absent). Anonymous memory backed by a host memfd of its own, addressed by guest pa inside
	   [nat_base, nat_base + nat_size), readable and writable through phystokv like RAM. First touch, from the kernel
	   or from a task, is a host page fault with no event to XNU. Sizes and pas are multiples of the kernel page size.
	   nat_alloc: *pa = a new zero-filled range of size bytes; 0, or -ENOMEM (window full), -EINVAL (size).
	   nat_free: give back a page-aligned subrange of earlier nat_alloc ranges. Its host pages go (punched) and the
	   pas may be handed out again; the caller removed every as_map of it first. 0 or -EINVAL.
	   nat_mincore: one byte per kernel page of [pa, pa + size): bit 0 = the page holds data on the host, resident or
	   swapped out; 0 only for a page never touched or punched. Other bits 0. Where the host cannot tell, the answer
	   is 1. It never blocks on I/O. 0 or -EINVAL.
	   phys_discard on native pas punches them (they read zero after). as_map / as_batch take native pas with any
	   prot: the stub maps the memfd MAP_SHARED at that offset. --- */
	int64_t (UM_HCALL *nat_alloc)(uint64_t size, uint64_t *pa); /* [SLEEP] */
	int64_t (UM_HCALL *nat_free)(uint64_t pa, uint64_t size); /* [SLEEP] */
	int64_t (UM_HCALL *nat_mincore)(uint64_t pa, uint64_t size, uint8_t *vec); /* [SLEEP] */
	/* --- as_batch2 (optional: NULL or ops->size too small = absent; the host fills it only while
	   its as_batch entry barrier is on). as_batch with an "entered host" word: the kernel stores 1 to *entered
	   before the call; the host stores 0 (release) once the batch is registered with the AS. From then on, any
	   uthread of as that is resumed (uthread_run) runs user code only after these ops are applied, whether
	   as_batch2 has returned yet or not. Return value and op semantics as as_batch (UM_AS_OP_ADDITIVE included).
	   *entered must stay valid until the call returns. --- */
	int64_t (UM_HCALL *as_batch2)(um_as_t as, const struct um_as_op *ops, uint32_t n, volatile uint32_t *entered); /* [SPIN] */
	/* --- cpu_wake (optional: NULL or ops->size too small = absent). End cpu's cpu_idle
	   without an interrupt: no pending bit, no signal. A wake that finds cpu outside cpu_idle makes its next
	   cpu_idle return at once (one token, not counted), so "set waitmask, recheck, cpu_idle" loses no wake.
	   Callable from any thread and from interrupt context. --- */
	void    (UM_HCALL *cpu_wake)(uint32_t cpu); /* [IRQ] */
	/* --- lock_park (optional: NULL or ops->size too small = absent). Park the calling vCPU thread on a word of its
	   own until lock_park(cpu, 0) or the deadline (now_ns). Interrupts, pending or new, do not end it, and it takes
	   nothing from cpu_idle / cpu_wake: for a spin-lock waiter with its soft mask off. deadline 0 = wake cpu; a wake
	   that finds it not parked is kept (one token) and ends its next park at once. Returns 1 = woken, 0 = deadline
	   (or cpu is not the caller's vCPU). The wake is callable from any thread and from interrupt context. --- */
	uint32_t (UM_HCALL *lock_park)(uint32_t cpu, uint64_t deadline); /* [SPIN; wake: IRQ] */
	/* --- nat_resident (optional: NULL or ops->size too small = absent; the host fills it only with a
	   native window). Bytes of host memory the native window holds now: the window memfd's allocated blocks
	   (fstat st_blocks * 512, in host pages). Pages a stub or the kernel first touched (a read fault on a hole
	   allocates too) are counted; punched pages (nat_free, phys_discard) are not; pages swapped out stay counted.
	   O(1), never blocks. Returns bytes >= 0 (0 with no window), or -UM_DARWIN_EIO if the host cannot read it. --- */
	int64_t (UM_HCALL *nat_resident)(void); /* [IRQ] */
	/* --- nat_swap_state (optional: NULL or ops->size too small = absent; the
	   host fills it only with a native window). Can this host process's memory be swapped out? 0 = no swap
	   possible, 1 = swap possible, -UM_DARWIN_EIO = unknown. A report only: the kernel does not read it, and swap
	   loses no data because nat_mincore counts a swapped-out page as there. Host rules, in order: own cgroup v2
	   memory.swap.max readable and "0" -> 0; else SwapTotal > 0 or an active /proc/swaps entry -> 1 (cgroup v1
	   memsw == mem does not give 0); else both files read and no host swap -> 0; else -UM_DARWIN_EIO. Evaluated
	   once at host start: swap turned on later is not noticed. O(1), never blocks. --- */
	int64_t (UM_HCALL *nat_swap_state)(void); /* [IRQ] */
	/* --- PCI slot (optional: NULL, or ops->size too small, = no slot; an empty slot
	   changes nothing in the boot layout or any fault path). A generic PCI slot backed by a separate device process
	   over a SOCK_SEQPACKET socket (no TCP, no listening socket); the device never gets guest RAM. --- */
	/* Fills *out for slot (0-based). 0, or -ENOENT (Darwin errno, as every op) for no such slot (the bridge then publishes nothing).
	   Never blocks. */
	int64_t (UM_HCALL *pci_slot_info)(uint32_t slot, struct um_pci_slot_info *out); /* [IRQ] */
	/* One register access to a UM_PCI_BAR_TRAP BAR: size 1, 2, 4 or 8, off aligned to size and inside the BAR. A read
	   fills *val; a write to a UM_PCI_BAR_WAIT BAR waits for the device's acknowledgement, other writes are posted
	   but never dropped on a live slot. Accesses take turns in arrival
	   order. From the moment an access has its turn it has one absolute deadline (EINTR does not restart it) covering
	   the send and the answer: 250 ms by default, the host option limit_ms, fixed for the boot. Waiting for the turn
	   has no deadline of its own; it ends when the slot dies. The host refuses a slot with vCPUs * limit > 2000 ms
	   (arm64 XNU panics after about 2.3 s with interrupts masked; x86_64 lock timeouts are 4 s or more). Past it, or on a closed
	   socket, a malformed message or an exited device, the slot is dead for the boot: this access and every later one
	   read all-ones for its size and drop writes, and the host logs one line. The host kills and reaps the device on
	   a host thread, never on the calling vCPU. Returns 0, or -ENXIO (dead slot; *val all-ones for a read).
	   Callable with kernel interrupts off and spin locks held (it stops the vCPU for its turn wait plus at most the limit). Before the send
	   the host issues a full fence, so the vCPU's earlier stores (BAR2 among them) reach the device first. Accesses
	   of one slot reach the device in the order they were made. */
	int64_t (UM_HCALL *pci_mmio)(uint32_t slot, uint32_t bar, uint64_t off, uint32_t size, uint64_t *val, uint32_t write); /* [SPIN] */
	/* The slot's raised MSI/MSI-X vectors since the last take, cleared in the same step: one atomic exchange of the
	   host's per-slot mask, never a message to the device. The host sets a vector's bit before it kicks irq_line, so
	   a vector raised after a take brings its own interrupt; repeats before a take merge. The kernel takes once per
	   interrupt on irq_line, and once right after it registers the line's handler (a kick before that is dropped).
	   Once the slot is dead it answers 0, and the host kicks irq_line once more when the slot dies while its device
	   runs, so a take that finds nothing can ask pci_slot_info whether the slot is gone, with no register access.
	   Never blocks; callable with interrupts off. */
	uint64_t (UM_HCALL *pci_msi_take)(uint32_t slot); /* [IRQ] */
#if defined(__aarch64__) || defined(__arm64__)
	/* --- arm64 only. Changed copies of text pages (optional: NULL = absent). pa: a 16 KiB page of the file window
	   (hfs_dax_map), or of guest RAM for the last page of a file, that passed XNU's check; page: the same page with thread
	   register instructions changed. From now on an executable mapping of pa in any address space shows a copy of page,
	   every other mapping the original. Every word must be the original's or what um_text_rewrite.h makes of it, else
	   -UM_DARWIN_EPERM and no copy. page NULL: a copy of a file page stays only if it still fits the file; for a RAM page
	   it ends, and no address space may map pa then. pa 0 and page NULL: returns the number of copies. A copy goes with
	   the extent (last hfs_dax_unmap). Call it before pa is mapped with execute. --- */
	int64_t (UM_HCALL *text_copy)(uint64_t pa, const void *page); /* [SLEEP] */
	/* --- The site list of a dyld cache file (optional, as text_copy): file offsets / 4 of its thread register
	   instructions, ascending. uuid, size: from its header and its length. Returns their number; they are written to site
	   only if all of them fit in n. -UM_DARWIN_ENOENT: no list. The caller checks the list like any input. --- */
	int64_t (UM_HCALL *text_sites)(const uint8_t uuid[16], uint64_t size, uint32_t *site, uint32_t n); /* [SLEEP] */
#endif
};
/* Appended ops never move: a kernel and a host built from different headers must agree on every slot. */
#ifndef __cplusplus
_Static_assert(__builtin_offsetof(struct um_hostops, slide_share) == 536, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, slide_share_commit) == 544, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, hfs_setattr2) == 552, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, hfs_write2) == 560, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, hfs_readdirplusx) == 568, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, hfs_fsync2) == 576, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, nat_alloc) == 584, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, nat_free) == 592, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, nat_mincore) == 600, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, as_batch2) == 608, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, cpu_wake) == 616, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, lock_park) == 624, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, nat_resident) == 632, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, nat_swap_state) == 640, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, pci_slot_info) == 648, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, pci_mmio) == 656, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, pci_msi_take) == 664, "hostops slot moved");
#if defined(__aarch64__) || defined(__arm64__)
_Static_assert(__builtin_offsetof(struct um_hostops, text_copy) == 672, "hostops slot moved");
_Static_assert(__builtin_offsetof(struct um_hostops, text_sites) == 680, "hostops slot moved");
#endif
#endif
#if defined(__aarch64__) || defined(__arm64__)
#define UM_HOSTOPS_TEXT_COPY 1u     /* struct um_hostops has text_copy (arm64) */
#define UM_HOSTOPS_TEXT_SITES 1u    /* struct um_hostops has text_sites (arm64) */
#endif
#define UM_HOSTOPS_PCI_SLOT 1u      /* struct um_hostops has pci_slot_info / pci_mmio / pci_msi_take */
#define UM_HOSTOPS_KFAULT_REGS 1u   /* struct um_hostops has set_kfault_entry_regs */
#define UM_HOSTOPS_LOCK_PARK 1u     /* struct um_hostops has lock_park */
#define UM_HOSTOPS_CPU_WAKE 1u      /* struct um_hostops has cpu_wake */
#define UM_HOSTOPS_NATIVE 1u        /* struct um_hostops has nat_alloc / nat_free / nat_mincore */
#define UM_HOSTOPS_NAT_RESIDENT 1u  /* struct um_hostops has nat_resident */
#define UM_HOSTOPS_NAT_SWAP 1u      /* struct um_hostops has nat_swap_state */
#define UM_HOSTOPS_SLIDE_SHARE 1u   /* struct um_hostops has slide_share / slide_share_commit */
#define UM_HOSTOPS_HFS_ATTR2 1u     /* struct um_hostops has hfs_setattr2 / hfs_write2 */
#define UM_BOOT_KEXTS_COPIED 1u
#define UM_HOSTOPS_SMC 1u   /* struct um_hostops has smc_read_key */

struct um_as_op { uint32_t op; uint32_t prot; uint64_t va, pa, size; }; /* op: 1 map, 2 unmap, 3 protect */
#define UM_UREGS_FPOK   2u  /* um_uregs.flags on a normal run: this kernel fetches live vector state (UM_UREGS_FPSYNC); older hosts ignore it */
#define UM_UREGS_FPSYNC 1u  /* um_uregs.flags: uthread_run does not run the thread, it only fills xsave[] / xsave_size from a stopped one */
#define UM_AS_OP_MASK     0xffu   /* the op number; the bits above are flags */
/* Only if boot_ext.flags has UM_BOOTEXT_AS_ADDITIVE. The op tears nothing down: map = no valid user mapping
   existed in [va, va+size); protect = same pages, permissions only widen. The host may complete it after as_batch
   returns, but before any later as op of the AS and before user code of the next uthread resumed in the AS runs.
   A sibling in user mode may fault on the range meanwhile: pmap must treat that as spurious (already mapped) and
   resume it. Ignored on unmap. */
#define UM_AS_OP_ADDITIVE 0x100u
#define UM_AS_OP_ORIG     0x200u  /* This task wants the original library pages (ignored by a host without the rewrite) */
#define UM_AS_OP_COPY     0x400u  /* protect of a mapping that the kernel can ask for again: the host may have dropped it, or may
                                     unmap it instead (an older host ignores this) */

/* hostfs attributes: Darwin semantics. Ownership/mode/flags/btime are persisted by the host in
   xattrs ("user.xnu-um.*") so a rootless host can represent root-owned, setuid, flagged files. */
struct um_hfs_attr {
	uint64_t ino, size, blocks, nlink;
	uint32_t mode;               /* Darwin S_IF* | perms */
	uint32_t uid, gid;
	uint32_t flags;              /* Darwin st_flags (UF_*, SF_*) */
	int64_t  atime_ns, mtime_ns, ctime_ns, btime_ns;
	uint32_t rdev;
	uint32_t gen;
};
#define UM_HFS_SET_MODE  1u
#define UM_HFS_SET_UID   2u
#define UM_HFS_SET_GID   4u
#define UM_HFS_SET_SIZE  8u
#define UM_HFS_SET_ATIME 16u
#define UM_HFS_SET_MTIME 32u
#define UM_HFS_SET_FLAGS 64u
#define UM_HFS_SET_BTIME 128u
#define UM_HFS_SET_RDEV  256u  /* attr->rdev (Darwin dev_t) of a device-node placeholder */

struct um_hfs_dirent {           /* packed in hfs_readdir buffers, 8-byte aligned records */
	uint64_t ino;
	uint64_t next_cookie;
	uint16_t reclen;             /* total record length incl. name and padding */
	uint8_t  type;               /* Darwin DT_* */
	uint8_t  namelen;
	char     name[];             /* NUL terminated */
};

struct um_hfs_direntplus {       /* packed in hfs_readdirplus buffers, 8-byte aligned records */
	struct um_hfs_attr attr;     /* valid when attr_err == 0 */
	uint64_t ino;                /* as in struct um_hfs_dirent */
	uint64_t next_cookie;
	int32_t  attr_err;           /* 0 or a negative Darwin errno */
	uint16_t reclen;             /* total record length incl. name and padding */
	uint8_t  type;               /* Darwin DT_* (from attr.mode when attr_err == 0) */
	uint8_t  namelen;
	char     name[];             /* NUL terminated */
};
#define UM_HOSTOPS_HFS_READDIRPLUS 1u   /* struct um_hostops has hfs_readdirplus */

struct um_hfs_direntplusx {      /* packed in hfs_readdirplusx buffers, 8-byte aligned records */
	struct um_hfs_attr attr;     /* valid when attr_err == 0 */
	uint64_t ino;                /* as in struct um_hfs_dirent */
	uint64_t next_cookie;
	uint64_t rsrc_length;        /* size of com.apple.ResourceFork, 0 if none */
	uint8_t  finderinfo[32];     /* com.apple.FinderInfo when xflags has UM_HFS_X_FINDERINFO, else zero */
	uint32_t xflags;             /* UM_HFS_X_*; 0 when attr_err != 0 */
	int32_t  attr_err;           /* 0 or a negative Darwin errno */
	uint16_t reclen;             /* total record length incl. name and padding */
	uint8_t  type;               /* Darwin DT_* (from attr.mode when attr_err == 0) */
	uint8_t  namelen;
	char     name[];             /* NUL terminated */
};
#define UM_HFS_X_ANY        1u   /* the entry has at least one Darwin xattr (hfs_listxattr would not be empty) */
#define UM_HFS_X_FINDERINFO 2u   /* com.apple.FinderInfo exists and is 32 bytes long: finderinfo holds it */
#define UM_HFS_X_RSRC       4u   /* com.apple.ResourceFork exists: rsrc_length is its size */
#define UM_HOSTOPS_HFS_READDIRPLUSX 1u  /* struct um_hostops has hfs_readdirplusx */
#define UM_HFS_FSYNC_DATA    0u   /* hfs_fsync2 how: fsync(2) */
#define UM_HFS_FSYNC_FULL    1u   /* F_FULLFSYNC */
#define UM_HFS_FSYNC_BARRIER 2u   /* F_BARRIERFSYNC */
#define UM_HOSTOPS_HFS_FSYNC2 1u  /* struct um_hostops has hfs_fsync2 */

struct um_hfs_statfs {
	uint64_t bsize, blocks, bfree, bavail, files, ffree;
	uint32_t case_sensitive;     /* host export property */
	uint32_t tree_id;            /* nonzero; equal for exports whose handles are interchangeable (same host
	                                root, same options); 0: not reported (older hosts zero the field) */
};
#define UM_HOSTOPS_HFS_TREE_ID 1u   /* struct um_hfs_statfs has tree_id */
#define UM_HFS_LOOKUP_DIRHINT 1u   /* hfs_lookup flags: the caller expects a directory (see hfs_lookup) */

struct um_dev_info {
	uint32_t dev_id;
	uint32_t irq_line;           /* UM_IRQ_DEVICE + n */
	uint64_t shm_pa, shm_size;   /* shared RAM window (inside guest RAM) */
	uint32_t nqueues;
	uint32_t type;               /* protocol id, see include/um/dev_*.h */
	char     model[32];
};

/* ---------- kernel image entry ---------- */
/* The host jumps here on vCPU 0 after loading/linking the kernel Mach-O. Never returns. */
typedef void (UM_HCALL *um_kernel_entry_t)(const struct um_hostops *ops, const struct um_boot_info *bi);
#define UM_KERNEL_ENTRY_SYMBOL "_um_kernel_entry"

#endif /* UM_HOSTOPS_H */
