/*
 * xnu-um host runtime internals (shared by the runtime sources and main.c only).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_RUNTIME_INT_H
#define UM_RUNTIME_INT_H
#include "runtime.h"
#include <um/hostops_d.h>   /* struct um_hostops_d_ops / um_hostops_x */
#include <stdbool.h>
#include <stdint.h>

struct um_runtime_cfg {
	uint32_t ncpus;
	uint64_t mem_size, phys_base, host_mem;
	uint64_t vcpu_stack;
};

int  um_runtime_init(const struct um_runtime_cfg *cfg);   /* physmem, cpus, signals, timer thread */
void um_runtime_fill_ops(struct um_hostops *ops);         /* runtime implementations + ENOSYS stubs */
void um_stubs_fill(struct um_hostops *ops);
int  um_install_modules(struct um_hostops *ops);
/* boot-time RAM allocation for kernel/kext images (bottom of RAM, bump allocator) */
uint64_t um_phys_boot_alloc(uint64_t size, uint64_t align);
uint64_t um_phys_boot_end(void);
uint64_t um_phys_avail_end(void);
/* shrink the host-reserved RAM to need bytes (2 MiB rounded); returns avail_end. Call before boot_info. */
uint64_t um_phys_host_fit(uint64_t need);
uint64_t um_dev_shm_need(void);      /* host-reserved RAM the registered device backends need (one open each) */
/* loader allocator: physmem-backed image at a fresh VA (or near hint) */
void *um_phys_image_alloc(void *ctx, uint64_t size, uint64_t align, void *hint, uint64_t *pa);
uint32_t um_hostops_version(void);   /* reported in ops->version and boot_info.version */
/* the physmap alias of boot-range pages [pa, +len) maps fd at fileoff read-only; their memfd pages are punched */
int um_phys_alias_file(int fd, uint64_t pa, uint64_t len, uint64_t fileoff);
/* DAX window (dax.c) */
uint64_t um_dax_window_request(void);
void um_dax_window_init(void *va, uint64_t pa, uint64_t size);
int um_dax_giveback(void);               /* XNU_UM_DAX_GIVEBACK=1 */
int64_t um_dax_map_at(void *va, uint64_t pa, uint64_t size, int prot);
void um_dax_stats(uint64_t *maps, uint64_t *unmaps, uint64_t *bytes, uint64_t *sigbus);
void um_dax_stats2(uint64_t *extents, uint64_t *slot_bytes, uint64_t *refused, uint64_t *vmas, uint64_t *vma_limit);
extern const int um_alloc_exact;     /* pass &um_alloc_exact as alloc_ctx: place exactly at hint */
int  um_kwin_init(void);             /* x86_64: reserve [UM_KWIN_BASE, UM_KWIN_END); no-op elsewhere */
int  um_kwin_enabled(void);
/* start vCPU 0 running fn(arg) and wait forever */
void um_run_boot_cpu(void (UM_HCALL *fn)(uint32_t, void *), void *arg) __attribute__((noreturn));
void um_opts_add(const char *name, const char *value);
const char *um_boot_args_build(const char *user_args);
const void *um_boot_dt(uint64_t *size);
struct um_cpu_shared *um_cpus_array(void);
void um_image_cache_init(const char *kernel);   /* imgdir.c: as XNU_UM_IMGCACHE says, else near the kernel file */
void um_host_text_init(void);
int  um_addr_is_host_text(uint64_t pc);
void um_crash_handlers_init(void);
void __attribute__((noreturn)) um_host_abort(const char *msg);
void um_memstat_report(const char *when);   /* XNU_UM_MEMSTAT (runtime.c) */
void um_memstat_start(void);
void um_memlog_start(void);                 /* per-memfd memory log, XNU_UM_MEMLOG_S (memlog.c) */
void um_memlog_sample(const char *tag);     /* one line now (tag e.g. "exit"; NULL = periodic) */
/* memroom.c: bytes that Linux can still give, or a negative errno; the pure part, on the text of the files (NULL: not
   there), XNU_UM_JOB_MB in bytes (0: not set) and the function that measures our own use (NULL or -1: cannot) */
