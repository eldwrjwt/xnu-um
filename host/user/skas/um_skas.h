/*
 * xnu-um SKAS engine: runs Darwin user code in Linux stub processes (ptrace SYSEMU).
 * Public API used by host/core. See host/user/skas/README.md.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SKAS_H
#define UM_SKAS_H

#include <stdint.h>
#include "um/hostops.h"

/* This architecture's address-space layer has host-owned memory, the clone fork and the file window (um_skas_hosted_*, _fs_*, _ip_as_clone, _hand_give,
   _mapped_present). arm64 has none */
#ifdef __x86_64__
#define UM_SKAS_HOSTED 1
#endif

#define UM_SKAS_FAULT_PRECISE   0u  /* page-fault error code from the stub sigframe (exact R/W/X, P bit) */
#define UM_SKAS_FAULT_HEURISTIC 1u  /* si_code + rip window + readability probe (no extra stop) */

#define UM_SKAS_MM_MAILBOX 0u       /* caller thread -> stub mm thread via shared page + futex, done via pipe */
#define UM_SKAS_MM_PTRACE  1u       /* per-AS tracer thread injects each syscall into the stub (UML classic) */
#define UM_SKAS_SPAWN_ZYGOTE 0u     /* stubs are forked by a tiny pre-made zygote process (cost independent of host size) */
#define UM_SKAS_SPAWN_FORK   1u     /* stubs are fork-like clones of the host itself (page tables copied per as_create) */
#define UM_SKAS_RUN_PTRACE   0u     /* uthread_run: a tracer thread per uthread, PTRACE_SYSEMU stops */
#define UM_SKAS_RUN_RING     1u     /* no ptrace on the run path. seccomp traps every syscall to the stub's own
                                       signal handler, whose sigframe sits in a slot shared with the host; the vCPU
                                       thread reads/writes it in place (spin, then futex). Needs FSGSBASE; more than
                                       RING_NSLOTS threads in one task fall back to ptrace per thread. */

struct um_skas_config {
	uint32_t size;                  /* sizeof(struct um_skas_config) */
	uint32_t fault_mode;            /* UM_SKAS_FAULT_* */
	uint32_t mm_mode;               /* UM_SKAS_MM_* */
	uint32_t spin_ns;               /* vCPU busy-waits this long for the tracer before futex sleep (0 = never) */
	uint64_t phys_base;             /* pa of byte 0 of the physmem memfd */
	uint64_t phys_size;             /* bytes of RAM in the memfd (pa range check) */
	/* Which vCPU is the calling thread (for um_skas_kick_cpu). NULL = ops->cpu_self (if set at install
	   time or later), else per-cpu kick tracking is disabled. Must return < UM_MAX_CPUS or UINT32_MAX. */
	uint32_t (*cpu_self)(void);
	/* Linux errno (positive) -> Darwin errno (positive). NULL = built-in table. */
	int (*errno_to_darwin)(int linux_errno);
	/* UM_SKAS_SPAWN_*. Optional: callers built before this field existed pass a smaller size (= zygote). */
	uint32_t spawn_mode;
	/* Ready address spaces (each with its first uthread parked) kept by a background thread, so that
	   as_create + uthread_create are a queue pop: 0 = default (UM_SKAS_POOL_DEFAULT), < 0 = off, max 16. */
	int32_t pool;
	/* Debug cross-check (see README "check mode"); also XNU_UM_SKAS_CHECK=<bits>. 0 = off. */
	uint32_t check;
	/* UM_SKAS_RUN_*; also XNU_UM_SKAS_RUN=ring|ptrace. Optional (smaller size = ptrace). */
	uint32_t run_mode;
	/* ring mode: the stub's handler busy-waits this long for the host's reply before FUTEX_WAIT (0 = never).
	   The host side spin is spin_ns. */
	uint32_t stub_spin_ns;
	/* mailbox: the contended-batch spin of the caller and the mm thread; 0 = the default
	   (CSPIN_NS_DEFAULT, or XNU_UM_SKAS_CSPIN_NS), UINT32_MAX = off. Optional. */
	uint32_t cspin_ns;
	/* custom EEVDF slice (sched_attr.sched_runtime, SCHED_OTHER; Linux >= 6.12 honours it, clamped to
	   0.1..100 ms) of the spawner thread, inherited by every stub and all its threads (ring, mm); 0 = the
	   kernel default (or XNU_UM_SKAS_SLICE_NS). Optional. */
	uint32_t slice_ns;
};
#define UM_SKAS_CHECK_FAULT 1u   /* compare shadow vs /proc/<stub>/maps at every FAULT and as_create */
#define UM_SKAS_CHECK_EVERY 2u   /* ... at every uthread_run event */
#define UM_SKAS_CHECK_BATCH 4u   /* ... after every as_batch */
#define UM_SKAS_POOL_DEFAULT 2

/*
 * Fill ops->as_* and ops->uthread_* with the SKAS engine. physmem_memfd stays owned by the caller
 * (the engine dup()s it into every stub). cfg may be NULL (defaults: precise faults, mailbox, phys_base 0,
 * phys_size = memfd size). Starts one helper thread (stub spawner). Returns 0 or -(Linux errno).
 * Call once, before any other thread uses the as_ and uthread_ ops.
 */
int um_skas_install(struct um_hostops *ops, int physmem_memfd, const struct um_skas_config *cfg);

/* 1 once the engine is installed and keeps the UM_BOOTEXT_STUB_GONE promise (include/um/hostops.h): every report of a
   task's death, and every as_destroy return, comes after no thread of the task's stub can run user code. 0 before
   install, and in backends that do not keep it (core/bootext.c declares it weak: absent = 0). */
int um_skas_stub_gone(void);

/* Make whatever uthread is running on vCPU `cpu` return UM_UEV_INTERRUPT (or, if none is running,
   make the next uthread_run on that cpu return INTERRUPT immediately). Async-signal-safe. */
void um_skas_kick_cpu(uint32_t cpu);
/* shape B user halves: uthread_run for a caller that is not a vCPU (a kernel half): no
   vCPU spin while the stub runs (futex wait at once), no per-vCPU kick (the caller's cpu_self is none). */
int64_t um_skas_uthread_run_nospin(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev);
/* bounded spin of the user halves: the runtime's count of vCPUs not in cpu_idle; counters (spins, slow, busy, in bound) */
/* on-CPU ns of the uthread's stub thread (UINT64_MAX = not available); counters */
uint64_t um_skas_uthread_cpu_ns(um_uthread_t t);
void um_skas_ucpu_stats(uint64_t out[4]);
/* 1 if vCPU `cpu` is currently inside uthread_run. Async-signal-safe. */
int um_skas_cpu_in_user(uint32_t cpu);