int64_t UM_HCALL um_mem_room(void);
/* the same with buffers of the caller's own, for a second kind of caller beside the hostops one */
struct um_mem_room_buf {
	char st[8192], mi[4096], n[4][32];
};
int64_t um_mem_room_buf(struct um_mem_room_buf *b);
uint64_t UM_HCALL um_map_limit(void);                /* dax.c: vm.max_map_count */
int64_t um_mem_room_eval(const char *max, const char *cur, const char *stat, const char *swmax, const char *swcur,
                         const char *meminfo, int64_t job, int64_t (*own)(int64_t avail));
/* memlog.c: our own use in bytes for memroom.c, or -1; avail: MemAvailable in bytes */
int64_t um_mem_room_own(int64_t avail);
void um_mem_room_own_procs(const char *path);       /* the list of our threads (unit test) */
void um_mem_room_own_stats(uint64_t *n, uint64_t *max_ns);
/* (mem.c): fit slide + GPU window (kernel part, host part) under container memory.max - 512 MiB - RAM; 1 = changed */
int um_windows_clamp(uint64_t ram, uint64_t mx, uint64_t *slide, uint64_t *gk, uint64_t *gh);
uint64_t um_native_clamp(uint64_t ram, uint64_t mx, uint64_t used, uint64_t nreq, uint64_t cap);  /* pure */
void __attribute__((noreturn)) um_host_exit(int32_t status);
void um_exit_reports_run(void);   /* (exitrep.c): the registered exit reports, once; called by um_host_exit */
void um_backtrace(uint64_t fp, uint64_t sp, int max); /* symbolized frame walk to stderr */
struct um_image;
extern struct um_image *um_kernel_image; /* set by main: symbolization, kernel log dumps */
void um_kernel_logs_dump(void);      /* tail of XNU debug_buf + msgbuf to stderr, if present */
extern long um_abort_gather_ms;      /* abort.c: the reporter's wait for vCPUs aborting with it (default 200) */
/* (abort.c): one crash report per process. claim: 1 = this thread reports, 2 = it already does (re-entry),
   0 = another thread does: write one line, then um_crash_wait (sleeps until that thread exits the process; exits
   with code itself after 30 s) */
int um_crash_claim(void);
/* guest console writes while a report is written: held (1 = held, do not write), flushed to fd 1 after the report */
int um_crash_hold_console(const char *buf, uint64_t len);
void um_crash_flush_console(void);      /* async-signal-safe; once */
void __attribute__((noreturn)) um_crash_wait(int code);
void um_cpu_stats(void);             /* per-vCPU irq statistics to stderr */
/* shape B (cpu.c): slot count (0 = off), host allowance, slot ops, exit statistics */
struct um_slot_ops;
uint32_t um_slots_n(void);
uint32_t um_slots_allow(void);
const struct um_slot_ops *um_slots_ops(void);
void um_slots_stats(void);
void um_cpu_irq_dump(void);          /* per-vCPU IRQ delivery state + signal masks to stderr (dump) */
/* boot_ext (bootext.c) */
struct um_boot_ext_src {
	uint64_t kext_info, dax_base, dax_size, slide_base, slide_size, gpu_base, gpu_size;
	const char *user_bootargs;     /* the user's --boot-args: um_*=v words become tunables */
	uint64_t nat_base, nat_size;   /* native window (0 = none) */
};
int um_boot_ext_build(struct um_boot_ext *e, const struct um_boot_ext_src *s, unsigned *dropped); /* -> # tunables */
int um_boot_ext_init(const struct um_boot_ext_src *s);
const struct um_boot_ext *um_boot_ext_get(void);
void um_gpu_window_log(void);         /* window use to stderr (mem.c) */
/* shared slid pages (slideshare.c): ops set only with XNU_UM_SLIDE_SHARE=1 and the windows/cache */
void um_slideshare_setup(struct um_hostops *ops);
/* hostops table size (opsize.c): appended ops are optional on both sides. trim: XNU_UM_HOSTOPS_SIZE emulation of an
   older host (1 applied, 0 unset, -1 refused); present: slot at byte offset off is inside ops->size and set */
uint32_t um_hostops_min_size(void);
int um_hostops_trim(struct um_hostops *ops, const char *want);
int um_hostop_present(const struct um_hostops *ops, size_t off);
void um_slideshare_log(void);
void um_kmem_lazy_log(void);          /* counters to stderr (mem.c) */
int  um_kmem_lazy_available(const char **why); /* userfaultfd usable? why = status text */