/* Introspection (tests / debugging). */
int32_t um_skas_as_pid(um_as_t as);
int32_t um_skas_uthread_tid(um_uthread_t t);
struct um_skas_info {
	uint64_t stub_base, stub_end;   /* stub window inside the user VA (Darwin must not map here) */
	uint64_t user_va_end;           /* first VA that as_map refuses (== stub_base) */
	uint64_t gadget_exit;           /* VA of the stub's exit syscall gadget (security tests) */
	uint64_t gadget_mm_syscall;     /* VA of the mm loop's generic syscall insn */
	uint32_t xsave_size;            /* host XSAVE (NT_X86_XSTATE) size */
	uint32_t kick_signo;
	uint32_t spawn_mode;            /* UM_SKAS_SPAWN_* in effect (zygote falls back to fork if it cannot start) */
	int32_t zygote_pid;             /* 0 = none */
	uint32_t pool_want, pool_ready; /* pool target size and currently ready address spaces */
	uint32_t teardown_pending;      /* as_destroy / uthread_destroy work still running in the background */
	uint32_t check_mode;
	uint64_t check_runs, check_mismatches, check_exec_bad;  /* check mode counters */
	uint64_t check_rsp_unmapped;  /* check mode: syscall/exception events whose rsp-8 the kernel has not mapped */
	uint64_t stale_handles;  /* calls with a destroyed or unknown um_as_t / um_uthread_t (logged, EINVAL) */
	uint64_t busy_runs;      /* uthread_run refused because the same uthread was already in uthread_run (EBUSY) */
	uint64_t phys_discard_calls, phys_discard_bytes, phys_discard_errors;  /* free-page reporting */
	uint64_t dax_maps, dax_opens, dax_evicts, dax_errors;   /* as_map ops on window pages, stub fd opens */
	uint64_t as_coalesced;   /* map ops merged into the previous mmap of the same batch (contiguous va + offset) */
	uint32_t run_mode;       /* UM_SKAS_RUN_* in effect (ring falls back to ptrace without FSGSBASE) */
	uint32_t ring_slots;     /* ring threads per task (more fall back to ptrace) */
	uint64_t ring_threads;   /* uthreads created in ring mode */
	uint64_t ring_fallbacks; /* uthreads created with ptrace although ring mode is on (slots exhausted) */
	uint64_t ring_reused;    /* ring uthreads that got the parked stub thread of a destroyed one (no clone) */
	uint64_t ring_broken;    /* tasks killed because their ring slot held an invalid frame (corrupted by the task) */
	uint32_t stub_spin_iters;/* ring mode: stub spin loop iterations (calibrated from stub_spin_ns) */
	uint64_t stub_op_kills;  /* tasks killed because their stub reported an mm op error (results are task-writable) */
	uint64_t gadget_ring_wake, gadget_ring_wait, gadget_ring_sigret;  /* ring handler's syscall insns (security tests) */
	uint64_t ring_base;      /* VA of ring slot 0 (RING_SLOT_SIZE each) */
	uint32_t ring_slot_size;
	uint64_t slide_maps;     /* as_map ops on slide-window pages */
	uint64_t gpu_maps;       /* as_map ops on GPU-window pages */
	/* as ops queued while the task's only uthread was stopped, resumes that carried them (one host round
	   trip per fault), and queues applied on their own instead (another mailbox use came first) */
	uint64_t defer_ops, defer_chains, defer_flushes;
	uint32_t defer;          /* queueing in effect (ring + mailbox mode; on by default, XNU_UM_SKAS_DEFER=0: off) */
	/* page-table trim (XNU_UM_SKAS_PTTRIM=<idle seconds>, default 10, 0 = off): tasks trimmed, trims refused because a uthread was in
	   user mode, shadow runs remapped / kept (GPU window, DAX file without a free stub fd), bytes remapped, stub ops,
	   time spent (host ns), failed trims */
	uint32_t pt_on;
	uint64_t pt_trims, pt_busy, pt_runs, pt_skipped, pt_bytes, pt_ops, pt_ns, pt_errors;
	uint64_t pt_press_passes;  /* trim passes with the memory cgroup above 90% of its limit (then 1 idle pass suffices) */
	/* VMA eviction (XNU_UM_SKAS_PTEVICT=<idle seconds>, default 60, 0 = off; needs the trim): tasks evicted
	   (their trimmable runs unmapped in the stub, kept in the shadow), runs unmapped, restores (before a resume or a
	   kernel op), their total and longest time (host ns), failed restores (the task was killed) */
	uint32_t pt_ev_on;
	uint64_t pt_evicts, pt_ev_runs, pt_restores, pt_restore_ns, pt_restore_max_ns, pt_restore_errors;
	uint64_t pt_sh_only_ops;   /* unmap/protect/RAM-map ops on evicted tasks applied to the shadow only */
	uint32_t ring_nm;          /* N:M ring uthreads in effect (XNU_UM_SKAS_NM=1, opt-in, ring mode) */
	uint32_t nap_ns;           /* ring NAP hint threshold in effect (XNU_UM_SKAS_NAP, 0 = off) */
	uint32_t nm_steal_us, pad0;/* N:M: minimum idle time of a slot taken over from its owner (XNU_UM_SKAS_NM_STEAL_US) */
	uint64_t ring_stolen;      /* N:M: slots taken over from an idle owner (its FP image saved) */
	/* handle tables: slots ever taken (the touched part) and freed slots waiting in the FIFO (quarantine 4096) */
	uint32_t ht_as_fresh, ht_as_free, ht_ut_fresh, ht_ut_free;
	/* mailbox completions: bytes ignored because MR_DONE was not the posted sequence (must stay 0 outside
	   um_skas_test_extra_byte); batches failed for a proven sequence violation */
	uint64_t mb_seq_skips, mb_seq_fails;
	/* extra completion bytes, counted exactly per stub at its teardown (bytes written - batches); must stay 0 */
	uint64_t mb_extra_bytes;
	/* UM_BOOTEXT_STUB_GONE: waits for a killed stub's end: [0] run path, [1] in an op, [2] in as_destroy; as_destroy
	   calls with a uthread in user mode, and of a task dead (killed without a wait) whose stub was not gone yet */
	uint64_t gone_waits[3];
	uint64_t destroy_running, destroy_dead;
	/* (UM_SKAS_INFO_DX3): DAX map ops split at an extent's end (one mmap per extent), and batches sent early
	   because the split's extra mmaps filled the op buffer, and fresh stub opens whose extent had gone (not mapped) */
	uint64_t dax_dx3_splits, dax_dx3_sends, dax_dx3_stale;
	/* (UM_SKAS_INFO_DX1): DAX fd evictions moved off an fd the current batch still names (each one mapped the
	   wrong file if it were closed), early sends of a batch that named every fd, tasks whose 256-fd table filled, the
	   most stub file opens in one task */
	uint64_t dax_dx1_skips, dax_dx1_sends, dax_full_stubs, dax_max_opens;
	/* pool of ready address spaces: times it switched off (POOL_FAILS failures in a row) and back on (a retry after
	   its pause succeeded); pool_off = 1 while off (pool_want then reads 0) */
	uint64_t pool_offs, pool_ons;
	uint32_t pool_off, pool_pause_ms;
	/* (UM_SKAS_INFO_BF1): batches failed by the stub's completion byte (2 = an op failed) although the
	   task-writable results showed no error (a forging task; must stay 0 otherwise) */
	uint64_t mb_fbyte_only;
};
#define UM_SKAS_INFO_DX1 1
#define UM_SKAS_INFO_BF1 1
void um_skas_get_info(struct um_skas_info *out);
#ifdef UM_SKAS_TEST_HOOKS
/* TEST ONLY, in libumskas-test.a only (never in xnu-um): run one batch that writes an extra completion byte (as an
   earlier batch could have left one); the engine must ignore it (um_skas_info.mb_seq_skips counts it).
   0, -EINVAL, -ENOTSUP (ptrace mm mode). */
int um_skas_test_extra_byte(um_as_t as);
/* take (lock 1) or drop (lock 0) the task's engine lock, so that a test reads the stub's view with no trim,
   eviction or kernel op of that task half done. 0, -EINVAL */
int um_skas_test_as_lock(um_as_t as, int lock);
/* hold every trim or eviction that changed something this long, under the task's lock, before the task is marked
   evicted (0 = off): widens that window for the tests */
void um_skas_test_trim_hold(uint32_t us);
/* the next n stub DAX opens report a bad fd (the task is killed, as for a forged result): UM_BOOTEXT_STUB_GONE tests */
void um_skas_test_dax_fail(uint32_t n);
/* op k-1 (k >= 1) of the next as op batch posted with a resume (a queued chain) fails in the stub (EINVAL,
   the mapping stays as it was); forge_results: the collect of the next such failed chain of that task clears the
   result words first, as a forging task could */
void um_skas_test_fail_chain(uint32_t k);
void um_skas_test_forge_results(um_as_t as);
/* mark a uthread / a task dead without killing it (a death seen without a wait): 0, -EINVAL */
int um_skas_test_ut_mark_dead(um_uthread_t t);
int um_skas_test_as_mark_dead(um_as_t as);
/* uthreads of the task in user mode now (as_destroy's run_n), or -EINVAL: lets a test wait until a run is really in */
int um_skas_test_as_run_n(um_as_t as);
/* ring mode: the next run whose wait ends without a stub event (a destroy's dead) is held ms there, and the next
   as_destroy waits (up to 1 s) until it is, before it reads run_n: 0. fired: how often a run was held. */
int um_skas_test_dead_exit_hold(int ms);
int um_skas_test_dead_exit_fired(void);
#endif
/* free the host page tables of a task now (unmap and map again every run it can; see skas_x86_64.c). Runs
   remapped, -EBUSY (a uthread of it is in user mode), -ENOSYS (trim off: XNU_UM_SKAS_PTTRIM=0, ptrace mm mode or check mode), -EINVAL. */