/* arch layer (runtime/<arch>/arch.c + irq.S) */
void     um_arch_init(void);
uint64_t um_arch_uc_pc(void *uc);
uint64_t um_arch_uc_sp(void *uc);
void     um_arch_redirect_irq(void *uc);     /* rewrite interrupted context to enter the irq trampoline */
int      um_arch_iret(void *uc);             /* arm64: restore the frame saved by the trampoline */
int      um_arch_trap_ret(void *uc);         /* arm64: SIGTRAP is the return from a kernel fault or trap: 1 = done */
void     um_arch_dump(void *uc);             /* register dump to stderr (async-signal context) */
/* kernel page-fault upcall */
/* a fault or trap of kernel code goes to the kernel, through a trampoline: true. false: crash report */
struct os_context;
struct os_fault;             /* os.h */
bool     um_kernel_fault(struct os_context *c, const struct os_fault *f);
int      UM_HCALL um_kfault_dispatch(uint64_t addr, uint32_t access, uint64_t pc, uint64_t *save); /* called by um_kfault_tramp */
int      um_arch_redirect_kfault(void *uc, uint64_t addr, uint32_t access, uint64_t pc); /* 0 = redirected */
/* the trampoline's frame <-> the general-register part of struct um_uregs */
struct um_uregs;
void     um_arch_kfault_to_uregs(const uint64_t *save, struct um_uregs *r);
int      um_arch_kfault_from_uregs(uint64_t *save, const struct um_uregs *r); /* -1 = a change it cannot resume */
/* ktrap (v5) */
void     UM_HCALL um_ktrap_dispatch(uint32_t trapno, uint64_t *save); /* called by um_ktrap_tramp */
int      um_arch_redirect_ktrap(void *uc, uint32_t trapno);  /* 0 = redirected; -1 = not supported / no stack */
struct um_uregs;
void     um_arch_ktrap_to_uregs(const uint64_t *save, struct um_uregs *r);
void     um_arch_ktrap_from_uregs(uint64_t *save, const struct um_uregs *r);
uint64_t um_arch_ktrap_pc(const uint64_t *save, uint32_t trapno); /* pc of the trapping instruction */
void     um_arch_ktrap_refault(uint64_t *save, uint32_t trapno);  /* resume so that the instruction traps again */
uint32_t um_arch_fault_access(void *uc, void *si);     /* arm64: UM_PROT_* from the ESR */
int      um_kva_is_kernel(uint64_t va);                /* x86_64: in the window; arm64: in a kmem_reserve range */
int      um_safe_write(uint64_t addr, const void *buf, size_t len); /* process_vm_writev; 0 = ok */
void     um_exit_reports_run(void);         /* (exitrep.c): once, by um_host_exit */
int      UM_HCALL um_irq_dispatch(void);              /* called by the trampoline on the interrupted kernel stack;
                                                1 = x86_64: leave through um_preempt_fn */
int64_t  um_arch_set_cpu_base(uint64_t base);/* x86_64: gs base of the calling thread */
/* hostops host stacks (hstack.c) */
void     um_hstack_bounds(uint64_t *lo, uint64_t *top);   /* calling thread's host stack, 0/0 if none */
void     um_kb_mem_stats(void);              /* shape B halves: resident KiB of their own stacks (cpu.c) */
void     um_hstack_thread_set(uint64_t lo, uint64_t top);
struct um_uregs;
void     um_hstack_thread_init(void);        /* allocate the calling vCPU thread's host stack */
extern __thread struct um_uregs *um_ktrap_regs;   /* this thread's register file for um_ktrap_dispatch (hstack.c) */
void     um_hstack_thread_fini(void);        /* free it (an exiting kernel-half thread) */
void     um_hstack_wrap(struct um_hostops *kops); /* route kernel-facing table entries through the thunks */
void     um_hstack_wrap_d(struct um_hostops_d_ops *d); /* the same for the shape D ops */
/* (runtime.c): the host-side shape D ops of the main table; NULL = this table has no D area (tests). A shape D
   backend fills them and then sets ops->size = sizeof(struct um_hostops_x). */
extern struct um_hostops_d_ops *um_hostops_d_area;
int      um_hstack_describe(uint64_t addr, char *buf, size_t len); /* 1 = addr is the host-stack guard */

#if defined(__aarch64__)
extern void (*um_dax_gone)(uint64_t pa, uint64_t size);  /* an extent is given back: called under dax.c's lock */
#endif
#endif