int um_skas_pt_trim(um_as_t as);
/* evict a task now (unmap every run a trim would remap; the next resume or kernel op maps them again). Runs
   unmapped (0: nothing to evict, or already evicted), -EBUSY, -ENOSYS, -EINVAL. um_skas_pt_evicted: 1 if evicted. */
int um_skas_pt_evict(um_as_t as);
int um_skas_pt_evicted(um_as_t as);
/* XNU_UM_SKAS_STATS: wrap the other modules' hfs_* and cpu_idle ops with timers; call after all modules installed. */
void um_skas_prof_late_install(void);
/* Per-op counts and times to stderr. Only collected when XNU_UM_SKAS_STATS=1 at install time
   (then also printed at exit). */
void um_skas_stats_dump(void);

/* Pure helpers (unit-tested). */
int um_skas_errno_l2d(int linux_errno);
/* op validation used by as_map/unmap/protect/batch: returns 0 or -(Linux errno) */
int um_skas_check_op(const struct um_as_op *op, uint64_t phys_base, uint64_t phys_size, uint64_t page_size);

/* DAX: guest-physical window [win_pa, win_pa + win_size) of host files mapped read-only (mem/dax.c).
   lookup(pa, len) gives the host fd, file offset, extent id (unique, never reused) and the bytes left in the
   extent, or nonzero. as_map of a window pa makes the stub mmap that file (read-only, MAP_SHARED); the stub
   opens it once per extent through /proc/<host pid>/fd/<fd> and keeps the fd, so adjacent pages merge into one
   VMA. UM_PROT_WRITE on a window pa: -EACCES. Without a window (default) every pa must be RAM. */
typedef int (*um_skas_dax_lookup_t)(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left);
void um_skas_set_dax(uint64_t win_pa, uint64_t win_size, um_skas_dax_lookup_t lookup);
/* (optional, after um_skas_set_dax): the extents a window range runs through, in order and pa-adjacent, all from
   ONE consistent look at the runtime's extent table. Returns the number of parts (1..max), -1 if a page of the range
   is in no extent, -2 if it needs more than max parts (p[] then holds the first max). Without it the engine asks
   lookup once per part. */
struct um_skas_dax_part { uint64_t id, foff, len; int fd; };
typedef int (*um_skas_dax_range_t)(uint64_t pa, uint64_t len, struct um_skas_dax_part *p, uint32_t max);
void um_skas_set_dax_range(um_skas_dax_range_t range);
#define UM_SKAS_INFO_DX3 1

/* slide window: guest-physical [win_pa, win_pa + win_size) backed by the RAM memfd at offset memfd_off (the
   runtime makes the memfd that much larger and maps the window into the physmap). The kernel puts the shared region's
   slid pages there, one contiguous run per slid mapping, so a task's slid pages coalesce into one VMA per mapping.
   as_map of a window pa mmaps the RAM memfd at memfd_off + (pa - win_pa); the pages are shared by every task, so
   UM_PROT_WRITE on a window pa is refused (-EACCES): a task copies on write. Without a window every pa must be RAM
   (or DAX). Call once, after um_skas_install, before the first as_create. */
void um_skas_set_slide(uint64_t win_pa, uint64_t win_size, uint64_t memfd_off);

/* GPU memory window: guest-physical [win_pa, win_pa + win_size) backed by its own memfd (the runtime's
   um_gpu_window(); never the RAM memfd), memfd offset = pa - win_pa. Every stub holds it as STUB_FD_GPU; as_map of a
   window pa mmaps it MAP_SHARED, read/write allowed, never executable (UM_PROT_EXEC: -EINVAL). Call BEFORE
   um_skas_install (the zygote takes the fd when it starts); later calls are ignored. */
void um_skas_set_gpu(uint64_t win_pa, uint64_t win_size, int memfd);
/* native window: like um_skas_set_gpu (before um_skas_install), but any prot. Every stub holds the memfd as
   STUB_FD_NAT; as_map of a window pa mmaps it MAP_SHARED at pa - win_pa. The page-table trim rebuilds these runs. */
#define UM_SKAS_HAVE_NATIVE 1
void um_skas_set_native(uint64_t win_pa, uint64_t win_size, int memfd);
/* PCI slot memory window (x86_64): like um_skas_set_gpu (before um_skas_install; read/write, never
   executable), for the slot device's memfd (runtime um_pcimem_window). Every stub holds it as STUB_FD_PCI. Its runs
   are never trimmed or evicted (like the GPU window's). At device death the slot empties the memfd: these mappings
   then read zeros; nothing is unmapped. */
#define UM_SKAS_HAVE_PCIMEM 1
void um_skas_set_pcimem(uint64_t win_pa, uint64_t win_size, int memfd);

/* write tracking of one guest-physical window (the display's VRAM), x86_64 only. um_phys_track: once, before
   any task maps it (-EBUSY after). um_phys_dirty_pages: the window's byte runs tasks wrote since the last call,
   through cb; 0 = exact, < 0 = not exact now and the caller scans itself (-ENOENT: no task maps it, -E2BIG: too
   many runs in a task, -EOPNOTSUPP: a task without a userfaultfd, -ENODEV: off). Writes by the host process itself are not seen. Each stub creates one
   userfaultfd (UFFD_USER_MODE_ONLY, the only form its mm filter allows) for the host, which keeps the only copy
   and does every ioctl. um_phys_track_stats: calls, scans, scan ns, pages, arms, rearms, errors, overflows. */
int um_phys_track(uint64_t pa, uint64_t len);
int um_phys_dirty_pages(uint64_t pa, uint64_t len, void (*cb)(void *arg, uint64_t pa, uint64_t len), void *arg);
void um_phys_track_stats(uint64_t out[8]);

/* x86_64/sysrw.h, only with XNU_UM_SYSRW=1: write the trampolines of n sites (sysc = VA of each syscall
   instruction, nr = its number, r10set = its mov %rcx,%r10 comes before the patched mov) for VA lo into out; before the first uthread_create. 0 or -errno */
int um_skas_sysrw_build(uint8_t *out, size_t len, uint64_t lo, const uint64_t *sysc, const uint32_t *nr,
			const uint8_t *r10set, uint32_t n);

/* inproc (user/fast/inproc.c) */
int64_t UM_HCALL um_skas_ip_as_create(um_as_t *out);
int64_t UM_HCALL um_skas_ip_as_create2(um_as_t *out, uint32_t flags);
int64_t UM_HCALL um_skas_ip_as_clone(um_as_t *out, um_as_t from, const uint64_t (*r)[2], uint32_t n);
int64_t UM_HCALL um_skas_hosted_unshared(um_as_t h, const uint64_t (*r)[2], uint32_t n);
int64_t UM_HCALL um_skas_hosted_give(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, const uint64_t *pa);   /* hostops_b.h */
int64_t UM_HCALL um_skas_hosted_take(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa, uint32_t *present);   /* hostops_b.h */
int64_t UM_HCALL um_skas_hand_give(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa);                        /* hostops_b.h */
int UM_HCALL um_skas_ip_self(um_as_t as);
int UM_HCALL um_skas_ip_as_own(um_as_t as);
int64_t UM_HCALL um_skas_hosted_advise(um_as_t as, uint64_t va, uint64_t size, uint32_t how);
int64_t UM_HCALL um_skas_hosted_lazy(um_as_t as);
int64_t UM_HCALL um_skas_hosted_present(um_as_t as, const uint64_t (*r)[2], uint32_t n);
int64_t UM_HCALL um_skas_hosted_fold(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, uint64_t *bits);
int64_t UM_HCALL um_skas_mapped_present(um_as_t as, const uint64_t (*r)[2], uint32_t n);
int64_t UM_HCALL um_skas_fs_open(um_hfd_t f, uint32_t write, uint32_t *copied);
int64_t UM_HCALL um_skas_fs_close(uint32_t slot);
struct um_fs_map;
int64_t um_skas_fs_maps(um_as_t as, struct um_fs_map *out, uint32_t max);
int64_t UM_HCALL um_skas_hosted_pages(um_as_t as, const uint64_t (*r)[2], uint32_t n, uint64_t base, uint64_t *bits);
int64_t UM_HCALL um_skas_hosted_anon(um_as_t as);
int     um_skas_ip_thread(um_as_t h, void (UM_HCALL *fn)(void *), void *arg);   /* 0 or a Linux errno */
#endif
