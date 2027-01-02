/*
 * xnu-um x86_64: the physical map layer ("pmap_um").
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Interface and several small routines follow Apple's osfmk/x86_64/pmap.c, osfmk/i386/pmap_x86_common.c,
 * osfmk/i386/pmap_common.c, osfmk/x86_64/pmap_pcid.c and osfmk/i386/phys.c:
 *   Copyright (c) 2000-2020 Apple Inc. All rights reserved.
 *   @APPLE_OSREFERENCE_LICENSE_HEADER_START@ ... (APSL 2.0, see the stock files) @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * Replaces (link.sh auto-exclusion) pmap.o, pmap_x86_common.o, pmap_common.o, pmap_pcid.o, phys.o.
 *
 * Design
 *  - XNU-side truth: one um_pmap_core radix table per pmap (pa, VM prot, host prot, wired, cache) and a
 *    pv list per managed physical page (um_pmap_core.h). There are no x86 page tables at all.
 *  - Kernel pmap: mappings are host aliases of RAM pages at the same VA (ops->kmem_map_phys / kmem_unmap /
 *    kmem_protect), applied immediately. Kernel VA is one big kmem_reserve() above the image (+ the kext
 *    basement below it when VM_MIN_KERNEL_AND_KEXT_ADDRESS < the image base: it lies at UM_KWIN_BASE, first-fit); see pmap_bootstrap.
 *  - User pmaps: lazily get a host address space (ops->as_create) on first activation; mappings are mirrored
 *    with as_map/as_unmap/as_protect, queued per pmap (umq, coalescing) and sent with ops->as_batch.
 *    Upgrades (pmap_enter, fast faults) are queued and flushed before the pmap's uthread runs
 *    (um_pmap_activate_user / um_pmap_flush) or when the queue fills; downgrades (remove, protect,
 *    page_protect, disconnect, ref/mod clearing) are flushed before the call returns, because another vCPU
 *    may be running a thread of that task (the host mailbox is served by the stub's own mm thread).
 *  - Software ref/mod: user mappings are mirrored with no access until the page is referenced and
 *    read-only until it is modified (umpv_host_prot); um_pmap_fast_fault() resolves those faults.
 *  - Nesting (shared region; x86 MASTER does NOT set NO_NESTED_PMAP): a grand pmap records nested ranges
 *    -> subord pmap; lookups in a nested range read the subord's table; every host change of a subord
 *    mapping is applied to the host AS of each grand it is nested in. The commpage is never nested
 *    (_COMM_PAGE64_AREA_LENGTH is 4 KiB, not a multiple of pmap_commpage_size_min() = 2 MiB), so it
 *    arrives as ordinary pmap_enter calls on each task pmap.
 *  - Locking: a global reader-writer spin lock (um_pmap_rw, preemption disabled) plus one spin lock per pmap. Held
 *    exclusively (UM_LOCK) it covers every radix table, pv list, nest record, the page pools and the host op queues;
 *    held shared with one pmap's lock (UM_LOCK_SH) it covers what touches only that pmap, with small leaf locks for the
 *    shared pools and pv lists (see "The split lock" below). Host calls are made with it held (as_batch is short);
 *    as_create/as_destroy (slow) are not. Nothing that can block in XNU is called with it held.
 *  - struct pmap layout is stock: the extension pointer lives in pm_pml4, which outside the replaced
 *    objects is only read by kdp_x86_common.c (copied into a debugger info struct; kdp is stubbed).
 *    pm_cr3 is a unique non-zero token (set_dirbase() in wrapped MI objects writes it to the virtual CR3).
 */
#include <string.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <mach/shared_region.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/zalloc.h>
#include <kern/zalloc_internal.h>
#include <kern/ledger.h>
#include <kern/misc_protos.h>
#include <kern/startup.h>
#include <kern/simple_lock.h>
#include <kern/cpu_data.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_protos.h>
#include <kern/thread.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/backtrace.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <vm/vm_kern.h>
#include <vm/vm_page.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_xnu.h>
#include <i386/pmap.h>
#include <i386/cpu_data.h>
#include <i386/misc_protos.h>
#include <i386/pmap_pcid.h>
#include <IOKit/IOHibernatePrivate.h>
#include <machine/pal_hibernate.h>
#include <pexpert/pexpert.h>

#include "um_private.h"
#include "um_pmap_core.h"
#include "um_pmap_x86.h"
#include "um_kb.h"
#include "um_heapf.h"
#include "um_native_kind.h"
#include "um_slot.h"
#include "um_hosted.h"
#include "um_ho_adopt.h"
#include <um/hostops_b.h>
#include "um_hand.h"

/* host-op results are -(Darwin errno) (hostops.h); osfmk has no <sys/errno.h> */
#define UM_EINVAL 22
#define UM_EBUSY  16
#define UM_ENOMEM 12

_Static_assert(sizeof(struct umq_op) == sizeof(struct um_as_op), "umq_op must match struct um_as_op");

/* ======================================================================================
 * globals defined by the replaced objects
 * ====================================================================================== */
struct pmap     kernel_pmap_store;
const pmap_t    kernel_pmap = &kernel_pmap_store;

pmap_memory_region_t pmap_memory_regions[PMAP_MEMORY_REGIONS_SIZE];
unsigned        pmap_memory_region_count;
unsigned        pmap_memory_region_current;

int             allow_data_exec  = VM_ABI_32;
int             allow_stack_exec = 0;
int             nx_enabled = 1;
boolean_t       no_shared_cr3 = FALSE;  /* read by XNU code; no boot-arg here: meaningless on xnu-um */
boolean_t       pmap_smep_enabled = FALSE;
boolean_t       pmap_smap_enabled = FALSE;
int             pmap_pagezero_mitigation = 1;
ppnum_t         last_managed_page = 0;
char           *pmap_phys_attributes;     /* not used by xnu-um (kept for the symbol) */
pt_entry_t     *PTE_corrupted_ptr;
int             pmap_inject_pte_corruption;
uint64_t        pmap_query_page_info_retries;
uint32_t        pv_hashed_low_water_mark, pv_hashed_kern_low_water_mark, pv_hashed_alloc_chunk, pv_hashed_kern_alloc_chunk;
int             pmap_asserts_enabled = 0;
int             pmap_asserts_traced = 0;
bool            invpcid_enabled = false;
uint32_t        pmap_pcid_ncpus = 0;
boolean_t       pmap_initialized = FALSE;
#if MACH_ASSERT
int             pmap_stats_assert = 1;
#endif

extern vm_offset_t      virtual_avail, virtual_end;   /* um_vm_init.c */
extern pmap_paddr_t     avail_start, avail_end;
extern vm_offset_t      sconst, econst;
extern boolean_t        cs_process_enforcement_enable;
ppnum_t um_pmap_steal_contig(uint32_t npages);        /* um_vm_init.c */

/* from osfmk/i386/pmap_internal.h (not included: its inline pv-hash helpers are stock-pmap only) */
#define PMAP_EXPAND_OPTIONS_NONE   (0x0)
#define PMAP_EXPAND_OPTIONS_NOWAIT (PMAP_OPTIONS_NOWAIT)
void pmap_set_reference(ppnum_t pn);
extern void pmap_alias(vm_offset_t ava, vm_map_offset_t start, vm_map_offset_t end, vm_prot_t prot,
    unsigned int options);

/* exported to um_trap.c / um_copyio.c (also declared in um_private.h where noted) */
void     um_pmap_flush(struct pmap *pmap);
void     um_pmap_user_enter(struct pmap *pmap);
void     um_pmap_user_exit(struct pmap *pmap);
void     um_pmap_activate_user(struct pmap *pmap);
bool     um_pmap_user_access(struct pmap *pmap, uint64_t va, uint32_t access,
    void (*fn)(void *kva, void *ctx), void *ctx);

/* ======================================================================================
 * per-pmap extension
 * ====================================================================================== */
/*
 * Nested ranges of a grand: inline room for UM_NEST_INLINE, then a kalloc'ed array that grows by doubling
 * (um_nest_reserve). Every pmap_unnest of a 2 MiB piece inside a nested range splits it, so a task that unnests
 * many separate pieces of the shared region (COW of shared __DATA pages, mprotect, debugger writes) needs one entry
 * per piece: a fixed table of 16 overflowed (panic "too many nested fragments").
 */
#define UM_NEST_INLINE 16

struct um_pmap_ext;
struct um_grand_link {                    /* on a subord: one per grand it is nested in */
	struct um_grand_link *next;
	struct um_pmap_ext   *grand;
};

struct um_pmap_ext {
	struct pmap          *pmap;
	struct umpt           pt;
	bool                  is_kernel;
	bool                  as_valid;
	bool                  destroying;
	um_as_t               as;
	um_as_t               as_pre;              /* made by um_pmap_prepare (fork, exec); installed on first activation */
	bool                  as_dead;             /* first-run as_create failed: this task is killed, no retry */
	bool                  ip;                  /* in-process mode: as is a guest process with the kernel mapped */
	bool                  pre_ip;              /* as_pre is one (written before as_pre) */
	bool                  ip_no;               /* the program began on the ring and stays there */
	bool                  ip_fresh;            /* its program changed credentials: a host process of its own, not used again */
	struct umq            q;
	uint32_t              nnest, nestcap;      /* nestcap 0: nest == nest_inline, capacity UM_NEST_INLINE */
	struct umnest_range  *nest;                /* as grand: subord = struct um_pmap_ext * */
	uint32_t              nestseq;             /* odd while nest/nnest change (for the lockless copyio readers) */
	struct umnest_range   nest_inline[UM_NEST_INLINE];
	struct um_grand_link *grands;              /* as subord */
	uint32_t              nrun;                /* vCPUs inside uthread_run on this pmap (um_pmap_user_enter) */
	uint32_t              rw_skip;             /* 0 not looked up, 1 rewrite allowed, 2 original library pages (um_sysrw_orig) */
	volatile uint32_t     lk;                  /* this pmap's spin lock, taken with um_pmap_rw shared */
	/* um_enter_share: q was sent this many times; somebody may sleep on qseq; qseq moves at the end of a hold of
	   lk */
	volatile uint32_t     qdone, qwait, qseq;
	/* native anonymous memory (um_native.c): native ranges, sorted by va, disjoint, never overlapping a leaf (see um_nr_*) */
	struct umnr_set       nr;
	bool                  nr_ever;             /* had a range once: pmap_destroy tells um_native.c */
	struct um_pmap_hp     hp;                  /* its records (um_native_kind.h) */
	/* atomic: uses that keep the pmap and its host address space from going away; UM_PINS_END: being destroyed, no new ones */
	uint32_t              nr_pins;
#define UM_PINS_END 0x80000000u
	/* host-owned memory (um_hosted.c, um_ho_adopt.h) */
	bool                  ho_due;              /* a sweep of its map is due */
	bool                  ho_told;             /* and its threads have been asked for it */
	bool                  ho_listed;           /* on the due list (UM_LOCK) */
	uint8_t               ho_missed;           /* due looks in a row that found no task for it (the look's alone) */
	uint64_t              ho_due_t;            /* mach time of the last one */
	queue_chain_t         ho_link;             /* the due list, in the order of ho_gen (UM_LOCK) */
	uint64_t              ho_gen;              /* when it was put on the list */
	int32_t               ho_pid;              /* pid of the task that has it as its map, as noted; compared only */
	uint64_t              ho_spur_va;          /* the last fault on a host-owned piece that had the rights (racy, as spur_va) */
	void                 *ho_spur_thr;
	uint64_t              ho_seen;             /* um_hosted_room.c's alone */
	bool                  nr_many;             /* too many pieces: its program is to be ended (um_nr_room_n) */
	/* changes of host-owned memory under way without the lock (um_ho_apply) */
	uint32_t              ho_out;
	uint64_t              shm_held;            /* bytes of window memory its program has (um_shm_held) */
	struct um_shm_map    *shm_maps;            /* its records of shared objects, um_shm.c's alone */
	uint32_t              shm_told;            /* the last pass of um_shm that told its task, um_shm.c's alone */
	/* file mappings that belong to Linux (um_fs_pmap.h) */
	_Atomic uint32_t      fs_around;           /* fault-arounds under way (um_pmap_fs_around) */
	uint64_t              fs_gen;              /* file ranges ever made here, for the checker (pmap lock) */
};

static struct um_pmap_ext um_kernel_ext;
static uint64_t           um_cr3_token = 0x1000;

static inline struct um_pmap_ext *
um_ext(pmap_t p)
{
	return (struct um_pmap_ext *)(void *)p->pm_pml4;
}

/* ======================================================================================
 * the lock
 * ====================================================================================== */
/*
 * The split lock: um_pmap_lock is a reader-writer spin lock. UM_LOCK() takes it exclusive, which is the old
 * global lock: every pmap, the pv lists, the pools, the kernel pmap. UM_LOCK_SH(x) takes it shared plus x's own spin
 * lock (um_pmap_ext.lk): paths that only touch x's tables and queue, and the REF/MOD bits of x's pages with atomic
 * ORs, run in parallel for different pmaps. Shared holders never take the lock exclusive (they drop it and retake it)
 * and never take a second pmap lock, so the order is simply: global (shared) -> one pmap lock. A waiting writer
 * holds off new readers. Bits: 31 a writer holds it, 30 a writer waits, 0-29 readers.
 */
static volatile uint32_t um_pmap_rw;
/*
 * Leaf spin locks for what UM_LOCK_SH paths share: the table and pv pools (um_pool_lk), and each page's pv list
 * (um_pvlk, hashed by page number). Exclusive holders take them too (the pool one) or need not (pv: no shared
 * holder exists then). Never held across anything but the list operation itself; at most one at a time.
 */
static volatile uint32_t um_pool_lk;
#define UM_PVLK_N 256
static struct { volatile uint32_t v; uint32_t pad[15]; } um_pvlk[UM_PVLK_N];

static void um_spin_wait(volatile uint32_t *l);

static inline void
um_spin_take(volatile uint32_t *l)
{
	if (__improbable(__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE) != 0)) {
		um_spin_wait(l);
	}
}

static inline void
um_spin_drop(volatile uint32_t *l)
{
	__atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

static inline void
um_pool_lock(void)
{
	um_spin_take(&um_pool_lk);
}

static inline void
um_pool_unlock(void)
{
	um_spin_drop(&um_pool_lk);
}

static inline volatile uint32_t *
um_pvlk_of(ppnum_t pn)
{
	return &um_pvlk[(pn * 2654435761u) >> 24].v;
}

/* boot-arg um_pmlock_split=0: every path exclusive (the old global lock) */
static TUNABLE(bool, um_pmlock_split, "um_pmlock_split", true);
#define UM_RW_W   0x80000000u
#define UM_RW_WW  0x40000000u
#define UM_RW_SR  0x20000000u     /* um_lock_sleep: readers may sleep on um_rw_seq[0] */
#define UM_RW_SW  0x10000000u     /* um_lock_sleep: writers may sleep on um_rw_seq[1] */
#define UM_RW_RD  0x0fffffffu

/*
 * Lock diagnostics. UM_LOCK records its owner (vCPU, call-site line, TSC at acquisition); every acquire
 * site counts acquisitions, contended ones, spin and hold cycles (sysctl machdep.um.pmlock, cleared by writing to
 * machdep.um.pmlock_reset). Waits under, or for, the lock leave a per-vCPU breadcrumb (um_lk_where). A waiter
 * spinning longer than um_pmlock_tmo seconds (default 20) panics with the owner's site, how long it has held the
 * lock and every vCPU's breadcrumb: on xnu-um the debugger "NMI" is an ordinary interrupt, so an owner spinning
 * with interrupts off never shows its own backtrace.
 */
enum { UM_LKW_NONE, UM_LKW_CIO_QUIESCE, UM_LKW_AS_SEND_LOCKED, UM_LKW_KMEM_OP, UM_LKW_LOCK_SPIN, UM_LKW_N };
static const char *const um_lkw_name[UM_LKW_N] = { "-", "cio_quiesce", "as_send_locked", "kmem_op", "lock_spin" };
static struct {
	uint32_t w, line;               /* breadcrumb, and the UM_LOCK site line while spinning (lock_spin) */
	uint64_t arg, t;                /* arg: the vCPU / AS waited for; t: TSC at the start of the wait */
} __attribute__((aligned(64))) um_lk_where[UM_MAX_CPUS];
#define UM_LKS_N 256
struct um_lks {
	uint32_t line, pad;
	uint64_t acq, cont, spin, hold, maxhold;
};
static struct um_lks um_lk_site[UM_LKS_N];       /* under the lock */
static volatile uint32_t um_lk_owner_cpu = UINT32_MAX, um_lk_owner_line;
static volatile uint64_t um_lk_t_acq;
static thread_t volatile um_lk_owner_thr;       /* the thread that took it exclusive */
static TUNABLE(uint32_t, um_pmlock_tmo, "um_pmlock_tmo", 20);
static TUNABLE(bool, um_pmlock_dump, "um_pmlock_dump", true);
extern uint64_t um_tsc_hz;

static inline void
um_lkw_set(uint32_t w, uint64_t arg)
{
	uint32_t c = (uint32_t)cpu_number();
	um_lk_where[c].arg = arg;
	um_lk_where[c].t = __builtin_ia32_rdtsc();
	__atomic_store_n(&um_lk_where[c].w, w, __ATOMIC_RELEASE);
}

static inline void
um_lkw_clr(void)
{
	__atomic_store_n(&um_lk_where[cpu_number()].w, UM_LKW_NONE, __ATOMIC_RELEASE);
}

static struct um_lks *
um_lk_site_of(uint32_t line)
{
	uint32_t h = (line * 2654435761u) >> 25;        /* 7 bits */
	for (uint32_t i = 0; i < UM_LKS_N; i++) {
		struct um_lks *s = &um_lk_site[(h + i) & (UM_LKS_N - 1)];
		uint32_t l = __atomic_load_n(&s->line, __ATOMIC_RELAXED);
		if (l == line || (l == 0 && __atomic_compare_exchange_n(&s->line, &l, line, false, __ATOMIC_RELAXED,
		    __ATOMIC_RELAXED)) || l == line) {
			return s;
		}
	}
	return &um_lk_site[0];
}

static void __attribute__((noinline, cold))
um_lock_stuck(uint32_t line, uint64_t t0)
{
	static char buf[1536];
	uint64_t now = __builtin_ia32_rdtsc(), hz = um_tsc_hz ? um_tsc_hz : 1000000000ull;
	uint32_t oc = um_lk_owner_cpu;
	int n = snprintf(buf, sizeof(buf), "waiter vCPU %d site %u waited %llu ms; rw 0x%x; exclusive owner vCPU %u site %u "
	    "held %llu ms thread %p;", cpu_number(), line, (now - t0) * 1000 / hz, um_pmap_rw, oc, um_lk_owner_line,
	    (now - um_lk_t_acq) * 1000 / hz, um_lk_owner_thr);
	for (uint32_t c = 0; c < UM_MAX_CPUS && c < (uint32_t)real_ncpus && n < (int)sizeof(buf) - 96; c++) {
		uint32_t w = um_lk_where[c].w;
		cpu_data_t *cd = cpu_datap((int)c);
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " cpu%u=%s", c, w < UM_LKW_N ? um_lkw_name[w] : "?");
		if (cd != NULL) {
			/* the owner's thread still active there? preemption level, interrupt nesting */
			n += snprintf(buf + n, sizeof(buf) - (size_t)n, "[thr %p%s pl %d il %d]", cd->cpu_active_thread,
			    cd->cpu_active_thread == um_lk_owner_thr ? " OWNER" : "", cd->cpu_preemption_level,
			    cd->cpu_interrupt_level);
		}
		if (w != UM_LKW_NONE) {
			n += snprintf(buf + n, sizeof(buf) - (size_t)n, "(arg 0x%llx line %u %llu ms)",
			    (unsigned long long)um_lk_where[c].arg, um_lk_where[c].line, (now - um_lk_where[c].t) * 1000 / hz);
		}
	}
	/*
	 * The owner's own state: the host runtime's SIGUSR2 handler (host/core/crash.c, "kill -USR2 <pid>") signals
	 * every vCPU thread with SIGRTMIN+4 and prints its pc and frame chain. That works whatever the owner is doing
	 * (interrupts off, inside a host op), unlike the debugger IPI. Raised on this process with the raw syscalls
	 * (no host op exists for it); the handler then runs on some host thread, so give it time before the panic.
	 * One waiter only; the others keep spinning. Boot-arg um_pmlock_dump=0 skips it.
	 */
	static uint32_t once;
	if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	/* not printf: interrupts are masked here, and console I/O from such a context panics */
	{ static const char m[] = "\nxnu-um pmap: um_pmap_lock stuck: "; um_ops->console_write(m, sizeof(m) - 1); }
	um_ops->console_write(buf, (uint64_t)strlen(buf));
	um_ops->console_write("\n", 1);
	if (um_pmlock_dump) {
		long pid, r;
		__asm__ volatile ("syscall" : "=a"(pid) : "a"(39L) : "rcx", "r11", "memory");                 /* getpid */
		__asm__ volatile ("syscall" : "=a"(r) : "a"(62L), "D"(pid), "S"(12L) : "rcx", "r11", "memory"); /* kill USR2 */
		(void)r;
		for (uint64_t w0 = __builtin_ia32_rdtsc(); __builtin_ia32_rdtsc() - w0 < (2ull * (uint64_t)real_ncpus + 3) * hz;) {
			__builtin_ia32_pause();
		}
	}
	panic("xnu-um pmap: um_pmap_lock stuck: %s", buf);
}

static inline void
um_lock_owned(uint32_t line, uint64_t t0, uint64_t spin, bool cont)
{
	struct um_lks *s = um_lk_site_of(line);
	s->acq++;
	if (cont) {
		s->cont++;
		s->spin += spin;
	}
	um_lk_owner_cpu = (uint32_t)cpu_number();
	um_lk_owner_line = line;
	um_lk_owner_thr = current_thread();
	um_lk_t_acq = t0 + spin;
}

static inline bool
um_rw_try_excl(void)
{
	uint32_t v = __atomic_load_n(&um_pmap_rw, __ATOMIC_RELAXED);
	return (v & (UM_RW_W | UM_RW_RD)) == 0 &&
	       __atomic_compare_exchange_n(&um_pmap_rw, &v, (v & ~UM_RW_WW) | UM_RW_W, false, __ATOMIC_ACQUIRE,
	    __ATOMIC_RELAXED);
}

static inline bool
um_rw_try_shared(void)
{
	uint32_t v = __atomic_load_n(&um_pmap_rw, __ATOMIC_RELAXED);
	return (v & (UM_RW_W | UM_RW_WW)) == 0 &&
	       __atomic_compare_exchange_n(&um_pmap_rw, &v, v + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/*
 * In-process mode: readers pass a waiting writer. A waiting writer sets UM_RW_WW, which keeps new readers out. If Linux takes
 * the CPU from that writer, or from a reader inside, all other readers wait for it although they could go in. So a reader in
 * the wait loop goes in past a mark older than um_rw_barge_us (0: never), but never past an exclusive holder. A writer that has
 * waited um_rw_hard_us makes the mark hard: no reader passes until a writer from the wait loop has the lock, so writers do not
 * starve. UM_RW_WW is only a hint, so who excludes whom stays the same.
 */
static TUNABLE(uint32_t, um_rw_barge_us, "um_rw_barge_us", 20);
static TUNABLE(uint32_t, um_rw_hard_us, "um_rw_hard_us", 2000);
static uint64_t um_rw_barge_t, um_rw_hard_t;    /* the same in TSC ticks; um_rw_barge_t 0: off (every other mode) */
static uint64_t um_rw_ww_t;                     /* when the mark was set */
static uint32_t um_rw_hard;
static uint64_t um_rw_barge_st[2];              /* readers that passed a mark; marks made hard */

/*
 * um_spin_yield=1: the wait for um_pmap_lock, for a leaf lock (um_spin_wait) and for a running copy (um_cio_quiesce)
 * gives up its host CPU after 5 us, as every spin lock of XNU does with native threads (um_lock_spin_timebase). More
 * host threads can be ready than there are CPUs; a waiter that only spins may hold the CPU that the holder needs.
 * Interrupts stay masked and preemption off: only the host thread steps back once.
 */
static TUNABLE(uint32_t, um_spin_yield, "um_spin_yield", 0);
static bool um_lk_yield;

/* pass i of a wait loop */
static inline void
um_spin_pause(uint32_t i, bool yield)
{
	__builtin_ia32_pause();
	if (__improbable(yield) && (i & 15) == 0) {
		(void)um_lock_spin_timebase();
	}
}

/* a leaf lock was taken: wait for it, then take it */
static void __attribute__((noinline))
um_spin_wait(volatile uint32_t *l)
{
	const bool yield = __atomic_load_n(&um_lk_yield, __ATOMIC_RELAXED);
	uint32_t i = 0;

	do {
		while (*l != 0) {
			um_spin_pause(++i, yield);
		}
	} while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE) != 0);
}

/*
 * um_lock_sleep=N (in-process mode): a wait for um_pmap_lock or for a pmap's own lock spins for N us and then sleeps in
 * the host. The waiter keeps its slot, its masked interrupts and its place in the kernel; only its host CPU is free.
 * The end of the lock wakes it, from whatever process. UM_LKSL_NS bounds each sleep, so an error here costs time only.
 *
 * A pmap's lock: 0 free, 1 held, 2 held and somebody may sleep. A waiter puts 2 with an exchange and sleeps while it is
 * 2; if the exchange returned 0 it has the lock (as 2: one wake too many at worst). The holder's end exchanges 0 in and
 * wakes one if it was 2. Everybody else takes it only from 0 to 1 with a compare, so no 2 gets lost; one who has slept
 * always takes it as 2, because others may still sleep.
 *
 * The global lock: a waiter reads its sequence word, then sets its mark (UM_RW_SR or UM_RW_SW) in um_pmap_rw. If the
 * value before that let it in, it tries again; else it sleeps while the sequence word is unchanged. The step that ends
 * an exclusive hold, or the last shared one, sees the mark (one atomic order on um_pmap_rw), clears it, moves the
 * sequence word and wakes: all readers, one writer. A writer that has slept sets its mark again once it has the lock,
 * because others may still sleep.
 *
 * A reader also sleeps when a waiting writer keeps it out for good (UM_RW_WW, and the mark is hard or readers never
 * pass). Only a writer that gets the lock clears UM_RW_WW, and it leaves UM_RW_SR: the end of its hold wakes the
 * reader. While the mark is not hard the reader stays awake, as it may pass soon (um_rw_barge_us). Without this, all
 * readers yield their CPUs to each other, and the reader inside, for which the writer waits, may not get one.
 */
#define UM_LKSL_NS 20000000ull
static TUNABLE(uint32_t, um_lock_sleep, "um_lock_sleep", 0);
static const struct um_slot_ops_b1 *um_lksl_ops;        /* NULL: waits spin */
static TUNABLE(uint32_t, um_enter_share, "um_enter_share", 0);
static uint64_t um_ensh_t;                              /* 20 ms in TSC ticks */
static bool um_ensh_on;                                 /* um_enter_wait is used */
static uint64_t um_lksl_t;                              /* um_lock_sleep in TSC ticks */
static volatile uint32_t um_rw_seq[2] __attribute__((aligned(64)));
/* sleeps for the global lock, for a pmap's; wakes; sleeps that reached the bound */
static uint64_t um_lksl_st[4];

static void
um_lksl_sleep(volatile uint32_t *w, uint32_t v, uint32_t kind, uint64_t most)
{
	const uint64_t dl = um_ops->now_ns() + most;

	um_kb_host_mark(__builtin_frame_address(0));
	um_lksl_ops->lock_wait(w, v, dl);
	um_kb_host_mark(NULL);
	__atomic_fetch_add(&um_lksl_st[kind], 1, __ATOMIC_RELAXED);
	if (most == UM_LKSL_NS && um_ops->now_ns() >= dl) {
		__atomic_fetch_add(&um_lksl_st[3], 1, __ATOMIC_RELAXED);
	}
}

/* an exclusive hold ended, or the last shared one: v is um_pmap_rw before that */
static void __attribute__((noinline))
um_rw_wake(uint32_t v)
{
	const uint32_t s = v & (UM_RW_SR | UM_RW_SW);

	__atomic_fetch_and(&um_pmap_rw, ~s, __ATOMIC_SEQ_CST);
	if (s & UM_RW_SR) {
		__atomic_fetch_add(&um_rw_seq[0], 1, __ATOMIC_SEQ_CST);
		um_lksl_ops->kb_futex_wake(&um_rw_seq[0], INT32_MAX);
	}
	if (s & UM_RW_SW) {
		__atomic_fetch_add(&um_rw_seq[1], 1, __ATOMIC_SEQ_CST);
		um_lksl_ops->kb_futex_wake(&um_rw_seq[1], 1);
	}
	__atomic_fetch_add(&um_lksl_st[2], 1, __ATOMIC_RELAXED);
}

/* what keeps a writer or a reader out until the end of a hold */
static inline uint32_t
um_rw_busy(bool excl)
{
	if (excl) {
		return UM_RW_W | UM_RW_RD;
	}
	return __atomic_load_n(&um_rw_barge_t, __ATOMIC_RELAXED) == 0 ||
	       __atomic_load_n(&um_rw_hard, __ATOMIC_RELAXED) != 0 ? UM_RW_W | UM_RW_WW : UM_RW_W;
}

/* one sleep of at most most ns for the global lock, if there is something to wait for */
static void
um_rw_sleep(bool excl, uint64_t most)
{
	const uint32_t q = __atomic_load_n(&um_rw_seq[excl], __ATOMIC_SEQ_CST);
	const uint32_t v = __atomic_load_n(&um_pmap_rw, __ATOMIC_RELAXED), busy = um_rw_busy(excl);

	if ((v & busy) == 0 ||
	    (__atomic_fetch_or(&um_pmap_rw, excl ? UM_RW_SW : UM_RW_SR, __ATOMIC_SEQ_CST) & busy) == 0) {
		return;
	}
	um_lksl_sleep(&um_rw_seq[excl], q, 0, most);
}

void
um_pmap_ip_waits(const struct um_slot_ops_b1 *o)
{
	uint64_t us = (um_tsc_hz ? um_tsc_hz : 1000000000ull) / 1000000;

	__atomic_store_n(&um_rw_hard_t, um_rw_hard_us * us, __ATOMIC_RELAXED);
	__atomic_store_n(&um_rw_barge_t, um_rw_barge_us * us, __ATOMIC_RELEASE);
	__atomic_store_n(&um_lk_yield, um_spin_yield != 0, __ATOMIC_RELAXED);
	printf("xnu-um pmap: readers pass a waiting writer after %u us, spin then yield %s\n", um_rw_barge_us,
	    um_spin_yield != 0 ? "on" : "off");
	if (um_lock_sleep != 0 && UM_SLOT_OPS_HAS(o, lock_wait) && UM_SLOT_OPS_HAS(o, kb_futex_wake)) {
		um_lksl_t = um_lock_sleep * us;
		__atomic_store_n(&um_lksl_ops, o, __ATOMIC_RELEASE);
		printf("xnu-um pmap: waits for the page map lock sleep after %u us\n", um_lock_sleep);
	} else if (um_lock_sleep != 0) {
		printf("xnu-um pmap: um_lock_sleep is off, the host has no lock_wait\n");
	}
	if (um_enter_share != 0) {
		um_ensh_t = 20000 * us;
		__atomic_store_n(&um_ensh_on, true, __ATOMIC_RELEASE);
		printf("xnu-um pmap: threads that go back to user code share one send\n");
	}
}

static bool
um_rw_try_barge(void)
{
	uint64_t lim = __atomic_load_n(&um_rw_barge_t, __ATOMIC_ACQUIRE);
	uint32_t v = __atomic_load_n(&um_pmap_rw, __ATOMIC_ACQUIRE);

	if (__probable(lim == 0) || (v & (UM_RW_W | UM_RW_WW)) != UM_RW_WW || __atomic_load_n(&um_rw_hard, __ATOMIC_RELAXED) != 0) {
		return false;
	}
	uint64_t t = __atomic_load_n(&um_rw_ww_t, __ATOMIC_RELAXED), now = __builtin_ia32_rdtsc();
	if (now < t || now - t < lim ||
	    !__atomic_compare_exchange_n(&um_pmap_rw, &v, v + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		return false;
	}
	__atomic_fetch_add(&um_rw_barge_st[0], 1, __ATOMIC_RELAXED);
	return true;
}

/* a pmap's own lock, from free to held */
static inline bool
um_plk_try(volatile uint32_t *pl)
{
	uint32_t z = 0;

	return __atomic_compare_exchange_n(pl, &z, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* spin (pause) until try() succeeds; the um_pmlock_tmo panic names the exclusive owner and every vCPU's wait */
static void __attribute__((noinline))
um_lock_spin(uint32_t line, uint64_t t0, bool excl, volatile uint32_t *pl)
{
	uint32_t c = (uint32_t)cpu_number();
	um_lk_where[c].line = line;
	um_lkw_set(UM_LKW_LOCK_SPIN, pl != NULL ? 0x100000000ull | (uint64_t)(uintptr_t)pl : um_lk_owner_cpu);
	uint64_t lim = (uint64_t)um_pmlock_tmo * (um_tsc_hz ? um_tsc_hz : 1000000000ull);
	const bool barge = __atomic_load_n(&um_rw_barge_t, __ATOMIC_RELAXED) != 0;
	const bool can_sleep = __atomic_load_n(&um_lksl_ops, __ATOMIC_ACQUIRE) != NULL;
	const bool yield = __atomic_load_n(&um_lk_yield, __ATOMIC_RELAXED);
	bool slept = false;
	/* it spins again after each sleep: whoever is woken finds the lock free or soon free */
	uint64_t ts = t0;
	for (uint32_t i = 1;; i++) {
		if (__improbable(can_sleep) && (i & 15) == 0) {
			const uint64_t now = __builtin_ia32_rdtsc();
			if (now - ts > um_lksl_t) {
				if (pl != NULL) {
					if (__atomic_exchange_n(pl, 2, __ATOMIC_ACQUIRE) == 0) {
						break;
					}
					um_lksl_sleep(pl, 2, 1, UM_LKSL_NS);
					slept = true;
				} else {
					/* a writer is awake in time to make its mark hard: until then readers may pass
					   it all the time */
					const bool soft = excl && barge &&
					    __atomic_load_n(&um_rw_hard, __ATOMIC_RELAXED) == 0;
					um_rw_sleep(excl, soft ? MIN(UM_LKSL_NS, um_rw_hard_us * 1000ull) : UM_LKSL_NS);
					slept = true;
				}
				ts = __builtin_ia32_rdtsc();
				if (lim != 0 && now - t0 > lim) {
					um_lock_stuck(line, t0);
				}
			}
		}
		um_spin_pause(i, yield);
		if (pl != NULL) {
			if (*pl == 0 &&
			    (__improbable(slept) ? __atomic_exchange_n(pl, 2, __ATOMIC_ACQUIRE) == 0 :
			    um_plk_try(pl))) {
				break;
			}
		} else if (excl) {
			if ((um_pmap_rw & UM_RW_WW) == 0) {
				if (__improbable(barge)) {
					__atomic_store_n(&um_rw_ww_t, __builtin_ia32_rdtsc(), __ATOMIC_RELAXED);
				}
				__atomic_fetch_or(&um_pmap_rw, UM_RW_WW, __ATOMIC_RELEASE);
			}
			if (__improbable(barge) && (i & 15) == 0 && __atomic_load_n(&um_rw_hard, __ATOMIC_RELAXED) == 0 &&
			    __builtin_ia32_rdtsc() - t0 > um_rw_hard_t) {
				__atomic_store_n(&um_rw_hard, 1, __ATOMIC_RELAXED);
				__atomic_fetch_add(&um_rw_barge_st[1], 1, __ATOMIC_RELAXED);
			}
			if (um_rw_try_excl()) {
				if (__improbable(barge)) {
					__atomic_store_n(&um_rw_hard, 0, __ATOMIC_RELAXED);
				}
				if (__improbable(slept)) {
					__atomic_fetch_or(&um_pmap_rw, UM_RW_SW, __ATOMIC_RELAXED);
				}
				break;
			}
		} else if (um_rw_try_shared() || um_rw_try_barge()) {
			break;
		}
		if (__improbable((i & 4095) == 0) && lim != 0 && __builtin_ia32_rdtsc() - t0 > lim) {
			um_lock_stuck(line, t0);
		}
	}
	um_lkw_clr();
}

/*
 * Interrupts: the trap path takes this lock with interrupts masked (um_trap.c:
 * um_pmap_fast_fault and um_pmap_user_enter run before interrupts are unmasked), every other path took it with
 * interrupts enabled. A holder (or a writer waiting with UM_RW_WW set, which holds off readers) that took a
 * cross-call IPI (mp_cpus_call / rendezvous: it waits in the handler for every target vCPU) waited there for a vCPU
 * spinning on this lock with interrupts masked: deadlock (a CPUS=4 shutdown hung this way). As in xnu's rule for a
 * spin lock that is ever taken with interrupts off: every acquisition masks interrupts first, and they stay masked
 * until the lock is released. The saved state is per vCPU (a vCPU holds this lock at most once).
 */
static bool um_lk_ie[UM_MAX_CPUS];

static inline void
um_lock_take(uint32_t line)
{
	uint64_t t0 = __builtin_ia32_rdtsc();

	disable_preemption();
	bool ie = um_irq_set_enabled(false);
	if (__probable(um_rw_try_excl())) {
		um_lock_owned(line, t0, 0, false);
		um_lk_ie[cpu_number()] = ie;
		return;
	}
	um_lock_spin(line, t0, true, NULL);
	um_lock_owned(line, t0, __builtin_ia32_rdtsc() - t0, true);
	um_lk_ie[cpu_number()] = ie;
}

/* the lock is held exclusive: account its hold time, then release it */
static inline void
um_lock_drop(void)
{
	uint64_t h = __builtin_ia32_rdtsc() - um_lk_t_acq;
	struct um_lks *s = um_lk_site_of(um_lk_owner_line);
	s->hold += h;
	if (h > s->maxhold) {
		s->maxhold = h;
	}
	um_lk_owner_cpu = UINT32_MAX;
	um_lk_owner_thr = THREAD_NULL;
	/* the bit is set: one xadd */
	const uint32_t v = __atomic_fetch_sub(&um_pmap_rw, UM_RW_W, __ATOMIC_SEQ_CST);
	if (__improbable((v & (UM_RW_SR | UM_RW_SW)) != 0)) {
		um_rw_wake(v);
	}
}

/* the try-lock of um_pmap_klazy_refault (may run with the lock held elsewhere, or with interrupts off) */
static inline bool
um_lock_try(uint32_t line)
{
	disable_preemption();
	bool ie = um_irq_set_enabled(false);
	if (um_rw_try_excl()) {
		um_lock_owned(line, __builtin_ia32_rdtsc(), 0, false);
		um_lk_ie[cpu_number()] = ie;
		return true;
	}
	if (ie) {
		(void)um_irq_set_enabled(true);
	}
	enable_preemption();
	return false;
}

/* shared + x's lock (UM_LOCK_SH); counted per site with atomics, hold time per vCPU */
static uint64_t um_lk_sh_t[UM_MAX_CPUS];
static uint32_t um_lk_sh_line[UM_MAX_CPUS];

static inline void
um_lock_take_sh(uint32_t line, volatile uint32_t *pl)
{
	uint64_t t0 = __builtin_ia32_rdtsc();
	bool cont = false;

	disable_preemption();
	bool ie = um_irq_set_enabled(false);
	if (__improbable(!um_rw_try_shared())) {
		um_lock_spin(line, t0, false, NULL);
		cont = true;
	}
	if (__improbable(!um_plk_try(pl))) {
#if XNU_UM_TESTS
		/* tests: the wait for the pmap's own lock as a row of its own, line + 100000 */
		const uint64_t tp = __builtin_ia32_rdtsc();
#endif
		um_lock_spin(line, __builtin_ia32_rdtsc(), false, pl);
		cont = true;
#if XNU_UM_TESTS
		struct um_lks *sp = um_lk_site_of(line + 100000);
		__atomic_fetch_add(&sp->acq, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&sp->cont, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&sp->spin, __builtin_ia32_rdtsc() - tp, __ATOMIC_RELAXED);
#endif
	}
	struct um_lks *s = um_lk_site_of(line);
	uint64_t now = __builtin_ia32_rdtsc();
	__atomic_fetch_add(&s->acq, 1, __ATOMIC_RELAXED);
	if (cont) {
		__atomic_fetch_add(&s->cont, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->spin, now - t0, __ATOMIC_RELAXED);
	}
	uint32_t c = (uint32_t)cpu_number();
	um_lk_sh_t[c] = now;
	um_lk_sh_line[c] = line;
	um_lk_ie[c] = ie;
}

static inline void
um_lock_drop_sh(volatile uint32_t *pl)
{
	uint32_t c = (uint32_t)cpu_number();
	struct um_lks *s = um_lk_site_of(um_lk_sh_line[c]);
	__atomic_fetch_add(&s->hold, __builtin_ia32_rdtsc() - um_lk_sh_t[c], __ATOMIC_RELAXED);
	if (__probable(um_lksl_ops == NULL)) {
		__atomic_store_n(pl, 0, __ATOMIC_RELEASE);
	} else {
		struct um_pmap_ext *x = __container_of(pl, struct um_pmap_ext, lk);

		if (__atomic_exchange_n(pl, 0, __ATOMIC_SEQ_CST) == 2) {
			um_lksl_ops->kb_futex_wake(pl, 1);
			__atomic_fetch_add(&um_lksl_st[2], 1, __ATOMIC_RELAXED);
		}
		if (__atomic_load_n(&x->qwait, __ATOMIC_SEQ_CST) != 0) {
			__atomic_store_n(&x->qwait, 0, __ATOMIC_SEQ_CST);
			__atomic_fetch_add(&x->qseq, 1, __ATOMIC_SEQ_CST);
			um_lksl_ops->kb_futex_wake(&x->qseq, INT32_MAX);
		}
	}
	const uint32_t v = __atomic_fetch_sub(&um_pmap_rw, 1, __ATOMIC_SEQ_CST);
	if (__improbable((v & UM_RW_RD) == 1 && (v & (UM_RW_SR | UM_RW_SW)) != 0)) {
		um_rw_wake(v);
	}
}

/* machdep.um.pmlock (um_sysctl.c): "tsc_hz N" then "line:acq/cont/spin_us/hold_us/maxhold_us" per site */
int um_pmap_lockstat(char *buf, size_t sz, bool reset);

int
um_pmap_lockstat(char *buf, size_t sz, bool reset)
{
	uint64_t hz = um_tsc_hz ? um_tsc_hz : 1000000000ull, us = hz / 1000000 ? hz / 1000000 : 1;
	int n = snprintf(buf, sz, "tsc_hz %llu", (unsigned long long)hz);
	if (um_rw_barge_t != 0 && n < (int)sz) {
		n += snprintf(buf + n, sz - (size_t)n, " barge:%llu/%llu", (unsigned long long)um_rw_barge_st[0],
		    (unsigned long long)um_rw_barge_st[1]);
	}
	if (um_lksl_ops != NULL && n < (int)sz) {
		n += snprintf(buf + n, sz - (size_t)n, " sleep:%llu/%llu/%llu/%llu", (unsigned long long)um_lksl_st[0],
		    (unsigned long long)um_lksl_st[1], (unsigned long long)um_lksl_st[2],
		    (unsigned long long)um_lksl_st[3]);
	}
	for (uint32_t i = 0; i < UM_LKS_N && n < (int)sz - 96; i++) {
		struct um_lks *s = &um_lk_site[i];
		if (s->line == 0 || s->acq == 0) {
			continue;
		}
		n += snprintf(buf + n, sz - (size_t)n, " %u:%llu/%llu/%llu/%llu/%llu", s->line,
		    (unsigned long long)s->acq, (unsigned long long)s->cont, (unsigned long long)(s->spin / us),
		    (unsigned long long)(s->hold / us), (unsigned long long)(s->maxhold / us));
	}
	if (reset) {
		for (uint32_t i = 0; i < UM_LKS_N; i++) {
			um_lk_site[i].acq = um_lk_site[i].cont = um_lk_site[i].spin = um_lk_site[i].hold = 0;
			um_lk_site[i].maxhold = 0;
		}
	}
	return n;
}

/*
 * Lockless copyio fast path (um_pmap_user_access_fast). A copy marks its vCPU busy (um_cio_busy),
 * fences, and then looks up both sides without the lock. Every change to a translation (pte cleared, downgraded or
 * repointed, ref/mod cleared, nest table changed) happens under UM_LOCK, and UM_UNLOCK first waits until no other vCPU
 * is busy (um_cio_quiesce). So a copy either sees the change, or the changer waits until the copy is done, as a TLB
 * shootdown would. That is Dekker's pattern: copier "store busy; fence; load pte", changer "store pte; fence; load busy".
 * The copier masks interrupts, never takes a lock and never faults (it only takes pages whose kernel side is wired
 * and present, and whose REF, plus MOD for writes, is already set), so the spin in um_cio_quiesce is bounded by one
 * page of memcpy. Boot-arg um_cio_fast=0 turns it off (every copy takes the lock, as before).
 */
static TUNABLE(bool, um_cio_fast, "um_cio_fast", true);
static struct {
	uint32_t v;                     /* a fast-path copy is running on this vCPU */
	uint32_t pad;
	uint64_t st[5];                 /* this vCPU's copies: fast, slow because of kside, nest, pte, refmod */
} __attribute__((aligned(64))) um_cio_busy[UM_MAX_CPUS];
static uint32_t um_cio_ncpu;            /* 1 + highest vCPU that ever took the fast path */
static uint64_t um_cio_waits;           /* um_cio_quiesce found a busy vCPU (under UM_LOCK) */

static inline void
um_cio_quiesce(void)
{
	uint32_t n, me;

	if (!um_cio_fast) {
		return;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	n = __atomic_load_n(&um_cio_ncpu, __ATOMIC_RELAXED);
	if (n == 0) {
		return;
	}
	me = (uint32_t)cpu_number();
	for (uint32_t c = 0; c < n; c++) {
		if (c == me || __atomic_load_n(&um_cio_busy[c].v, __ATOMIC_ACQUIRE) == 0) {
			continue;
		}
		um_cio_waits++;
		um_lkw_set(UM_LKW_CIO_QUIESCE, c);
		const bool yield = __atomic_load_n(&um_lk_yield, __ATOMIC_RELAXED);
		for (uint32_t i = 1; __atomic_load_n(&um_cio_busy[c].v, __ATOMIC_ACQUIRE) != 0; i++) {
			um_spin_pause(i, yield);
		}
		um_lkw_clr();
	}
}

/* writers of a grand's nest table (UM_LOCK held): bracket every change, so a lockless lookup can detect it */
static inline void
um_nest_wbegin(struct um_pmap_ext *g)
{
	__atomic_store_n(&g->nestseq, g->nestseq + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void
um_nest_wend(struct um_pmap_ext *g)
{
	__atomic_store_n(&g->nestseq, g->nestseq + 1, __ATOMIC_RELEASE);
}

/* pl NULL: the lock is held exclusive, else shared with pmap lock *pl. Interrupts and preemption come back last */
static inline void
um_unlock(volatile uint32_t *pl)
{
	bool ie = um_lk_ie[cpu_number()];

	if (pl == NULL) {
		um_lock_drop();
	} else {
		um_lock_drop_sh(pl);
	}
	if (ie) {
		(void)um_irq_set_enabled(true);
	}
	enable_preemption();
}

#define UM_LOCK()    um_lock_take(__LINE__)
#define UM_UNLOCK()  do { um_cio_quiesce(); um_unlock(NULL); } while (0)
/* shared global lock + x's lock, for paths that touch only x (see um_pmap_rw) */
#define UM_LOCK_SH(x)   um_lock_take_sh(__LINE__, &(x)->lk)
#define UM_UNLOCK_SH(x) do { um_cio_quiesce(); um_unlock(&(x)->lk); } while (0)

/* pmap_lock_phys_page: hashed spin locks, independent of the pmap lock */
#define UM_PHYS_LOCKS 64
decl_simple_lock_data(static, um_phys_locks[UM_PHYS_LOCKS]);
extern void um_lk_mix_note(const void *l, uintptr_t pc);   /* um_intr.c: mixed interrupt-state check */

/* ======================================================================================
 * physical page database
 * ====================================================================================== */
static struct umpv_head *um_pvh;          /* [um_pvh_n], indexed by ppn - um_pvh_base */
static ppnum_t           um_pvh_base;
static uint32_t          um_pvh_n;

/* DAX window (um_dax.c): pv heads in 2 MiB chunks, made when the DAX pager first fills a chunk */
extern uint32_t um_dax_pn0, um_dax_npn;
extern struct umpv_dchunk **um_dax_pvdir;
/* slide window (um_slide.c): the same */
extern uint32_t um_slide_pn0, um_slide_npn;
extern struct umpv_head **um_slide_pvdir;

static inline struct umpv_head *
um_pvhead(ppnum_t pn)
{
	uint32_t i = pn - um_pvh_base;
	if (um_pvh != NULL && pn >= um_pvh_base && i < um_pvh_n) {
		return &um_pvh[i];
	}
	i = pn - um_dax_pn0;
	if (__improbable(pn >= um_dax_pn0 && i < um_dax_npn && um_dax_pvdir != NULL)) {
		struct umpv_dchunk *d = os_atomic_load(&um_dax_pvdir[i >> 9], acquire);
		struct umpv_head *h = d != NULL ?
		    os_atomic_load(&d->sub[(i >> UMPV_DSUB_SHIFT) & (UMPV_DCHUNK_SUBS - 1)], acquire) : NULL;
		return h != NULL ? &h[i & (UMPV_DSUB - 1)] : NULL;      /* lazy 64-head sub-chunks */
	}
	i = pn - um_slide_pn0;
	if (__improbable(pn >= um_slide_pn0 && i < um_slide_npn && um_slide_pvdir != NULL)) {
		struct umpv_head *c = os_atomic_load(&um_slide_pvdir[i >> 9], acquire);
		return c != NULL ? &c[i & 511] : NULL;
	}
	return NULL;
}

/* IS_MANAGED_PAGE() for the stock code this layer still compiles (ml_static_mfree) */
bool um_pmap_page_managed(ppnum_t pn);

bool
um_pmap_page_managed(ppnum_t pn)
{
	struct umpv_head *h = um_pvhead(pn);
	return h != NULL && (h->attrs & UMPV_MANAGED) != 0;
}

static inline bool
um_pa_is_ram(uint64_t pa)
{
	return pa >= um_bi.phys_base && pa < um_bi.phys_base + um_bi.phys_size;
}

/* RAM, or a DAX window page (a read-only host file page): both can be mirrored into stubs and the host */
extern uint64_t um_dax_base, um_dax_size;
extern uint64_t um_slide_base, um_slide_size;   /* slide window (um_slide.c): RAM-backed, shared read-only */
/*
 * GPU window (um_gpumem.c), plus the host part right after it (device shm: gpu0's shm_pa), which is the same
 * memfd; its size is a host setting (XNU_UM_GPU_HOST_MB, default 32), so up to UM_GPU_HOST_MAX is accepted here and
 * the host validates the rest. Window pages have no pv heads: entered unmanaged (no ref/mod emulation).
 */
extern uint64_t um_gpumem_base, um_gpumem_size;
extern uint64_t um_nat_base, um_nat_size;       /* native anonymous memory (um_native.c) */
/* BAR2: the PCI slot's memory BAR, the last window (um_pcislot.c um_pcimem_early_window); 0/0 without one.
   Entered unmanaged like the GPU window (no pv heads); in the physmap like RAM, so phystokv is linear. */
extern uint64_t um_pcimem_base, um_pcimem_size;
#define UM_GPU_HOST_MAX (1ull << 30)            /* = um_pcislot.c UM_PCIMEM_GPU_HOST_MAX */
static inline bool
um_pa_is_mirrorable(uint64_t pa)
{
	return um_pa_is_ram(pa) || (pa - um_dax_base < um_dax_size) || (pa - um_slide_base < um_slide_size) ||
	       (um_gpumem_size != 0 && pa - um_gpumem_base < um_gpumem_size + UM_GPU_HOST_MAX) ||
	       (pa - um_pcimem_base < um_pcimem_size) || (pa - um_nat_base < um_nat_size) || um_hf_is_pa(pa);
}

/*
 * Which mirrorable window pa lies in (0: none). A range is one window when both ends are in the same one: two
 * mirrorable ends alone would also pass a range over the unmirrored gap between two windows (the gap before the
 * memory BAR, or register BARs). native before the GPU claim: the native window may begin inside the GPU window's
 * UM_GPU_HOST_MAX claim, and a native range must stay one window.
 */
static inline uint32_t
um_pa_mirror_win(uint64_t pa)
{
	return um_pa_is_ram(pa) ? 1 : (pa - um_dax_base < um_dax_size) ? 2 : (pa - um_slide_base < um_slide_size) ? 3 :
	       (pa - um_nat_base < um_nat_size) ? 4 :
	       (um_gpumem_size != 0 && pa - um_gpumem_base < um_gpumem_size + UM_GPU_HOST_MAX) ? 5 :
	       (pa - um_pcimem_base < um_pcimem_size) ? 6 : um_hf_is_pa(pa) ? 7 : 0;
}

static inline bool
um_pa_range_one_win(uint64_t pa, uint64_t size)
{
	const uint32_t w = um_pa_mirror_win(pa);
	return w != 0 && size != 0 && pa + size - 1 >= pa && um_pa_mirror_win(pa + size - 1) == w;
}

/*
 * The slot's memory BAR (um_pcislot.c). The kernel keeps two rules itself:
 *  - in every mode, whenever there is a window (um_pcimem_size != 0; with no slot this is a compare with 0): no
 *    execute right on a memory-BAR page, in any pmap. The leaf never gets X (enter), and protect only masks the
 *    leaf's rights, so no later protect adds it; um_desired_hw clips the host rights again, so neither a map nor a
 *    PROTECT the host gets ever asks for X. An execute fault there ends in a memory exception (um_pcimem_user_hit,
 *    um_trap.c), not a vm_fault loop.
 *  - in fast mode only (the host's UM_PCI_SLOT_IPMEM bit, um_pcimem_ip; the host cannot see a pa in an in-process
 *    protect): once the slot is gone (um_pcimem_gone), no new host page of it in a user pmap. The leaf is entered with
 *    no host rights and the fast fault does not map it, so the host is never asked (a refused map panics in
 *    um_q_send2). What is mapped already stays and reads zeros; the kernel's own view stays.
 */
extern bool um_pcimem_ip;
bool um_pcimem_gone(void);              /* um_pcislot.c: never blocks, callable under UM_LOCK */
static inline uint32_t
um_pcimem_clip(uint64_t pa, uint64_t len, uint32_t prot)
{
	if (__improbable(um_pcimem_size != 0) && pa < um_pcimem_base + um_pcimem_size && pa + len > um_pcimem_base) {
		prot &= ~(uint32_t)UMP_X;
	}
	return prot;
}

/* um_pa_is_mirrorable for a new host page in a user pmap */
static inline bool
um_pa_user_mirrorable(uint64_t pa)
{
	return um_pa_is_mirrorable(pa) && !(__improbable(um_pcimem_ip) && pa - um_pcimem_base < um_pcimem_size && um_pcimem_gone());
}

/*
 * The host rights a user leaf of pa gets, given the rights hw that um_desired_hw computed and whether a host page of it
 * already exists (had_host: same pa and old host rights != 0). A fast-mode memory-BAR page of a gone slot without a
 * host page gets none: no new host mapping, whether by enter or by protect. Kernel leaves are not asked.
 */
static inline uint32_t
um_pcimem_user_hw(uint64_t pa, bool had_host, uint32_t hw)
{
	return __improbable(um_pcimem_ip) && hw != 0 && !had_host && !um_pa_user_mirrorable(pa) ? 0 : hw;
}

static inline uint32_t
um_vmprot_to_ump(vm_prot_t prot)
{
	return ((prot & VM_PROT_READ) ? UMP_R : 0) | ((prot & VM_PROT_WRITE) ? UMP_W : 0) |
	       ((prot & VM_PROT_EXECUTE) ? UMP_X : 0);
}

static inline vm_prot_t
um_ump_to_vmprot(uint32_t p)
{
	return ((p & UMP_R) ? VM_PROT_READ : 0) | ((p & UMP_W) ? VM_PROT_WRITE : 0) |
	       ((p & UMP_X) ? VM_PROT_EXECUTE : 0);
}

/* ======================================================================================
 * page pools (radix tables, pv entries); refilled without the lock
 * ====================================================================================== */
#define UM_TPOOL_EARLY 256u               /* pages kept for radix tables before pmap_init */

static uint64_t           um_tfree_pa;    /* free table pages, linked through their first word */
static uint64_t           um_tkeep_pa;    /* boot-stolen free table pages the trim keeps (counted in um_tfree_n) */
static uint32_t           um_tkeep_n;
static uint32_t           um_tfree_n;
static uint32_t           um_pvfree_n;    /* free pv entries (in the slabs on um_pv_partial) */
static bool               um_vm_ready;    /* pmap_init done: refill with vm_page_grab */
static uint64_t           um_npv_pages;
unsigned int              inuse_ptepages_count = 0;   /* radix table pages (zalloc.c reports it) */

static void
um_tpool_push(uint64_t pa)
{
	um_pool_lock();
	*(uint64_t *)um_phystokv(pa) = um_tfree_pa;
	um_tfree_pa = pa;
	um_tfree_n++;
	um_pool_unlock();
}

/*
 * pv entries come from page slabs. Each pv page keeps its own free list and count in a header (the first
 * two entry slots); pages with free entries are on a doubly linked partial list. A page whose entries are all free
 * while the pool holds more than UM_PVPOOL_TRIM entries goes on um_pv_empty, and the refill thread gives it back to
 * the VM (as table pages above UM_TPOOL_TRIM), so the pools shrink after a peak instead of only growing.
 * Boot-arg um_pool_trim=0: keep everything (the old behaviour).
 */
struct umpv_slab {
	struct umpv_slab  *next, *prev;        /* partial list (um_pv_partial) or empty list (um_pv_empty, next only) */
	struct umpv_entry *free;               /* this page's free entries */
	uint32_t           nfree;
	uint32_t           pad;
};
_Static_assert(sizeof(struct umpv_slab) <= 2 * sizeof(struct umpv_entry), "slab header fits two pv slots");
#define UMPV_SLAB_FIRST 2u
#define UMPV_PER_SLAB   ((uint32_t)(PAGE_SIZE / sizeof(struct umpv_entry)) - UMPV_SLAB_FIRST)

static struct umpv_slab  *um_pv_partial;  /* pages with free entries; allocation takes the head */
static struct umpv_slab  *um_pv_ptail;
static struct umpv_slab  *um_pv_empty;    /* all-free pages waiting to go back to the VM */
static TUNABLE(bool, um_pool_trim, "um_pool_trim", true);
uint64_t um_pool_trim_st[2];             /* table pages, pv pages given back to the VM */

static inline struct umpv_slab *
umpv_slab_of(struct umpv_entry *e)
{
	return (struct umpv_slab *)((uintptr_t)e & ~(uintptr_t)PAGE_MASK);
}

/* under um_pool_lk */
static inline void
umpv_slab_unlink(struct umpv_slab *sl)
{
	if (sl->prev != NULL) {
		sl->prev->next = sl->next;
	} else {
		um_pv_partial = sl->next;
	}
	if (sl->next != NULL) {
		sl->next->prev = sl->prev;
	} else {
		um_pv_ptail = sl->prev;
	}
	sl->next = sl->prev = NULL;
}

/* under um_pool_lk: newly partial pages go to the tail, so allocation drains the older ones first */
static inline void
umpv_slab_append(struct umpv_slab *sl)
{
	sl->next = NULL;
	sl->prev = um_pv_ptail;
	if (um_pv_ptail != NULL) {
		um_pv_ptail->next = sl;
	} else {
		um_pv_partial = sl;
	}
	um_pv_ptail = sl;
}

static void
um_pvpool_carve(uint64_t pa)
{
	struct umpv_entry *e = (struct umpv_entry *)um_phystokv(pa);
	struct umpv_slab *sl = (struct umpv_slab *)(void *)e;

	sl->free = NULL;
	for (uint32_t i = UMPV_SLAB_FIRST; i < UMPV_SLAB_FIRST + UMPV_PER_SLAB; i++) {
		e[i].pmap = NULL;
		e[i].next = sl->free;
		sl->free = &e[i];
	}
	sl->nfree = UMPV_PER_SLAB;
	um_pool_lock();
	umpv_slab_append(sl);
	um_pvfree_n += UMPV_PER_SLAB;
	um_npv_pages++;
	um_pool_unlock();
}

static void *
um_tbl_alloc(void *ctx)
{
	(void)ctx;
	um_pool_lock();
	if (um_tfree_n == 0) {
		um_pool_unlock();
		return NULL;
	}
	uint64_t pa;
	void *p;
	if (um_tfree_pa != 0) {
		pa = um_tfree_pa;
		p = um_phystokv(pa);
		um_tfree_pa = *(uint64_t *)p;
	} else {
		pa = um_tkeep_pa;
		p = um_phystokv(pa);
		um_tkeep_pa = *(uint64_t *)p;
		um_tkeep_n--;
	}
	um_tfree_n--;
	um_pool_unlock();
	bzero(p, PAGE_SIZE);
	return p;
}

static void um_pool_kick(void);
#define UM_TPOOL_TRIM   256u              /* free table pages above this: give back down to 2 x UM_TPOOL_HIGH */

static void
um_tbl_free(void *ctx, void *table)
{
	(void)ctx;
	um_tpool_push(um_bi.phys_base + ((uintptr_t)table - (uintptr_t)um_bi.physmap));
	if (um_pool_trim && um_vm_ready && um_tfree_n - um_tkeep_n > UM_TPOOL_TRIM) {
		um_pool_kick();
	}
}

static const struct umpt_alloc um_tbl_allocator = { um_tbl_alloc, um_tbl_free, NULL };

static struct umpv_entry *
um_pv_alloc(void)
{
	struct umpv_entry *e = NULL;

	um_pool_lock();
	struct umpv_slab *sl = um_pv_partial;
	if (sl != NULL) {
		e = sl->free;
		sl->free = e->next;
		e->next = NULL;
		um_pvfree_n--;
		if (--sl->nfree == 0) {
			umpv_slab_unlink(sl);
		}
	}
	um_pool_unlock();
	return e;
}

#define UM_PVPOOL_TRIM  ((uint32_t)(32 * PAGE_SIZE / sizeof(struct umpv_entry)))

static void
um_pv_free(struct umpv_entry *e)
{
	struct umpv_slab *sl = umpv_slab_of(e);
	bool kick = false;

	e->pmap = NULL;
	um_pool_lock();
	e->next = sl->free;
	sl->free = e;
	um_pvfree_n++;
	if (++sl->nfree == 1) {
		umpv_slab_append(sl);
	}
	if (sl->nfree == UMPV_PER_SLAB && um_pool_trim && um_vm_ready && um_pvfree_n > UM_PVPOOL_TRIM) {
		umpv_slab_unlink(sl);
		um_pvfree_n -= UMPV_PER_SLAB;
		sl->next = um_pv_empty;
		um_pv_empty = sl;
		kick = true;
	}
	um_pool_unlock();
	if (kick) {
		um_pool_kick();
	}
}

/* called with the lock held, before pmap_init: take pages straight from the boot allocator */
static void
um_pool_steal_locked(uint32_t ntbl, uint32_t npv)
{
	ppnum_t pn;

	while (um_tfree_n < MAX(ntbl, UM_TPOOL_EARLY) && pmap_next_page_hi(&pn, FALSE)) {
		um_tpool_push(ptoa_64(pn));
		inuse_ptepages_count++;
	}
	while (um_pvfree_n < npv && pmap_next_page_hi(&pn, FALSE)) {
		um_pvpool_carve(ptoa_64(pn));
	}
}

/*
 * A logged-in GUI session at MEM=1G could stop for good: um_reserve runs at
 * the top of every pmap_enter, and callers may hold the page queues lock: vm_page_relocate (cpm_allocate, from the
 * kchunk spare thread) enters compressor pages with it held. When the pools were short, um_reserve grabbed a page
 * (vm_page_grab waits inside for a VM-privileged thread) and took the page queues lock to wire it: the kchunk thread
 * blocked on the lock it held, and the stack daemon (kmem_alloc -> pmap_enter -> um_reserve) queued behind it, so
 * threads waited for kernel stacks with every vCPU idle.
 * So:
 *   - the pools have watermarks; a VM-privileged refill thread (um_pool_refill_thread) keeps them at UM_*POOL_HIGH,
 *     woken when a caller sees them under UM_*POOL_LOW, so pmap_enter normally never allocates;
 *   - a caller that still finds them short grabs with VM_PAGE_GRAB_NOPAGEWAIT. It never takes a vm page lock it
 *     already owns (Q_LOCK_HELD when it holds the queues lock, no grab at all when it holds the free lock) and never
 *     waits for free pages while it holds either lock: it returns false (KERN_RESOURCE_SHORTAGE) instead;
 *   - machdep.um.pool: pool levels and refill / synchronous / lock-held / failed counts.
 */
#define UM_TPOOL_LOW    16u
#define UM_TPOOL_HIGH   64u
#define UM_PVPOOL_LOW   ((uint32_t)(4 * PAGE_SIZE / sizeof(struct umpv_entry)))
#define UM_PVPOOL_HIGH  ((uint32_t)(8 * PAGE_SIZE / sizeof(struct umpv_entry)))

uint64_t um_pool_st[4];         /* refill pages, synchronous grabs, grabs with the queues lock held, failures */
static uint32_t um_pool_kicked;
static thread_t um_pool_thread;

void um_pool_levels(uint32_t out[4]);
void
um_pool_levels(uint32_t out[4])
{
	out[0] = um_tfree_n;
	out[1] = um_pvfree_n;
	out[2] = inuse_ptepages_count;          /* pages ever given to the table pool (tables in use + free) */
	out[3] = (uint32_t)um_npv_pages;        /* pages carved into pv entries */
}

/* does the current thread own this (x86 arch) mutex? The owner field is cleared on unlock */
static inline bool
um_mtx_owned(lck_mtx_t *lck)
{
	return __atomic_load_n(&lck->lck_mtx_owner, __ATOMIC_RELAXED) == current_thread()->ctid;
}

static void
um_pool_kick(void)
{
	if (um_pool_thread != THREAD_NULL && !__atomic_exchange_n(&um_pool_kicked, 1, __ATOMIC_RELAXED)) {
		thread_wakeup((event_t)&um_pool_kicked);
	}
}

/* put a wired page into the table pool (tbl) or carve it into pv entries */
static void
um_pool_add(vm_page_t m, bool tbl, bool qheld)
{
	uint64_t pa = ptoa_64(VM_PAGE_GET_PHYS_PAGE(m));

	if (!qheld) {
		vm_page_lockspin_queues();
	}
	vm_page_wire(m, VM_KERN_MEMORY_PTE, TRUE);
	if (!qheld) {
		vm_page_unlock_queues();
	}
	UM_LOCK();
	if (tbl) {
		um_tpool_push(pa);
		inuse_ptepages_count++;
	} else {
		um_pvpool_carve(pa);
	}
	UM_UNLOCK();
}

/* the vm_page of a pool page, if the VM gave it (vm_page_grab + wire, no object): else NULL (boot-stolen page) */
static vm_page_t
um_pool_vmpage(uint64_t pa)
{
	if (vm_pages_count == 0) {
		return VM_PAGE_NULL;
	}
	uint64_t idx = atop_64(pa) - VM_PAGE_GET_PHYS_PAGE(vm_page_get(0));     /* x86: vm_pages is linear by pa */
	vm_page_t m = idx < vm_pages_count ? vm_page_get((uint32_t)idx) : VM_PAGE_NULL;
	if (m == VM_PAGE_NULL || VM_PAGE_GET_PHYS_PAGE(m) != atop_64(pa) || VM_PAGE_OBJECT(m) != VM_OBJECT_NULL ||
	    m->vmp_q_state != VM_PAGE_IS_WIRED) {
		return VM_PAGE_NULL;
	}
	return m;
}

/*
 * Give pool pages above the trim levels back to the VM (the refill thread, no locks held). Under memory pressure
 * (free pages below vm_page_free_target) table pages go down to UM_TPOOL_HIGH, else to 2 x UM_TPOOL_HIGH.
 * Returns true if it freed anything.
 */
static bool
um_pool_trim_some(void)
{
	bool did = false;
	uint32_t keep = vm_page_free_count < vm_page_free_target ? UM_TPOOL_HIGH : 2 * UM_TPOOL_HIGH;

	for (int i = 0; i < 64; i++) {
		uint64_t pa = 0;
		struct umpv_slab *sl = NULL;

		um_pool_lock();
		if (um_pv_empty != NULL) {
			sl = um_pv_empty;
			um_pv_empty = sl->next;
		} else if (um_tfree_pa != 0 && um_tfree_n > keep) {
			pa = um_tfree_pa;
			um_tfree_pa = *(uint64_t *)um_phystokv(pa);
			um_tfree_n--;
		}
		um_pool_unlock();
		if (sl != NULL) {
			pa = um_bi.phys_base + ((uintptr_t)sl - (uintptr_t)um_bi.physmap);
		} else if (pa == 0) {
			break;
		}
		vm_page_t m = um_pool_vmpage(pa);
		if (m == VM_PAGE_NULL) {
			/* boot-stolen: keep it (a table page on the keep list, which allocation also uses) */
			um_pool_lock();
			if (sl != NULL) {
				umpv_slab_append(sl);
				um_pvfree_n += sl->nfree;
			} else {
				*(uint64_t *)um_phystokv(pa) = um_tkeep_pa;
				um_tkeep_pa = pa;
				um_tkeep_n++;
				um_tfree_n++;
			}
			um_pool_unlock();
			continue;
		}
		if (sl != NULL) {
			um_npv_pages--;
			um_pool_trim_st[1]++;
		} else {
			inuse_ptepages_count--;
			um_pool_trim_st[0]++;
		}
		VM_PAGE_FREE(m);
		did = true;
	}
	return did;
}

static void __attribute__((noreturn))
um_pool_refill_thread(void *arg __unused, wait_result_t wr __unused)
{
	current_thread()->options |= TH_OPT_VMPRIV;     /* like the pageout threads: may use the reserved pages */
	for (;;) {
		bool tbl, pv;

		if (um_pool_trim && um_pool_trim_some()) {
			continue;
		}

		UM_LOCK();
		tbl = um_tfree_n < UM_TPOOL_HIGH;
		pv = um_pvfree_n < UM_PVPOOL_HIGH;
		UM_UNLOCK();
		if (tbl || pv) {
			vm_page_t m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
			if (m == VM_PAGE_NULL) {
				VM_PAGE_WAIT();
				continue;
			}
			um_pool_add(m, tbl, false);
			um_pool_st[0]++;
			continue;
		}
		assert_wait((event_t)&um_pool_kicked, THREAD_UNINT);
		__atomic_store_n(&um_pool_kicked, 0, __ATOMIC_RELAXED);
		UM_LOCK();
		tbl = um_tfree_n < UM_TPOOL_LOW || um_pvfree_n < UM_PVPOOL_LOW ||
		    (um_pool_trim && (um_pv_empty != NULL || um_tfree_n - um_tkeep_n > UM_TPOOL_TRIM));
		UM_UNLOCK();
		if (tbl) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
um_pool_thread_init(void)
{
	thread_t thread;

	if (kernel_thread_start_priority(um_pool_refill_thread, NULL, BASEPRI_VM, &thread) != KERN_SUCCESS) {
		panic("xnu-um pmap: pool refill thread create failed");
	}
	thread_set_thread_name(thread, "VM_um_pmap_pool");
	um_pool_thread = thread;
	thread_deallocate(thread);
	um_pool_kick();
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, um_pool_thread_init);

/*
 * Make sure the pools hold at least ntbl table pages and npv pv entries. Must be called WITHOUT the pmap lock.
 * Returns false if memory is short and !canwait or the caller holds a vm page lock (or before pmap_init when the
 * boot allocator is empty).
 */
static bool
um_reserve(uint32_t ntbl, uint32_t npv, bool canwait)
{
	for (;;) {
		bool ok, low, need_tbl;

		/*
		 * Once the VM runs, the levels are read without the lock (this check was a large share of all
		 * acquisitions). They are only advisory anyway: the lock is dropped before the caller uses the pools.
		 */
		if (__probable(um_vm_ready)) {
			uint32_t t = __atomic_load_n(&um_tfree_n, __ATOMIC_RELAXED), v = __atomic_load_n(&um_pvfree_n, __ATOMIC_RELAXED);
			ok = t >= ntbl && v >= npv;
			need_tbl = t < ntbl;
			low = t < UM_TPOOL_LOW || v < UM_PVPOOL_LOW;
		} else {
			UM_LOCK();
			um_pool_steal_locked(ntbl, npv);
			ok = um_tfree_n >= ntbl && um_pvfree_n >= npv;
			need_tbl = um_tfree_n < ntbl;
			low = um_tfree_n < UM_TPOOL_LOW || um_pvfree_n < UM_PVPOOL_LOW;
			UM_UNLOCK();
		}
		if (low && um_vm_ready) {
			um_pool_kick();
		}
		if (ok) {
			return true;
		}
		if (!um_vm_ready) {
			return false;
		}

		bool qheld = um_mtx_owned(&vm_page_queue_lock), fheld = um_mtx_owned(&vm_page_queue_free_lock);
		vm_page_t m = VM_PAGE_NULL;
		if (!fheld) {
			m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT | (qheld ? VM_PAGE_GRAB_Q_LOCK_HELD : 0));
		}
		if (m == VM_PAGE_NULL) {
			if (!canwait || qheld || fheld) {
				um_pool_st[3]++;
				return false;
			}
			VM_PAGE_WAIT();
			continue;
		}
		um_pool_add(m, need_tbl, qheld);
		um_pool_st[qheld ? 2 : 1]++;
	}
}

/* ======================================================================================
 * host mirror
 * ====================================================================================== */
uint64_t um_stat_as_batch_calls, um_stat_as_batch_ops;     /* machdep.um.stats (um_sysctl.c) */

int um_dax_diag(uint64_t pa, char *buf, size_t sz);     /* um_dax.c */
bool um_pa_is_dax(uint64_t pa);                         /* um_dax.c */

/*
 * For um_dax.c um_dax_pv_release: retire a DAX pv chunk. The emptiness check and the pvdir clear run under the
 * exclusive lock, so no enter (shared or exclusive; both look the heads up under the lock) can insert into heads
 * that are about to be freed. 0 = cleared (the caller frees h), 1 = a mapping is still in it (*busy_i).
 */
int um_pmap_dax_chunk_retire(struct umpv_dchunk **slot, struct umpv_dchunk *d, uint32_t *busy_i);
int
um_pmap_dax_chunk_retire(struct umpv_dchunk **slot, struct umpv_dchunk *d, uint32_t *busy_i)
{
	int busy = 0;

	UM_LOCK();
	for (uint32_t k = 0; k < UMPV_DCHUNK_SUBS && !busy; k++) {
		struct umpv_head *h = d->sub[k];
		for (uint32_t i = 0; h != NULL && i < UMPV_DSUB; i++) {
			if (h[i].first != NULL) {
				*busy_i = k * UMPV_DSUB + i;
				busy = 1;
				break;
			}
		}
	}
	if (!busy) {
		os_atomic_store(slot, (struct umpv_dchunk *)NULL, release);
	}
	UM_UNLOCK();
	return busy;
}

/* a window page entered with no pv heads (see um_dax.c um_dax_relscan); last one in um_dax_nohead_last */
uint64_t um_dax_st_nohead;
extern uint64_t um_daxrel_st;           /* DAX releases settled under the lock (below) */
uint64_t um_dax_nohead_last[2];

static inline void
um_dax_nohead_note(uint64_t pa, uint64_t va)
{
	if (__improbable(um_pa_is_dax(pa))) {
		__atomic_fetch_add(&um_dax_st_nohead, 1, __ATOMIC_RELAXED);
		um_dax_nohead_last[0] = pa;
		um_dax_nohead_last[1] = va;
	}
}

static void
um_q_send(struct um_pmap_ext *x, const struct umq *q)
{
	int64_t r = um_ops->as_batch(x->as, (const struct um_as_op *)(const void *)q->ops, q->n);

	if (__improbable(r < 0)) {
		/*
		 * hostops: the host applies every valid op and returns the first error, so any
		 * error means this layer sent a bad op (or a stale handle: EINVAL). That is a kernel bug:
		 * dump the batch and panic instead of letting the host AS drift from the pmap.
		 */
		const struct um_as_op *op = (const struct um_as_op *)(const void *)q->ops;
		static char dump[1024];
		int len = 0;

		/* no printf: UM_LOCK holds interrupts off, and console I/O there panics on its own */
		for (uint64_t i = 0; i < q->n && i < 6 && len < (int)sizeof(dump) - 80; i++) {
			len += snprintf(dump + len, sizeof(dump) - (size_t)len,
			    " op[%llu] %u va 0x%llx pa 0x%llx size 0x%llx prot 0x%x;", (unsigned long long)i,
			    op[i].op, (unsigned long long)op[i].va, (unsigned long long)op[i].pa,
			    (unsigned long long)op[i].size, op[i].prot);
			if (op[i].pa != 0 && len < (int)sizeof(dump) - 120) {
				len += um_dax_diag(op[i].pa, dump + len, sizeof(dump) - (size_t)len);
			}
		}
		{       /* the host's abort line keeps 600 bytes: the full dump first */
			static const char m[] = "\nxnu-um pmap: failed as_batch:";
			um_ops->console_write(m, sizeof(m) - 1);
			um_ops->console_write(dump, (uint64_t)strlen(dump));
			um_ops->console_write("\n", 1);
		}
		panic("xnu-um pmap: as_batch(%llu ops) on as %llu failed: %lld%s:%s",
		    (unsigned long long)q->n, (unsigned long long)x->as, (long long)r,
		    r == -UM_ENOMEM ? " (host VMA limit, vm.max_map_count)" : "", dump);
	}
}

/*
 * Send x's queue to the host and wait for the answer, under the lock. Sending after the lock is dropped was faster and
 * lost writes: a page-wide operation finished while another vCPU's UNMAP was still on its way, so guest threads kept
 * writing to a page that was already cleaned or freed (removed; it was boot-arg um_flush_defer).
 */
static void
um_q_flush_locked(struct um_pmap_ext *x)
{
	if (x->q.n == 0) {
		return;
	}
	if (x->as_valid) {
		/* atomics: um_q_flush_locked also runs under UM_LOCK_SH */
		__atomic_fetch_add(&um_stat_as_batch_calls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&um_stat_as_batch_ops, x->q.n, __ATOMIC_RELAXED);
		um_lkw_set(UM_LKW_AS_SEND_LOCKED, x->as);
		um_q_send(x, &x->q);
		um_lkw_clr();
	}
	umq_reset(&x->q);
	if (__improbable(um_ensh_on)) {
		__atomic_fetch_add(&x->qdone, 1, __ATOMIC_SEQ_CST);
	}
}

/*
 * For the DAX release scan: every pmap lock hold that began before this call has ended, and with it its host sends.
 * um_dax_relscan reads the pv lists without the lock: a holder can have removed an entry and not yet told the host.
 */
void
um_pmap_settle_sync(void)
{
	if (__atomic_load_n(&um_pmap_rw, __ATOMIC_RELAXED) != 0) {
		os_atomic_inc(&um_daxrel_st, relaxed);
	}
	UM_LOCK();
	UM_UNLOCK();
}

uint64_t um_q_mapdrop;                  /* unsent maps dropped by a later unmap (um_pmap_x86.h umq_push) */

/*
 * Original library pages: programs that must see the original system library text (self-checks, code hooking) run without the host's
 * syscall rewrite: boot-arg um_sysrw_skip=name[,name...] (process names). The faulting process is the pmap's own for
 * every user page fault, so the name is looked up once per pmap, at its first executable shared-region map.
 */
static TUNABLE_STR(um_sysrw_skip, 128, "um_sysrw_skip", "");
extern bool um_sysrw_on;      /* um_trap.c, boot-arg um_sysrw */

static bool
um_sysrw_orig(struct um_pmap_ext *x)
{
	if (x->rw_skip == 0) {
		struct proc *p = current_proc();
		const char *n = p != NULL ? proc_best_name(p) : "";
		size_t l = strlen(n);
		if (um_ext(vm_map_pmap(current_map())) != x) {
			return false;           /* someone else maps for it: decide at its own fault */
		}
		x->rw_skip = 1;
		for (const char *s = um_sysrw_skip; l != 0 && *s != 0;) {
			const char *e = s;
			while (*e != 0 && *e != ',') {
				e++;
			}
			if ((size_t)(e - s) == l && strncmp(s, n, l) == 0) {
				x->rw_skip = 2;
				break;
			}
			s = *e != 0 ? e + 1 : e;
		}
	}
	return x->rw_skip == 2;
}

static void
um_q_push_locked(struct um_pmap_ext *x, uint32_t op, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	uint32_t d0 = x->q.mapdrop;

	if (!x->as_valid) {
		return;                 /* replayed from the radix table when the AS is created */
	}
	if (__improbable(um_sysrw_skip[0] != 0) && um_sysrw_on && (op & UMQ_OP_MASK) == UMQ_OP_MAP && (prot & UM_PROT_EXEC) != 0 &&
	    va >= SHARED_REGION_BASE && um_sysrw_orig(x)) {
		op |= UMQ_OP_ORIG;
	}
	if (umq_push(&x->q, op, va, pa, size, prot)) {
		um_q_flush_locked(x);
	}
	if (__improbable(x->q.mapdrop != d0)) {
		__atomic_fetch_add(&um_q_mapdrop, x->q.mapdrop - d0, __ATOMIC_RELAXED);
	}
}

/*
 * Downgrade sync point. The host AS is only observed while one of the pmap's threads is inside
 * uthread_run (copyio and the kernel read the radix table, not the host AS), and every run is preceded
 * by um_pmap_user_enter(), which counts the vCPU in x->nrun and flushes x's queue under the lock. So
 * a downgrade must reach the host before returning only if some vCPU runs x right now; otherwise it
 * stays queued and goes with the next as_batch (e.g. fork's write-protection of the whole parent map
 * becomes one batch at the parent's return to user instead of one per map entry).
 */
static TUNABLE(bool, um_pmap_defer, "um_pmap_defer", true);   /* 0: flush every downgrade (A/B measurement) */

/* DAX releases whose scan ended with the pmap lock held */
uint64_t um_daxrel_st;

static void
um_q_sync_locked(struct um_pmap_ext *x)
{
	/*
	 * um_pmap_user_enter() counts itself in nrun without the lock and then looks at q.n. The op this
	 * caller just queued and enter's nrun store are ordered by full fences on both sides (store, fence, load): either
	 * enter sees the op and flushes, or this sees nrun != 0 and flushes.
	 */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&x->nrun, __ATOMIC_RELAXED) != 0 || !um_pmap_defer) {
		um_q_flush_locked(x);
	}
}

/*
 * Lazy nested mirroring (default; boot-arg um_nest_lazy=0 restores eager mirroring for A/B runs).
 * A subord (shared region) page reaches a grand's host AS only when that grand faults on it
 * (um_pmap_fast_fault, um_pmap_nested_fault_done), so a stub holds host VMAs only for the shared pages
 * its own task touched. Eager mirroring pushed every resident shared region page into every stub: each
 * non-contiguous page is one host VMA, so every stub carried the system-wide shared working set and a long
 * run hit vm.max_map_count (65530), with the host kernel memory of all those VMAs charged
 * to the container. Any reduction of a subord page (unmap, pa change, protection downgrade) unmaps it from
 * every grand, so a grand never holds more than the subord entry allows; a grand that holds less (or
 * nothing) faults and gets the page again. Pure upgrades and new mappings are not sent to grands.
 */
static TUNABLE(bool, um_nest_lazy, "um_nest_lazy", true);
/*
 * lazy mode: pages per aligned fault-around block for a grand's nested fault (power of two, 1 = off, max 512).
 * 64: posix_spawn and fork are faster than with 16 (about half the fast faults per spawn, fewer stub VMAs).
 * 512 (one 2 MiB nest piece) is not the default: it saves some CPU in a saturated guest, but on the desktop Safari's
 * first launch was slower, cause not found.
 */
static TUNABLE(uint32_t, um_nest_around, "um_nest_around", 64);
extern uint32_t um_nest_around_pages;
uint32_t um_nest_around_pages;          /* machdep.um.nest_around */

static void
um_nest_around_init(void)
{
	uint32_t n = um_nest_around;

	if (n > 512) {
		n = 512;
	}
	um_nest_around_pages = n <= 1 ? 1 : 1u << (31 - __builtin_clz(n));
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, um_nest_around_init);
uint64_t um_stat_nest_lazy_maps;        /* pages mapped into a grand on its own fault (machdep.um.stats) */

/*
 * Additive ops (hostops.h UM_AS_OP_ADDITIVE): with UM_BOOTEXT_AS_ADDITIVE the host may apply an op that tears nothing down
 * after as_batch returns, before the next resume or as op in that AS. Set on a user map where this AS had no host
 * mapping of the page, and on a same-page protection widening (um_user_host_update_locked); never on an unmap, a pa
 * change or a downgrade, nor on ops for grands. A sibling already in user mode may fault on the page before the host
 * applies it: um_add_spurious resumes that fault without an op. boot-arg um_as_additive=0: never set.
 */
static TUNABLE(bool, um_as_additive, "um_as_additive", true);
static uint32_t um_as_add;              /* UMQ_OP_ADDITIVE when the host takes it, else 0 */
uint64_t um_add_st[3];                  /* [0] additive ops queued [1] faults resumed as spurious [2] repeats re-sent */
_Static_assert(UMQ_OP_ADDITIVE == UM_AS_OP_ADDITIVE && UMQ_OP_ORIG == 0x200u && UMQ_OP_COPY == UM_AS_OP_COPY && UMQ_OP_MASK == UM_AS_OP_MASK, "umq op flags == hostops");

static void
um_as_additive_init(void)
{
	bool host = UM_BEXT_HAS(flags) && (um_bext->flags & UM_BOOTEXT_AS_ADDITIVE) != 0;

	um_as_add = host && um_as_additive ? UMQ_OP_ADDITIVE : 0;
	printf("xnu-um pmap: additive as ops %s\n", um_as_add ? "on" : !host ? "off (host has no UM_BOOTEXT_AS_ADDITIVE)" :
	    "off (um_as_additive=0)");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_as_additive_init);

/*
 * A fast fault on a page of x whose table entry already grants the access with the host rights it has (the mirror
 * looks behind). With additive ops that is most likely a sibling that ran ahead of a queued map or widening: resume
 * once without an op (the host applies the chain before this thread runs again). The same thread faulting at the
 * same va again means the mirror really is behind: the caller re-sends, as without additive ops. That is usual after
 * the host gave mappings back (vm.max_map_count), and then for many threads at once: the mark belongs to the thread
 * (let, in its struct um_uthr). With one mark for the pmap they overwrite each other's and fault for ever.
 */
static inline bool
um_add_spurious(uint64_t *let, uint64_t va)
{
	if (um_as_add == 0 || let == NULL) {
		return false;
	}
	if (*let == (va | 1)) {         /* 0: no mark */
		*let = 0;
		__atomic_fetch_add(&um_add_st[2], 1, __ATOMIC_RELAXED);
		return false;
	}
	*let = va | 1;
	__atomic_fetch_add(&um_add_st[1], 1, __ATOMIC_RELAXED);
	return true;
}

/*
 * queue one host op for the mapping (x, va) on x's own AS, and gop (0: nothing; lazy mode only) on every
 * grand x is nested in
 */
static void
um_host_op2_locked(struct um_pmap_ext *x, uint32_t op, uint64_t va, uint64_t pa, uint32_t prot, uint32_t gop)
{
	um_q_push_locked(x, op, va, pa, PAGE_SIZE, prot);
	if (!um_nest_lazy) {
		gop = op & UMQ_OP_MASK;         /* a grand's own state is not known here: never additive */
	}
	if (gop == 0) {
		return;
	}
	for (struct um_grand_link *l = x->grands; l != NULL; l = l->next) {
		struct um_pmap_ext *g = l->grand;
		int i = umnest_find(g->nest, g->nnest, va);
		if (i >= 0 && g->nest[i].subord == x) {
			um_q_push_locked(g, gop, va, pa, PAGE_SIZE, prot);
		}
	}
}

/* an unmap reaches every grand */
static void
um_host_op_locked(struct um_pmap_ext *x, uint32_t op, uint64_t va, uint64_t pa, uint32_t prot)
{
	assert(op == UMQ_OP_UNMAP);
	um_host_op2_locked(x, op, va, pa, prot, UMQ_OP_UNMAP);
}

static void
um_flush_tree_locked(struct um_pmap_ext *x)
{
	um_q_sync_locked(x);
	for (struct um_grand_link *l = x->grands; l != NULL; l = l->next) {
		um_q_sync_locked(l->grand);
	}
}

/* user mapping host-protection change old_hw -> new_hw (same pa unless pa_changed) */
static void
um_user_host_update_locked(struct um_pmap_ext *x, uint64_t va, uint64_t pa, uint32_t old_hw, uint32_t new_hw,
    bool pa_changed)
{
	if (new_hw == 0) {
		if (old_hw != 0) {
			um_host_op_locked(x, UMQ_OP_UNMAP, va, 0, 0);
		}
	} else if (old_hw == 0 || pa_changed) {
		/* old_hw == 0: no grand holds the page (lazy mode); a pa change must drop the old page from them */
		uint32_t add = pa_changed ? 0 : um_as_add;     /* additive: no host mapping of the page in this AS */
		if (add != 0) {
			__atomic_fetch_add(&um_add_st[0], 1, __ATOMIC_RELAXED);
		}
		um_host_op2_locked(x, UMQ_OP_MAP | add, va, pa, new_hw, pa_changed ? UMQ_OP_UNMAP : 0);
	} else if (old_hw != new_hw) {
		/* a grand may not hold the page at all, and a host mprotect of a hole fails: unmap instead */
		bool widen = (old_hw & ~new_hw) == 0;
		uint32_t add = widen ? um_as_add : 0;           /* additive: same page, rights only grow */
		if (add != 0) {
			__atomic_fetch_add(&um_add_st[0], 1, __ATOMIC_RELAXED);
		}
		um_host_op2_locked(x, UMQ_OP_PROTECT | UMQ_OP_COPY | add, va, 0, new_hw, widen ? 0 : UMQ_OP_UNMAP);
	}
}

/* kernel mapping: immediate (current_proc / proc_best_name: vm_protos.h) */

/* boot-arg um_pmap_watch=<kernel va> (diagnostics): log a backtrace for each host mapping that covers it */
static TUNABLE(uint64_t, um_pmap_watch, "um_pmap_watch", 0);

static void
um_kernel_host_map(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (__improbable(um_pmap_watch != 0 && um_pmap_watch - va < size)) {
		uintptr_t bt[10] = { };
		unsigned int n = backtrace(bt, 10, NULL, NULL);
		printf("xnu-um pmap watch: map va 0x%llx pa 0x%llx size 0x%llx prot %u bt %lx %lx %lx %lx %lx %lx %lx %lx %lx"
		    " %lx (%u)\n", va, pa, size, prot, bt[0], bt[1], bt[2], bt[3], bt[4], bt[5], bt[6], bt[7], bt[8], bt[9], n);
	}
	um_lkw_set(UM_LKW_KMEM_OP, va);
	int64_t r = um_ops->kmem_map_phys((void *)(uintptr_t)va, pa, size, prot);
	um_lkw_clr();
	if (r < 0) {
		/* ENOMEM is the host's vm.max_map_count in the kernel process: say who was allocating */
		uintptr_t bt[12] = { };
		unsigned int n = backtrace(bt, 12, NULL, NULL);
		struct proc *p = current_proc();
		panic("xnu-um pmap: kmem_map_phys(va 0x%llx, pa 0x%llx, size 0x%llx, prot %u) failed: %lld (proc %s; bt"
		    " %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx, %u)", va, pa, size, prot, (long long)r,
		    p ? proc_best_name(p) : "?", bt[0], bt[1], bt[2], bt[3], bt[4], bt[5], bt[6], bt[7], bt[8], bt[9],
		    bt[10], bt[11], n);
	}
}

/*
 * A kernel page of a heap file range (um_heapf.h): the host only makes the pages exist in the file, as one map op would
 * under the pmap lock. Here, before the lock, it may wait: a host short of memory at that moment (Darwin ENOMEM or
 * ENOSPC from its fallocate) gives KERN_RESOURCE_SHORTAGE without wait, and kernel_memory_populate then asks again with
 * wait, which waits here until the host has the memory. Any other failure is a bug, as for um_kernel_host_map.
 */
static kern_return_t
um_hf_fill(unsigned hf, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot, bool wait)
{
	if (um_hf_at(va + size - PAGE_SIZE) != hf || pa != um_hf_va_pa(hf, va)) {
		um_hf_bad("kernel enter", va, pa);
	}
	for (uint64_t n = 0;; n++) {
		um_lkw_set(UM_LKW_KMEM_OP, va);
		int64_t r = um_ops->kmem_map_phys((void *)(uintptr_t)va, pa, size, prot);
		um_lkw_clr();
		if (r == 0) {
			if (n != 0) {
				printf("xnu-um heap file: host memory for 0x%llx there after %llu waits\n", va, n);
			}
			return KERN_SUCCESS;
		}
		if (r != -12 && r != -28) {             /* Darwin ENOMEM, ENOSPC */
			panic("xnu-um pmap: heap file fill (va 0x%llx, pa 0x%llx, size 0x%llx, prot %u) failed: %lld", va, pa, size,
			    prot, (long long)r);
		}
		os_atomic_inc(&um_hf_st[4], relaxed);
		if (!wait) {
			return KERN_RESOURCE_SHORTAGE;
		}
		if (n % 1000 == 0) {                    /* every 10 s */
			printf("xnu-um heap file: the host has no memory for 0x%llx + 0x%llx (%lld), waiting\n", va, size, (long long)r);
		}
		os_atomic_inc(&um_hf_st[5], relaxed);
		delay(10 * 1000);                       /* 10 ms; pmap_enter_options may block when wait is set (um_reserve) */
	}
}

static void
um_kernel_host_unmap(uint64_t va, uint64_t size)
{
	um_lkw_set(UM_LKW_KMEM_OP, va);
	int64_t r = um_ops->kmem_unmap((void *)(uintptr_t)va, size);
	um_lkw_clr();
	if (r < 0) {
		panic("xnu-um pmap: kmem_unmap(va 0x%llx, size 0x%llx) failed: %lld", va, size, (long long)r);
	}
}

static void
um_kernel_host_protect(uint64_t va, uint64_t size, uint32_t prot)
{
	um_lkw_set(UM_LKW_KMEM_OP, va);
	int64_t r = um_ops->kmem_protect((void *)(uintptr_t)va, size, prot);
	um_lkw_clr();
	if (r < 0) {
		panic("xnu-um pmap: kmem_protect(va 0x%llx, size 0x%llx, prot %u) failed: %lld",
		    va, size, prot, (long long)r);
	}
}

/*
 * Lazy kernel chunks (hostops v6 extension: kmem_map_lazy, kmem_pte_install, kmem_pte_zap; all three or
 * none). The first page entered in an aligned um_klazy-KiB chunk of kernel heap / kext basement VA, when no other
 * page of the chunk is mapped, maps the whole chunk with one kmem_map_lazy at base = pa - offset: one host VMA in
 * which no page is present. A page whose pa matches the base is then made present with kmem_pte_install and
 * absent again with kmem_pte_zap; any other pa ("foreign") gets its own kmem_map_phys as before, and goes back
 * to the lazy range when removed. The kernel slot says which state the host has (UMPT_LAZY, um_pmap_core.h):
 *   VALID|LAZY: present in a lazy range; VALID: own mapping; LAZY: absent in a lazy range at pa; 0: hole.
 * Invariant: a page is accessible on the host only while its slot is VALID, exactly as with holes, so zone
 * guards and freed pages still fault. Absent pages never cost a host VMA; that is the whole point.
 * boot-arg um_klazy=<KiB> (power of two, 16..2048, default 64; 0 = off: the kmem_map_phys path of before).
 */
static uint64_t um_kheap_base, um_kheap_size;           /* defined with pmap_bootstrap below */
static uint64_t um_kbasement_base, um_kbasement_size;
static uint64_t um_klazy_size;          /* bytes; 0 = off (no host ops or um_klazy=0) */
uint64_t um_klz_st[9];                  /* chunks, installs, zaps, relazy, foreign, refault, fail, reprot, holes */
enum { UM_KLZ_CHUNKS, UM_KLZ_INSTALL, UM_KLZ_ZAP, UM_KLZ_RELAZY, UM_KLZ_FOREIGN, UM_KLZ_REFAULT, UM_KLZ_FAIL,
       UM_KLZ_REPROT, UM_KLZ_HOLES };

static uint32_t um_khist_on;           /* boot-arg um_khist=1 (diagnostics): kernel pmap transition ring */
/* boot-arg um_klazy_log=N / sysctl machdep.um.klazy_log (diagnostics, writable): log the next N
 * foreign enters, with the slot's old entry and a backtrace */
uint32_t um_klazy_log;

static void
um_klazy_init(void)
{
	uint32_t kb = 64;

	(void)PE_parse_boot_argn("um_klazy", &kb, sizeof(kb));
	(void)PE_parse_boot_argn("um_klazy_log", &um_klazy_log, sizeof(um_klazy_log));
	(void)PE_parse_boot_argn("um_khist", &um_khist_on, sizeof(um_khist_on));
	if (um_ops->kmem_map_lazy == NULL || um_ops->kmem_pte_install == NULL || um_ops->kmem_pte_zap == NULL ||
	    kb < 16 || kb > 2048 || (kb & (kb - 1)) != 0) {
		return;
	}
	um_klazy_size = (uint64_t)kb << 10;
	kprintf("xnu-um pmap: lazy kernel chunks %u KiB\n", kb);
}

/*
 * kmem_map_lazy without a window: the host maps the memfd range and only then registers it with userfaultfd, so for a
 * moment it is a plain shared mapping in which any access silently faults the page at pa in (no SIGBUS, no kfault).
 * Pageable kernel memory is touched concurrently with its removal (copyio re-touches a page that pageout is
 * disconnecting, vm_fault brings it back), so a re-touch could land in that window and leave a host PTE for pa where
 * the kernel slot says absent: later writes went to that page and not to the kernel's page (msgstress OOL data
 * corruption with copyio through a bounce buffer: re-touches that took no kernel fault). Map PROT_NONE
 * first (an access faults to kfault, which waits for the pmap lock), then set the protection.
 */
static int64_t
um_klazy_map(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	um_lkw_set(UM_LKW_KMEM_OP, va);
	int64_t r = um_ops->kmem_map_lazy((void *)(uintptr_t)va, pa, size, 0);
	um_lkw_clr();

	if (r >= 0 && (prot & UMP_RWX) != 0) {
		um_kernel_host_protect(va, size, prot);
	}
	return r;
}

/* chunk at c entirely inside the heap reservation or the kext basement */
static inline bool
um_klazy_va_ok(uint64_t c)
{
	return (c - um_kheap_base < um_kheap_size && um_kheap_size - (c - um_kheap_base) >= um_klazy_size) ||
	       (c - um_kbasement_base < um_kbasement_size &&
	       um_kbasement_size - (c - um_kbasement_base) >= um_klazy_size);
}

/* pa run [b, b + chunk) entirely inside RAM (not the DAX window, not device memory) */
static inline bool
um_klazy_pa_ok(uint64_t b)
{
	return b >= um_bi.phys_base && b - um_bi.phys_base < um_bi.phys_size &&
	       um_bi.phys_size - (b - um_bi.phys_base) >= um_klazy_size;
}

static inline umpt_entry_t
um_klazy_marker(uint64_t pa, uint32_t hostprot)
{
	return (pa & UMPT_PA_MASK) | UMPT_LAZY | ((umpt_entry_t)(hostprot & UMP_RWX) << UMPT_HW_SHIFT);
}

/* VA-contiguous run of lazy pages waiting for one kmem_pte_install */
struct um_klz_run {
	uint64_t va, end;
};

static void
um_klazy_install_flush(struct um_klz_run *r)
{
	if (r->end > r->va) {
		int64_t n = um_ops->kmem_pte_install((void *)(uintptr_t)r->va, r->end - r->va);
		if (n < 0) {
			panic("xnu-um pmap: kmem_pte_install(va 0x%llx, size 0x%llx) failed: %lld", r->va,
			    r->end - r->va, (long long)n);
		}
		um_klz_st[UM_KLZ_INSTALL] += atop_64(r->end - r->va);
	}
	r->va = r->end = 0;
}

/*
 * Enter of a mirrorable kernel page; *slot already holds the new VALID entry (hw = prot). Returns false when the
 * page is not lazy-eligible: the caller then maps it with kmem_map_phys. On true the page is (or, after the run
 * is flushed, will be) present in a lazy range and *slot has UMPT_LAZY.
 */
static bool
um_klazy_enter_locked(uint64_t va, uint64_t pa, uint32_t prot, umpt_entry_t old, umpt_entry_t *slot,
    struct um_klz_run *run)
{
	uint32_t hostprot;

	if ((old & UMPT_LAZY) && umpt_pa(old) == pa) {
		hostprot = umpt_hwprot(old);    /* VALID: current protection; marker: protection of the host range */
	} else {
		uint64_t c = va & ~(um_klazy_size - 1), b = pa - (va - c);
		uint32_t n = (uint32_t)atop_64(um_klazy_size), self = (uint32_t)atop_64(va - c);
		umpt_entry_t *cs = slot - self;

		if (!um_klazy_va_ok(c) || !um_klazy_pa_ok(b)) {
			return false;
		}
		for (uint32_t i = 0; i < n; i++) {
			if (i != self && (cs[i] & UMPT_VALID)) {
				um_klz_st[UM_KLZ_FOREIGN]++;
				if (__improbable(um_klazy_log != 0)) {
					um_klazy_log--;
					uintptr_t bt[10] = { };
					unsigned int nb = backtrace(bt, 10, NULL, NULL);
					kprintf("xnu-um pmap klazy: foreign va 0x%llx pa 0x%llx (chunk base pa 0x%llx) old 0x%llx bt %lx %lx %lx %lx "
					    "%lx %lx %lx %lx %lx %lx (%u)\n", va, pa, umpt_pa(cs[i]) - ptoa_64(i) + (va - c), (unsigned long long)old, bt[0], bt[1],
					    bt[2], bt[3], bt[4], bt[5], bt[6], bt[7], bt[8], bt[9], nb);
				}
				return false;   /* the chunk has live pages at another base */
			}
		}
		int64_t r = um_klazy_map(c, b, um_klazy_size, prot);
		if (r < 0) {
			if (r == -45 && um_klz_st[UM_KLZ_CHUNKS] == 0) {
				um_klazy_size = 0;      /* Darwin ENOTSUP: host without userfaultfd; nothing lazy exists */
				kprintf("xnu-um pmap: kmem_map_lazy unavailable on this host; kernel pages use kmem_map_phys\n");
			}
			um_klz_st[UM_KLZ_FAIL]++;
			return false;
		}
		for (uint32_t i = 0; i < n; i++) {
			if (i != self) {
				cs[i] = um_klazy_marker(b + ptoa_64(i), prot);
			}
		}
		um_klz_st[UM_KLZ_CHUNKS]++;
		hostprot = prot;
	}
	*slot |= UMPT_LAZY;
	if (hostprot != prot) {
		struct um_klz_run one = { va, va + PAGE_SIZE };
		um_klazy_install_flush(run);
		um_klazy_install_flush(&one);
		um_kernel_host_protect(va, PAGE_SIZE, prot);
		um_klz_st[UM_KLZ_REPROT]++;
	} else if (run->end == va) {
		run->end += PAGE_SIZE;
	} else {
		um_klazy_install_flush(run);
		run->va = va;
		run->end = va + PAGE_SIZE;
	}
	return true;
}

/*
 * Removal of a foreign kernel page (own kmem_map_phys) in a chunk that is otherwise lazy: put the page back into
 * the lazy range (absent) so the VMA can merge again. Returns the marker for *slot, or 0 (caller unmaps: hole).
 */
static umpt_entry_t
um_klazy_relazy_locked(uint64_t va, umpt_entry_t *slot)
{
	uint64_t c = va & ~(um_klazy_size - 1);
	uint32_t n = (uint32_t)atop_64(um_klazy_size), self = (uint32_t)atop_64(va - c);
	umpt_entry_t *cs = slot - self;

	if (!um_klazy_va_ok(c)) {
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (i != self && (cs[i] & UMPT_LAZY)) {
			uint64_t pa = umpt_pa(cs[i]) - ptoa_64(i) + ptoa_64(self);
			uint32_t hp = umpt_hwprot(cs[i]);
			if (um_klazy_map(va, pa, PAGE_SIZE, hp) < 0) {
				um_klz_st[UM_KLZ_FAIL]++;
				return 0;
			}
			um_klz_st[UM_KLZ_RELAZY]++;
			return um_klazy_marker(pa, hp);
		}
	}
	return 0;
}

/*
 * The page number the host has at kernel va while va is absent in a lazy chunk (UMPT_LAZY marker), else 0.
 * Populating va with that page makes the enter a kmem_pte_install instead of a foreign kmem_map_phys. Lock-free
 * read like pmap_find_phys: a stale answer only costs that foreign mapping. Not used by the shipped kernel: the
 * vm_um_kchunk_page() hint built on it was tried and did not help under memory pressure, where the pa a lazy chunk
 * wants at a va is usually in use elsewhere.
 */
ppnum_t um_pmap_klazy_hint(vm_offset_t va);

ppnum_t
um_pmap_klazy_hint(vm_offset_t va)
{
	struct um_pmap_ext *x;
	umpt_entry_t e;

	if (um_klazy_size == 0 || (x = um_ext(kernel_pmap)) == NULL || x->pt.root == NULL ||
	    !um_klazy_va_ok(va & ~(um_klazy_size - 1))) {
		return 0;
	}
	e = umpt_get(&x->pt, va);
	if ((e & (UMPT_LAZY | UMPT_VALID)) != UMPT_LAZY) {
		return 0;
	}
	return (ppnum_t)atop_64(umpt_pa(e));
}

/*
 * kfault safety net (um_kfault.c): a kernel access faulted on a page the pmap has present in a lazy range, so the
 * host lost the PTE (shmem swap-out or THP collapse; neither is enabled on the reference host). Re-install it if
 * the slot's protection covers the access. Try-lock only: the fault may come from code holding the pmap lock or
 * running with interrupts off; on contention the normal kfault path runs instead.
 */
bool um_pmap_klazy_refault(uint64_t va, uint32_t access);

bool
um_pmap_klazy_refault(uint64_t va, uint32_t access)
{
	uint32_t need = UMP_R | ((access & UM_PROT_WRITE) ? UMP_W : 0) | ((access & UM_PROT_EXEC) ? UMP_X : 0);
	bool ok = false;

	if (um_klazy_size == 0) {
		return false;
	}
	for (unsigned i = 0; !um_lock_try(__LINE__); i++) {
		if (i >= 4096) {
			return false;
		}
		__builtin_ia32_pause();
	}
	va = trunc_page_64(va);
	umpt_entry_t *s = umpt_slot(&um_kernel_ext.pt, va, false);
	if (s != NULL && (*s & (UMPT_VALID | UMPT_LAZY)) == (UMPT_VALID | UMPT_LAZY) && (umpt_hwprot(*s) & need) == need &&
	    um_ops->kmem_pte_install((void *)(uintptr_t)va, PAGE_SIZE) >= 0) {
		um_klz_st[UM_KLZ_REFAULT]++;
		ok = true;
	}
	UM_UNLOCK();
	return ok;
}

/*
 * Diagnostics for unresolved kernel faults (boot-arg um_khist=1): a ring of the last UM_KHIST_N kernel pmap
 * slot transitions (enters and drops) with a short backtrace, written under the pmap lock. um_kfault.c dumps
 * the entries of the faulting page when a kernel fault cannot be resolved. Off by default: no cost.
 */
#define UM_KHIST_N 16384
enum { UM_KH_ENTER = 1, UM_KH_DROP_RANGE, UM_KH_DROP_PV };
struct um_khist {
	uint64_t va, old, ne;
	uint32_t kind, cpu;
	uintptr_t bt[6];
};
static struct um_khist um_khist[UM_KHIST_N];
static uint64_t um_khist_pos;

static void
um_khist_rec(uint32_t kind, uint64_t va, umpt_entry_t old, umpt_entry_t ne)
{
	struct um_khist *h = &um_khist[um_khist_pos++ % UM_KHIST_N];

	h->va = va;
	h->old = old;
	h->ne = ne;
	h->kind = kind;
	h->cpu = (uint32_t)cpu_number();
	for (unsigned i = 0; i < 6; i++) {
		h->bt[i] = 0;
	}
	if (current_thread() != THREAD_NULL && startup_phase >= STARTUP_SUB_KMEM) {
		(void)backtrace(h->bt, 6, NULL, NULL);  /* needs the thread's kernel stack bounds */
	}
}

void um_pmap_khist_dump(uint64_t va);

void
um_pmap_khist_dump(uint64_t va)
{
	uint64_t pos = um_khist_pos, n = pos < UM_KHIST_N ? pos : UM_KHIST_N, shown = 0;
	umpt_entry_t *s = umpt_slot(&um_kernel_ext.pt, trunc_page_64(va), false);
	uint64_t pa = s != NULL ? umpt_pa(*s) : 0;

	va = trunc_page_64(va);
	/* the vm_page at the slot's pa (an absent lazy marker keeps it): whose page is it now? */
	if (pa != 0 && vm_pages_count != 0) {
		uint64_t idx = atop_64(pa) - VM_PAGE_GET_PHYS_PAGE(vm_page_get(0));     /* x86: vm_pages is linear by pa */
		vm_page_t m = idx < vm_pages_count ? vm_page_get((uint32_t)idx) : VM_PAGE_NULL;
		if (m != VM_PAGE_NULL && VM_PAGE_GET_PHYS_PAGE(m) == atop_64(pa)) {
			vm_object_t o = VM_PAGE_OBJECT(m);
			printf("xnu-um khist: page 0x%llx q_state %u wire %u busy %d object %p%s offset 0x%llx (kernel offset "
			    "of va 0x%llx)\n", atop_64(pa), m->vmp_q_state, m->vmp_wire_count, m->vmp_busy, o,
			    is_kernel_object(o) ? " (kernel_object)" : "", (unsigned long long)m->vmp_offset,
			    va - VM_MIN_KERNEL_AND_KEXT_ADDRESS);
		}
	}
	if (!um_khist_on) {
		printf("xnu-um khist: off (boot-arg um_khist=1 records kernel pmap transitions)\n");
		return;
	}
	printf("xnu-um khist: %llu transitions recorded, scanning the last %llu for va 0x%llx / pa 0x%llx\n", pos, n,
	    va, pa);
	for (uint64_t k = 0; k < n && shown < 32; k++) {
		struct um_khist *h = &um_khist[(pos - 1 - k) % UM_KHIST_N];
		bool hit = h->va == va || (pa != 0 && (umpt_pa(h->old) == pa || umpt_pa(h->ne) == pa));
		if (!hit) {
			continue;
		}
		shown++;
		printf("xnu-um khist: -%llu %s cpu %u va 0x%llx old 0x%llx new 0x%llx bt %lx %lx %lx %lx %lx %lx\n", k,
		    h->kind == UM_KH_ENTER ? "enter" : h->kind == UM_KH_DROP_RANGE ? "drop-range" : "drop-pv", h->cpu, h->va,
		    (unsigned long long)h->old, (unsigned long long)h->ne, h->bt[0], h->bt[1], h->bt[2], h->bt[3], h->bt[4],
		    h->bt[5]);
	}
	if (shown == 0) {
		printf("xnu-um khist: no transition of this page in the ring\n");
	}
}

/* diagnostics (um_kfault.c): the kernel pmap slot of va, read without the lock (0 = no table / hole) */
uint64_t um_pmap_kslot_peek(uint64_t va);

uint64_t
um_pmap_kslot_peek(uint64_t va)
{
	umpt_entry_t *s = umpt_slot(&um_kernel_ext.pt, trunc_page_64(va), false);

	return s != NULL ? (uint64_t)*s : 0;
}

/* heap file: the host mapping of va was replaced by the file; the table follows */
uint64_t
um_pmap_hf_switch(uint64_t va, uint64_t pa)
{
	uint64_t old = 0;

	UM_LOCK();
	umpt_entry_t *s = umpt_slot(&um_kernel_ext.pt, va, false);
	if (s != NULL && (*s & UMPT_VALID)) {
		old = umpt_pa(*s);
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(old));
		struct umpv_entry *pv = h != NULL ? umpv_remove(h, &um_kernel_ext, va) : NULL;
		if (pv != NULL) {
			um_pv_free(pv);
		}
		*s = (*s & ~(umpt_entry_t)UMPT_PA_MASK & ~(umpt_entry_t)UMPT_LAZY) | pa;
	}
	UM_UNLOCK();
	return old;
}

struct um_kunmap_run;
static void um_krun_flush(struct um_kunmap_run *r);

/*
 * After a removal: if the chunk of va has no present page left but is (partly) lazy, turn the whole chunk back
 * into a hole. Neighbouring holes merge into one host VMA; absent lazy chunks at unrelated bases would not.
 * Returns true if it did (the caller then needs no zap / unmap of its own page).
 */
static bool
um_klazy_hole_if_empty_locked(uint64_t va, umpt_entry_t *slot, struct um_kunmap_run *krun)
{
	uint64_t c = va & ~(um_klazy_size - 1);
	uint32_t n = (uint32_t)atop_64(um_klazy_size), self = (uint32_t)atop_64(va - c);
	umpt_entry_t *cs = slot - self;
	bool lazy = false;

	if (!um_klazy_va_ok(c)) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (cs[i] & UMPT_VALID) {
			return false;
		}
		lazy |= (cs[i] & UMPT_LAZY) != 0;
	}
	if (!lazy) {
		return false;
	}
	if (krun != NULL) {
		um_krun_flush(krun);    /* pending zaps / unmaps of this chunk: harmless, the unmap below supersedes them */
	}
	um_kernel_host_unmap(c, um_klazy_size);
	for (uint32_t i = 0; i < n; i++) {
		cs[i] = 0;
	}
	um_klz_st[UM_KLZ_HOLES]++;
	return true;
}

/* host protection a mapping should have now */
static inline uint32_t
um_desired_hw(struct um_pmap_ext *x, umpt_entry_t e)
{
	uint32_t prot = umpt_prot(e);
	struct umpv_head *h;

	if (x->is_kernel) {
		return um_pcimem_clip(umpt_pa(e), PAGE_SIZE, prot);
	}
	if (!um_pa_is_mirrorable(umpt_pa(e))) {
		return 0;               /* device memory cannot be mirrored */
	}
	h = um_pvhead((ppnum_t)atop_64(umpt_pa(e)));
	return um_pcimem_clip(umpt_pa(e), PAGE_SIZE, umpv_host_prot(prot, h ? h->attrs : (UMPV_REF | UMPV_MOD), true));
}

/* ======================================================================================
 * lookups
 * ====================================================================================== */
/* entry for va in pmap x, following nested ranges; *owner = pmap whose table holds it */
static umpt_entry_t *
um_lookup_slot_locked(struct um_pmap_ext *x, uint64_t va, struct um_pmap_ext **owner)
{
	umpt_entry_t *s;

	if (x->nnest != 0) {
		int i = umnest_find(x->nest, x->nnest, va);
		if (i >= 0) {
			x = (struct um_pmap_ext *)x->nest[i].subord;
		}
	}
	*owner = x;
	if (x->pt.root == NULL) {
		return NULL;
	}
	s = umpt_slot(&x->pt, va, false);
	return (s != NULL && (*s & UMPT_VALID)) ? s : NULL;
}

static inline bool
um_in_image(uint64_t va)
{
	return va >= um_bi.kernel_va && va < um_bi.kernel_va + um_bi.kernel_size;
}

/*
 * va is a physmap alias (um_phystokv) of a host-backed guest-physical page: RAM, and also the DAX, slide and GPU
 * windows, which the physmap covers linearly too. If only RAM counted, kvtophys / pmap_find_phys
 * of a GPU-window alias would return 0 and copypv (IOMemoryDescriptor::readBytes/writeBytes into or out of such a
 * buffer) would fail with EFAULT, which readBytes ignores: full length reported, no byte moved.
 */
static inline bool
um_in_physmap(uint64_t va)
{
	uint64_t pm = (uint64_t)(uintptr_t)um_bi.physmap;
	uint64_t pa = um_bi.phys_base + (va - pm);      /* wraps; below the physmap only a memory BAR below RAM is linear */
	/* the heap file's window has no alias there */
	return (va >= pm || pa - um_pcimem_base < um_pcimem_size) && um_pa_is_mirrorable(pa) && !um_hf_is_pa(pa);
}

/* lock-free translation (tables are never freed while the pmap lives) */
static uint64_t
um_translate(pmap_t pmap, uint64_t va)
{
	struct um_pmap_ext *x;
	umpt_entry_t e;

	if (pmap == PMAP_NULL || (x = um_ext(pmap)) == NULL) {
		return 0;
	}
	if (x->is_kernel) {
		if (um_in_image(va)) {
			return um_bi.kernel_pa + (va - um_bi.kernel_va);
		}
		if (um_in_physmap(va)) {
			return um_bi.phys_base + (va - (uint64_t)(uintptr_t)um_bi.physmap);
		}
	}
	if (x->nnest != 0) {
		int i = umnest_find(x->nest, x->nnest, va);
		if (i >= 0) {
			x = (struct um_pmap_ext *)x->nest[i].subord;
		}
	}
	if (x->pt.root == NULL) {
		return 0;
	}
	e = umpt_get(&x->pt, va);
	if (!(e & UMPT_VALID)) {
		return 0;
	}
	return umpt_pa(e) | (va & PAGE_MASK);
}

/*
 * For the PCI slot's register-window fault hook (um_pcislot.c): pa of kernel va and the mapping's rights as
 * UM_PROT_READ / UM_PROT_WRITE, from the kernel table's leaf only, without a lock. 0 = no valid leaf. Nothing else
 * can hold a window pa in kernel space: um_translate's other answers there are the image and the physmap (RAM).
 */
uint64_t um_pmap_kpa_prot(uint64_t va, uint32_t *prot);
uint64_t
um_pmap_kpa_prot(uint64_t va, uint32_t *prot)
{
	const umpt_entry_t e = um_kernel_ext.pt.root != NULL ? umpt_get(&um_kernel_ext.pt, va) : 0;

	if (!(e & UMPT_VALID)) {
		*prot = 0;
		return 0;
	}
	const uint32_t p = umpt_prot(e);
	*prot = ((p & UMP_R) ? UM_PROT_READ : 0u) | ((p & UMP_W) ? UM_PROT_WRITE : 0u);
	return umpt_pa(e) | (va & PAGE_MASK);
}

/*
 * up to n bytes of kernel code at va into buf, page by page through RAM only (the kernel image and
 * boot-loaded kexts lie in RAM below phys_free, which ml_nofault_copy refuses as not managed). Stops at the first
 * page that is unmapped or not RAM, never reads through a device pa. No lock. Returns the bytes read.
 */
uint32_t um_pmap_kcode_read(uint64_t va, uint8_t *buf, uint32_t n);
uint32_t
um_pmap_kcode_read(uint64_t va, uint8_t *buf, uint32_t n)
{
	uint32_t done = 0;

	while (done < n) {
		const uint64_t a = va + done;
		const uint64_t pa = um_translate(kernel_pmap, a);
		uint32_t k = (uint32_t)(PAGE_SIZE - (a & PAGE_MASK));
		if (k > n - done) {
			k = n - done;
		}
		if (pa == 0 || !um_pa_is_ram(pa) || !um_pa_is_ram(pa + k - 1)) {
			break;
		}
		memcpy(buf + done, um_phystokv(pa), k);
		done += k;
	}
	return done;
}

/* ======================================================================================
 * mapping removal (shared by pmap_remove, pmap_destroy, pv-based removal)
 * ====================================================================================== */
struct um_kunmap_run {
	uint64_t va, end;
	bool     zap;           /* lazy kernel chunks: the run is present lazy pages (kmem_pte_zap), else own mappings (kmem_unmap) */
};

static void
um_krun_flush(struct um_kunmap_run *r)
{
	if (r->end > r->va) {
		if (r->zap) {
			int64_t n = um_ops->kmem_pte_zap((void *)(uintptr_t)r->va, r->end - r->va);
			if (n < 0) {
				panic("xnu-um pmap: kmem_pte_zap(va 0x%llx, size 0x%llx) failed: %lld", r->va,
				    r->end - r->va, (long long)n);
			}
			um_klz_st[UM_KLZ_ZAP] += atop_64(r->end - r->va);
		} else if (__improbable(um_ip_unmap_lazy != NULL)) {
			/* runs come from pmap_remove only: the owner gave the addresses up. Other processes drop their mapping later,
			   at the latest before the addresses are mapped again (um_ip_map_wait) */
			if (um_ip_unmap_lazy((void *)(uintptr_t)r->va, r->end - r->va) < 0) {
				panic("xnu-um pmap: ip_kmem_unmap_lazy(va 0x%llx, size 0x%llx) failed", r->va, r->end - r->va);
			}
		} else {
			um_kernel_host_unmap(r->va, r->end - r->va);
		}
	}
	r->va = r->end = 0;
}

static void
um_krun_add(struct um_kunmap_run *r, uint64_t va, bool zap)
{
	if (r->end != va || r->zap != zap) {
		um_krun_flush(r);
		r->va = va;
		r->zap = zap;
	}
	r->end = va + PAGE_SIZE;
}

/*
 * umpt_account plus the task's phys_mem ledger, which task_info's resident_size (ps RSS, proc_pidinfo
 * pti_resident_size) reads. The stock x86 pmap credits it per page entered and debits it per page removed
 * (pmap_x86_common.c); a user pmap here does the same on every VALID transition of one of its own leaves.
 * Nested (shared region) leaves live in the subordinate pmap, which has no task ledger, and mirrors in the
 * grand pmap are host-side only, so nothing is counted twice.
 *
 * Also the footprint ledgers, with the stock x86 rules (pmap_x86_common.c pmap_enter_options,
 * pmap_remove_range_options, pmap_page_protect_options, phys_attribute_clear), which jetsam limits, memorystatus,
 * task_info phys_footprint and top read:
 *   - a VALID leaf of a managed page is credited by category: internal (+ phys_footprint, or + alternate_accounting
 *     for an ALTACCT leaf), reusable, or external; the category goes into the leaf (UMPT_ACCT), so the debit is
 *     exactly the credit even when the page's INTERNAL/REUSABLE attributes change later;
 *   - a compressed marker (UMPT_COMPRESSED) is internal_compressed (+ alternate_accounting_compressed for an ALTACCT
 *     one, else + phys_footprint): sending an internal page to the compressor leaves phys_footprint unchanged;
 *   - wired_mem follows the WIRED bit of VALID leaves.
 * Boot-arg um_ledgers=0: phys_mem only (the old behaviour).
 */
static TUNABLE(bool, um_ledgers, "um_ledgers", true);

#define UM_ACCT_NONE 0u         /* unmanaged page (device, DAX without a pv head): phys_mem only, as stock */
#define UM_ACCT_EXT  1u
#define UM_ACCT_INT  2u
#define UM_ACCT_REU  3u

static inline uint32_t
umpt_acct(umpt_entry_t e)
{
	return (uint32_t)((e & UMPT_ACCT_MASK) >> UMPT_ACCT_SHIFT);
}

static inline umpt_entry_t
umpt_set_acct(umpt_entry_t e, uint32_t c)
{
	return (e & ~UMPT_ACCT_MASK) | ((umpt_entry_t)(c & 3u) << UMPT_ACCT_SHIFT);
}

/* the category a new mapping of page pa gets from the page's attributes */
static inline uint32_t
um_acct_of_pa(uint64_t pa)
{
	struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
	uint32_t a;

	if (h == NULL) {
		return UM_ACCT_NONE;
	}
	a = __atomic_load_n(&h->attrs, __ATOMIC_RELAXED);
	if (!(a & UMPV_MANAGED)) {
		return UM_ACCT_NONE;
	}
	return (a & UMPV_REUSABLE) ? UM_ACCT_REU : (a & UMPV_INTERNAL) ? UM_ACCT_INT : UM_ACCT_EXT;
}

/* credit (n = 1) or debit (n = -1) one page of category c (alt: ALTACCT internal) */
static void
um_ledger_cat(pmap_t p, uint32_t c, bool alt, int n)
{
	int le;

	switch (c) {
	case UM_ACCT_EXT:
		le = task_ledgers.external;
		break;
	case UM_ACCT_REU:
		le = task_ledgers.reusable;
		break;
	case UM_ACCT_INT:
		if (n > 0) {
			pmap_ledger_credit(p, task_ledgers.internal, PAGE_SIZE);
		} else {
			pmap_ledger_debit(p, task_ledgers.internal, PAGE_SIZE);
		}
		le = alt ? task_ledgers.alternate_accounting : task_ledgers.phys_footprint;
		break;
	default:
		return;
	}
	if (n > 0) {
		pmap_ledger_credit(p, le, PAGE_SIZE);
	} else {
		pmap_ledger_debit(p, le, PAGE_SIZE);
	}
}

/* one compressed page (marker) */
static void
um_ledger_cmp(pmap_t p, bool alt, int n)
{
	int le = alt ? task_ledgers.alternate_accounting_compressed : task_ledgers.phys_footprint;

	if (n > 0) {
		pmap_ledger_credit(p, task_ledgers.internal_compressed, PAGE_SIZE);
		pmap_ledger_credit(p, le, PAGE_SIZE);
	} else {
		pmap_ledger_debit(p, task_ledgers.internal_compressed, PAGE_SIZE);
		pmap_ledger_debit(p, le, PAGE_SIZE);
	}
}

uint64_t um_ledger_st[4];       /* machdep.um.ledgers: leaf category changes, marker changes, reusable flips, -- */

/*
 * Accounts the change of one leaf of pmap x from old to ne and returns ne with its ledger category (UMPT_ACCT) for
 * the caller to store. A new VALID leaf of the same page keeps the old leaf's category; one of another page takes
 * the page's (um_acct_of_pa, after the caller set the page's attributes).
 */
static inline umpt_entry_t
um_account(struct um_pmap_ext *x, umpt_entry_t old, umpt_entry_t ne)
{
	bool was = (old & UMPT_VALID) != 0, is = (ne & UMPT_VALID) != 0;

	umpt_account(&x->pt, old, ne);
	if (x->is_kernel || x->pmap == NULL || x->pmap->ledger == LEDGER_NULL) {
		return ne;
	}
	pmap_t p = x->pmap;
	if (was != is) {
		if (is) {
			pmap_ledger_credit(p, task_ledgers.phys_mem, PAGE_SIZE);
		} else {
			pmap_ledger_debit(p, task_ledgers.phys_mem, PAGE_SIZE);
		}
	}
	if (!um_ledgers) {
		return ne;
	}
	bool ow = was && (old & UMPT_WIRED), nw = is && (ne & UMPT_WIRED);
	if (ow != nw) {
		if (nw) {
			pmap_ledger_credit(p, task_ledgers.wired_mem, PAGE_SIZE);
		} else {
			pmap_ledger_debit(p, task_ledgers.wired_mem, PAGE_SIZE);
		}
	}
	uint32_t oc = was ? umpt_acct(old) : UM_ACCT_NONE, nc = UM_ACCT_NONE;
	if (is) {
		nc = (was && umpt_pa(old) == umpt_pa(ne)) ? oc : um_acct_of_pa(umpt_pa(ne));
		ne = umpt_set_acct(ne, nc);
	}
	bool oalt = oc == UM_ACCT_INT && (old & UMPT_ALTACCT), nalt = nc == UM_ACCT_INT && (ne & UMPT_ALTACCT);
	if (oc != nc || oalt != nalt) {
		um_ledger_cat(p, oc, oalt, -1);
		um_ledger_cat(p, nc, nalt, 1);
		um_ledger_st[0]++;
	}
	bool ocmp = !was && (old & UMPT_COMPRESSED), ncmp = !is && (ne & UMPT_COMPRESSED);
	bool ocalt = ocmp && (old & UMPT_ALTACCT), ncalt = ncmp && (ne & UMPT_ALTACCT);
	if (ocmp != ncmp || ocalt != ncalt) {
		if (ocmp) {
			um_ledger_cmp(p, ocalt, -1);
		}
		if (ncmp) {
			um_ledger_cmp(p, ncalt, 1);
		}
		um_ledger_st[1]++;
	}
	return ne;
}

/* drop the mapping in *slot (VALID) of pmap x at va; leaves the slot = newval */
static void
um_drop_mapping_locked(struct um_pmap_ext *x, uint64_t va, umpt_entry_t *slot, umpt_entry_t newval,
    struct um_kunmap_run *krun, bool remove_pv)
{
	umpt_entry_t e = *slot;
	uint64_t pa = umpt_pa(e);

	if (__improbable(um_khist_on) && x->is_kernel) {
		um_khist_rec(remove_pv ? UM_KH_DROP_RANGE : UM_KH_DROP_PV, va, e, newval);
	}
	if (remove_pv) {
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
		if (h != NULL) {
			struct umpv_entry *pv = umpv_remove(h, x, va);
			if (pv != NULL) {
				um_pv_free(pv);
			}
		}
	}
	if (x->is_kernel && (e & UMPT_LAZY)) {
		/* present lazy page: make it absent; the slot keeps pa and the host range's protection */
		newval = um_klazy_marker(pa, umpt_hwprot(e));
		*slot = newval;
		um_account(x, e, newval);
		if (um_klazy_hole_if_empty_locked(va, slot, krun)) {
			return;
		}
		if (krun != NULL) {
			um_krun_add(krun, va, true);
		} else {
			struct um_kunmap_run one = { va, va + PAGE_SIZE, true };
			um_krun_flush(&one);
		}
		return;
	}
	*slot = newval;
	um_account(x, e, newval);
	if (x->is_kernel) {
		umpt_entry_t m = 0;
		if (um_klazy_size != 0) {
			if (um_klazy_hole_if_empty_locked(va, slot, krun)) {
				return;
			}
			m = um_klazy_relazy_locked(va, slot);
		}
		if (m != 0) {
			*slot = m;      /* own mapping replaced by the absent lazy page (no unmap needed) */
		} else if (krun != NULL) {
			um_krun_add(krun, va, false);
		} else {
			um_kernel_host_unmap(va, PAGE_SIZE);
		}
	} else if (umpt_hwprot(e) != 0) {
		um_host_op_locked(x, UMQ_OP_UNMAP, va, 0, 0);
	}
}

struct um_remove_ctx {
	struct um_pmap_ext  *x;
	struct um_kunmap_run krun;
};

static int
um_remove_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_remove_ctx *c = ctx;

	if (*slot & UMPT_VALID) {
		um_drop_mapping_locked(c->x, va, slot, 0, &c->krun, true);
	} else if (*slot != 0 && !(*slot & UMPT_LAZY)) {
		um_account(c->x, *slot, 0);
		*slot = 0;              /* compressed marker (an absent lazy kernel page keeps its entry) */
	}
	return 0;
}

/* um_remove_cb for a user pmap with no grands under UM_LOCK_SH(x) (pv list under its um_pvlk) */
static int
um_remove_cb_sh(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_pmap_ext *x = ctx;
	umpt_entry_t e = *slot;

	if (e & UMPT_VALID) {
		ppnum_t pn = (ppnum_t)atop_64(umpt_pa(e));
		struct umpv_head *h = um_pvhead(pn);
		if (h != NULL) {
			volatile uint32_t *l = um_pvlk_of(pn);
			um_spin_take(l);
			struct umpv_entry *pv = umpv_remove(h, x, va);
			um_spin_drop(l);
			if (pv != NULL) {
				um_pv_free(pv);
			}
		}
		*slot = 0;
		um_account(x, e, 0);
		if (umpt_hwprot(e) != 0) {
			um_host_op_locked(x, UMQ_OP_UNMAP, va, 0, 0);
		}
	} else if (e != 0 && !(e & UMPT_LAZY)) {
		um_account(x, e, 0);
		*slot = 0;              /* compressed marker */
	}
	return 0;
}

/*
 * Native ranges (um_native.c; prototype, off by default). A native anonymous entry is mapped on the host with one
 * as_map of its whole window range; no radix leaf exists for those pages until XNU faults one in. Invariants:
 *  - ranges are sorted by va, disjoint, page aligned, and every page of a range is host-mapped at r->hw with
 *    pa = r->pa + (va - r->va): no holes, so a host protect of a range piece never meets a hole;
 *  - no leaf lies inside a range: an enter clips the range at that page first (the leaf takes the page over);
 *  - a range only loses access (remove, protect); dropping a piece to the host is always safe (a hole faults into
 *    vm_fault, whose object - the um_native pager - gives the same page back), so when the array has no room for a
 *    split, the cut-off piece is unmapped instead (counted in um_nr_st[3]);
 *  - not so a host-owned range (UMNR_HOSTED): its data is nowhere else. Only a real unmap (PMAP_OPTIONS_UM_DELETE) ends
 *    it. Ranges live only in task pmaps that are no one's subord. They change under um_nr_lock: x's own lock, or
 *    UM_LOCK when x is nested somewhere; and they are read under either.
 */
uint64_t um_nr_st[UMNR_ST];     /* [0]-[6] as in um_pmap_x86.h; [7] pmap_remove calls that deleted a host-owned piece. The others belong to um_hosted */

/* true: x's own lock (with the global one shared), so no other pmap waits; false: the global one, as x has grands or
   the split is off */
static bool
um_nr_take(struct um_pmap_ext *x, uint32_t line)
{
	if (um_pmlock_split && !x->is_kernel && x->grands == NULL) {
		um_lock_take_sh(line, &x->lk);
		if (__probable(x->grands == NULL)) {    /* again, under the lock: see um_enter_user_sh */
			return true;
		}
		UM_UNLOCK_SH(x);
	}
	um_lock_take(line);
	return false;
}
#define um_nr_lock(x) um_nr_take(x, __LINE__)

static void
um_nr_unlock(struct um_pmap_ext *x, bool own)
{
	if (own) {
		UM_UNLOCK_SH(x);
	} else {
		UM_UNLOCK();
	}
}

/* what one operation counted: other pmaps count at the same time */
static void
um_nr_count(const uint64_t st[UMNR_ST])
{
	for (uint32_t i = 0; i < UMNR_ST; i++) {
		if (st[i] != 0) {
			__atomic_fetch_add(&um_nr_st[i], st[i], __ATOMIC_RELAXED);
		}
	}
}

static void
um_nr_op(void *ctx, uint32_t op, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	um_q_push_locked(ctx, op, va, pa, size, prot);
}

static void
um_nr_op_none(__unused void *ctx, __unused uint32_t op, __unused uint64_t va, __unused uint64_t pa,
    __unused uint64_t size,
    __unused uint32_t prot)
{
}

static inline void
um_nr_clip_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e)
{
	uint64_t st[UMNR_ST] = { 0 };

	umnr_clip(&x->nr, s, e, um_nr_op, x, st);
	um_nr_count(st);
}

/* remove [s, e) from the ranges; del: host-owned pieces go too (the caller made room), else they stay with no rights */
static void
um_nr_remove_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e, bool del)
{
	uint64_t st[UMNR_ST] = { 0 };

	const bool ok = umnr_clip2(&x->nr, s, e, del, um_nr_op, x, st);
	if (__improbable(!ok)) {
		panic("xnu-um pmap: no room to split a host-owned range for the unmap of 0x%llx-0x%llx", (unsigned long long)s,
		    (unsigned long long)e);
	}
	st[7] = st[4] != 0;
	um_nr_count(st);
}

/* a leaf never takes a host-owned page over: its data would be lost. The VM converts the object first */
static inline void
um_nr_enter_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e)
{
	const struct umnr *r = umnr_hosted_in(&x->nr, s, e);

	if (__improbable(r != NULL)) {
		panic("xnu-um pmap: enter of 0x%llx-0x%llx into host-owned 0x%llx-0x%llx pa 0x%llx hw %u", (unsigned long long)s,
		    (unsigned long long)e, (unsigned long long)r->va, (unsigned long long)r->end, (unsigned long long)r->pa, r->hw);
	}
	um_nr_clip_locked(x, s, e);
}

static inline void
um_nr_protect_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e, uint32_t mask)
{
	uint64_t st[UMNR_ST] = { 0 };

	umnr_protect(&x->nr, s, e, mask, um_nr_op, x, st);
	um_nr_count(st);
}

/* Each piece of host-owned memory is a mapping in Linux, which allows a process only so many (vm.max_map_count, 65530
   unless changed). With more than this its program is ended; the array then grows in small steps until it is gone */
uint32_t um_nr_many = UINT32_MAX;       /* um_hosted_room_start */

/* make room for at least so many more ranges (outside the lock); false when !canwait and no memory */
static bool
um_nr_room_n(struct um_pmap_ext *x, uint32_t need, bool canwait)
{
	for (;;) {
		uint32_t cap = __atomic_load_n(&x->nr.cap, __ATOMIC_RELAXED);
		if (__atomic_load_n(&x->nr.n, __ATOMIC_RELAXED) + need <= cap) {
			return true;
		}
		uint32_t ncap = cap < 8 ? 8 : cap * 2;
		if (__improbable(ncap > um_nr_many)) {
			ncap = MAX(um_nr_many, cap + 1024 + need);
			if (cap >= um_nr_many && !__atomic_exchange_n(&x->nr_many, true, __ATOMIC_RELAXED)) {
				um_hosted_many();
			}
		}
		struct umnr *n = kalloc_data(ncap * sizeof(*n), canwait ? Z_WAITOK : Z_NOWAIT);
		struct umnr *old = NULL;
		if (n == NULL) {
			return false;
		}
		const bool own = um_nr_lock(x);
		if (x->destroying && x->nr.r == NULL) {
			/* pmap_destroy has freed the array (a pin or a record can still name x): nobody would free a new one */
			um_nr_unlock(x, own);
			kfree_data(n, ncap * sizeof(*n));
			return false;
		}
		if (x->nr.cap == cap) {
			if (x->nr.n != 0) {
				memcpy(n, x->nr.r, x->nr.n * sizeof(*n));
			}
			old = x->nr.r;
			x->nr.r = n;
			x->nr.cap = ncap;
			n = NULL;
		}
		um_nr_unlock(x, own);
		if (old != NULL) {
			kfree_data(old, cap * sizeof(*old));
		}
		if (n != NULL) {
			kfree_data(n, ncap * sizeof(*n));
		}
	}
}

/* room for two: what one clip or one protect can need */
static bool
um_nr_room(struct um_pmap_ext *x, bool canwait)
{
	return um_nr_room_n(x, 2, canwait);
}

static void
um_nr_replay_locked(struct um_pmap_ext *x)
{
	if (__improbable(umnr_hosted_in(&x->nr, 0, ~0ull) != NULL)) {
		panic("xnu-um pmap: replay of a pmap with host-owned ranges: their data is in the old address space");
	}
	umnr_replay(&x->nr, um_nr_op, x);
}

/*
 * map [va, va + size) of a user pmap to the native window range [pa, pa + size) with one host mapping.
 * The caller (um_native.c, vm_map_enter path) guarantees that the va range has no leaves and no ranges.
 */
kern_return_t um_pmap_native_map(pmap_t pmap, uint64_t va, uint64_t size, uint64_t pa, vm_prot_t prot);
kern_return_t
um_pmap_native_map(pmap_t pmap, uint64_t va, uint64_t size, uint64_t pa, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);

	if (pmap == kernel_pmap || size == 0 || ((va | size | pa) & PAGE_MASK) != 0 || !um_pa_range_one_win(pa, size) ||
	    hw == 0) {
		return KERN_INVALID_ARGUMENT;
	}
	if (!um_nr_room(x, true)) {
		return KERN_RESOURCE_SHORTAGE;
	}
	UM_LOCK();
	if (x->grands != NULL || x->destroying || umnr_add(&x->nr, va, va + size, pa, hw, um_nr_op, x, um_nr_st) != 0) {
		UM_UNLOCK();
		return KERN_FAILURE;
	}
	x->nr_ever = true;
	UM_UNLOCK();
	return KERN_SUCCESS;
}

/*
 * For um_native.c: drop every range piece of pmap that maps window pas in [pa, pa + size), as a downgrade
 * (synced like pmap_remove: no user thread of pmap can touch those pas once this returns). The native fault fill
 * calls it for one page before it copies that page out of the window, and object teardown for the whole object.
 */
void um_pmap_native_unmap_pa(pmap_t pmap, uint64_t pa, uint64_t size);
void
um_pmap_native_unmap_pa(pmap_t pmap, uint64_t pa, uint64_t size)
{
	struct um_pmap_ext *x;
	bool any = false;

	if (pmap == PMAP_NULL || pmap == kernel_pmap || size == 0) {
		return;
	}
	x = um_ext(pmap);
	(void)um_nr_room(x, false);     /* no room: the clip drops the cut-off piece instead (it refaults) */
	UM_LOCK();
	for (uint32_t i = 0; i < x->nr.n;) {
		const struct umnr *r = &x->nr.r[i];
		uint64_t rlen = r->end - r->va;
		if (pa < r->pa + rlen && r->pa < pa + size) {
			uint64_t s = MAX(pa, r->pa), e = MIN(pa + size, r->pa + rlen);
			um_nr_clip_locked(x, r->va + (s - r->pa), r->va + (e - r->pa));
			any = true;
			i = 0;          /* the array changed; the clipped pas are gone, so this ends */
			continue;
		}
		i++;
	}
	if (any) {
		um_q_sync_locked(x);
	}
	UM_UNLOCK();
}

/* ranges of a pmap and their total size (diagnostics) */
uint32_t um_pmap_native_ranges(pmap_t pmap, uint64_t *bytes);
uint32_t
um_pmap_native_ranges(pmap_t pmap, uint64_t *bytes)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t b = 0;
	uint32_t n;

	UM_LOCK();
	n = 0;
	for (uint32_t i = 0; i < x->nr.n; i++) {
		if (!(x->nr.r[i].flags & (UMNR_HOSTED | UMNR_FILE))) {
			b += x->nr.r[i].end - x->nr.r[i].va;
			n++;
		}
	}
	UM_UNLOCK();
	*bytes = b;
	return n;
}

/* ---- shared ranges (um_shm.c): window ranges of objects that many page maps share. All of them reach the host before they return ---- */
#include "um_shm.h"
extern int64_t um_native_resident(uint64_t pa, uint64_t size, uint8_t *vec);
static void um_remove_range_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e, bool del);
static bool um_enter_locked(struct um_pmap_ext *x, uint64_t va, uint64_t pa, uint32_t prot, uint32_t fault, bool wired, unsigned int options,
    uint32_t npages, uint32_t cache);
/* which pages of these ranges the guest process has in its own page table: hostops_b.h. NULL: the host has no such call, the slot's pages count */
int64_t (*um_mapped_present_op)(um_as_t as, const uint64_t (*r)[2], uint32_t n);

/* all of [pa, pa + size) in the native window */
static inline bool
um_shm_pa_ok(uint64_t pa, uint64_t size)
{
	return size != 0 && pa - um_nat_base < um_nat_size && size <= um_nat_size - (pa - um_nat_base);
}

/* a look without a lock; um_pmap_shm_map decides */
bool
um_pmap_shm_ok(pmap_t pmap)
{
	const struct um_pmap_ext *x = pmap == kernel_pmap ? NULL : um_ext(pmap);

	return x != NULL && x->ip && x->as_valid && !x->destroying && x->grands == NULL && um_ip_on != 0;
}

bool
um_pmap_shm_room(pmap_t pmap)
{
	return um_nr_room_n(um_ext(pmap), 4, true);
}

/* map the window range pa at [va, end) in place of whatever is there; the host has it when this returns. The caller holds the entry */
kern_return_t
um_pmap_shm_map(pmap_t pmap, uint64_t va, uint64_t end, uint64_t pa, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	kern_return_t kr = KERN_FAILURE;

	x->nr_ever = true;      /* also when it fails below: the object has pmap on its list already, so pmap_destroy must tell it */
	if (pmap == kernel_pmap || end <= va || ((va | end | pa) & PAGE_MASK) != 0 || !um_shm_pa_ok(pa, end - va) ||
	    !(hw & UMP_R)) {
		return KERN_INVALID_ARGUMENT;
	}
	UM_LOCK();
	if (x->ip && x->as_valid && !x->destroying && x->grands == NULL && x->nr.cap - x->nr.n >= 3 && umnr_hosted_in(&x->nr, va, end) == NULL) {
		/* what is there already stays, with its host pages: it only gets the new rights. The rest is mapped piece by piece */
		kr = KERN_SUCCESS;
		uint32_t pieces = 0;
		for (uint64_t at = va, to; at < end && kr == KERN_SUCCESS; at = to) {
			const uint32_t i = umnr_first(&x->nr, at);
			struct umnr *r = i < x->nr.n && x->nr.r[i].va < end ? &x->nr.r[i] : NULL;
			if (r != NULL && r->va <= at) {
				to = MIN(end, r->end);
				if (r->flags == 0 && r->pa + (at - r->va) == pa + (at - va)) {
					if (r->hw == hw) {
						continue;       /* another thread was first */
					}
					if (r->va >= va && r->end <= end) {
						r->hw = hw;
						um_nr_op(x, UMQ_OP_PROTECT, r->va, 0, r->end - r->va, hw);
						continue;
					}
				}
			} else {
				to = r != NULL ? r->va : end;
			}
			if (x->nr.cap - x->nr.n < 3 || ++pieces > 32) {
				at = va;                /* no room for pieces, or too many for one hold of the lock: one range */
				to = end;
			}
			um_remove_range_locked(x, at, to, true);
			if (umnr_add(&x->nr, at, to, pa + (at - va), hw, um_nr_op, x, um_nr_st) != 0) {
				kr = KERN_FAILURE;
			}
		}
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	return kr;
}

/* as um_pmap_native_unmap_pa, and the host has done it, also when no thread of pmap runs: the slot can be used again. false: pmap is being
 * destroyed, and what its process has mapped stays until its host address space is gone */
bool
um_pmap_shm_unmap(pmap_t pmap, uint64_t pa, uint64_t size)
{
	struct um_pmap_ext *x = um_ext(pmap);

	um_pmap_native_unmap_pa(pmap, pa, size);
	UM_LOCK();
	const bool ok = !x->destroying;         /* else the queue was thrown away, maybe with this unmap in it */
	um_q_flush_locked(x);
	UM_UNLOCK();
	return ok;
}

int
um_pmap_shm_leaves(ppnum_t pn, struct um_shm_leaf *v, int max)
{
	int n = 0;

	UM_LOCK();
	const struct umpv_head *h = um_pvhead(pn);
	for (const struct umpv_entry *e = h != NULL ? h->first : NULL; e != NULL && n >= 0; e = e->next) {
		struct um_pmap_ext *x = e->pmap;
		const umpt_entry_t *slot = umpt_slot(&x->pt, e->va, false);
		if (x->is_kernel) {
			continue;               /* not charged to anybody; it goes with pmap_disconnect and faults again */
		}
		if (n == max || !x->ip || !x->as_valid || x->destroying || x->grands != NULL || slot == NULL || !(umpt_prot(*slot) & UMP_R)) {
			n = -1;
			break;
		}
		x->nr_ever = true;
		v[n++] = (struct um_shm_leaf){ .pmap = x->pmap, .va = e->va, .alt = (*slot & UMPT_ALTACCT) != 0,
			                          .free = umpt_acct(*slot) == UM_ACCT_REU };
	}
	for (int i = 0; i < n; i++) {
		(void)um_pmap_pin(v[i].pmap);   /* not dying, see above */
	}
	UM_UNLOCK();
	return n;
}

void
um_pmap_shm_leaves_done(const struct um_shm_leaf *v, int n)
{
	for (int i = 0; i < n; i++) {
		um_pmap_unpin(v[i].pmap);
	}
}

void
um_pmap_shm_lower(pmap_t pmap, uint64_t pa, uint64_t size)
{
	struct um_pmap_ext *x = um_ext(pmap);

	(void)um_nr_room_n(x, 4, false);        /* no room: the piece is unmapped instead */
	UM_LOCK();
	for (uint32_t i = 0; i < x->nr.n;) {
		const struct umnr *r = &x->nr.r[i];
		const uint64_t rlen = r->end - r->va;
		if (r->flags != 0 || !(r->hw & ~UMP_R) || pa >= r->pa + rlen || r->pa >= pa + size) {
			i++;
			continue;
		}
		const uint64_t s = MAX(pa, r->pa) - r->pa + r->va, e = MIN(pa + size, r->pa + rlen) - r->pa + r->va;
		umnr_protect(&x->nr, s, e, UMP_R, um_nr_op, x, um_nr_st);
		i = 0;                  /* the array changed; what was lowered is not found again */
	}
	um_q_flush_locked(x);
	UM_UNLOCK();
}

int
um_pmap_shm_held(pmap_t pmap, uint64_t pa, bool owed, uint64_t *va, int max)
{
	struct um_pmap_ext *x = um_ext(pmap);
	int n = 0, k = 0;

	UM_LOCK_SH(x);
	if (!x->as_valid || x->destroying) {
		UM_UNLOCK_SH(x);
		return 0;
	}
	const um_as_t as = x->as;
	for (uint32_t i = 0; i < x->nr.n && n < max; i++) {
		const struct umnr *r = &x->nr.r[i];
		if (r->flags == 0 && pa >= r->pa && pa - r->pa < r->end - r->va) {
			va[n++] = r->va + (pa - r->pa);
		}
	}
	UM_UNLOCK_SH(x);
	if (owed) {
		return n;
	}
	for (int i = 0; i < n; i++) {
		const uint64_t r[1][2] = { { va[i], va[i] + PAGE_SIZE } };
		const int64_t b = um_mapped_present_op != NULL ? um_mapped_present_op(as, r, 1) : um_native_resident(pa, PAGE_SIZE, NULL);
		if (b < 0) {
			return -1;
		}
		if (b != 0) {
			va[k++] = va[i];
		}
	}
	return k;
}

int
um_pmap_shm_back(pmap_t pmap, uint64_t pa, ppnum_t pn, bool alt, const uint64_t *va, int n)
{
	struct um_pmap_ext *x = um_ext(pmap);
	int done = 0;

	if (n != 0) {
		(void)um_reserve(4, (uint32_t)n, false);        /* not enough: um_enter_locked says so */
	}
	(void)um_nr_room_n(x, 4, false);        /* no room: the clip drops the cut-off piece instead (it refaults) */
	UM_LOCK();
	for (uint32_t i = 0; i < x->nr.n;) {
		const struct umnr *r = &x->nr.r[i];
		if (r->flags != 0 || pa < r->pa || pa - r->pa >= r->end - r->va) {
			i++;
			continue;
		}
		const uint64_t at = r->va + (pa - r->pa);
		um_nr_clip_locked(x, at, at + PAGE_SIZE);
		i = 0;                  /* the array changed; this place is gone from it */
		for (int k = 0; k < n; k++) {
			if (va[k] == at && x->ip && x->as_valid && !x->destroying && x->grands == NULL) {
				done += um_enter_locked(x, at, ptoa_64(pn), UMP_R, 0, false, PMAP_OPTIONS_INTERNAL | (alt ? PMAP_OPTIONS_ALT_ACCT : 0), 1, 0);
				break;
			}
		}
	}
	um_q_flush_locked(x);
	UM_UNLOCK();
	return done;
}

bool
um_pmap_shm_room_now(pmap_t pmap, uint32_t n)
{
	return um_nr_room_n(um_ext(pmap), n, false);
}

uint64_t
um_pmap_shm_swap(pmap_t pmap, uint64_t va, uint64_t n, uint64_t pa, const ppnum_t *pns)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t done = 0;

	UM_LOCK();
	if (x->ip && x->as_valid && !x->destroying && x->grands == NULL) {
		for (uint64_t i = 0, j; i < n; i = j) {
			uint64_t k = i;
			for (; k < n; k++) {
				const umpt_entry_t *slot = umpt_slot(&x->pt, va + (k << PAGE_SHIFT), false);
				if (slot == NULL || !(*slot & UMPT_VALID) || umpt_pa(*slot) != ptoa_64(pns[k]) || !(umpt_prot(*slot) & UMP_R)) {
					break;
				}
			}
			j = MAX(k, i + 1);
			if (k == i || x->nr.cap - x->nr.n < 3) {
				continue;               /* unmapped since, or no room: the caller counts what is left */
			}
			const uint64_t s = va + (i << PAGE_SHIFT), e = va + (k << PAGE_SHIFT);
			um_remove_range_locked(x, s, e, true);
			if (umnr_add(&x->nr, s, e, pa + (i << PAGE_SHIFT), UMP_R, um_nr_op, x, um_nr_st) == 0) {
				done += k - i;
			}
		}
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	return done;
}

/* bytes of the slot [pa, pa + size) that are present in pmap's ranges, -1: not known. The caller keeps pmap from being freed; may sleep.
 * owed: only the pages with a bit in it, and those of them that are not present */
int64_t
um_pmap_shm_present(pmap_t pmap, uint64_t pa, uint64_t size, const uint64_t *owed)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t at = 0;
	int64_t sum = 0;

	for (;;) {
		int64_t all = 0;
		uint64_t r[32][2], p[32];
		uint32_t n = 0;
		UM_LOCK_SH(x);
		if (!x->as_valid || x->destroying) {
			UM_UNLOCK_SH(x);
			return sum;
		}
		const um_as_t as = x->as;
		for (uint32_t i = umnr_first(&x->nr, at); i < x->nr.n && n < 32; i++) {
			const struct umnr *q = &x->nr.r[i];
			if (!(q->flags & UMNR_HOSTED) && q->pa - pa < size) {   /* a range lies in one slot */
				if (owed == NULL) {
					r[n][0] = q->va;
					r[n][1] = q->end;
					p[n++] = q->pa;
					continue;
				}
				for (uint64_t v = MAX(q->va, at); v < q->end && n < 32;) {     /* the runs of it that have the bit */
					const uint64_t g0 = (q->pa - pa + (v - q->va)) >> PAGE_SHIFT;
					uint64_t g = g0 + 1;    /* a bit can be cleared meanwhile: a run is never empty */
					const uint64_t gend = g0 + ((q->end - v) >> PAGE_SHIFT);
					const bool b = (owed[g0 >> 6] >> (g0 & 63)) & 1;
					while (g < gend && ((owed[g >> 6] >> (g & 63)) & 1) == b) {
						g++;
					}
					if (b) {
						r[n][0] = v;
						r[n][1] = v + ((g - g0) << PAGE_SHIFT);
						all += (int64_t)(r[n][1] - r[n][0]);
						p[n++] = q->pa + (v - q->va);
					}
					v += (g - g0) << PAGE_SHIFT;
				}
			}
		}
		UM_UNLOCK_SH(x);
		if (n == 0) {
			return sum;
		}
		at = r[n - 1][1];
		if (um_mapped_present_op != NULL) {
			const int64_t k = um_mapped_present_op(as, (const uint64_t (*)[2])r, n);
			if (k < 0) {
				return -1;
			}
			sum += owed == NULL ? k : all - k;
		} else {
			for (uint32_t i = 0; i < n; i++) {
				const int64_t k = um_native_resident(p[i], r[i][1] - r[i][0], NULL);
				if (k < 0) {
					return -1;
				}
				sum += owed == NULL ? k << PAGE_SHIFT : (int64_t)(r[i][1] - r[i][0]) - (k << PAGE_SHIFT);
			}
		}
	}
}

uint64_t
um_shm_held(pmap_t pmap)
{
	return pmap == kernel_pmap ? 0 : __atomic_load_n(&um_ext(pmap)->shm_held, __ATOMIC_RELAXED);
}

struct um_shm_map **
um_pmap_shm_maps(pmap_t pmap)
{
	return &um_ext(pmap)->shm_maps;
}

uint32_t *
um_pmap_shm_told(pmap_t pmap)
{
	return &um_ext(pmap)->shm_told;
}

void
um_pmap_shm_count(pmap_t pmap, int64_t bytes)
{
	__atomic_fetch_add(&um_ext(pmap)->shm_held, (uint64_t)bytes, __ATOMIC_RELAXED);
}

/* its last reference is gone: nothing more is sent to its host address space, and pmap_destroy tells um_shm_pmap_gone. The caller has a record of
 * pmap in an object it has locked, so it is not freed yet */
bool um_pmap_dying(pmap_t pmap);
bool
um_pmap_dying(pmap_t pmap)
{
	return __atomic_load_n(&um_ext(pmap)->destroying, __ATOMIC_ACQUIRE);
}

/*
 * A pin keeps a pmap and its host address space without a lock. A pmap found through a record under the lock of its um_nprog is not
 * freed yet (um_native_pmap_gone takes that lock first), but its last reference can be gone, so pmap_reference would not do.
 */
struct um_pmap_hp *
um_pmap_hp(pmap_t pmap)
{
	return &um_ext(pmap)->hp;
}

bool
um_pmap_pin(pmap_t pmap)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t o, n;

	os_atomic_rmw_loop(&x->nr_pins, o, n, acquire, {
		if (o & UM_PINS_END) {
			os_atomic_rmw_loop_give_up(return false);
		}
		n = o + 1;
	});
	return true;
}

void
um_pmap_unpin(pmap_t pmap)
{
	uint32_t *const w = &um_ext(pmap)->nr_pins;

	/* the last one: from here on pmap can be freed, and w is only a name to wake by */
	if (os_atomic_dec(w, release) == UM_PINS_END) {
		thread_wakeup((event_t)w);
	}
}

/* pmap_destroy, no reference left and its ranges removed. A pin's user needs nothing the caller may hold but the object of a range */
void
um_pmap_pins_end(pmap_t pmap)
{
	struct um_pmap_ext *x = um_ext(pmap);

	(void)os_atomic_or(&x->nr_pins, UM_PINS_END, acq_rel);
	while (os_atomic_load(&x->nr_pins, acquire) != UM_PINS_END) {
		(void)assert_wait((event_t)&x->nr_pins, THREAD_UNINT);
		if (os_atomic_load(&x->nr_pins, acquire) == UM_PINS_END) {     /* went between the two looks, maybe before anybody waited */
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

/* host-owned ranges of the pmap, a hint (no lock) */
uint64_t um_pmap_pieces(pmap_t pmap);
uint64_t
um_pmap_pieces(pmap_t pmap)
{
	return __atomic_load_n(&um_ext(pmap)->nr.nh, __ATOMIC_RELAXED);
}

/*
 * Host-owned ranges (UMNR_HOSTED, um_pmap_x86.h): private anonymous memory of the pmap's own host process, for um_hosted.c. They exist
 * only in an in-process pmap. um_nr_st[4]-[6] as in um_pmap_x86.h; here: [7] pmap_remove calls that deleted a
 * host-owned piece, [8] takes, [9] takes refused or failed, [10] longest take (ns), [11] user accesses on the address itself.
 * The host calls are set by um_hosted_enable; NULL: no host-owned ranges.
 *
 * Linux's mmap and munmap of such memory run without the pmap lock (they can take long, and Linux makes the threads of
 * a process wait for each other there). The caller holds the map or its entry until they are done, so nobody else can
 * use the addresses:
 *  - new memory: what is still queued for the process goes first, then the memory, then its record;
 *  - a delete: what is still queued goes first, then the record, then the memory;
 *  - fewer rights: as a delete, and the call returns when Linux has done it;
 *  - more rights: Linux first, then the record, so a thread that finds the right in the record finds it in Linux too.
 *    x->ho_out counts what is between its two steps, for a clone fork: the record does not tell what the clone would
 *    get. Whoever raised it lowers it: after um_ho_apply, and for more rights only once the record has them.
 */
int64_t (*um_hosted_take_op)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa, uint32_t *present);
int64_t (*um_hosted_present_op)(um_as_t as, const uint64_t (*r)[2], uint32_t n);
int64_t (*um_hosted_pages_op)(um_as_t as, const uint64_t (*r)[2], uint32_t n, uint64_t base, uint64_t *bits);
int64_t (*um_hosted_anon_op)(um_as_t as);
int64_t (*um_hosted_unshared_op)(um_as_t as, const uint64_t (*r)[2], uint32_t n);
int64_t (*um_hosted_advise_op)(um_as_t as, uint64_t va, uint64_t size, uint32_t how);
int64_t (*um_hosted_lazy_op)(um_as_t as);
int64_t (*um_ip_clone_op)(um_as_t *as, um_as_t from, const uint64_t (*r)[2], uint32_t n);
int (*um_ip_self)(um_as_t as);
#define um_hosted_tfar 1          /* a thread on a vCPU: the process's helper takes the piece */
int um_hosted_other = 1;    /* 0: another task's host-owned memory is refused */
uint64_t um_hosted_far;     /* pieces the helper took for a thread on a vCPU */

/* may the calling thread give x memory or take it away itself? */
static bool
um_ho_direct(struct um_pmap_ext *x)
{
	return x->ip && x->as_valid && um_hosted_advise_op != NULL && um_ip_self != NULL && um_ip_self(x->as) == 1;
}

#define UM_HO_OUT 16
struct um_ho_op { uint64_t va, end; uint32_t how; };    /* how: UM_HA_UNMAP, or UM_HA_PROT and the rights */

/*
 * Without a lock: tell Linux what the records say already (or will say, for more rights). x->ho_out was raised under
 * the lock. false: Linux did not do all of it. It stops at a hole, and a page can be taken out of the range meanwhile
 * (um_pmap_hosted_take: under the object lock, without the entry). Then each piece gets the rights in its record, under
 * the lock.
 */
static bool
um_ho_apply(struct um_pmap_ext *x, um_as_t as, const struct um_ho_op *v, uint32_t n)
{
	bool ok = true;

	for (uint32_t i = 0; i < n; i++) {
		if (__probable(um_hosted_advise_op(as, v[i].va, v[i].end - v[i].va, v[i].how) >= 0)) {
			continue;
		}
		const bool own = um_nr_lock(x);
		if (v[i].how == UM_HA_UNMAP) {
			um_nr_op(x, UMQ_OP_UNMAP, v[i].va, 0, v[i].end - v[i].va, 0);
		}
		for (uint32_t k = umnr_first(&x->nr, v[i].va); v[i].how != UM_HA_UNMAP && k < x->nr.n &&
		    x->nr.r[k].va < v[i].end; k++) {
			const struct umnr *const r = &x->nr.r[k];
			if (r->flags & UMNR_HOSTED) {
				um_nr_op(x, UMQ_OP_PROTECT, r->va, 0, r->end - r->va, r->hw);
			}
		}
		um_q_flush_locked(x);
		um_nr_unlock(x, own);
		ok = false;
	}
	return ok;
}

/* the change that um_ho_out_locked counted is in the records and in Linux */
static inline void
um_ho_in(struct um_pmap_ext *x)
{
	__atomic_fetch_sub(&x->ho_out, 1, __ATOMIC_RELEASE);
}

#include "um_fs_pmap.h"         /* file mappings that belong to Linux: records with UMNR_FILE */

/* map [va, va + size) to fresh private memory of the pmap's host process. The caller holds the range's map entry locked exclusive and
 * guarantees that the va range has no leaves. pa: the object's cookie range, never used before. zero: a zero piece (UMNR_ZERO), for prot without write */
kern_return_t
um_pmap_hosted_map(pmap_t pmap, uint64_t va, uint64_t size, uint64_t pa, vm_prot_t prot, bool zero)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	kern_return_t kr = KERN_FAILURE;

	if (pmap == kernel_pmap || size == 0 || ((va | size | pa) & PAGE_MASK) != 0 || pa < UM_HOSTED_PA || va + size < va ||
	    pa + size < pa || hw == 0 || (prot & VM_PROT_EXECUTE) != 0 || (zero && (hw & UMP_W) != 0)) {
		return KERN_INVALID_ARGUMENT;
	}
	if (um_hosted_take_op == NULL || um_ip_self == NULL || !um_nr_room(x, true)) {
		return KERN_FAILURE;
	}
	/*
	 * No leaf lies inside the new range: a grant is made only in vm_map_enter, for a new entry and with that locked exclusive, and an
	 * enter or remove under a live, locked entry cannot be in it.
	 */
	uint64_t st[UMNR_ST] = { 0 };
	bool own = um_nr_lock(x), direct = own && !x->destroying && um_ho_direct(x);
	if (direct) {
		const uint32_t i = umnr_first(&x->nr, va);
		const um_as_t as = x->as;
		if (i < x->nr.n && x->nr.r[i].va < va + size) {
			um_nr_unlock(x, own);
			return kr;
		}
		/* an unmap of the range still in the queue would take the new memory away */
		um_q_flush_locked(x);
		um_nr_unlock(x, own);
		direct = um_hosted_advise_op(as, va, size, (hw & UMP_W) != 0 ? UM_HA_MAP_RW : UM_HA_MAP_R) == 0;
		own = um_nr_lock(x);
	}
	if (x->ip && x->as_valid && !x->destroying && x->grands == NULL) {
		int e;
		while ((e = umnr_add_fl(&x->nr, va, va + size, pa, hw, UMNR_HOSTED | (zero ? UMNR_ZERO : 0),
		    direct ? um_nr_op_none : um_nr_op,
		    x, st)) == -2 && direct) {
			um_nr_unlock(x, own);
			(void)um_nr_room(x, true);      /* others used the room up */
			own = um_nr_lock(x);
		}
		if (e == 0) {
			x->nr_ever = true;
			kr = KERN_SUCCESS;
		}
	}
	if (__improbable(direct && kr != KERN_SUCCESS)) {
		panic("xnu-um pmap: 0x%llx+0x%llx was mapped while its entry was held", (unsigned long long)va,
		    (unsigned long long)size);
	}
	um_nr_unlock(x, own);
	um_nr_count(st);
	return kr;
}

/* the first piece at [start, end), cut to it, with a cookie in [pa, pa + size); false: none (left). Records are sorted by address */
bool
um_pmap_hosted_next(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *va, uint64_t *rpa, uint64_t *len)
{
	bool zero;

	return um_pmap_hosted_next_z(pmap, start, end, pa, size, va, rpa, len, &zero);
}

/* zero: is it a zero piece? Such a piece has no page and no charge */
bool
um_pmap_hosted_next_z(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *va, uint64_t *rpa, uint64_t *len, bool *zero)
{
	struct um_pmap_ext *x = um_ext(pmap);
	bool found = false;

	UM_LOCK_SH(x);
	for (uint32_t i = umnr_first(&x->nr, start); i < x->nr.n && x->nr.r[i].va < end && !found; i++) {
		const struct umnr *r = &x->nr.r[i];
		const uint64_t s = MAX(start, r->va), c = r->pa + (s - r->va);

		if ((r->flags & UMNR_HOSTED) && c - pa < size) {
			*va = s;
			*rpa = c;
			*len = MIN(MIN(end, r->end) - s, pa + size - c);
			*zero = (r->flags & UMNR_ZERO) != 0;
			found = true;
		}
	}
	UM_UNLOCK_SH(x);
	return found;
}

uint64_t um_hosted_take_wait;            /* longest wait for the pmap lock below, ns */
/*
 * Move one piece (part of one range, at most UM_HOSTED_TAKE pages) out of the process into the guest pages pa[]; bit i of
 * *present: page i was not all zero and is in pa[i]. On success no thread reaches the data at va and the record is gone;
 * on any failure nothing changed. Called with the object lock held: never sleeps for memory. The pmap's own lock is
 * held across the host call (um_nr_lock), so nobody sees the record without the memory or the reverse. Other programs
 * go on meanwhile, but whoever wants the global lock alone waits.
 */
kern_return_t
um_pmap_hosted_take(pmap_t pmap, uint64_t va, uint64_t cookie, uint64_t len, const uint64_t *pa, uint32_t *present)
{
	struct um_pmap_ext *x = um_ext(pmap);
	kern_return_t kr = KERN_INVALID_ARGUMENT;
	uint64_t t0;
	uint32_t i;

	if (len == 0 || ((va | len) & PAGE_MASK) != 0 || len > UM_HOSTED_TAKE * (uint64_t)PAGE_SIZE || um_hosted_take_op == NULL) {
		return kr;
	}
	(void)um_nr_room(x, false);
	t0 = um_ops->now_ns();
	const bool own = um_nr_lock(x);
	os_atomic_max(&um_hosted_take_wait, um_ops->now_ns() - t0, relaxed);
	if (!x->as_valid) {
		kr = KERN_FAILURE;
		goto out;
	}
	kr = KERN_INVALID_ADDRESS;              /* what the caller looked up is not there any more: it looks again */
	i = umnr_first(&x->nr, va);
	if (i >= x->nr.n || !(x->nr.r[i].flags & UMNR_HOSTED) || x->nr.r[i].va > va || x->nr.r[i].end < va + len ||
	    x->nr.r[i].pa + (va - x->nr.r[i].va) != cookie) {   /* unmapped since the caller looked, and va may be another range now */
		goto out;
	}
	/*
	 * A thread of the owning task normally runs in the process and does it itself. On a vCPU, or for another task (which has passed the
	 * rights checks: it has the map), the process's helper does the copy, as for every other map operation from there. The wait ends
	 * whatever the owner does: the helper is a host thread of its own, which task_suspend and signals do not reach; it takes no lock of
	 * this kernel, so not this one nor the object's; and the process goes only with the address space, in pmap_destroy, after the
	 * caller's reference to the map or its pin. An unmap needs this lock, so va cannot become other memory meanwhile.
	 */
	const bool far = um_ip_self == NULL || um_ip_self(x->as) != 1;
	if (um_ip_self == NULL || (far && (vm_map_pmap(current_task()->map) == pmap ? !um_hosted_tfar : !um_hosted_other))) {
		kr = KERN_FAILURE;
		goto out;
	}
	if ((x->nr.r[i].flags & UMNR_ZERO) != 0) {      /* um_pmap_hosted_zdrop */
		kr = KERN_INVALID_ARGUMENT;
		goto out;
	}
	if (umnr_hneed(&x->nr, va, va + len) && x->nr.n >= x->nr.cap) {
		kr = KERN_RESOURCE_SHORTAGE;
		goto out;
	}
	um_q_flush_locked(x);           /* applied when it returns (um_pmap_hosted_map) */
	*present = (x->nr.r[i].flags & UMNR_FILE) != 0; /* of a file: only the pages the program changed */
	t0 = um_ops->now_ns();
	if (um_hosted_take_op(x->as, va, len, pa, present) < 0) {
		kr = KERN_FAILURE;
		goto out;
	}
	t0 = um_ops->now_ns() - t0;
	os_atomic_add(&um_hosted_far, far, relaxed);
	os_atomic_max(&um_nr_st[10], t0, relaxed);
	(void)umnr_hcut(&x->nr, i, va, va + len);       /* has room: checked above, under this hold */
	kr = KERN_SUCCESS;
out:
	os_atomic_inc(&um_nr_st[kr == KERN_SUCCESS ? 8 : 9], relaxed);
	um_nr_unlock(x, own);
	return kr;
}

/* [va, va + len), part of one zero piece, goes: it holds nothing. The object lock is held, so never sleeps. false: no room for the split, nothing changed */
bool um_pmap_hosted_zdrop(pmap_t pmap, uint64_t va, uint64_t len);
bool
um_pmap_hosted_zdrop(pmap_t pmap, uint64_t va, uint64_t len)
{
	struct um_pmap_ext *x = um_ext(pmap);
	bool ok = true;

	(void)um_nr_room(x, false);
	const bool own = um_nr_lock(x);
	const uint32_t i = umnr_first(&x->nr, va);
	if (i < x->nr.n && x->nr.r[i].va <= va && x->nr.r[i].end >= va + len && (x->nr.r[i].flags & UMNR_ZERO) != 0) {  /* else unmapped meanwhile */
		ok = !umnr_hneed(&x->nr, va, va + len) || x->nr.n < x->nr.cap;
		if (ok) {
			um_nr_remove_locked(x, va, va + len, true);
			um_flush_tree_locked(x);
		}
	}
	um_nr_unlock(x, own);
	return ok;
}

/* of the pieces of pmap: r[0] zero pieces, r[1] their bytes, r[2] bytes the host holds in them (must be 0), r[3] all host-owned pieces. For a report */
uint64_t um_hz_again[3];         /* second looks with the lock held, bytes the first looks had found, looks without an answer or not complete */
void um_pmap_hosted_zero(pmap_t pmap, uint64_t r[4]);
void
um_pmap_hosted_zero(pmap_t pmap, uint64_t r[4])
{
	struct um_pmap_ext *x = um_ext(pmap);

	for (uint64_t at = 0;;) {
		uint64_t v[32][2];
		uint32_t n = 0;

		UM_LOCK_SH(x);
		if (!x->as_valid || x->destroying) {
			UM_UNLOCK_SH(x);
			return;
		}
		const um_as_t as = x->as;
		uint32_t i = umnr_first(&x->nr, at);
		for (; i < x->nr.n && n < 32; i++) {
			const struct umnr *q = &x->nr.r[i];
			r[3] += (q->flags & UMNR_HOSTED) != 0;
			if ((q->flags & UMNR_ZERO) != 0) {
				v[n][0] = q->va;
				v[n++][1] = q->end;
				r[1] += q->end - q->va;
			}
			at = q->end;
		}
		const bool more = i < x->nr.n;
		UM_UNLOCK_SH(x);
		r[0] += n;
		if (n != 0 && um_hosted_present_op != NULL) {
			int64_t k = um_hosted_present_op(as, (const uint64_t (*)[2])v, n);
			if (k > 0) {            /* another thread can have opened one meanwhile: only what is there with the lock held counts */
				uint32_t m = 0;
				bool cut = false;
				uint64_t w[32][2];
				os_atomic_inc(&um_hz_again[0], relaxed);
				os_atomic_add(&um_hz_again[1], (uint64_t)k, relaxed);
				UM_LOCK();
				um_q_flush_locked(x);
				for (uint32_t j = 0; j < n && x->as_valid && !x->destroying; j++) {
					for (uint32_t l = umnr_first(&x->nr, v[j][0]); l < x->nr.n && x->nr.r[l].va < v[j][1]; l++) {
						if ((x->nr.r[l].flags & UMNR_ZERO) != 0 && m == 32) {
							cut = true;
						} else if ((x->nr.r[l].flags & UMNR_ZERO) != 0) {
							w[m][0] = MAX(x->nr.r[l].va, v[j][0]);
							w[m++][1] = MIN(x->nr.r[l].end, v[j][1]);
						}
					}
				}
				k = m != 0 ? um_hosted_present_op(as, (const uint64_t (*)[2])w, m) : 0;
				UM_UNLOCK();
				os_atomic_add(&um_hz_again[2], cut, relaxed);
			}
			os_atomic_add(&um_hz_again[2], k < 0, relaxed);
			r[2] += k > 0 ? (uint64_t)k : 0;
		}
		if (!more) {
			return;
		}
	}
}

/*
 * Adds to *sum the bytes the host holds in the next piece of pmap's host-owned ranges: at most 32 of them and 16 MiB, from *at on, below end.
 * unshared: only those no other process has. bits: set bit i for the page at base + i pages, for each page counted (a plain count is not enough then). 1: there is more, 0: that was all, -1: not known. The caller keeps the pmap from going away (a pin or its map); preemption on.
 */
#define UM_PRESENT_PIECE (16ull << 20)
int
um_pmap_hosted_present(pmap_t pmap, uint64_t *at, uint64_t end, uint64_t *sum, bool unshared, uint64_t base, uint64_t *bits)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t r[32][2], left = UM_PRESENT_PIECE;
	uint32_t n = 0;

	int64_t (*const op)(um_as_t, const uint64_t (*)[2], uint32_t) = unshared ? um_hosted_unshared_op : um_hosted_present_op;

	if (bits != NULL ? um_hosted_pages_op == NULL : op == NULL) {
		return -1;
	}
	UM_LOCK_SH(x);
	if (!x->as_valid || x->destroying) {
		UM_UNLOCK_SH(x);
		return 0;
	}
	const um_as_t as = x->as;
	for (uint32_t i = umnr_first(&x->nr, *at); i < x->nr.n && x->nr.r[i].va < end && n < 32 && left != 0; i++) {
		if ((x->nr.r[i].flags & UMNR_HOSTED) && x->nr.r[i].end > *at) {
			r[n][0] = MAX(x->nr.r[i].va, *at);
			*at = r[n][1] = MIN(MIN(x->nr.r[i].end, end), r[n][0] + left);
			left -= r[n][1] - r[n][0];
			n++;
		}
	}
	UM_UNLOCK_SH(x);
	if (n == 0) {
		return 0;
	}
	const int64_t k = bits != NULL ? um_hosted_pages_op(as, r, n, base, bits) : op(as, r, n);
	if (k < 0) {
		return -1;
	}
	*sum += (uint64_t)k;
	return n == 32 || left == 0;
}

/*
 * The next host-owned piece at *at below end with a cookie in [pa, pa + size), at most UM_HOSTED_FOLD pages of it: what holds nothing goes, from the
 * process and from the records; without the write right it stays mapped, as a zero piece: no page can come. *gone: bytes that are not charged any more. *left: bytes that were not looked at, because there are too many pieces already or the
 * host would not. The caller holds the object lock, so no page comes or goes otherwise. false: no more
 */
int64_t (*um_hosted_fold_op)(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, uint64_t *bits);
bool
um_pmap_hosted_fold(pmap_t pmap, uint64_t *at, uint64_t end, uint64_t pa, uint64_t size, uint64_t *gone, uint64_t *left)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t va = 0, len = 0, bits = ~0ull;
	uint32_t hw = 0;

	(void)um_nr_room_n(x, UM_HOSTED_FOLD + 2, true);
	const bool own = um_nr_lock(x);
	for (uint32_t i = umnr_first(&x->nr, *at); i < x->nr.n && x->nr.r[i].va < end && len == 0; i++) {
		const struct umnr *r = &x->nr.r[i];
		const uint64_t v = MAX(*at, r->va), c = r->pa + (v - r->va);
		if ((r->flags & (UMNR_HOSTED | UMNR_ZERO)) == UMNR_HOSTED && c - pa < size) {
			va = v;
			len = MIN(MIN(end, r->end) - v, UM_HOSTED_FOLD * (uint64_t)PAGE_SIZE);
			hw = r->hw & (UMP_R | UMP_W);
		}
	}
	if (len == 0 || !x->as_valid || x->destroying) {
		um_nr_unlock(x, own);
		return false;
	}
	*at = va + len;
	const uint32_t np = (uint32_t)(len >> PAGE_SHIFT);
	if (um_hosted_fold_op == NULL || um_hosted_pages_op == NULL || x->nr.n > UM_HO_PIECES || x->nr.n + UM_HOSTED_FOLD + 1 > x->nr.cap || um_ip_self == NULL ||
	    /* or rights are on their way to Linux */
	    um_ip_self(x->as) != 1 || __atomic_load_n(&x->ho_out, __ATOMIC_ACQUIRE) != 0) {
		*left += len;
	} else if ((hw & UMP_W) == 0) {
		/* once the host has these rights nothing can be written to it: a look is enough, and what is not there stays so */
		const uint64_t r[1][2] = { { va, va + len } };
		um_q_flush_locked(x);
		bits = 0;
		if (um_hosted_pages_op(x->as, r, 1, va, &bits) < 0) {
			bits = ~0ull;
			*left += len;
		}
		for (uint32_t i = 0, j; i < np; i = j) {
			const uint64_t in = bits >> i & 1;
			for (j = i + 1; j < np && (bits >> j & 1) == in; j++) {
			}
			if (!in) {
				const uint64_t s = va + ptoa_64(i), e = va + ptoa_64(j);
				umnr_hzero(&x->nr, umnr_first(&x->nr, s), s, e);
				*gone += e - s;
			}
		}
	} else {
		um_q_flush_locked(x);
		if (um_hosted_fold_op(x->as, va, len, hw, &bits) < 0) {
			bits = ~0ull;
			*left += len;
		}
		x->ho_spur_thr = NULL;          /* a fault taken meanwhile does not mean that the host is behind */
		for (uint32_t i = 0, j; i < np; i = j) {
			const uint64_t in = bits >> i & 1;
			for (j = i + 1; j < np && (bits >> j & 1) == in; j++) {
			}
			if (!in) {
				const uint64_t s = va + ptoa_64(i), e = va + ptoa_64(j);
				if (!umnr_hcut(&x->nr, umnr_first(&x->nr, s), s, e)) {
					panic("xnu-um pmap: no room to cut 0x%llx-0x%llx", (unsigned long long)s, (unsigned long long)e);
				}
				*gone += e - s;
			}
		}
	}
	um_nr_unlock(x, own);
	return true;
}

/* the n changes go into the records (each lies in one host-owned piece; the caller made room). Then, without the lock,
   um_ho_apply */
static void
um_ho_out_locked(struct um_pmap_ext *x, const struct um_ho_op *v, uint32_t n)
{
	uint64_t st[UMNR_ST] = { 0 };

	um_q_flush_locked(x);                   /* what was queued for these addresses may not run after this */
	for (uint32_t k = 0; k < n; k++) {
		const uint32_t i = umnr_first(&x->nr, v[k].va);
		if (v[k].how != UM_HA_UNMAP) {
			st[5] += v[k].how == UM_HA_PROT;
			umnr_hlower(&x->nr, i, v[k].va, v[k].end, v[k].how & ~UM_HA_PROT, um_nr_op_none, x, st);
			continue;
		}
		if (__improbable(!umnr_hcut(&x->nr, i, v[k].va, v[k].end))) {
			panic("xnu-um pmap: no room to split a host-owned range for the unmap of 0x%llx-0x%llx",
			    (unsigned long long)v[k].va,
			    (unsigned long long)v[k].end);
		}
		st[4]++;
		st[7] = 1;
	}
	__atomic_fetch_add(&x->ho_out, 1, __ATOMIC_RELAXED);
	um_nr_count(st);
}

/* the changes that taking [s, *to) away (del), or lowering it to mask, means for host-owned pieces: at most UM_HO_OUT,
   then *to is less */
static uint32_t
um_ho_changes_locked(struct um_pmap_ext *x, uint64_t s, uint64_t *to, bool del, uint32_t mask,
    struct um_ho_op v[UM_HO_OUT])
{
	const uint64_t e = *to;
	uint32_t n = 0;

	for (uint32_t i = umnr_first(&x->nr, s); i < x->nr.n && x->nr.r[i].va < e; i++) {
		const struct umnr *const r = &x->nr.r[i];
		if ((r->flags & UMNR_HOSTED) == 0 || (!del && (r->hw & mask) == r->hw)) {
			continue;
		}
		if (n == UM_HO_OUT) {
			*to = r->va;
			break;
		}
		v[n++] = (struct um_ho_op){ MAX(r->va, s), MIN(r->end, e),
			del ? UM_HA_UNMAP : UM_HA_PROT | (r->hw & mask) };
	}
	return n;
}

/* a delete (vm_map_delete, which holds the entry): remove the first piece at [start, end) with a cookie in [pa, pa +
   size); false: none (left). Adds what it was charged to *charged. May wait for memory */
bool
um_pmap_hosted_cut(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *charged)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t s = 0, e = 0;
	bool zero = false, own;

	for (;;) {
		own = um_nr_lock(x);
		s = e = 0;
		for (uint32_t i = umnr_first(&x->nr, start); i < x->nr.n && x->nr.r[i].va < end && e == 0; i++) {
			const struct umnr *r = &x->nr.r[i];
			const uint64_t v = MAX(start, r->va), c = r->pa + (v - r->va);
			if ((r->flags & UMNR_HOSTED) && c - pa < size) {
				s = v;
				e = MIN(end, r->end);
				zero = (r->flags & UMNR_ZERO) != 0;
			}
		}
		if (e == 0 || x->nr.n < x->nr.cap || !umnr_hneed(&x->nr, s, e)) {
			break;
		}
		um_nr_unlock(x, own);
		(void)um_nr_room(x, true);      /* as um_pmap_remove: the split waits for memory */
	}
	if (e != 0 && own && um_ho_direct(x)) {
		const struct um_ho_op v = { s, e, UM_HA_UNMAP };
		um_ho_out_locked(x, &v, 1);
		const um_as_t as = x->as;
		um_nr_unlock(x, own);
		(void)um_ho_apply(x, as, &v, 1);
		um_ho_in(x);
	} else {
		if (e != 0) {
			um_nr_remove_locked(x, s, e, true);     /* no leaf lies inside a host-owned piece */
			um_flush_tree_locked(x);
		}
		um_nr_unlock(x, own);
	}
	*charged += zero ? 0 : e - s;
	return e != 0;
}

/*
 * Advice (UM_HA_*) for the host-owned pieces at [start, end) with a cookie in [pa, pa + size), by a thread of the process. The host call is made without
 * the pmap lock, so for FREE and DROP the caller holds the map entry: nobody unmaps the range and gives its address to something else.
 * SETTLE loses no data wherever it goes. -1: the host refused (nothing is lost then).
 */
int
um_pmap_hosted_advise(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint32_t how)
{
	const um_as_t as = um_pmap_ip(pmap);
	uint64_t va, rpa, len;
	int r = 0;

	if (um_hosted_advise_op == NULL || as == 0) {
		return -1;
	}
	if (how == UM_HA_FILL) {                /* the range can be on its way still, and a page needs a place */
		struct um_pmap_ext *const x = um_ext(pmap);
		UM_LOCK();
		um_q_flush_locked(x);
		UM_UNLOCK();
	}
	while (start < end) {
		if (!um_pmap_hosted_next(pmap, start, end, pa, size, &va, &rpa, &len)) {
			break;
		}
		r = um_hosted_advise_op(as, va, len, how) < 0 ? -1 : r;
		start = va + len;
	}
	return r;
}

/* the caller keeps the pmap from going away */
/* all private anonymous memory of pmap's process: never less than what the host holds of its host-owned ranges. -1: not known. pmap is pinned */
int64_t
um_pmap_hosted_anon(pmap_t pmap)
{
	const um_as_t as = um_pmap_ip(pmap);

	return um_hosted_anon_op != NULL && as != 0 ? um_hosted_anon_op(as) : -1;
}

/* was it found to have too many pieces? True once for each time it was; *n: how many now */
bool
um_pmap_hosted_many(pmap_t pmap, uint32_t *n)
{
	struct um_pmap_ext *x = um_ext(pmap);

	*n = __atomic_load_n(&x->nr.n, __ATOMIC_RELAXED);
	return __atomic_load_n(&x->nr_many, __ATOMIC_RELAXED) && __atomic_exchange_n(&x->nr_many, false, __ATOMIC_RELAXED);
}

/* what um_hosted_room.c keeps for each program */
uint64_t *
um_pmap_hosted_seen(pmap_t pmap)
{
	return &um_ext(pmap)->ho_seen;
}

int64_t
um_pmap_hosted_lazy(pmap_t pmap)
{
	const um_as_t as = um_pmap_ip(pmap);

	return um_hosted_lazy_op != NULL && as != 0 ? um_hosted_lazy_op(as) : -1;
}

/* the host-owned pieces of pmap by address: va, end, cookie, rights and UM_HP_ZERO. How many there are; the first max go into r */
uint32_t
um_pmap_hosted_list(pmap_t pmap, uint64_t (*r)[4], uint32_t max)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t n = 0;

	UM_LOCK_SH(x);
	for (uint32_t i = 0; i < x->nr.n; i++) {
		const struct umnr *q = &x->nr.r[i];
		if ((q->flags & UMNR_HOSTED) == 0) {
			continue;
		}
		if (n < max) {
			r[n][0] = q->va;
			r[n][1] = q->end;
			r[n][2] = q->pa;
			r[n][3] = q->hw | ((q->flags & UMNR_ZERO) != 0 ? UM_HP_ZERO : 0);
		}
		n++;
	}
	UM_UNLOCK_SH(x);
	return n;
}

/*
 * Fork by clone (um_hosted.c). Are the pieces listed still all there are, whole and with the same rights? A cookie is used once, a piece that is
 * taken or removed leaves the array under this lock with its memory, and while the gate is up no piece is added and none gets rights back.
 * So yes, asked twice, means that nothing happened to any of them in between.
 */
bool
um_pmap_hosted_same(pmap_t pmap, const uint64_t (*r)[4], uint32_t n)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t k = 0;

	UM_LOCK_SH(x);
	bool ok = x->ip && x->as_valid && !x->destroying && x->ho_out == 0;
	if (ok) {
		um_q_flush_locked(x);           /* rights lowered while no thread of the process ran can still be queued: the clone must not have more than r says */
	}
	for (uint32_t i = 0; i < x->nr.n && ok; i++) {
		const struct umnr *q = &x->nr.r[i];
		if ((q->flags & UMNR_HOSTED) != 0) {
			ok = k < n && q->va == r[k][0] && q->end == r[k][1] && q->pa == r[k][2] && (q->hw | ((q->flags & UMNR_ZERO) != 0 ? UM_HP_ZERO : 0)) == r[k][3];
			k++;
		}
	}
	UM_UNLOCK_SH(x);
	return ok && k == n;
}

static void um_replay_locked(struct um_pmap_ext *x);

/* the new pmap of a fork, which nobody uses yet, gets the clone's address space; the memory of the n ranges is in it already.
 * false: as still belongs to the caller */
bool
um_pmap_hosted_adopt(pmap_t pmap, um_as_t as, const uint64_t (*r)[4], uint32_t n)
{
	struct um_pmap_ext *x = um_ext(pmap);
	bool ok;

	if (pmap == kernel_pmap || !um_nr_room_n(x, n + 2, true)) {
		return false;
	}
	UM_LOCK();
	ok = !x->as_valid && !x->destroying && x->grands == NULL && x->nr.n == 0;
	if (ok) {
		x->as = as;
		x->ip = true;
		x->as_valid = true;
		umq_reset(&x->q);
		um_replay_locked(x);
		for (uint32_t i = 0; i < n; i++) {
			if (umnr_add_fl(&x->nr, r[i][0], r[i][1], r[i][2], (uint32_t)r[i][3], UMNR_HOSTED, um_nr_op_none, x, um_nr_st) != 0) {
				panic("xnu-um pmap: range %u of a cloned address space does not fit", i);
			}
		}
		x->nr_ever = true;
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	return ok;
}

/* um_ho_adopt.h. The memory comes before its record, and the lock is not held while the pages are copied: the caller holds the entry, nothing
 * is mapped there, and nobody else maps or unmaps anything in it. Without the write right the pages that are 0 become zero pieces */
int64_t (*um_hosted_give_op)(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, const uint64_t *pa);
kern_return_t
um_pmap_hosted_give(pmap_t pmap, uint64_t va, uint64_t size, uint64_t cookie, vm_prot_t prot, const uint64_t *pa)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	uint64_t st[UMNR_ST] = { 0 };
	const uint32_t np = (uint32_t)(size >> PAGE_SHIFT);
	const bool ro = (hw & UMP_W) == 0;
	uint32_t runs = 1;

	for (uint32_t i = 1; i < np && ro; i++) {
		runs += (pa[i] != 0) != (pa[i - 1] != 0);
	}
	if (pmap == kernel_pmap || size == 0 || ((va | size | cookie) & PAGE_MASK) != 0 || cookie < UM_HOSTED_PA || hw == 0 ||
	    (prot & VM_PROT_EXECUTE) != 0 || um_hosted_give_op == NULL || !um_nr_room_n(x, runs + 1, true)) {
		return KERN_FAILURE;
	}
	bool own = um_nr_lock(x);
	const bool ok = x->ip && x->as_valid && !x->destroying && x->grands == NULL;
	const um_as_t as = x->as;
	if (ok) {
		um_q_flush_locked(x);           /* an unmap of the range still in the queue would take the new memory away */
	}
	um_nr_unlock(x, own);
	if (!ok) {
		return KERN_FAILURE;
	}
	disable_preemption();                   /* the host holds a lock of the process meanwhile that others want with the pmap lock held */
	const uint64_t t0 = um_ops->now_ns();
	const int64_t r = um_hosted_give_op(as, va, size, hw, pa);
	os_atomic_max(&um_ha_n[UM_HA_N_GIVENS], um_ops->now_ns() - t0, relaxed);
	enable_preemption();
	if (r < 0) {
		return KERN_FAILURE;            /* nothing is there */
	}
	for (uint32_t i = 0; i < np;) {
		int e = 0;
		own = um_nr_lock(x);
		while (i < np && e == 0) {
			uint32_t j = ro ? i + 1 : np;
			while (j < np && (pa[j] != 0) == (pa[i] != 0)) {
				j++;
			}
			e = umnr_add_fl(&x->nr, va + ptoa_64(i), va + ptoa_64(j), cookie + ptoa_64(i), hw, UMNR_HOSTED | (ro && pa[i] == 0 ? UMNR_ZERO : 0), um_nr_op_none,
			    x, st);
			i = e == 0 ? j : i;
		}
		x->nr_ever = true;
		um_nr_unlock(x, own);
		if (e == -1) {
			panic("xnu-um pmap: 0x%llx-0x%llx was mapped while its entry was held", (unsigned long long)va, (unsigned long long)(va + size));
		}
		if (e == -2) {
			(void)um_nr_room_n(x, runs + 1, true);  /* others used the room up */
		}
	}
	__atomic_fetch_add(&um_nr_st[0], st[0], __ATOMIC_RELAXED);
	return KERN_SUCCESS;
}

/* host-owned piece i gets the rights hw, Linux first. The lock is given up meanwhile; the caller holds the entry and
   the object */
static bool
um_ho_raise_locked(struct um_pmap_ext *x, bool *own, uint32_t i, uint32_t hw)
{
	const struct umnr r = x->nr.r[i];
	const struct um_ho_op v = { r.va, r.end, UM_HA_PROT | hw };
	const um_as_t as = x->as;

	if (!*own || !um_ho_direct(x)) {
		x->nr.r[i].hw = hw;
		um_nr_op(x, UMQ_OP_PROTECT, r.va, 0, r.end - r.va, hw);
		um_flush_tree_locked(x);
		return true;
	}
	um_q_flush_locked(x);
	__atomic_fetch_add(&x->ho_out, 1, __ATOMIC_RELAXED);
	um_nr_unlock(x, *own);
	const bool ok = um_ho_apply(x, as, &v, 1);
	*own = um_nr_lock(x);
	const uint32_t k = umnr_first(&x->nr, r.va);
	const bool same = ok && k < x->nr.n && x->nr.r[k].va == r.va && x->nr.r[k].end == r.end &&
	    x->nr.r[k].pa == r.pa && x->nr.r[k].flags == r.flags;
	if (same) {
		x->nr.r[k].hw = hw;
	}
	um_ho_in(x);
	return same;
}

/*
 * vm_map_protect: the host-owned pieces of [start, end) with a cookie in [pa, pa + size) get the rights prot now, so no
 * fault asks for them. A zero piece does not: a write to it needs memory. Nor does one that goes on outside the entry.
 * The caller holds the entry and the object.
 */
void
um_pmap_hosted_up(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	bool own = um_nr_lock(x);

	for (uint64_t at = start; at < end && x->as_valid && !x->destroying;) {
		const uint32_t i = umnr_first(&x->nr, at);
		if (i >= x->nr.n || x->nr.r[i].va >= end) {
			break;
		}
		const struct umnr r = x->nr.r[i];
		at = r.end;
		if ((r.flags & (UMNR_HOSTED | UMNR_ZERO)) == UMNR_HOSTED && r.pa - pa < size && r.va >= start &&
		    r.end <= end && (r.hw & hw) != hw) {
			(void)um_ho_raise_locked(x, &own, i, hw);
		}
	}
	um_nr_unlock(x, own);
}

/* the host-owned piece at va, which lies inside [start, end), gets the rights prot it had lost. The caller holds the entry, whose rights these
 * are. false: no such piece, or it has them. A zero piece never gets the write right: its part in [start, end) goes, and the caller finds a hole */
bool
um_pmap_hosted_raise(pmap_t pmap, uint64_t va, uint64_t start, uint64_t end, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	bool done = false;

	(void)um_nr_room(x, false);
	bool own = um_nr_lock(x);
	const uint32_t i = umnr_first(&x->nr, va);
	if (x->as_valid && !x->destroying && i < x->nr.n && x->nr.r[i].va <= va && (x->nr.r[i].flags & UMNR_ZERO) != 0 && (hw & UMP_W) != 0) {
		const uint64_t s = MAX(start, x->nr.r[i].va), e = MIN(end, x->nr.r[i].end);
		if (!umnr_hneed(&x->nr, s, e) || x->nr.n < x->nr.cap) {         /* else it stays, and stock's fault takes the page */
			um_nr_remove_locked(x, s, e, true);
			um_flush_tree_locked(x);
		}
	} else if (x->as_valid && !x->destroying && i < x->nr.n && x->nr.r[i].va <= va && (x->nr.r[i].flags & UMNR_HOSTED) && x->nr.r[i].va >= start &&
	    x->nr.r[i].end <= end && (x->nr.r[i].hw & hw) != hw) {
		done = um_ho_raise_locked(x, &own, i, hw);
	} else if (x->as_valid && !x->destroying && i < x->nr.n && x->nr.r[i].va <= va && (x->nr.r[i].flags & UMNR_HOSTED) && (x->nr.r[i].hw & hw) == hw) {
		/* another thread opened or raised it first: go back, once. The same thread at the same address again: the host is really behind */
		void *const t = (void *)current_thread();
		done = !(x->ho_spur_va == va && x->ho_spur_thr == t);
		x->ho_spur_va = va;
		x->ho_spur_thr = done ? t : NULL;
		os_atomic_add(&um_ha_n[UM_HA_N_SPUR], done, relaxed);
	}
	um_nr_unlock(x, own);
	return done;
}

/* the last case of um_pmap_hosted_raise without the map entry: a look, so that the threads behind the one that opened a
   range do not queue for it */
bool
um_pmap_hosted_there(pmap_t pmap, uint64_t va, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	bool there = false;

	UM_LOCK_SH(x);
	const uint32_t i = umnr_first(&x->nr, va);
	if (x->as_valid && !x->destroying && i < x->nr.n && x->nr.r[i].va <= va &&
	    (x->nr.r[i].flags & (UMNR_HOSTED | UMNR_ZERO)) == UMNR_HOSTED &&
	    (x->nr.r[i].hw & hw) == hw) {
		void *const t = (void *)current_thread();
		/* if so um_pmap_hosted_raise is to see it too: the mark stays */
		there = !(x->ho_spur_va == va && x->ho_spur_thr == t);
		if (there) {
			x->ho_spur_va = va;
			x->ho_spur_thr = t;
			os_atomic_inc(&um_ha_n[UM_HA_N_SPUR], relaxed);
		}
	}
	UM_UNLOCK_SH(x);
	return there;
}

/*
 * pmaps whose sweep is due, each once, oldest first (um_hosted.c's due look). No reference: pmap_destroy takes one off
 * the list under the same hold of UM_LOCK that marks it destroying, and the look takes a reference under that lock.
 */
static queue_head_t um_ho_due_q = { &um_ho_due_q, &um_ho_due_q };
static uint64_t um_ho_due_gen;

void
um_pmap_ho_due_set(pmap_t pmap)
{
	struct um_pmap_ext *const x = um_ext(pmap);

	if (os_atomic_load(&x->ho_due, relaxed) && os_atomic_load(&x->ho_listed, relaxed)) {
		return;                         /* only a sweep clears the mark, and it covers what came before */
	}
	UM_LOCK();
	if (!x->destroying) {
		os_atomic_store(&x->ho_due, true, relaxed);
		if (!x->ho_listed) {
			os_atomic_store(&x->ho_listed, true, relaxed);
			x->ho_gen = ++um_ho_due_gen;
			queue_enter(&um_ho_due_q, x, struct um_pmap_ext *, ho_link);
		}
	}
	UM_UNLOCK();
}

/* the point a look ends at: what was put on the list after this is for the next look */
uint64_t
um_pmap_ho_due_mark(void)
{
	return os_atomic_load(&um_ho_due_gen, relaxed);
}

/* the oldest on the list if it came before mark, taken off and with a reference (pmap_destroy gives it back) */
pmap_t
um_pmap_ho_due_pop(uint64_t mark)
{
	pmap_t p = PMAP_NULL;

	UM_LOCK();
	if (!queue_empty(&um_ho_due_q)) {
		struct um_pmap_ext *const x = (struct um_pmap_ext *)(void *)queue_first(&um_ho_due_q);
		if (x->ho_gen <= mark) {
			queue_remove(&um_ho_due_q, x, struct um_pmap_ext *, ho_link);
			os_atomic_store(&x->ho_listed, false, relaxed);
			os_ref_retain_locked(&x->pmap->ref_count);      /* listed: not destroying, so not 0 */
			p = x->pmap;
		}
	}
	UM_UNLOCK();
	return p;
}

/* its threads have not been told after all: the next look tells them */
void
um_pmap_ho_untold(pmap_t pmap)
{
	os_atomic_store(&um_ext(pmap)->ho_told, false, relaxed);
}

/* the pid of the task whose map has pmap: noted when a thread of it is made, at an exec's new map, and on its way to
   user mode (no lock; compared only) */
void
um_pmap_ho_owner_set(pmap_t pmap, int pid)
{
	struct um_pmap_ext *const x = um_ext(pmap);

	if (os_atomic_load(&x->ho_pid, relaxed) != pid) {
		os_atomic_store(&x->ho_pid, pid, relaxed);
	}
}

/* its owner's pid as noted; missed > 0: a look found none (the looks in a row are counted), < 0: it found it */
uint32_t
um_pmap_ho_owner(pmap_t pmap, int *pid, int missed)
{
	struct um_pmap_ext *const x = um_ext(pmap);

	*pid = os_atomic_load(&x->ho_pid, relaxed);
	if (missed > 0) {
		x->ho_missed = (uint8_t)MIN(x->ho_missed + 1, 255);
	} else if (missed < 0) {
		x->ho_missed = 0;
	}
	return x->ho_missed;
}

/* take: true at most once a second */
int
um_pmap_ho_due(pmap_t pmap, bool take)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t ns = 0;

	if (pmap == kernel_pmap || !os_atomic_load(&x->ho_due, relaxed)) {
		return 0;
	}
	if (!take) {
		return !os_atomic_xchg(&x->ho_told, true, relaxed);
	}
	{
		const uint64_t now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - x->ho_due_t, &ns);
		os_atomic_store(&x->ho_told, false, relaxed);
		if (x->ho_due_t != 0 && ns < NSEC_PER_SEC) {
			return -1;
		}
		x->ho_due_t = now;
		os_atomic_store(&x->ho_due, false, relaxed);
	}
	return 1;
}

/* what is mapped, charged or not (um_hofk_begin: is there anything at all?) */
uint64_t
um_pmap_hosted_bytes(pmap_t pmap)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint64_t b = 0;

	UM_LOCK_SH(x);
	for (uint32_t i = 0; i < x->nr.n; i++) {
		b += (x->nr.r[i].flags & UMNR_HOSTED) ? x->nr.r[i].end - x->nr.r[i].va : 0;
	}
	UM_UNLOCK_SH(x);
	return b;
}

static void
um_remove_range_locked(struct um_pmap_ext *x, uint64_t s, uint64_t e, bool del)
{
	struct um_remove_ctx c = { .x = x };

	if (__improbable(x->nr.n != 0) && s < e) {
		um_nr_remove_locked(x, s, e, del);
	}
	if (x->pt.root == NULL || s >= e) {
		return;
	}
	(void)umpt_visit(&x->pt, s, e, um_remove_cb, &c);
	um_krun_flush(&c.krun);
}

/* ======================================================================================
 * bootstrap / init
 * ====================================================================================== */
static uint64_t um_kheap_base, um_kheap_size;
static uint64_t um_kbasement_base, um_kbasement_size;

void
pmap_bootstrap(
	__unused vm_offset_t    load_start,
	__unused boolean_t      IA32e)
{
	struct umk_layout l;
	void *va = NULL;
	uint64_t size;

	um_pmap_rw = 0;
	for (unsigned i = 0; i < UM_PHYS_LOCKS; i++) {
		simple_lock_init(&um_phys_locks[i], 0);
	}

	vm_last_addr = VM_MAX_KERNEL_ADDRESS;

	/* ---- kernel pmap ---- */
	um_kernel_ext.pmap = kernel_pmap;
	um_kernel_ext.is_kernel = true;
	os_ref_init(&kernel_pmap->ref_count, NULL);
#if DEVELOPMENT || DEBUG
	kernel_pmap->nx_enabled = TRUE;
#endif
	kernel_pmap->pm_task_map = TASK_MAP_64BIT;
	kernel_pmap->pm_obj = (vm_object_t) NULL;
	kernel_pmap->pm_pml4 = (pml4_entry_t *)(void *)&um_kernel_ext;
	kernel_pmap->pm_upml4 = NULL;
	kernel_pmap->pm_cr3 = um_cr3_token;
	kernel_pmap->pm_ucr3 = um_cr3_token;
	kernel_pmap->pm_eptp = 0;
	um_cr3_token += PAGE_SIZE;

	/* pv heads for the managed region (physically contiguous, accessed through the physmap) */
	if (pmap_memory_region_count != 1) {
		um_fatal("pmap_bootstrap: expected one memory region (um_vm_init.c)");
	}
	um_pvh_base = pmap_memory_regions[0].base;
	um_pvh_n = pmap_memory_regions[0].end - pmap_memory_regions[0].base + 1;
	{
		uint64_t bytes = (uint64_t)um_pvh_n * sizeof(struct umpv_head);
		uint32_t np = (uint32_t)atop_64(round_page_64(bytes));
		ppnum_t first = um_pmap_steal_contig(np);
		if (first == 0) {
			um_fatal("pmap_bootstrap: cannot steal the pv head table");
		}
		um_pvh = (struct umpv_head *)um_phystokv(ptoa_64(first));
		bzero(um_pvh, ptoa_64(np));
	}

	UM_LOCK();
	um_pool_steal_locked(UM_TPOOL_EARLY, 0);
	if (umpt_init(&um_kernel_ext.pt, PAGE_SHIFT, &um_tbl_allocator) != 0) {
		UM_UNLOCK();
		um_fatal("pmap_bootstrap: cannot allocate the kernel radix root");
	}
	UM_UNLOCK();

	/* ---- kernel VA: basement (kext submap) + one big heap reservation ---- */
	umk_layout_compute(&l, UM_KWIN_BASE, UM_KWIN_END, VM_MIN_KERNEL_AND_KEXT_ADDRESS,
	    um_bi.kernel_va, um_bi.kernel_size, I386_LPGBYTES);
	if (l.basement_size != 0) {
		/* host first-fit from the window base: succeeds only if the host window includes the basement */
		void *b = um_ops->kmem_reserve(l.basement_size, PAGE_SIZE);
		if (b == (void *)(uintptr_t)l.basement_start) {
			um_kbasement_base = l.basement_start;
			um_kbasement_size = l.basement_size;
		} else {
			um_early_putx("pmap_bootstrap: WARNING kext basement not reservable at ", l.basement_start);
			um_early_putx("pmap_bootstrap:   kmem_reserve returned ", (uint64_t)(uintptr_t)b);
		}
	}
	for (size = l.heap_size_max; size >= (1ull << 30); size >>= 1) {
		va = um_ops->kmem_reserve(size, I386_LPGBYTES);
		if (va != NULL) {
			break;
		}
	}
	if (va == NULL) {
		um_fatal("pmap_bootstrap: kmem_reserve of the kernel heap failed");
	}
	um_kheap_base = (uint64_t)(uintptr_t)va;
	um_kheap_size = size;
	um_klazy_init();
	if (um_kheap_base < VM_MIN_KERNEL_AND_KEXT_ADDRESS || um_kheap_base + size - 1 > VM_MAX_KERNEL_ADDRESS) {
		um_early_putx("pmap_bootstrap: heap reservation ", um_kheap_base);
		um_fatal("pmap_bootstrap: heap reservation outside [VM_MIN_KERNEL_AND_KEXT_ADDRESS, VM_MAX_KERNEL_ADDRESS]");
	}
	/*
	 * kmem_init(virtual_avail, virtual_end) builds kernel_map = [VM_MIN_KERNEL_AND_KEXT_ADDRESS, virtual_end)
	 * and reserves everything below virtual_avail (image, host kexts, basement; kext_alloc_init then
	 * overwrites its piece of the basement). So every VA kernel_map can hand out is inside a host
	 * reservation, as kmem_map_phys requires.
	 */
	virtual_avail = (vm_offset_t)um_kheap_base;
	virtual_end = (vm_offset_t)(um_kheap_base + um_kheap_size);
	vm_last_addr = virtual_end;

	kprintf("xnu-um pmap: image [0x%llx, 0x%llx) pa 0x%llx, heap [0x%llx, 0x%llx), basement [0x%llx, +0x%llx)\n",
	    um_bi.kernel_va, um_bi.kernel_va + um_bi.kernel_size, um_bi.kernel_pa,
	    um_kheap_base, um_kheap_base + um_kheap_size, um_kbasement_base, um_kbasement_size);

	pmap_cpu_init();

#if MACH_ASSERT
	PE_parse_boot_argn("pmap_asserts", &pmap_asserts_enabled, sizeof(pmap_asserts_enabled));
	PE_parse_boot_argn("pmap_stats_assert", &pmap_stats_assert, sizeof(pmap_stats_assert));
#endif
}

void
pmap_virtual_space(
	vm_offset_t *startp,
	vm_offset_t *endp)
{
	*startp = virtual_avail;
	*endp = virtual_end;
}

static zone_t pmap_zone;

void
pmap_init(void)
{
	ppnum_t pn;

	pmap_zone = zone_create_ext("pmap", sizeof(struct pmap),
	    ZC_NOENCRYPT | ZC_ZFREE_CLEARMEM, ZONE_ID_PMAP, NULL);

	UM_LOCK();
	for (pn = pmap_memory_regions[0].base; pn <= pmap_memory_regions[0].end; pn++) {
		um_pvh[pn - um_pvh_base].attrs |= UMPV_MANAGED;
	}
	last_managed_page = pmap_memory_regions[0].end;
	um_vm_ready = true;
	pmap_initialized = TRUE;
	UM_UNLOCK();
	kprintf("xnu-um pmap: init, %u managed pages, %u early table pages free\n", um_pvh_n, um_tfree_n);
}

void
pmap_cpu_init(void)
{
	cpu_data_t *cdp = current_cpu_datap();

	cdp->cpu_kernel_cr3 = kernel_pmap->pm_cr3;
	if (cdp->cd_shadow != NULL) {          /* no doublemap shadow on xnu-um unless the boot code made one */
		((cpu_data_t *)cdp->cd_shadow)->cpu_kernel_cr3 = cdp->cpu_kernel_cr3;
	}
	cdp->cpu_active_cr3 = kernel_pmap->pm_cr3;
	cdp->cpu_tlb_invalid = 0;
	cdp->cpu_task_map = TASK_MAP_64BIT;
	cdp->cpu_pmap_pcid_enabled = FALSE;
}

/* pmap_cpu_init's per-CPU fields for a slot that is never started (um_slot.c) */
void um_pmap_slot_cpu_init(cpu_data_t *cdp);
void
um_pmap_slot_cpu_init(cpu_data_t *cdp)
{
	cdp->cpu_kernel_cr3 = kernel_pmap->pm_cr3;
	cdp->cpu_active_cr3 = kernel_pmap->pm_cr3;
	cdp->cpu_tlb_invalid = 0;
	cdp->cpu_task_map = TASK_MAP_64BIT;
	cdp->cpu_pmap_pcid_enabled = FALSE;
}

void
pmap_lowmem_finalize(void)
{
	/* no low memory below the kernel on xnu-um (RAM starts at phys_base) */
}

void
mapping_adjust(void)
{
}

void
mapping_free_prime(void)
{
}

void
compute_pmap_gc_throttle(void *arg __unused)
{
}

/* ======================================================================================
 * create / destroy
 * ====================================================================================== */
pmap_t
pmap_create_options(
	ledger_t        ledger,
	vm_map_size_t   sz,
	unsigned int    flags)
{
	pmap_t p;
	struct um_pmap_ext *x;

	if (sz != 0) {
		return PMAP_NULL;
	}
	if ((flags & ~(PMAP_CREATE_KNOWN_FLAGS)) != 0 || (flags & PMAP_CREATE_EPT)) {
		return PMAP_NULL;
	}
	p = zalloc_flags(pmap_zone, Z_WAITOK | Z_ZERO);
	x = kalloc_type(struct um_pmap_ext, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	x->pmap = p;
	x->nest = x->nest_inline;

	os_ref_init(&p->ref_count, NULL);
#if DEVELOPMENT || DEBUG
	p->nx_enabled = 1;
#endif
	p->pm_shared = FALSE;
	ledger_reference(ledger);
	p->ledger = ledger;
	p->pm_task_map = ((flags & PMAP_CREATE_64BIT) ? TASK_MAP_64BIT : TASK_MAP_32BIT);
	p->pagezero_accessible = FALSE;
	p->pm_vm_map_cs_enforced = FALSE;
	p->pm_eptp = 0;
	p->pm_pml4 = (pml4_entry_t *)(void *)x;
	p->pm_upml4 = NULL;
#if MACH_ASSERT
	p->pmap_stats_assert = TRUE;
	p->pmap_pid = 0;
	strlcpy(p->pmap_procname, "<nil>", sizeof(p->pmap_procname));
#endif

	for (;;) {
		(void)um_reserve(1, 0, true);
		UM_LOCK();
		int r = umpt_init(&x->pt, PAGE_SHIFT, &um_tbl_allocator);
		if (r == 0) {
			p->pm_cr3 = um_cr3_token;
			p->pm_ucr3 = um_cr3_token;
			um_cr3_token += PAGE_SIZE;
		}
		UM_UNLOCK();
		if (r == 0) {
			break;
		}
	}
	return p;
}

pmap_t
pmap_create_wrapper(int flags);
pmap_t
pmap_create_wrapper(int flags)
{
	return pmap_create_options(NULL, 0, (unsigned int)flags);
}

static void
um_unnest_all_locked(struct um_pmap_ext *g, struct um_grand_link **freelist);
static void
um_unmirror_locked(struct um_pmap_ext *g, struct um_pmap_ext *sub, uint64_t s, uint64_t e);

void
pmap_destroy(pmap_t p)
{
	struct um_pmap_ext *x;
	struct um_grand_link *fl = NULL;
	os_ref_count_t c;
	bool had_as;
	um_as_t as;

	if (p == PMAP_NULL) {
		return;
	}
	x = um_ext(p);
	UM_LOCK();
	c = os_ref_release_locked(&p->ref_count);
	if (c != 0) {
		UM_UNLOCK();
		return;
	}
	x->destroying = true;
	if (x->ho_listed) {                     /* off the due list in this same hold */
		queue_remove(&um_ho_due_q, x, struct um_pmap_ext *, ho_link);
		os_atomic_store(&x->ho_listed, false, relaxed);
	}
	/*
	 * Nothing more goes to x's own host AS, which is destroyed below. Its queue may hold ops deferred while no
	 * vCPU ran x (um_q_sync_locked), e.g. a MAP of a DAX window page whose extent the host has dropped since (the
	 * map was torn down without pmap cleanup, then the file's pager went away): sent here, together with the UNMAP
	 * of the removal, the host refused it (as_batch EINVAL, seen at a CPUS=4 shutdown).
	 */
	had_as = x->as_valid;
	as = x->as;
	um_as_t pre = x->as_pre;   /* prepared (fork, exec) but never run */
	x->as_pre = 0;
	x->as_valid = false;
	umq_reset(&x->q);
	/* as grand: drop nested ranges; as subord: detach from every grand */
	um_unnest_all_locked(x, &fl);
	while (x->grands != NULL) {
		struct um_grand_link *l = x->grands;
		struct um_pmap_ext *g = l->grand;
		um_nest_wbegin(g);
		for (uint32_t i = 0; i < g->nnest;) {
			if (g->nest[i].subord == x) {
				um_unmirror_locked(g, x, g->nest[i].start, g->nest[i].end);
				g->nest[i] = g->nest[--g->nnest];
			} else {
				i++;
			}
		}
		um_nest_wend(g);
		um_q_sync_locked(g);
		x->grands = l->next;
		l->next = fl;
		fl = l;
	}
	um_remove_range_locked(x, 0, ~0ull, true);
	umq_reset(&x->q);
	um_cio_quiesce();       /* a lockless copy in a grand may still walk x's tables (looked up before the detach) */
	umpt_destroy(&x->pt);
	struct umnr *nr = x->nr.r;
	uint32_t nrcap = x->nr.cap;
	x->nr.r = NULL;
	x->nr.n = x->nr.cap = x->nr.nh = 0;
	UM_UNLOCK();
	if (nr != NULL) {
		kfree_data(nr, nrcap * sizeof(*nr));
	}
	const bool native = x->nr_ever || x->hp.np != NULL;     /* a slot without a range: its first map failed */
	if (native) {
		um_pmap_pins_end(p);            /* before the host address space goes; may sleep */
		if (__improbable(um_fs_on)) {
			um_fs_pmap_gone(p);     /* no new pin, no thread left: the files forget p */
		}
	}

	if (had_as && __improbable(um_ops->as_destroy(as) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle", (unsigned long long)as);
	}
	if (pre != 0 && __improbable(um_ops->as_destroy(pre) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle", (unsigned long long)pre);
	}
	if (native) {                           /* the host address space is gone: window memory that waited for it is free now */
		extern void um_native_pmap_gone(pmap_t pmap);
		um_native_pmap_gone(p);         /* um_native.c forgets p before it is freed */
		um_shm_pmap_gone(p);
	}
	while (fl != NULL) {
		struct um_grand_link *n = fl->next;
		kfree_type(struct um_grand_link, fl);
		fl = n;
	}
	ledger_dereference(p->ledger);
	p->pm_pml4 = NULL;
	if (x->nestcap != 0) {
		kfree_data(x->nest, x->nestcap * sizeof(struct umnest_range));
	}
	kfree_type(struct um_pmap_ext, x);
	zfree(pmap_zone, p);
}

void
pmap_reference(pmap_t p)
{
	if (p != PMAP_NULL) {
		UM_LOCK();
		os_ref_retain_locked(&p->ref_count);
		UM_UNLOCK();
	}
}

void
pmap_require(pmap_t pmap)
{
	if (pmap != kernel_pmap) {
		zone_id_require(ZONE_ID_PMAP, sizeof(struct pmap), pmap);
	}
}

/* ======================================================================================
 * user address spaces (um_trap.c interface)
 * ====================================================================================== */
struct um_replay_ctx {
	struct um_pmap_ext *dst;
};

static int
um_replay_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_replay_ctx *c = ctx;
	umpt_entry_t e = *slot;

	if ((e & UMPT_VALID) && umpt_hwprot(e) != 0) {
		um_q_push_locked(c->dst, UMQ_OP_MAP, va, umpt_pa(e), PAGE_SIZE, umpt_hwprot(e));
	}
	return 0;
}

/* push every mirrored mapping of x (and of its nested subords) into x's queue */
static void
um_replay_locked(struct um_pmap_ext *x)
{
	struct um_replay_ctx c = { .dst = x };

	um_nr_replay_locked(x);
	(void)umpt_visit(&x->pt, 0, ~0ull, um_replay_cb, &c);
	for (uint32_t i = 0; i < x->nnest && !um_nest_lazy; i++) {
		struct um_pmap_ext *s = x->nest[i].subord;
		(void)umpt_visit(&s->pt, x->nest[i].start, x->nest[i].end, um_replay_cb, &c);
	}
}

/*
 * machdep.um.pacensus (um_fwatch.c): the host-mirrored pages of one pmap grouped in runs whose va and pa
 * both continue with the same host protection, i.e. what one host mmap (one VMA) can cover. Classes: RAM, DAX
 * window. Buckets by run length: 1, 2-3, 4-15, 16-63, 64-511, 512+ pages; each bucket counts runs and pages.
 * Nested (shared-region) pages live in their subord and are not counted.
 */
#define UM_CENSUS_B 6
struct um_census_ctx {
	uint64_t va, pa, len;
	uint32_t hw;
	int      cls;
	uint64_t h[2][UM_CENSUS_B][2];
};
bool um_pa_is_dax(uint64_t pa);
void um_pmap_census(struct pmap *pmap, uint64_t h[2][UM_CENSUS_B][2]);

static void
um_census_close(struct um_census_ctx *c)
{
	uint64_t l = c->len;
	unsigned b = l == 1 ? 0 : l < 4 ? 1 : l < 16 ? 2 : l < 64 ? 3 : l < 512 ? 4 : 5;

	if (l != 0) {
		c->h[c->cls][b][0]++;
		c->h[c->cls][b][1] += l;
		c->len = 0;
	}
}

static int
um_census_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_census_ctx *c = ctx;
	umpt_entry_t e = *slot;

	if (!(e & UMPT_VALID) || umpt_hwprot(e) == 0) {
		return 0;
	}
	uint64_t pa = umpt_pa(e);
	uint32_t hw = umpt_hwprot(e);
	int cls = um_pa_is_dax(pa) ? 1 : 0;

	if (c->len != 0 && va == c->va + PAGE_SIZE && pa == c->pa + PAGE_SIZE && hw == c->hw && cls == c->cls) {
		c->len++;
	} else {
		um_census_close(c);
		c->len = 1;
		c->hw = hw;
		c->cls = cls;
	}
	c->va = va;
	c->pa = pa;
	return 0;
}

void
um_pmap_census(struct pmap *pmap, uint64_t h[2][UM_CENSUS_B][2])
{
	struct um_pmap_ext *x = um_ext(pmap);
	struct um_census_ctx *c = kalloc_type(struct um_census_ctx, Z_WAITOK | Z_ZERO | Z_NOFAIL);

	if (x != NULL && !x->is_kernel) {
		UM_LOCK_SH(x);
		(void)umpt_visit(&x->pt, 0, ~0ull, um_census_cb, c);
		UM_UNLOCK_SH(x);
		um_census_close(c);
	}
	memcpy(h, c->h, sizeof(c->h));
	kfree_type(struct um_census_ctx, c);
}

static uint32_t um_pmap_as_fails;
uint32_t um_ip_ring;

static void
um_pmap_as_failed(struct pmap *pmap, int64_t r, const char *when)
{
	uint32_t n = __atomic_add_fetch(&um_pmap_as_fails, 1, __ATOMIC_RELAXED);

	if (n <= 8 || (n % 1000) == 0) {
		printf("xnu-um pmap: as_create failed (%lld) for pmap %p at %s (%u so far)\n", (long long)r, pmap, when, n);
	}
}

/*
 * In-process mode: a finished host process may be cleaned and used again (boot-arg um_ip_reuse=1, off by default). The host
 * decides, when it is asked to make one with UM_IP_AS_REUSE: only a process whose address space is destroyed and that it has
 * cleaned and checked from outside is used again (host/user/fast/inproc.c, reuse). A program whose credentials changed gets a
 * process that no other program had, and nobody gets it later (UM_IP_AS_FRESH, um_pmap_ip_fresh).
 */
TUNABLE(uint32_t, um_ip_reuse, "um_ip_reuse", 0);
static int64_t (*um_ip_create2)(um_as_t *as, uint32_t flags);
static int (*um_ip_own_op)(um_as_t as);
uint64_t um_ip_pre_st[2];               /* set-id execs whose prepared process was kept, replaced */

void um_ip_reuse_enable(const struct um_slot_ops_b1 *ops);
void
um_ip_reuse_enable(const struct um_slot_ops_b1 *ops)
{
	um_ip_create2 = UM_SLOT_OPS_HAS(ops, ip_as_create2) ? ops->ip_as_create2 : NULL;
	um_ip_own_op = UM_SLOT_OPS_HAS(ops, ip_as_own) ? ops->ip_as_own : NULL;
	if (um_ip_reuse != 0) {
		printf("xnu-um: inproc reuse %s\n", um_ip_create2 != NULL ? "on: finished host processes are cleaned and used again" :
		    "off: the host has no ip_as_create2");
	}
}

static int64_t
um_ip_make(const struct um_pmap_ext *x, um_as_t *as)
{
	if (um_ip_create2 == NULL) {
		return um_kb_ip_create(as);
	}
	return um_ip_create2(as, (um_ip_reuse != 0 ? UM_IP_AS_REUSE : 0) | (x->ip_fresh ? UM_IP_AS_FRESH : 0));
}

/*
 * fork (vm_map_fork) and exec (load_machfile) call this right after pmap_create_options. The host address space is
 * made here, where a failure (host out of fds or memory) is an ordinary resource shortage for the caller: fork fails
 * with EAGAIN, exec and posix_spawn fail. um_pmap_as installs it on first activation as before (replay from the radix
 * table). Other user pmaps stay lazy: posix_spawn's empty task map never runs, nested pmaps never get an AS.
 * In-process mode, um_kb_user=* and a place free: the guest process is made here, and the first run installs the same
 * one. With a name list the new program's name is not known yet: a ring AS, which um_pmap_inproc replaces later.
 */
int
um_pmap_prepare(struct pmap *pmap)
{
	struct um_pmap_ext *x;
	um_as_t as = 0;
	int64_t r;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return KERN_SUCCESS;
	}
	x = um_ext(pmap);
	if (x->as_valid || __atomic_load_n(&x->as_pre, __ATOMIC_ACQUIRE) != 0) {
		return KERN_SUCCESS;
	}
	bool ip = __improbable(um_kb_ip_create != NULL) && um_kb_user_all() && um_kb_ip_spare() &&
	    um_ip_make(x, &as) >= 0 && as != 0;
	r = ip ? 0 : um_ops->as_create(&as);
	if (r < 0 || as == 0) {
		um_pmap_as_failed(pmap, r, "fork/exec");
		return KERN_RESOURCE_SHORTAGE;
	}
	if (__improbable(um_ip_on)) {
		x->pre_ip = ip;
		os_atomic_add(&um_ip_ring, !ip, relaxed);
	}
	__atomic_store_n(&x->as_pre, as, __ATOMIC_RELEASE);
	return KERN_SUCCESS;
}

/* prepared as a guest process and not run yet, but the first run got no place (or is not wanted): a ring AS then */
static void
um_pmap_pre_drop(struct um_pmap_ext *x)
{
	um_as_t p = 0;

	UM_LOCK();
	if (!x->as_valid && x->pre_ip) {
		p = x->as_pre;
		x->as_pre = 0;
		x->pre_ip = false;
	}
	UM_UNLOCK();
	if (p != 0 && __improbable(um_ops->as_destroy(p) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle", (unsigned long long)p);
	}
}

/*
 * exec, credentials final and changed: a host process no other program had, and none gets it later. One prepared before that
 * was known stays if it was never used (the host marks it); else it goes, and the first run makes one of its own.
 */
void um_pmap_ip_fresh(struct pmap *pmap);
void
um_pmap_ip_fresh(struct pmap *pmap)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const um_as_t p = __atomic_load_n(&x->as_pre, __ATOMIC_ACQUIRE);

	x->ip_fresh = true;
	if (p != 0 && x->pre_ip) {
		const bool own = um_ip_own_op != NULL && um_ip_own_op(p) == 1;
		os_atomic_inc(&um_ip_pre_st[own ? 0 : 1], relaxed);
		if (!own) {
			um_pmap_pre_drop(x);
		}
	}
}

um_as_t
um_pmap_as(struct pmap *pmap)
{
	struct um_pmap_ext *x;
	um_as_t as = 0, spare = 0;
	bool lost = false, ip = false, pre;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	x = um_ext(pmap);
again:
	if (x->as_valid) {
		return x->as;
	}
	pre = __atomic_load_n(&x->as_pre, __ATOMIC_ACQUIRE) != 0;
	if (__improbable(um_kb_ip_create != NULL)) {
		const bool self = current_map() != NULL && vm_map_pmap(current_map()) == pmap;
		if (pre && x->pre_ip) {
			/* only a half can run the threads of a guest process: install it for a wanted thread that has a place */
			if (!self) {
				return 0;       /* no caller does this: all run on a thread of pmap. The prepared process stays */
			}
			if (um_kb_user_want(current_thread()) && um_kb_ip_room()) {
				ip = true;
			} else {
				um_pmap_pre_drop(x);
				pre = false;    /* and no um_kb_ip_create: it was just refused */
			}
		} else if (!pre && self && um_kb_user_want(current_thread()) && um_kb_ip_room()) {
			ip = um_ip_make(x, &as) >= 0 && as != 0;
		}
	}
	if (!pre && !ip) {
		int64_t r;

		if (x->as_dead) {
			return 0;
		}
		r = um_ops->as_create(&as);
		if (__improbable(um_ip_on)) {
			os_atomic_inc(&um_ip_ring, relaxed);
		}
		if (r < 0 || as == 0) {
			/*
			 * No clean error at this point: um_trap_setup finds no AS and kills this task alone. Another thread of the
			 * task may have installed the prepared AS meanwhile (as_pre read 0 after it was taken): look again under
			 * the lock, so a healthy task is not killed.
			 */
			um_as_t got = 0;

			UM_LOCK();
			if (x->as_valid) {
				got = x->as;
			} else {
				x->as_dead = true;
			}
			UM_UNLOCK();
			if (got == 0) {
				um_pmap_as_failed(pmap, r, "first run");
			}
			return got;
		}
	}
	UM_LOCK();
	if (x->as_valid) {
		lost = true;
	} else {
		if (x->as_pre != 0) {
			if (__improbable(x->pre_ip && !ip)) {
				/* read as a ring AS (or none) above: only a thread with a place may install it */
				UM_UNLOCK();
				if (as != 0) {
					(void)um_ops->as_destroy(as);
					as = 0;
				}
				goto again;
			}
			spare = as;
			as = x->as_pre;
			x->as_pre = 0;
			ip = x->pre_ip;
			x->pre_ip = false;
		} else if (__improbable(as == 0)) {
			UM_UNLOCK();    /* another thread of the task dropped the prepared one (um_pmap_pre_drop) */
			ip = false;
			goto again;
		}
		x->as = as;
		x->ip = ip;
		x->as_valid = true;
		umq_reset(&x->q);
		um_replay_locked(x);
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	if (lost && as != 0 && __improbable(um_ops->as_destroy(as) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle", (unsigned long long)as);
	}
	if (spare != 0 && __improbable(um_ops->as_destroy(spare) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle", (unsigned long long)spare);
	}
	return x->as;
}

um_as_t
um_pmap_ip(struct pmap *pmap)
{
	struct um_pmap_ext *x = (pmap == PMAP_NULL || pmap == kernel_pmap) ? NULL : um_ext(pmap);

	return x != NULL && x->ip && x->as_valid ? x->as : 0;
}

/* pmap's threads run in-process, now or from their first run: a new thread needs a place */
bool
um_pmap_ip_any(struct pmap *pmap)
{
	struct um_pmap_ext *x = (pmap == PMAP_NULL || pmap == kernel_pmap) ? NULL : um_ext(pmap);

	return x != NULL && (x->as_valid ? x->ip : __atomic_load_n(&x->as_pre, __ATOMIC_ACQUIRE) != 0 && x->pre_ip);
}

/*
 * A program that began on the ring (no place, or more than one thread by now) stays there: its other threads have uthreads
 * in the ring address space, so a later thread must not replace it. set: note that; returns the note.
 */
bool
um_pmap_ip_no(struct pmap *pmap, bool set)
{
	struct um_pmap_ext *x = um_ext(pmap);

	if (set) {
		os_atomic_store(&x->ip_no, true, relaxed);
	}
	return os_atomic_load(&x->ip_no, relaxed);
}

/*
 * Replace the pmap's ring address space by a new guest process and mirror the pmap into it. The caller is the task's only
 * thread, in thread context on a vCPU, interrupts on, its uthread released.
 */
bool
um_pmap_inproc(struct pmap *pmap)
{
	struct um_pmap_ext *x = um_ext(pmap);
	um_as_t as = 0, old, pre;
	bool had;

	if (um_ip_make(x, &as) < 0 || as == 0) {
		return false;
	}
	UM_LOCK();
	had = x->as_valid;
	old = x->as;
	pre = x->as_pre;        /* prepared but not installed */
	x->as_pre = 0;
	x->pre_ip = false;
	x->as = as;
	x->ip = true;
	x->as_valid = true;
	umq_reset(&x->q);
	um_replay_locked(x);
	um_q_flush_locked(x);
	UM_UNLOCK();
	if (had && __improbable(um_ops->as_destroy(old) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle (in-process swap)", (unsigned long long)old);
	}
	if (pre != 0 && __improbable(um_ops->as_destroy(pre) == -UM_EINVAL)) {
		panic("xnu-um pmap: as_destroy(%llu): stale handle (in-process swap)", (unsigned long long)pre);
	}
	return true;
}

void
um_pmap_flush(struct pmap *pmap)
{
	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return;
	}
	UM_LOCK();
	um_q_flush_locked(um_ext(pmap));
	UM_UNLOCK();
}

void
um_pmap_activate_user(struct pmap *pmap)
{
	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return;
	}
	(void)um_pmap_as(pmap);
	um_pmap_flush(pmap);
}

/*
 * um_enter_share: x's queue is not empty, and a thread goes back to user code. It needs every op queued before now to
 * be with the host, nothing else. Most often the op belongs to another thread that holds x's lock and sends it before
 * the end of its hold. Then waiting for the lock itself would only make a line of threads that find the queue empty.
 * Ops are queued and sent under the lock, so each send takes all that was queued before it: true once one has ended
 * since (qdone), or the queue is empty. false: nobody holds the lock, or 20 ms went by: the caller takes it and sends.
 * With um_lock_sleep the wait sleeps as the lock's does, without it it spins as the lock does.
 */
static bool __attribute__((noinline))
um_enter_wait(struct um_pmap_ext *x)
{
	const uint32_t d = __atomic_load_n(&x->qdone, __ATOMIC_SEQ_CST);
	const uint64_t t0 = __builtin_ia32_rdtsc();
	const bool can_sleep = __atomic_load_n(&um_lksl_ops, __ATOMIC_ACQUIRE) != NULL;
	const bool yield = __atomic_load_n(&um_lk_yield, __ATOMIC_RELAXED);

	for (uint32_t i = 1;; i++) {
		const uint32_t q = __atomic_load_n(&x->qseq, __ATOMIC_SEQ_CST);
		const bool sl = can_sleep && __builtin_ia32_rdtsc() - t0 > um_lksl_t;

		if (sl) {
			/* before the looks below: see um_lock_drop_sh */
			__atomic_store_n(&x->qwait, 1, __ATOMIC_SEQ_CST);
		}
		if (__atomic_load_n(&x->q.n, __ATOMIC_SEQ_CST) == 0 ||
		    __atomic_load_n(&x->qdone, __ATOMIC_SEQ_CST) != d) {
			return true;
		}
		if (__atomic_load_n(&x->lk, __ATOMIC_SEQ_CST) == 0 || __builtin_ia32_rdtsc() - t0 > um_ensh_t) {
			return false;
		}
		if (sl) {
			um_lksl_sleep(&x->qseq, q, 1, UM_LKSL_NS);
		} else {
			um_spin_pause(i, yield);
		}
	}
}

/* this vCPU is about to run user code of pmap: count it and send everything queued */
void
um_pmap_user_enter(struct pmap *pmap)
{
	struct um_pmap_ext *x;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return;
	}
	(void)um_pmap_as(pmap);
	x = um_ext(pmap);
	/*
	 * No global lock when nothing is queued (the common case: a syscall or fault return). The increment is
	 * a full barrier (lock xadd), then q.n is read; see um_q_sync_locked for the other half. An op queued after
	 * this check without a sync is not needed before the next run, as before (it would also have been queued
	 * after the locked flush).
	 */
	__atomic_fetch_add(&x->nrun, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&x->q.n, __ATOMIC_SEQ_CST) != 0) {
		/* only x's queue: shared */
		if (um_pmlock_split && x->grands == NULL) {
			if (__improbable(um_ensh_on)) {
				disable_preemption();
				const bool ie = um_irq_set_enabled(false), done = um_enter_wait(x);
				(void)um_irq_set_enabled(ie);
				enable_preemption();
				if (done) {
					return;
				}
			}
			UM_LOCK_SH(x);
			um_q_flush_locked(x);
			UM_UNLOCK_SH(x);
		} else {
			UM_LOCK();
			um_q_flush_locked(x);
			UM_UNLOCK();
		}
	}
}

/* uthread_run on pmap returned on this vCPU */
void
um_pmap_user_exit(struct pmap *pmap)
{
	struct um_pmap_ext *x;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return;
	}
	x = um_ext(pmap);
	/* lock-free; a late decrement only makes a concurrent um_q_sync_locked flush once more */
	assert(__atomic_load_n(&x->nrun, __ATOMIC_RELAXED) != 0);
	__atomic_fetch_sub(&x->nrun, 1, __ATOMIC_RELEASE);
}

/*
 * ref/mod emulation + stale-mirror fault (+ lazy nested mirroring); true = only emulation, resume the user
 * thread. nested_only: only act on a page of a nested range (um_pmap_nested_fault_done).
 */
uint64_t um_ff_st[4];           /* um_fast_fault outcomes, under UM_LOCK (machdep.um.fastfault) */
extern bool um_fwatch_on;       /* um_fwatch.c: per-process breakdown (machdep.um.fwstat) */
extern void um_fwatch_fast(int cause);

/*
 * um_fast_fault under UM_LOCK_SH(x). x's slot and queue are x's, REF/MOD only gain bits (atomic OR; every
 * clear runs exclusive). A nested range: the subord's tables and the grand's nest table only change under the
 * exclusive lock (subords always have grands, so their enters, removes and fast faults take the exclusive paths), so
 * they are stable here; the lazy case where the subord already mirrors the page (new_hw == old_hw: a second task touches
 * shared text) only queues maps into x, and runs here. That was the largest exclusive user (machdep.um.fastfault
 * "nested": most fast faults of a GUI session). A subord protection change takes the exclusive path.
 * 1 = handled, 0 = not an emulation fault, -1 = take the exclusive path.
 */
static TUNABLE(bool, um_nest_ff_sh, "um_nest_ff_sh", true);

static int
um_fast_fault_sh(struct um_pmap_ext *x, uint64_t va, uint32_t access, bool nested_only, uint64_t *let)
{
	struct um_pmap_ext *owner;
	umpt_entry_t *slot;
	int handled = 0;

	UM_LOCK_SH(x);
	if (__improbable(x->grands != NULL)) {
		UM_UNLOCK_SH(x);        /* nested since the caller looked: see um_enter_user_sh */
		return -1;
	}
	slot = um_lookup_slot_locked(x, va, &owner);
	if (owner == x && nested_only) {
		UM_UNLOCK_SH(x);
		return 0;
	}
	if (owner != x && (!um_nest_lazy || !um_nest_ff_sh)) {
		UM_UNLOCK_SH(x);
		return -1;
	}
	if (slot != NULL) {
		umpt_entry_t e = *slot;
		uint32_t allowed = umpt_prot(e), old_hw = umpt_hwprot(e), new_hw = 0;
		uint64_t pa = umpt_pa(e);
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
		uint32_t attrs = h ? __atomic_load_n(&h->attrs, __ATOMIC_RELAXED) : (UMPV_REF | UMPV_MOD);

		if (um_pa_user_mirrorable(pa) && umpv_fast_fault(access, allowed, &attrs, &new_hw)) {   /* user_: fast-mode memory BAR of a gone slot is not mapped */
			if (owner != x && new_hw != old_hw) {
				UM_UNLOCK_SH(x);
				return -1;
			}
			if (h != NULL) {
				__atomic_fetch_or(&h->attrs, attrs & (UMPV_REF | UMPV_MOD), __ATOMIC_RELAXED);
			}
			int ffc = owner != x ? 3 : new_hw == old_hw ? 2 : old_hw == 0 ? 0 : 1;
			__atomic_fetch_add(&um_ff_st[ffc], 1, __ATOMIC_RELAXED);
			if (__improbable(um_fwatch_on)) {
				um_fwatch_fast(ffc);
			}
			if (owner != x) {
				/* as um_fast_fault: this page and the referenced pages of its um_nest_around block, into x only */
				uint32_t na = um_nest_around_pages;
				if (na > 1) {
					uint64_t b = va & ~((uint64_t)na * PAGE_SIZE - 1);
					struct um_replay_ctx c = { .dst = x };
					(void)umpt_visit(&owner->pt, b, b + (uint64_t)na * PAGE_SIZE, um_replay_cb, &c);
				} else {
					um_q_push_locked(x, UMQ_OP_MAP, va, pa, PAGE_SIZE, new_hw);
				}
				__atomic_fetch_add(&um_stat_nest_lazy_maps, 1, __ATOMIC_RELAXED);
			} else if (new_hw != old_hw) {
				*slot = umpt_set_hwprot(e, new_hw);
				um_user_host_update_locked(x, va, pa, old_hw, new_hw, false);
			} else if (!um_add_spurious(let, va)) {
				um_host_op2_locked(x, UMQ_OP_MAP, va, pa, new_hw, UMQ_OP_MAP);
			}
			handled = 1;
			um_q_flush_locked(x);
		}
	}
	UM_UNLOCK_SH(x);
	return handled;
}

static bool
um_fast_fault(struct pmap *pmap, uint64_t va, uint32_t access, bool nested_only, uint64_t *let)
{
	struct um_pmap_ext *x, *owner;
	umpt_entry_t *slot;
	bool handled = false;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return false;
	}
	x = um_ext(pmap);
	va &= ~(uint64_t)PAGE_MASK;
	if (um_pmlock_split && x->grands == NULL) {
		int r = um_fast_fault_sh(x, va, access, nested_only, let);
		if (r >= 0) {
			return r != 0;
		}
	}
	UM_LOCK();
	slot = um_lookup_slot_locked(x, va, &owner);
	if (slot != NULL && (owner != x || !nested_only)) {
		umpt_entry_t e = *slot;
		uint32_t allowed = umpt_prot(e), old_hw = umpt_hwprot(e), new_hw = 0;
		uint64_t pa = umpt_pa(e);
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
		uint32_t attrs = h ? h->attrs : (UMPV_REF | UMPV_MOD);

		if (um_pa_user_mirrorable(pa) && umpv_fast_fault(access, allowed, &attrs, &new_hw)) {   /* user_: fast-mode memory BAR of a gone slot is not mapped */
			if (h != NULL) {
				h->attrs = attrs;
			}
			/* machdep.um.fastfault: why (REF was clear / only MOD was clear / mirror behind / nested lazy) */
			int ffc = owner != x && um_nest_lazy ? 3 : new_hw == old_hw ? 2 : old_hw == 0 ? 0 : 1;
			um_ff_st[ffc]++;
			if (__improbable(um_fwatch_on)) {
				um_fwatch_fast(ffc);
			}
			if (new_hw != old_hw) {
				*slot = umpt_set_hwprot(e, new_hw);
				um_user_host_update_locked(owner, va, pa, old_hw, new_hw, false);
			} else if ((owner == x && !um_add_spurious(let, va)) || (owner != x && !um_nest_lazy)) {
				/* the host mirror is behind (queued op not yet flushed, or lost): re-send */
				um_host_op2_locked(owner, UMQ_OP_MAP, va, pa, new_hw, UMQ_OP_MAP);
			}
			if (owner != x && um_nest_lazy) {
				/*
				 * lazy nested mirroring: the page goes to this grand only, together with the subord pages
				 * of its aligned um_nest_around block that some task already referenced (hwprot != 0):
				 * shared text is touched in runs, and each lazy fault is a host round trip. Nest ranges
				 * are 2 MiB aligned, so the block never leaves the range.
				 */
				uint32_t na = um_nest_around_pages;
				if (na > 1) {
					uint64_t b = va & ~((uint64_t)na * PAGE_SIZE - 1);
					struct um_replay_ctx c = { .dst = x };
					(void)umpt_visit(&owner->pt, b, b + (uint64_t)na * PAGE_SIZE, um_replay_cb, &c);
				} else {
					um_q_push_locked(x, UMQ_OP_MAP, va, pa, PAGE_SIZE, new_hw);
				}
				__atomic_fetch_add(&um_stat_nest_lazy_maps, 1, __ATOMIC_RELAXED);
			}
			handled = true;
		}
	}
	if (handled) {
		um_q_flush_locked(x);
		if (owner != x) {
			um_flush_tree_locked(owner);
		}
	}
	UM_UNLOCK();
	return handled;
}

bool
um_pmap_fast_fault(struct pmap *pmap, uint64_t va, uint32_t access, uint64_t *let)
{
	return um_fast_fault(pmap, va, access, false, let);
}

/*
 * user_trap resolved a fault at va: in lazy nested mode vm_fault entered a shared region page into the
 * subord pmap only, so map it into the faulting grand now instead of taking a second fault for it
 */
void
um_pmap_nested_fault_done(struct pmap *pmap, uint64_t va, uint32_t access)
{
	if (um_nest_lazy) {
		(void)um_fast_fault(pmap, va, access, true, NULL);
	}
}

/* diagnostics (um_sysctl.c): nested ranges of a user pmap, and the first one */
uint32_t um_pmap_nest_info(struct pmap *pmap, uint64_t *start, uint64_t *end);

uint32_t
um_pmap_nest_info(struct pmap *pmap, uint64_t *start, uint64_t *end)
{
	struct um_pmap_ext *x;
	uint32_t n;

	*start = *end = 0;
	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	x = um_ext(pmap);
	UM_LOCK();
	n = x->nnest;
	if (n != 0) {
		*start = x->nest[0].start;
		*end = x->nest[0].end;
	}
	UM_UNLOCK();
	return n;
}

/* translate for a kernel access (copyio); 0 = not accessible (caller runs vm_fault) */
uint64_t
um_pmap_user_pa(struct pmap *pmap, uint64_t va, uint32_t access)
{
	struct um_pmap_ext *x, *owner;
	umpt_entry_t *slot;
	uint64_t pa = 0;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	x = um_ext(pmap);
	UM_LOCK();
	slot = um_lookup_slot_locked(x, va & ~(uint64_t)PAGE_MASK, &owner);
	if (slot != NULL) {
		umpt_entry_t e = *slot;
		uint32_t eff = umpt_prot(e);
		if (eff & (UMP_W | UMP_X)) {
			eff |= UMP_R;
		}
		if (eff != 0 && (access & ~eff & UMP_RWX) == 0 && um_pa_is_mirrorable(umpt_pa(e))) {
			struct umpv_head *h = um_pvhead((ppnum_t)atop_64(umpt_pa(e)));
			if (h != NULL) {
				h->attrs |= UMPV_REF | ((access & UMP_W) ? UMPV_MOD : 0);
			}
			pa = umpt_pa(e) | (va & PAGE_MASK);
		}
	}
	UM_UNLOCK();
	return pa;
}

/*
 * The kernel side [kva, kva + len) of a copy is present with the needed host rights (pmap lock held, so it stays
 * so until the unlock). Only kernel heap / kext basement VA is checked: the image, physmap and DAX window are host
 * mappings of their own that the pmap never removes.
 */
static bool
um_kside_ok_locked(uint64_t kva, uint64_t len, bool write)
{
	uint32_t need = UMP_R | (write ? UMP_W : 0);

	for (uint64_t p = trunc_page_64(kva); p < kva + len; p += PAGE_SIZE) {
		if (!(p - um_kheap_base < um_kheap_size) && !(p - um_kbasement_base < um_kbasement_size)) {
			continue;
		}
		umpt_entry_t *s = umpt_slot(&um_kernel_ext.pt, p, false);
		if (s == NULL || !(*s & UMPT_VALID) || (umpt_hwprot(*s) & need) != need) {
			return false;
		}
	}
	return true;
}

/*
 * um_pmap_user_access_k without the pmap lock (protocol at um_cio_quiesce). Returns true when fn ran;
 * false = nothing done, take the locked path (it handles pageable kernel buffers, ref/mod updates and faults).
 * kbuf NULL = the kernel side is the physmap (always mapped).
 */
bool
um_pmap_user_access_fast(struct pmap *pmap, uint64_t va, uint32_t access, const void *kbuf, uint64_t klen,
    bool kwrite, void (*fn)(void *kva, void *ctx), void *ctx)
{
	struct um_pmap_ext *x, *owner;
	umpt_entry_t *slot, e;
	uint32_t seq, cpu, eff, need, why = 1;
	boolean_t istate;
	bool ok = false;

	if (!um_cio_fast || pmap == PMAP_NULL || pmap == kernel_pmap) {
		return false;
	}
	x = um_ext(pmap);
	istate = ml_set_interrupts_enabled(FALSE);
	cpu = (uint32_t)cpu_number();
	if (__improbable(cpu >= __atomic_load_n(&um_cio_ncpu, __ATOMIC_RELAXED))) {
		uint32_t n = __atomic_load_n(&um_cio_ncpu, __ATOMIC_RELAXED);
		while (n <= cpu && !__atomic_compare_exchange_n(&um_cio_ncpu, &n, cpu + 1, false,
		    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
		}
	}
	__atomic_store_n(&um_cio_busy[cpu].v, 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	/* kernel side: heap / basement pages must be present, wired (nobody removes them under a live copy) and allowed */
	if (kbuf != NULL) {
		uint64_t kva = (uint64_t)(uintptr_t)kbuf;
		uint32_t kneed = UMP_R | (kwrite ? UMP_W : 0);
		for (uint64_t p = trunc_page_64(kva); p < kva + klen; p += PAGE_SIZE) {
			if (!(p - um_kheap_base < um_kheap_size) && !(p - um_kbasement_base < um_kbasement_size)) {
				continue;
			}
			umpt_entry_t *ks = umpt_slot(&um_kernel_ext.pt, p, false);
			umpt_entry_t ke = ks != NULL ? __atomic_load_n(ks, __ATOMIC_RELAXED) : 0;
			if ((ke & (UMPT_VALID | UMPT_WIRED)) != (UMPT_VALID | UMPT_WIRED) || (umpt_hwprot(ke) & kneed) != kneed) {
				goto out;
			}
		}
	}

	/* user side: the nest table may change under us; nestseq brackets every change */
	why = 2;
	seq = __atomic_load_n(&x->nestseq, __ATOMIC_ACQUIRE);
	if (seq & 1) {
		goto out;
	}
	owner = x;
	{
		uint32_t n = __atomic_load_n(&x->nnest, __ATOMIC_RELAXED);
		struct umnest_range *r = __atomic_load_n(&x->nest, __ATOMIC_RELAXED);
		for (uint32_t i = 0; i < n; i++) {
			if (va >= __atomic_load_n(&r[i].start, __ATOMIC_RELAXED) &&
			    va < __atomic_load_n(&r[i].end, __ATOMIC_RELAXED)) {
				owner = __atomic_load_n((struct um_pmap_ext **)(void *)&r[i].subord, __ATOMIC_RELAXED);
				break;
			}
		}
	}
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (owner == NULL || __atomic_load_n(&x->nestseq, __ATOMIC_RELAXED) != seq) {
		goto out;
	}
	why = 3;
	if (__atomic_load_n(&owner->pt.root, __ATOMIC_ACQUIRE) == NULL) {
		goto out;
	}
	slot = umpt_slot(&owner->pt, va & ~(uint64_t)PAGE_MASK, false);
	e = slot != NULL ? __atomic_load_n(slot, __ATOMIC_RELAXED) : 0;
	if (!(e & UMPT_VALID)) {
		goto out;
	}
	eff = umpt_prot(e);
	if (eff & (UMP_W | UMP_X)) {
		eff |= UMP_R;
	}
	if (eff == 0 || (access & ~eff & UMP_RWX) != 0 || !um_pa_is_mirrorable(umpt_pa(e))) {
		goto out;
	}
	/* ref/mod must already be recorded: clearing them happens under UM_LOCK, so the clearer waits for this copy */
	why = 4;
	need = UMPV_REF | ((access & UMP_W) ? UMPV_MOD : 0);
	{
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(umpt_pa(e)));
		if (h != NULL && (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & need) != need) {
			goto out;
		}
	}
	fn((char *)um_phystokv(umpt_pa(e)) + (va & PAGE_MASK), ctx);
	ok = true;
	why = 0;
out:
	um_cio_busy[cpu].st[why]++;
	__atomic_store_n(&um_cio_busy[cpu].v, 0, __ATOMIC_RELEASE);
	(void)ml_set_interrupts_enabled(istate);
	return ok;
}

/* machdep.um.ciofast (um_sysctl.c): fast, then slow because of kside, nest, pte, refmod; then quiesce waits */
void
um_cio_stats(uint64_t out[6])
{
	for (uint32_t i = 0; i < 5; i++) {
		out[i] = 0;
		for (uint32_t c = 0; c < UM_MAX_CPUS; c++) {
			out[i] += um_cio_busy[c].st[i];
		}
	}
	out[5] = um_cio_waits;
}

uint64_t um_cio_kretry;         /* copies whose kernel side went away between the pre-touch and the pmap lock */

/*
 * Run fn(kva, ctx) on the kernel (physmap) alias of user va while the mapping is pinned by the pmap
 * lock (so a concurrent pmap_remove cannot free the page under the copy). fn must not block or
 * fault and should touch at most the rest of the page. Returns 1 = done; 0 = user va not accessible with
 * 'access'; -1 = the kernel side [kbuf, kbuf + klen) (pre-touched by the caller; NULL = not checked) is not
 * present any more: a fault inside fn would come with the pmap lock held, where vm_fault refuses to run
 * (preemption disabled) and the klazy refault cannot take the lock, so the caller touches it again and retries.
 */
int
um_pmap_user_access_k(struct pmap *pmap, uint64_t va, uint32_t access, const void *kbuf, uint64_t klen, bool kwrite,
    void (*fn)(void *kva, void *ctx), void *ctx)
{
	struct um_pmap_ext *x, *owner;
	umpt_entry_t *slot;
	int ok = 0;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	x = um_ext(pmap);
	/* a subord of x changes only with the global lock exclusive, and so does the kernel's page table:
	   um_kside_ok_locked */
	const bool own = um_nr_lock(x);
	if (kbuf != NULL && !um_kside_ok_locked((uint64_t)(uintptr_t)kbuf, klen, kwrite)) {
		__atomic_fetch_add(&um_cio_kretry, 1, __ATOMIC_RELAXED);
		um_nr_unlock(x, own);
		return -1;
	}
	slot = um_lookup_slot_locked(x, va & ~(uint64_t)PAGE_MASK, &owner);
	if (slot != NULL) {
		umpt_entry_t e = *slot;
		uint32_t eff = umpt_prot(e);
		if (eff & (UMP_W | UMP_X)) {
			eff |= UMP_R;
		}
		if (eff != 0 && (access & ~eff & UMP_RWX) == 0 && um_pa_is_mirrorable(umpt_pa(e))) {
			struct umpv_head *h = um_pvhead((ppnum_t)atop_64(umpt_pa(e)));
			if (h != NULL) {
				__atomic_fetch_or(&h->attrs, UMPV_REF | ((access & UMP_W) ? UMPV_MOD : 0),
				    __ATOMIC_RELAXED);
			}
			fn((char *)um_phystokv(umpt_pa(e)) + (va & PAGE_MASK), ctx);
			ok = 1;
		}
	}
	if (!ok && __improbable(x->nr.n != 0)) {
		/* a native range page has no leaf; copy through the physmap (no fault, no copy-out) */
		uint64_t pva = va & ~(uint64_t)PAGE_MASK;
		uint32_t i = umnr_first(&x->nr, pva);
		if (i < x->nr.n && x->nr.r[i].va <= pva && (access & ~x->nr.r[i].hw & UMP_RWX) == 0 &&
		    (x->nr.r[i].flags & (UMNR_HOSTED | UMNR_FILE)) == UMNR_HOSTED) {
			/*
			 * Host-owned: no physmap alias. In the owning process the kernel uses the user address itself, after the map op
			 * has reached the host; Linux fills an absent page. The record has the rights, so a host signal here is a bug
			 * (or the host is out of memory). Anywhere else: vm_fault, which converts the object.
			 */
			if (x->as_valid && um_ip_self != NULL && um_ip_self(x->as) == 1) {
				um_q_flush_locked(x);
				fn((void *)(uintptr_t)va, ctx);
				__atomic_fetch_add(&um_nr_st[11], 1, __ATOMIC_RELAXED);
				ok = 1;
			}
		} else if (i < x->nr.n && x->nr.r[i].va <= pva && (access & ~x->nr.r[i].hw & UMP_RWX) == 0 &&
		    !(x->nr.r[i].flags & UMNR_FILE)) {  /* a file range has no alias, and a page may be missing: vm_fault */
			fn((char *)um_phystokv(x->nr.r[i].pa + (pva - x->nr.r[i].va)) + (va & PAGE_MASK), ctx);
			ok = 1;
		}
	}
	um_nr_unlock(x, own);
	return ok;
}

bool
um_pmap_user_access(struct pmap *pmap, uint64_t va, uint32_t access,
    void (*fn)(void *kva, void *ctx), void *ctx)
{
	return um_pmap_user_access_k(pmap, va, access, NULL, 0, false, fn, ctx) > 0;
}

/* ======================================================================================
 * enter
 * ====================================================================================== */
static bool
um_enter_locked(struct um_pmap_ext *x, uint64_t va, uint64_t pa, uint32_t prot, uint32_t fault,
    bool wired, unsigned int options, uint32_t npages, uint32_t cache)
{
	bool managed_ok = pmap_initialized;

	if (um_tfree_n < 4 || (managed_ok && um_pvfree_n < npages)) {
		return false;
	}
	prot = um_pcimem_clip(pa, (uint64_t)npages * PAGE_SIZE, prot);        /* memory BAR: never X (kernel runs included) */
	uint64_t krun_va = 0, krun_pa = 0, krun_len = 0;
	struct um_klz_run lrun = { 0, 0 };

	for (uint32_t i = 0; i < npages; i++, va += PAGE_SIZE, pa += PAGE_SIZE) {
		umpt_entry_t *slot = umpt_slot(&x->pt, va, true);
		if (slot == NULL) {
			if (krun_len) {
				um_kernel_host_map(krun_va, krun_pa, krun_len, prot);
			}
			um_klazy_install_flush(&lrun);
			return false;
		}
		/* a heap file range holds only its own window pages, each at its place; a window page of the compressor's range
		   may also be mapped at another kernel address (swap I/O of compressed segments: a UPL of the buffer); no other
		   window page anywhere else, and none for a user */
		unsigned hf = x->is_kernel ? um_hf_at(va) : 0;
		if (__improbable(um_hf_size != 0) &&
		    (hf != 0 ? pa != um_hf_va_pa(hf, va) : um_hf_is_pa(pa) && (!x->is_kernel || !um_hf_cf_pa(pa)))) {
			um_hf_bad(x->is_kernel ? "kernel enter" : "user enter", va, pa);
		}
		umpt_entry_t old = *slot;
		bool same = (old & UMPT_VALID) && umpt_pa(old) == pa;
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
		uint32_t old_hw = (old & UMPT_VALID) ? umpt_hwprot(old) : 0;

		if (h == NULL) {
			um_dax_nohead_note(pa, va);
		}

		if ((old & UMPT_VALID) && !same) {
			/* replace: drop the old pv; the host map below overwrites the old host mapping */
			struct umpv_head *oh = um_pvhead((ppnum_t)atop_64(umpt_pa(old)));
			if (oh != NULL) {
				struct umpv_entry *pv = umpv_remove(oh, x, va);
				if (pv != NULL) {
					um_pv_free(pv);
				}
			}
		}
		if (h != NULL) {
			h->attrs = umpv_enter_attrs(h->attrs, prot, fault, wired);
			if (x->is_kernel) {
				h->attrs |= UMPV_REF | ((prot & UMP_W) ? UMPV_MOD : 0);
			}
			if (!same && h->first == NULL) {
				/* first mapping: the page's INTERNAL/REUSABLE come from it, as stock pmap_enter */
				h->attrs = (h->attrs & ~(UMPV_INTERNAL | UMPV_REUSABLE)) |
				    ((options & PMAP_OPTIONS_INTERNAL) ? UMPV_INTERNAL : 0) |
				    ((options & PMAP_OPTIONS_REUSABLE) ? UMPV_REUSABLE : 0);
			}
			if (!same && managed_ok && (h->attrs & UMPV_MANAGED)) {
				umpv_insert(h, um_pv_alloc(), x, va);
			}
		}
		umpt_entry_t ne = umpt_make(pa, prot, 0, wired, cache);
		uint32_t hw = um_desired_hw(x, ne);
		if (!x->is_kernel) {
			hw = um_pcimem_user_hw(pa, same && old_hw != 0, hw);  /* fast-mode memory BAR of a gone slot: no new host page */
		}
		ne = umpt_set_hwprot(ne, hw);
		if (old & UMPT_ALTACCT) {
			ne |= (options & PMAP_OPTIONS_ALT_ACCT) ? UMPT_ALTACCT : 0;
		} else if (options & PMAP_OPTIONS_ALT_ACCT) {
			ne |= UMPT_ALTACCT;
		}
		ne = um_account(x, old, ne);
		*slot = ne;

		if (x->is_kernel) {
			if (__improbable(um_khist_on)) {
				um_khist_rec(UM_KH_ENTER, va, old, ne);
			}
			if (hf != 0 || !um_pa_is_mirrorable(pa)) {
				continue;               /* the heap file: pmap_enter_options had the host fill it (um_hf_fill) */
			}
			if (um_klazy_size != 0 && um_klazy_enter_locked(va, pa, hw, old, slot, &lrun)) {
				continue;
			}
			if (krun_len && krun_va + krun_len == va && krun_pa + krun_len == pa) {
				krun_len += PAGE_SIZE;
			} else {
				if (krun_len) {
					um_kernel_host_map(krun_va, krun_pa, krun_len, prot);
				}
				krun_va = va;
				krun_pa = pa;
				krun_len = PAGE_SIZE;
			}
		} else {
			um_user_host_update_locked(x, va, pa, old_hw, hw, !same && old_hw != 0);
		}
	}
	if (krun_len) {
		um_kernel_host_map(krun_va, krun_pa, krun_len, prot);
	}
	um_klazy_install_flush(&lrun);
	return true;
}

/*
 * um_enter_locked for one page of a user pmap that is neither nested anywhere (no grands) nor entered
 * inside one of its nested ranges, under UM_LOCK_SH(x): x's table and queue are x's, the pools have their own lock,
 * each page's pv list and REF/MOD/INTERNAL/REUSABLE bits change under its um_pvlk (bits atomically, as the shared
 * fast fault ORs REF/MOD in without it). -1: not such a case (take the exclusive path); 0: short of memory; 1: done.
 */
static int
um_enter_user_sh(struct um_pmap_ext *x, uint64_t va, uint64_t pa, uint32_t prot, uint32_t fault, bool wired,
    unsigned int options, uint32_t cache)
{
	if (__improbable(um_hf_is_pa(pa))) {
		um_hf_bad("user enter", va, pa);
	}
	/*
	 * The caller's look at x->grands before the lock is only a hint: pmap_nest links a grand under UM_LOCK. With a grand, a change of x
	 * also goes into the grand's queue, which x's lock does not cover, and the grand has to be flushed: exclusive.
	 */
	if (__improbable(x->grands != NULL)) {
		return -1;
	}
	if (x->nnest != 0 && umnest_find(x->nest, x->nnest, va) >= 0) {
		return -1;
	}
	struct umpv_head *h = um_pvhead((ppnum_t)atop_64(pa));
	if (h == NULL) {
		um_dax_nohead_note(pa, va);
	}
	bool managed = h != NULL && pmap_initialized && (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & UMPV_MANAGED);
	struct umpv_entry *npv = NULL;
	umpt_entry_t *slot = umpt_slot(&x->pt, va, true);

	if (slot == NULL) {
		return 0;
	}
	umpt_entry_t old = *slot;
	bool same = (old & UMPT_VALID) && umpt_pa(old) == pa;
	uint32_t old_hw = (old & UMPT_VALID) ? umpt_hwprot(old) : 0;

	if (!same && managed && (npv = um_pv_alloc()) == NULL) {
		return 0;
	}
	if ((old & UMPT_VALID) && !same) {
		ppnum_t opn = (ppnum_t)atop_64(umpt_pa(old));
		struct umpv_head *oh = um_pvhead(opn);
		if (oh != NULL) {
			volatile uint32_t *l = um_pvlk_of(opn);
			um_spin_take(l);
			struct umpv_entry *pv = umpv_remove(oh, x, va);
			um_spin_drop(l);
			if (pv != NULL) {
				um_pv_free(pv);
			}
		}
	}
	if (h != NULL) {
		volatile uint32_t *l = um_pvlk_of((ppnum_t)atop_64(pa));
		uint32_t set = umpv_enter_attrs(0, prot, fault, wired);
		um_spin_take(l);
		if (!same && h->first == NULL) {
			/* first mapping: the page's INTERNAL/REUSABLE come from it, as stock pmap_enter */
			__atomic_fetch_and(&h->attrs, ~(UMPV_INTERNAL | UMPV_REUSABLE), __ATOMIC_RELAXED);
			set |= ((options & PMAP_OPTIONS_INTERNAL) ? UMPV_INTERNAL : 0) |
			    ((options & PMAP_OPTIONS_REUSABLE) ? UMPV_REUSABLE : 0);
		}
		if (set != 0) {
			__atomic_fetch_or(&h->attrs, set, __ATOMIC_RELAXED);
		}
		if (npv != NULL) {
			umpv_insert(h, npv, x, va);
		}
		um_spin_drop(l);
	}
	umpt_entry_t ne = umpt_make(pa, um_pcimem_clip(pa, PAGE_SIZE, prot), 0, wired, cache);
	uint32_t hw = um_desired_hw(x, ne);
	hw = um_pcimem_user_hw(pa, same && old_hw != 0, hw);  /* fast-mode memory BAR of a gone slot: no new host page */
	ne = umpt_set_hwprot(ne, hw);
	if (old & UMPT_ALTACCT) {
		ne |= (options & PMAP_OPTIONS_ALT_ACCT) ? UMPT_ALTACCT : 0;
	} else if (options & PMAP_OPTIONS_ALT_ACCT) {
		ne |= UMPT_ALTACCT;
	}
	ne = um_account(x, old, ne);
	*slot = ne;
	um_user_host_update_locked(x, va, pa, old_hw, hw, !same && old_hw != 0);
	return 1;
}

void um_sidt_rewrite_page(uint8_t *pg);
void um_dax_left_code(uint32_t pn);      /* um_dax.c */
extern uint32_t um_a64sr_on;             /* um_a64sr.c */
extern bool um_os27;                     /* the same */
extern uint64_t um_a64sr_rw;
#include "um_a64exec_k.h"

/* an enter's cache attribute (umpt_make), from VM_WIMG_* */
static uint32_t
um_enter_cache(unsigned int flags)
{
	switch (flags & VM_WIMG_MASK) {
	case VM_WIMG_IO:
		return 1;
	case VM_WIMG_WTHRU:
		return 2;
	case VM_WIMG_WCOMB:
		return 3;
	default:
		return 0;
	}
}

static uint32_t
um_enter_prot(pmap_t pmap, vm_prot_t prot)
{
	uint32_t uprot = um_vmprot_to_ump(prot);

	(void)pmap;
#if DEVELOPMENT || DEBUG
	if (!pmap->nx_enabled && (uprot & UMP_R)) {
		uprot |= UMP_X;
	}
#endif
	return uprot;
}

kern_return_t
pmap_enter_options(
	pmap_t                  pmap,
	vm_map_offset_t         vaddr,
	ppnum_t                 pn,
	vm_prot_t               prot,
	vm_prot_t               fault_type,
	unsigned int            flags,
	boolean_t               wired,
	unsigned int            options,
	void                    *arg,
	pmap_mapping_type_t     mapping_type)
{
	struct um_pmap_ext *x;
	bool superpage = (flags & VM_MEM_SUPERPAGE) != 0;
	uint32_t npages = superpage ? (uint32_t)(I386_LPGBYTES >> PAGE_SHIFT) : 1;
	bool canwait = !(options & PMAP_OPTIONS_NOWAIT);

	(void)arg;
	(void)mapping_type;
	if (pmap == PMAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	if (pn == vm_page_guard_addr || pn == vm_page_fictitious_addr) {
		if (options & PMAP_OPTIONS_NOENTER) {
			return KERN_SUCCESS;
		}
		return KERN_INVALID_ARGUMENT;
	}
	x = um_ext(pmap);
	vaddr &= ~(vm_map_offset_t)PAGE_MASK;
	if (superpage) {
		vaddr &= ~(vm_map_offset_t)I386_LPGMASK;
	}

	if (options & PMAP_OPTIONS_NOENTER) {
		/* "expand only": make sure later enters will not need memory */
		return um_reserve(4, npages, canwait) ? KERN_SUCCESS : KERN_RESOURCE_SHORTAGE;
	}

	uint32_t cache = um_enter_cache(flags), uprot = um_enter_prot(pmap, prot);
	uint32_t ufault = um_vmprot_to_ump(fault_type);
	uint64_t pa = ptoa_64(pn);

	if ((uprot & UMP_X) && pmap != kernel_pmap && !superpage && pmap_valid_page(pn)) {
		if (um_pa_is_dax(pa)) {
			/* a page of a file, as the file has it: um_dax.c decided at the fill, and gave a page to rewrite another address */
			um_dax_left_code(pn);
		} else {
			if (__improbable(um_a64sr_on) && vaddr - 0x180000000ull < (um_os27 ? 0x200000000ull : 0x180000000ull)) {
				os_atomic_inc(&um_a64sr_rw, relaxed);
			}
			/* um_a64exec: in such a process only a64run and the native dyld (and, by its own pmap, the native cache) are x86_64 code */
			if (__probable(um_a64exec_on == 0) || vaddr >= UM_A64RUN_BASE || vm_map_pmap(current_map()) != pmap || !um_a64_map_marked(current_map())) {
				um_sidt_rewrite_page((uint8_t *)um_phystokv(pa));      /* um_sidt.c */
			}
		}
	}
	if (__improbable(um_ip_map_wait != NULL) && x->is_kernel) {
		um_ip_map_wait(vaddr, (uint64_t)npages * PAGE_SIZE);    /* sleeps for other processes: not under UM_LOCK */
	}
	if (__improbable(um_hf_size != 0) && x->is_kernel) {
		unsigned hf = um_hf_at(vaddr);
		if (hf != 0) {
			kern_return_t kr = um_hf_fill(hf, vaddr, pa, (uint64_t)npages * PAGE_SIZE, uprot, canwait);
			if (kr != KERN_SUCCESS) {
				return kr;
			}
		}
	}

	for (;;) {
		if (!um_reserve(4, npages, canwait)) {
			if (!canwait) {
				return KERN_RESOURCE_SHORTAGE;
			}
			panic("xnu-um pmap_enter: out of page-table memory before pmap_init");
		}
		if (__improbable(x->nr.n != 0)) {
			(void)um_nr_room(x, canwait);   /* no room: the clip drops the rest of the split range */
		}
		if (um_pmlock_split && npages == 1 && !x->is_kernel && x->grands == NULL) {
			UM_LOCK_SH(x);
			if (x->nr.n != 0 && __probable(x->grands == NULL)) {
				um_nr_enter_locked(x, vaddr, vaddr + PAGE_SIZE);
			}
			int r = um_enter_user_sh(x, vaddr, pa, uprot, ufault, wired, options, cache);
			UM_UNLOCK_SH(x);
			if (r > 0) {
				return KERN_SUCCESS;
			}
			if (r == 0) {
				continue;
			}
		}
		UM_LOCK();
		if (__improbable(x->nr.n != 0)) {
			um_nr_enter_locked(x, vaddr, vaddr + (uint64_t)npages * PAGE_SIZE);
		}
		bool ok = um_enter_locked(x, vaddr, pa, uprot, ufault, wired, options, npages, cache);
		UM_UNLOCK();
		if (ok) {
			return KERN_SUCCESS;
		}
	}
}

kern_return_t
pmap_enter(
	pmap_t          pmap,
	vm_map_offset_t vaddr,
	ppnum_t         pn,
	vm_prot_t       prot,
	vm_prot_t       fault_type,
	unsigned int    flags,
	boolean_t       wired,
	pmap_mapping_type_t mapping_type)
{
	return pmap_enter_options(pmap, vaddr, pn, prot, fault_type, flags, wired, PMAP_EXPAND_OPTIONS_NONE,
	           NULL, mapping_type);
}

kern_return_t
pmap_enter_options_addr(
	pmap_t pmap,
	vm_map_address_t v,
	pmap_paddr_t pa,
	vm_prot_t prot,
	vm_prot_t fault_type,
	unsigned int flags,
	boolean_t wired,
	unsigned int options,
	__unused void *arg,
	pmap_mapping_type_t mapping_type)
{
	return pmap_enter_options(pmap, v, (ppnum_t)atop_64(pa), prot, fault_type, flags, wired, options, arg,
	           mapping_type);
}

kern_return_t
pmap_map_block_addr(
	pmap_t pmap,
	addr64_t va,
	pmap_paddr_t pa,
	uint32_t size,
	vm_prot_t prot,
	int attr,
	unsigned int flags)
{
	return pmap_map_block(pmap, va, (ppnum_t)atop_64(pa), size, prot, attr, flags);
}

/*
 * How many of the next left pages of a block mapping go in as one piece: up to the next 2 MiB of addresses, so that a
 * piece fills one page table and the lock is held for a bounded time. All of it is in one mirrorable window: there
 * the host can map a run at once. 1: pmap_enter does it, page by page (register BARs, the end of a window, heap file
 * pages, which um_hf_fill makes exist first, code of a program, which may have to be rewritten, and the time before
 * the pools can grow).
 */
#define UM_BLOCK_PIECE (2ull << 20)
static uint32_t
um_block_pages(pmap_t pmap, uint64_t va, uint64_t pa, uint32_t left, uint32_t uprot)
{
	const uint64_t to_end = (UM_BLOCK_PIECE - (va & (UM_BLOCK_PIECE - 1))) >> PAGE_SHIFT;
	const uint32_t n = (uint32_t)MIN(to_end, (uint64_t)left);

	if (!um_vm_ready || ((uprot & UMP_X) && pmap != kernel_pmap) || um_hf_is_pa(pa) ||
	    !um_pa_range_one_win(pa, ptoa_64(n))) {
		return 1;
	}
	return n;
}

/* one piece (um_block_pages), wired: what pmap_enter does for each page, with one reserve, one lock and one host map.
   Waits for memory; a try that ran out of table pages is done again from the start, over the same entries */
static void
um_enter_block(struct um_pmap_ext *x, uint64_t va, uint64_t pa, uint32_t uprot, uint32_t npages, uint32_t cache)
{
	const uint64_t len = ptoa_64(npages);
	bool ok = false;

	if (__improbable(um_ip_map_wait != NULL) && x->is_kernel) {
		um_ip_map_wait(va, len);        /* sleeps for other processes: not under UM_LOCK */
	}
	while (!ok) {
		if (!um_reserve(4, npages, true)) {
			panic("xnu-um pmap_map_block: out of page-table memory");
		}
		if (__improbable(x->nr.n != 0)) {
			(void)um_nr_room(x, true);
		}
		UM_LOCK();
		if (__improbable(x->nr.n != 0)) {
			um_nr_enter_locked(x, va, va + len);
		}
		ok = um_enter_locked(x, va, pa, uprot, 0, true, PMAP_EXPAND_OPTIONS_NONE, npages, cache);
		UM_UNLOCK();
	}
}

/* physically contiguous, wired. Each page ends up as pmap_enter would leave it */
kern_return_t
pmap_map_block(
	pmap_t          pmap,
	addr64_t        va,
	ppnum_t         pa,
	uint32_t        size,
	vm_prot_t       prot,
	int             attr,
	__unused unsigned int   flags)
{
	const bool superpage = (attr & VM_MEM_SUPERPAGE) != 0;
	uint32_t step = superpage ? (uint32_t)(I386_LPGBYTES / PAGE_SIZE) : 1;

	for (uint32_t page = 0; page < size; page += step) {
		if (!superpage && pmap != PMAP_NULL) {
			const uint32_t uprot = um_enter_prot(pmap, prot);

			va &= ~(addr64_t)PAGE_MASK;
			step = um_block_pages(pmap, va, ptoa_64(pa), size - page, uprot);
			if (step > 1) {
				um_enter_block(um_ext(pmap), va, ptoa_64(pa), uprot, step,
				    um_enter_cache((unsigned int)attr));
				va += ptoa_64(step);
				pa += step;
				continue;
			}
		}
		kern_return_t kr = pmap_enter(pmap, va, pa, prot, VM_PROT_NONE, (unsigned int)attr, TRUE,
		    PMAP_MAPPING_TYPE_INFER);
		if (kr != KERN_SUCCESS) {
			panic("%s: failed pmap_enter, pmap=%p, va=%#llx, pa=%u, size=%u, prot=%#x",
			    __FUNCTION__, pmap, va, pa, size, prot);
		}
		va += ptoa_64(step);
		pa += step;
	}
	return KERN_SUCCESS;
}

/* map physical [start, end) at kernel virt; returns the next free virt */
vm_offset_t
pmap_map(
	vm_offset_t     virt,
	vm_map_offset_t start_addr,
	vm_map_offset_t end_addr,
	vm_prot_t       prot,
	unsigned int    flags)
{
	while (start_addr < end_addr) {
		(void)pmap_enter(kernel_pmap, (vm_map_offset_t)virt, (ppnum_t)atop_64(start_addr), prot,
		    VM_PROT_NONE, flags, TRUE, PMAP_MAPPING_TYPE_INFER);
		virt += PAGE_SIZE;
		start_addr += PAGE_SIZE;
	}
	return virt;
}

vm_offset_t
pmap_map_bd(
	vm_offset_t     virt,
	vm_map_offset_t start_addr,
	vm_map_offset_t end_addr,
	vm_prot_t       prot,
	unsigned int    flags)
{
	/* device ranges outside RAM cannot be mirrored: the radix records them, the host VA stays PROT_NONE */
	return pmap_map(virt, start_addr, end_addr, prot, (flags & ~VM_WIMG_MASK) | VM_WIMG_IO);
}

/* ======================================================================================
 * read-only zones: writes go through the (writable) physmap alias, like stock x86_64/pmap.c
 * ====================================================================================== */
static void
pmap_ro_zone_validate_element_dst(
	zone_id_t           zid,
	vm_offset_t         va,
	vm_offset_t         offset,
	vm_size_t           new_data_size)
{
	if (__improbable((zid < ZONE_ID__FIRST_RO) || (zid > ZONE_ID__LAST_RO))) {
		panic("%s: ZoneID %u outside RO range %u - %u", __func__, zid,
		    ZONE_ID__FIRST_RO, ZONE_ID__LAST_RO);
	}

	vm_size_t elem_size = zone_ro_size_params[zid].z_elem_size;

	zone_require_ro(zid, elem_size, (void*)va);

	if (__improbable(new_data_size > (elem_size - offset))) {
		panic("%s: New data size %lu too large for elem size %lu at addr %p",
		    __func__, (uintptr_t)new_data_size, (uintptr_t)elem_size, (void*)va);
	}
	if (__improbable(offset >= elem_size)) {
		panic("%s: Offset %lu too large for elem size %lu at addr %p",
		    __func__, (uintptr_t)offset, (uintptr_t)elem_size, (void*)va);
	}
}

static void
pmap_ro_zone_validate_element(
	zone_id_t           zid,
	vm_offset_t         va,
	vm_offset_t         offset,
	const vm_offset_t   new_data,
	vm_size_t           new_data_size)
{
	vm_offset_t sum = 0;

	if (__improbable(os_add_overflow(new_data, new_data_size, &sum))) {
		panic("%s: Integer addition overflow %p + %lu = %lu",
		    __func__, (void*)new_data, (uintptr_t)new_data_size, (uintptr_t)sum);
	}
	pmap_ro_zone_validate_element_dst(zid, va, offset, new_data_size);
}

static void *
um_ro_alias(vm_offset_t va)
{
	uint64_t pa = um_translate(kernel_pmap, va);
	if (pa == 0) {
		panic("xnu-um pmap: RO zone element %p is not mapped", (void *)va);
	}
	return um_phystokv(pa);
}

/* write (src) or zero (src == NULL) len bytes at kernel va through the physmap, page by page */
static void
um_ro_write(vm_offset_t va, const void *src, vm_size_t len)
{
	while (len != 0) {
		vm_size_t n = MIN(len, PAGE_SIZE - (va & PAGE_MASK));
		if (src != NULL) {
			memcpy(um_ro_alias(va), src, n);
			src = (const char *)src + n;
		} else {
			bzero(um_ro_alias(va), n);
		}
		va += n;
		len -= n;
	}
}

void
pmap_ro_zone_memcpy(
	zone_id_t             zid,
	vm_offset_t           va,
	vm_offset_t           offset,
	const vm_offset_t     new_data,
	vm_size_t             new_data_size)
{
	if (!new_data || new_data_size == 0) {
		return;
	}
	pmap_ro_zone_validate_element(zid, va, offset, new_data, new_data_size);
	um_ro_write(va + offset, (const void *)new_data, new_data_size);
}

uint64_t
pmap_ro_zone_atomic_op(
	zone_id_t             zid,
	vm_offset_t           va,
	vm_offset_t           offset,
	zro_atomic_op_t       op,
	uint64_t              value)
{
	vm_size_t value_size = op & 0xf;

	pmap_ro_zone_validate_element_dst(zid, va, offset, value_size);
	return __zalloc_ro_mut_atomic((vm_offset_t)um_ro_alias(va + offset), op, value);
}

void
pmap_ro_zone_bzero(
	zone_id_t         zid,
	vm_offset_t       va,
	vm_offset_t       offset,
	vm_size_t         size)
{
	pmap_ro_zone_validate_element(zid, va, offset, 0, size);
	um_ro_write(va + offset, NULL, size);
}

/* ======================================================================================
 * remove / protect / wiring
 * ====================================================================================== */
/*
 * um_pmap_remove of a pmap without grands, under its own lock. held: the caller keeps the entry until this returns, so
 * host-owned memory is unmapped without the lock. false: not such a pmap (any more), what is left is the caller's
 */
static bool
um_pmap_remove_own(struct um_pmap_ext *x, uint64_t s, uint64_t e, bool del, bool held)
{
	while (s < e) {
		struct um_ho_op v[UM_HO_OUT];
		uint64_t to = e;
		uint32_t n = 0;

		if (held && x->nr.n != 0) {
			(void)um_nr_room(x, true);
		}
		UM_LOCK_SH(x);
		if (__improbable(x->grands != NULL)) {  /* again, under the lock: see um_enter_user_sh */
			UM_UNLOCK_SH(x);
			return false;
		}
		const um_as_t as = x->as;
		if (x->nr.n != 0) {
			if (del && x->nr.n >= x->nr.cap && umnr_hneed(&x->nr, s, e)) {
				UM_UNLOCK_SH(x);
				/* a host-owned range is split, never dropped: this unmap waits for memory */
				(void)um_nr_room(x, true);
				continue;
			}
			/* without room for a split a piece loses its rights as a whole, also outside the entry: not
			   without the lock */
			if (held && (del || x->nr.cap - x->nr.n >= 2) && um_ho_direct(x)) {
				n = um_ho_changes_locked(x, s, &to, del, 0, v);
			}
			if (n != 0) {
				um_ho_out_locked(x, v, n);
			}
			um_nr_remove_locked(x, s, to, del);
		}
		if (x->pt.root != NULL) {
			(void)umpt_visit(&x->pt, s, to, um_remove_cb_sh, x);
		}
		um_q_sync_locked(x);
		UM_UNLOCK_SH(x);
		if (n != 0) {
			(void)um_ho_apply(x, as, v, n);
			um_ho_in(x);
		}
		s = to;
	}
	return true;
}

/* del: a real unmap, which also ends host-owned pieces; else those only lose their rights */
static void
um_pmap_remove(pmap_t map, addr64_t s64, addr64_t e64, bool del, bool held)
{
	struct um_pmap_ext *x;

	if (map == PMAP_NULL || s64 >= e64) {
		return;
	}
	x = um_ext(map);
	if (um_pmlock_split && !x->is_kernel && x->grands == NULL &&
	    um_pmap_remove_own(x, trunc_page_64(s64), round_page_64(e64), del, held)) {
		return;
	}
	for (;;) {
		UM_LOCK();
		if (__probable(!del || x->nr.n < x->nr.cap || !umnr_hneed(&x->nr, trunc_page_64(s64), round_page_64(e64)))) {
			break;
		}
		UM_UNLOCK();
		(void)um_nr_room(x, true);      /* a host-owned range is split, never dropped: this unmap waits for memory */
	}
	um_remove_range_locked(x, trunc_page_64(s64), round_page_64(e64), del);
	um_flush_tree_locked(x);
	UM_UNLOCK();
}

void
pmap_remove_options(
	pmap_t          map,
	addr64_t        s64,
	addr64_t        e64,
	int             options)
{
	um_pmap_remove(map, s64, e64, (options & PMAP_OPTIONS_UM_DELETE) != 0, (options & PMAP_OPTIONS_UM_HELD) != 0);
}

void
pmap_remove(
	pmap_t          map,
	addr64_t        s64,
	addr64_t        e64)
{
	pmap_remove_options(map, s64, e64, PMAP_OPTIONS_REMOVE);
}

struct um_protect_ctx {
	struct um_pmap_ext *x;
	uint32_t            mask;
	uint64_t            krun_va, krun_end;
	uint32_t            krun_prot;
};

static void
um_kprot_flush(struct um_protect_ctx *c)
{
	if (c->krun_end > c->krun_va) {
		um_kernel_host_protect(c->krun_va, c->krun_end - c->krun_va, c->krun_prot);
	}
	c->krun_va = c->krun_end = 0;
}

static int
um_protect_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_protect_ctx *c = ctx;
	umpt_entry_t e = *slot;

	if (!(e & UMPT_VALID)) {
		return 0;
	}
	uint32_t np = umpt_prot(e) & c->mask;
	if (np == umpt_prot(e)) {
		return 0;
	}
	umpt_entry_t ne = umpt_set_prot(e, np);
	uint32_t old_hw = umpt_hwprot(e);
	uint32_t hw = um_desired_hw(c->x, ne);
	if (!c->x->is_kernel) {
		hw = um_pcimem_user_hw(umpt_pa(e), old_hw != 0, hw);  /* fast-mode memory BAR of a gone slot: no new host page */
	}
	ne = umpt_set_hwprot(ne, hw);
	*slot = ne;
	if (c->x->is_kernel) {
		if (!um_pa_is_mirrorable(umpt_pa(e))) {
			return 0;
		}
		if (c->krun_end == va && c->krun_prot == hw) {
			c->krun_end += PAGE_SIZE;
		} else {
			um_kprot_flush(c);
			c->krun_va = va;
			c->krun_end = va + PAGE_SIZE;
			c->krun_prot = hw;
		}
	} else {
		um_user_host_update_locked(c->x, va, umpt_pa(e), old_hw, hw, false);
	}
	return 0;
}

void
pmap_protect_options(
	pmap_t          map,
	vm_map_offset_t sva,
	vm_map_offset_t eva,
	vm_prot_t       prot,
	unsigned int    options,
	void            *arg)
{
	struct um_pmap_ext *x;
	struct um_protect_ctx c = { 0 };

	(void)arg;
	if (map == PMAP_NULL || sva >= eva) {
		return;
	}
	if (prot == VM_PROT_NONE) {
		/* never a real unmap, whatever the options say */
		um_pmap_remove(map, sva, eva, false, (options & PMAP_OPTIONS_UM_HELD) != 0);
		return;
	}
	x = um_ext(map);
	c.x = x;
	/* never increase: drop W and/or X; R stays (x86 has no "no read" mapping) */
	c.mask = UMP_R | ((prot & VM_PROT_WRITE) ? UMP_W : 0) | ((prot & VM_PROT_EXECUTE) ? UMP_X : 0);
#if DEVELOPMENT || DEBUG
	if (!map->nx_enabled) {
		c.mask |= UMP_X;
	}
#endif
	const uint64_t e = round_page_64(eva);
	const bool held = (options & PMAP_OPTIONS_UM_HELD) != 0;
	for (uint64_t s = trunc_page_64(sva), to; s < e; s = to) {
		struct um_ho_op v[UM_HO_OUT];
		uint32_t n = 0;

		to = e;
		if (held && x->nr.n != 0) {
			(void)um_nr_room(x, true);
		}
		const bool own = um_nr_lock(x);
		const um_as_t as = x->as;
		if (x->nr.n != 0) {
			/* as in um_pmap_remove_own */
			if (held && own && x->nr.cap - x->nr.n >= 2 && um_ho_direct(x)) {
				n = um_ho_changes_locked(x, s, &to, false, c.mask, v);
			}
			if (n != 0) {
				um_ho_out_locked(x, v, n);
			}
			um_nr_protect_locked(x, s, to, c.mask);
		}
		if (x->pt.root != NULL) {
			(void)umpt_visit(&x->pt, s, to, um_protect_cb, &c);
		}
		um_kprot_flush(&c);
		um_flush_tree_locked(x);
		um_nr_unlock(x, own);
		if (n != 0) {
			(void)um_ho_apply(x, as, v, n);
			um_ho_in(x);
		}
	}
}

void
pmap_protect(
	pmap_t          map,
	vm_map_offset_t sva,
	vm_map_offset_t eva,
	vm_prot_t       prot)
{
	pmap_protect_options(map, sva, eva, prot, 0, NULL);
}

/*
 * The VM unwires by map entry, not by mapping: vm_fault_unwire (munlock, or munmap and exit of a wired entry) calls this
 * for every page of the entry, also when an earlier mprotect(PROT_NONE) removed the mapping. That removal has already
 * taken the page out of the wired ledger (um_account), so there is nothing to change then. Stock x86 looks at the PTE
 * only: with an empty one it changes nothing, and it panics only when the whole page table is missing. Here a missing
 * slot counts as an empty one too (as in stock's arm pmap for an unwire): our tables are filled at other times than
 * stock's. The only caller (vm_fault.c) never wires through here.
 */
uint64_t um_chwire_absent;      /* machdep.um.chwire_absent */

void
pmap_change_wiring(
	pmap_t          map,
	vm_map_offset_t vaddr,
	boolean_t       wired)
{
	struct um_pmap_ext *x = um_ext(map);
	umpt_entry_t *slot;

	UM_LOCK();
	slot = (x->pt.root != NULL) ? umpt_slot(&x->pt, trunc_page_64(vaddr), false) : NULL;
	if (slot != NULL && (*slot & UMPT_VALID)) {
		umpt_entry_t old = *slot, ne = wired ? (old | UMPT_WIRED) : (old & ~UMPT_WIRED);
		ne = um_account(x, old, ne);
		*slot = ne;
	} else {
		um_chwire_absent++;
	}
	UM_UNLOCK();
}

void
pmap_pageable(
	__unused pmap_t                 pmap,
	__unused vm_map_offset_t        start_addr,
	__unused vm_map_offset_t        end_addr,
	__unused boolean_t              pageable)
{
}

void
pmap_pre_expand(pmap_t pmap, vm_map_offset_t vaddr)
{
	(void)pmap;
	(void)vaddr;
	(void)um_reserve(4, 1, true);
}

kern_return_t
pmap_pre_expand_large(pmap_t pmap, vm_map_offset_t vaddr)
{
	(void)pmap;
	(void)vaddr;
	return um_reserve(4, (uint32_t)(I386_LPGBYTES >> PAGE_SHIFT), true) ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t
pmap_expand(pmap_t map, vm_map_offset_t vaddr, unsigned int options)
{
	(void)map;
	(void)vaddr;
	return um_reserve(4, 1, !(options & PMAP_EXPAND_OPTIONS_NOWAIT)) ? KERN_SUCCESS : KERN_RESOURCE_SHORTAGE;
}

/* ======================================================================================
 * physical-page (pv) operations
 * ====================================================================================== */
#define UM_PV_REMOVE   1
#define UM_PV_RDONLY   2
#define UM_PV_REFRESH  3              /* attributes changed: recompute host protections */
#define UM_PV_REMOVE_SYNC 4           /* UM_PV_REMOVE, and every touched queue is sent before the unlock returns */

struct um_touched {
	uint32_t n;
	bool     overflow;
	struct um_pmap_ext *x[16];
};

static void
um_touch(struct um_touched *t, struct um_pmap_ext *x)
{
	for (uint32_t i = 0; i < t->n; i++) {
		if (t->x[i] == x) {
			return;
		}
	}
	if (t->n < 16) {
		t->x[t->n++] = x;
	} else {
		um_flush_tree_locked(x);  /* rare: flush right away */
	}
}

/* kernel-writable mappings keep a page referenced+modified (kernel writes are not observable) */
static uint32_t
um_kernel_refmod(struct umpv_head *h)
{
	uint32_t a = 0;
	for (struct umpv_entry *e = h->first; e != NULL; e = e->next) {
		struct um_pmap_ext *x = e->pmap;
		if (x->is_kernel) {
			umpt_entry_t *s = umpt_slot(&x->pt, e->va, false);
			a |= UMPV_REF;
			if (s != NULL && (umpt_prot(*s) & UMP_W)) {
				a |= UMPV_MOD;
			}
		}
	}
	return a;
}

/* returns VM_MEM_REFERENCED/MODIFIED of the page before the operation */
static unsigned int
um_pv_op_locked(ppnum_t pn, int op, unsigned int options)
{
	struct umpv_head *h = um_pvhead(pn);
	struct um_touched t = { 0 };
	unsigned int refmod;

	if (h == NULL) {
		return 0;
	}
	refmod = ((h->attrs & UMPV_REF) ? VM_MEM_REFERENCED : 0) | ((h->attrs & UMPV_MOD) ? VM_MEM_MODIFIED : 0);

	struct umpv_entry **pp = &h->first;
	while (*pp != NULL) {
		struct umpv_entry *e = *pp;
		struct um_pmap_ext *x = e->pmap;
		umpt_entry_t *slot = umpt_slot(&x->pt, e->va, false);

		if (slot == NULL || !(*slot & UMPT_VALID) || umpt_pa(*slot) != ptoa_64(pn)) {
			panic("xnu-um pmap: pv entry (pmap %p va 0x%llx) does not map page 0x%x",
			    x->pmap, e->va, pn);
		}
		if (op == UM_PV_REMOVE || op == UM_PV_REMOVE_SYNC) {
			umpt_entry_t marker = 0;
			/* only internal pages go to the compressor (stock pmap_page_protect_options) */
			if (!x->is_kernel && (h->attrs & UMPV_INTERNAL) && (options & PMAP_OPTIONS_COMPRESSOR)) {
				marker = UMPT_COMPRESSED | ((*slot & UMPT_ALTACCT) ? UMPT_ALTACCT : 0);
			} else if (!x->is_kernel && (h->attrs & UMPV_INTERNAL) &&
			    (options & PMAP_OPTIONS_COMPRESSOR_IFF_MODIFIED) && (h->attrs & UMPV_MOD)) {
				marker = UMPT_COMPRESSED | ((*slot & UMPT_ALTACCT) ? UMPT_ALTACCT : 0);
			}
			*pp = e->next;
			h->nmap--;
			e->next = NULL;
			um_drop_mapping_locked(x, e->va, slot, marker, NULL, false);
			um_pv_free(e);
			if (x->is_kernel) {
				/* kernel host ops are immediate */
			} else if (op == UM_PV_REMOVE_SYNC) {
				/* no deferral (um_q_sync_locked): x's and its grands' queues go to the host at this unlock */
				um_q_flush_locked(x);
				for (struct um_grand_link *l = x->grands; l != NULL; l = l->next) {
					um_q_flush_locked(l->grand);
				}
			} else {
				um_touch(&t, x);
			}
			continue;
		}

		umpt_entry_t old = *slot, ne = old;
		if (op == UM_PV_RDONLY) {
			ne = umpt_set_prot(old, umpt_prot(old) & ~UMP_W);
		}
		uint32_t hw = um_desired_hw(x, ne);
		if (!x->is_kernel) {
			hw = um_pcimem_user_hw(umpt_pa(old), umpt_hwprot(old) != 0, hw);  /* the memory BAR has no pv entries: for uniformity */
		}
		ne = umpt_set_hwprot(ne, hw);
		*slot = ne;
		if (x->is_kernel) {
			if (umpt_hwprot(old) != hw) {
				um_kernel_host_protect(e->va, PAGE_SIZE, hw);
			}
		} else if (umpt_hwprot(old) != hw) {
			um_user_host_update_locked(x, e->va, umpt_pa(old), umpt_hwprot(old), hw, false);
			um_touch(&t, x);
		}
		pp = &e->next;
	}
	for (uint32_t i = 0; i < t.n; i++) {
		um_flush_tree_locked(t.x[i]);
	}
	return refmod;
}

unsigned int
pmap_disconnect_options(ppnum_t pa, unsigned int options, void *arg)
{
	unsigned int refmod;

	(void)arg;
	UM_LOCK();
	refmod = um_pv_op_locked(pa, UM_PV_REMOVE, options);
	UM_UNLOCK();
	if (options & PMAP_OPTIONS_NOREFMOD) {
		return 0;
	}
	return refmod;
}

/*
 * For um_dax.c um_dax_relscan: pmap_disconnect whose queued ops (including ops deferred earlier for the same
 * pmaps) reach the host before it returns: the caller is about to give the page's host backing away.
 */
void um_pmap_disconnect_sync(ppnum_t pn);
void
um_pmap_disconnect_sync(ppnum_t pn)
{
	UM_LOCK();
	(void)um_pv_op_locked(pn, UM_PV_REMOVE_SYNC, 0);
	UM_UNLOCK();
}

unsigned int
pmap_disconnect(ppnum_t pa)
{
	return pmap_disconnect_options(pa, 0, NULL);
}

void
pmap_page_protect_options(
	ppnum_t         pn,
	vm_prot_t       prot,
	unsigned int    options,
	void            *arg)
{
	(void)arg;
	switch (prot) {
	case VM_PROT_READ:
	case VM_PROT_READ | VM_PROT_EXECUTE:
		UM_LOCK();
		(void)um_pv_op_locked(pn, UM_PV_RDONLY, options);
		UM_UNLOCK();
		return;
	case VM_PROT_ALL:
		return;
	default:
		UM_LOCK();
		(void)um_pv_op_locked(pn, UM_PV_REMOVE, options);
		UM_UNLOCK();
		return;
	}
}

void
pmap_page_protect(
	ppnum_t         pn,
	vm_prot_t       prot)
{
	pmap_page_protect_options(pn, prot, 0, NULL);
}

static unsigned int
um_refmod_bits(struct umpv_head *h)
{
	uint32_t a = h->attrs | um_kernel_refmod(h);
	return ((a & UMPV_REF) ? VM_MEM_REFERENCED : 0) | ((a & UMPV_MOD) ? VM_MEM_MODIFIED : 0);
}

unsigned int
pmap_get_refmod(ppnum_t pn)
{
	struct umpv_head *h;
	unsigned int r = 0;

	if ((h = um_pvhead(pn)) == NULL) {
		return 0;
	}
	/*
	 * A hot path: the attrs word alone needs no lock. Only kernel mappings can add bits, and
	 * finding them walks the pv list, which needs the lock: skip that when both bits are set or nothing is mapped.
	 */
	uint32_t a = __atomic_load_n(&h->attrs, __ATOMIC_RELAXED);
	if ((a & (UMPV_REF | UMPV_MOD)) == (UMPV_REF | UMPV_MOD) || __atomic_load_n(&h->first, __ATOMIC_RELAXED) == NULL) {
		return ((a & UMPV_REF) ? VM_MEM_REFERENCED : 0) | ((a & UMPV_MOD) ? VM_MEM_MODIFIED : 0);
	}
	UM_LOCK();
	r = um_refmod_bits(h);
	UM_UNLOCK();
	return r;
}

boolean_t
pmap_is_modified(ppnum_t pn)
{
	return (pmap_get_refmod(pn) & VM_MEM_MODIFIED) ? TRUE : FALSE;
}

boolean_t
pmap_is_referenced(ppnum_t pn)
{
	return (pmap_get_refmod(pn) & VM_MEM_REFERENCED) ? TRUE : FALSE;
}

/*
 * Diagnostic, test builds only (boot-arg um_refclr_diag=1): who clears REF on mapped pages (each clear costs a
 * ref-emulation fault on the next access, where hardware would only set the A bit). machdep.um.refclr: the callers 2
 * and 3 frames up.
 */
#if XNU_UM_TESTS
static TUNABLE(bool, um_refclr_diag, "um_refclr_diag", false);
#define UM_REFCLR_N 12
uint64_t um_refclr_pc[UM_REFCLR_N][3];          /* pc2, pc3, count (under UM_LOCK) */

static void
um_refclr_note(void)
{
	uintptr_t bt[5] = { 0 };
	unsigned n = backtrace(bt, 5, NULL, NULL);
	uint64_t p2 = n > 2 ? bt[2] : 0, p3 = n > 3 ? bt[3] : 0;
	for (unsigned i = 0; i < UM_REFCLR_N; i++) {
		if (um_refclr_pc[i][2] == 0 || (um_refclr_pc[i][0] == p2 && um_refclr_pc[i][1] == p3)) {
			um_refclr_pc[i][0] = p2;
			um_refclr_pc[i][1] = p3;
			um_refclr_pc[i][2]++;
			return;
		}
	}
}
#endif /* XNU_UM_TESTS */

/*
 * Second-write refaults: vm_page_balance_inactive (vm_pageout.c) keeps the inactive queue at its target by moving
 * pages off the active tail and clearing REF with PMAP_OPTIONS_NOFLUSH, also with no memory pressure at all
 * (um_refclr_diag: nearly all REF clears on mapped pages in a benchmark loop). On x86 hardware that only
 * clears the PTE A bit: the next access sets it again with a page walk. Here the only way to observe the next access
 * is to revoke the host mirrors, and every such access then costs a ref-emulation fault. The caller marks
 * that clear PMAP_OPTIONS_UM_AGE (patches/um/vm-balance-inactive-age.patch). With um_reflazy (default on) it is
 * skipped while free memory is plentiful (vm_page_free_count above 2x vm_page_free_target): the page stays referenced.
 * That is a legal outcome of the hardware clear: a stale TLB entry or a later access sets the A bit again, and REF never
 * affects data integrity (MOD clears are always exact). Below the threshold every clear is
 * exact, so under memory pressure ageing works as before. The cost is that pages aged while memory was plentiful get
 * one extra second chance from the first pageout_scan pass. Boot-arg um_reflazy=0 gives the old behaviour (A/B).
 * machdep.um.refclr: the "skipped" count.
 */
static TUNABLE(bool, um_reflazy, "um_reflazy", true);
uint64_t um_reflazy_skipped;
extern uint32_t um_room_step_now;       /* not 0: the host is short, and file pages have to age (um_hosted_room.c) */

/*
 * PMAP_OPTIONS_SET_REUSABLE / CLEAR_REUSABLE (madvise MADV_FREE_REUSABLE / REUSE: vm_object_deactivate_pages,
 * vm_object_reuse_pages) flip the page's REUSABLE attribute and move each user mapping between internal (+ phys_footprint)
 * or external and reusable, as stock phys_attribute_clear. ALTACCT leaves stay where they are (stock leaves their
 * footprint unchanged too). Under UM_LOCK.
 */
static void
um_reusable_locked(ppnum_t pn, struct umpv_head *h, bool set)
{
	uint32_t a = h->attrs;

	if (set == ((a & UMPV_REUSABLE) != 0)) {
		return;
	}
	h->attrs = set ? (a | UMPV_REUSABLE) : (a & ~UMPV_REUSABLE);
	if (!um_ledgers) {
		return;
	}
	uint32_t nc = set ? UM_ACCT_REU : (a & UMPV_INTERNAL) ? UM_ACCT_INT : UM_ACCT_EXT;
	for (struct umpv_entry *e = h->first; e != NULL; e = e->next) {
		struct um_pmap_ext *x = e->pmap;
		umpt_entry_t *slot;

		if (x->is_kernel || x->pmap == NULL || x->pmap->ledger == LEDGER_NULL ||
		    (slot = umpt_slot(&x->pt, e->va, false)) == NULL || !(*slot & UMPT_VALID) ||
		    umpt_pa(*slot) != ptoa_64(pn)) {
			continue;
		}
		umpt_entry_t old = *slot;
		uint32_t oc = umpt_acct(old);
		if (oc == UM_ACCT_NONE || oc == nc || (oc == UM_ACCT_INT && (old & UMPT_ALTACCT))) {
			continue;
		}
		um_ledger_cat(x->pmap, oc, false, -1);
		um_ledger_cat(x->pmap, nc, false, 1);
		*slot = umpt_set_acct(old, nc);
		um_ledger_st[2]++;
	}
}

void
pmap_clear_refmod_options(ppnum_t pn, unsigned int mask, unsigned int options, void *arg)
{
	struct umpv_head *h;

	(void)arg;
	if (um_reflazy && (options & PMAP_OPTIONS_UM_AGE) &&
	    (mask & (VM_MEM_REFERENCED | VM_MEM_MODIFIED)) == VM_MEM_REFERENCED &&
	    vm_page_free_count > 2 * vm_page_free_target && os_atomic_load(&um_room_step_now, relaxed) == 0) {
		um_reflazy_skipped++;   /* statistics only: racy increments are fine */
		return;
	}
	UM_LOCK();
	if ((h = um_pvhead(pn)) != NULL) {
		uint32_t clr = ((mask & VM_MEM_REFERENCED) ? UMPV_REF : 0) | ((mask & VM_MEM_MODIFIED) ? UMPV_MOD : 0);
#if XNU_UM_TESTS
		if (um_refclr_diag && (clr & UMPV_REF) && (h->attrs & UMPV_REF) && h->first != NULL) {
			um_refclr_note();
		}
#endif /* XNU_UM_TESTS */
		h->attrs &= ~clr;
		if (options & (PMAP_OPTIONS_SET_REUSABLE | PMAP_OPTIONS_CLEAR_REUSABLE)) {
			um_reusable_locked(pn, h, (options & PMAP_OPTIONS_SET_REUSABLE) != 0);
		}
		/* downgrade every mirror so the next access is observed again */
		if (clr != 0) {
			(void)um_pv_op_locked(pn, UM_PV_REFRESH, 0);
		}
	}
	UM_UNLOCK();
}

void
pmap_clear_refmod(ppnum_t pn, unsigned int mask)
{
	pmap_clear_refmod_options(pn, mask, 0, NULL);
}

bool
pmap_clear_refmod_range_options(
	pmap_t pmap __unused,
	vm_map_address_t start __unused,
	vm_map_address_t end __unused,
	unsigned int mask __unused,
	unsigned int options __unused)
{
	return false;
}

void
pmap_clear_modify(ppnum_t pn)
{
	pmap_clear_refmod(pn, VM_MEM_MODIFIED);
}

void
pmap_clear_reference(ppnum_t pn)
{
	pmap_clear_refmod(pn, VM_MEM_REFERENCED);
}

/*
 * pmap_clear_noencrypt runs on every page release (vm_page_free_prepare / vm_page_release) and would take
 * the global pmap lock each time (a real part of the lock spin during a GUI boot). The bits are already in the
 * wanted state almost always: look first, unlocked (attrs is one word; a concurrent change to other bits is redone
 * under the lock below), and only lock to change them.
 */
static void
um_set_attr(ppnum_t pn, uint32_t bits)
{
	struct umpv_head *h = um_pvhead(pn);

	if (h == NULL || (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & bits) == bits) {
		return;
	}
	UM_LOCK();
	h->attrs |= bits;
	UM_UNLOCK();
}

static void
um_clear_attr(ppnum_t pn, uint32_t bits)
{
	struct umpv_head *h = um_pvhead(pn);

	if (h == NULL || (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & bits) == 0) {
		return;
	}
	UM_LOCK();
	h->attrs &= ~bits;
	UM_UNLOCK();
}

static bool
um_test_attr(ppnum_t pn, uint32_t bits)
{
	struct umpv_head *h = um_pvhead(pn);
	return h != NULL && (h->attrs & bits) != 0;
}

void
pmap_set_modify(ppnum_t pn)
{
	um_set_attr(pn, UMPV_MOD | UMPV_REF);
}

void
pmap_set_reference(ppnum_t pn)
{
	um_set_attr(pn, UMPV_REF);
}

void
pmap_set_noencrypt(ppnum_t pn)
{
	um_set_attr(pn, UMPV_NOENCRYPT);
}

void
pmap_clear_noencrypt(ppnum_t pn)
{
	um_clear_attr(pn, UMPV_NOENCRYPT);
}

boolean_t
pmap_is_noencrypt(ppnum_t pn)
{
	return um_test_attr(pn, UMPV_NOENCRYPT) ? TRUE : FALSE;
}

boolean_t
pmap_has_managed_page(ppnum_t first, ppnum_t last)
{
	ppnum_t lo = um_pvh_base, hi = um_pvh_base + um_pvh_n - 1;
	return (um_pvh_n != 0 && first <= hi && last >= lo) ? TRUE : FALSE;
}

void
pmap_lock_phys_page(ppnum_t pn)
{
	um_lk_mix_note(&um_phys_locks[pn % UM_PHYS_LOCKS], (uintptr_t)__builtin_return_address(0));
	simple_lock(&um_phys_locks[pn % UM_PHYS_LOCKS], LCK_GRP_NULL);
}

void
pmap_unlock_phys_page(ppnum_t pn)
{
	simple_unlock(&um_phys_locks[pn % UM_PHYS_LOCKS]);
}

/* pages that carry UMPV_DISCARDED, free or not (um_freerep_there). A line of its own: every CPU that frees a marked
   page writes it */
static struct {
	uint64_t n;
	uint8_t pad[120];
} __attribute__((aligned(128))) um_pmap_marked;

uint64_t um_pmap_marked_count(void);
uint64_t
um_pmap_marked_count(void)
{
	return __atomic_load_n(&um_pmap_marked.n, __ATOMIC_RELAXED);
}

void
pmap_recycle_page(ppnum_t pn)
{
	/* the page is being freed: whatever it held since its last report is real data again */
	struct umpv_head *h = um_pvhead(pn);
	if (h != NULL && (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & UMPV_DISCARDED) &&
	    (__atomic_fetch_and(&h->attrs, ~UMPV_DISCARDED, __ATOMIC_RELAXED) & UMPV_DISCARDED)) {
		__atomic_fetch_sub(&um_pmap_marked.n, 1, __ATOMIC_RELAXED);
	}
}

/* free-page reporting (um_freerep.c): is the page's host copy discarded (UMPV_DISCARDED)? */
bool um_pmap_discarded(ppnum_t pn);
bool
um_pmap_discarded(ppnum_t pn)
{
	struct umpv_head *h = um_pvhead(pn);
	return h == NULL || (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & UMPV_DISCARDED) != 0;
}

/* May the new owner of a page just taken off the free queue use it without a memset (vm_fault.c)? Only when its host copy was
   given back, and the host promises that a program reported dead cannot write to it after that. */
bool um_pmap_zero_ok(ppnum_t pn);
bool
um_pmap_zero_ok(ppnum_t pn)
{
	struct umpv_head *h = um_pvhead(pn);
	return h != NULL && (__atomic_load_n(&h->attrs, __ATOMIC_RELAXED) & UMPV_DISCARDED) != 0 &&
	       UM_BEXT_HAS(flags) && (um_bext->flags & UM_BOOTEXT_STUB_GONE) != 0;
}

/* free-page reporting (um_freerep.c): mark a free page (held by the caller) discarded; true if it was not yet */
bool um_pmap_discard_mark(ppnum_t pn);
bool
um_pmap_discard_mark(ppnum_t pn)
{
	struct umpv_head *h = um_pvhead(pn);
	if (h == NULL || !(h->attrs & UMPV_MANAGED)) {
		return false;
	}
	if (__atomic_fetch_or(&h->attrs, UMPV_DISCARDED, __ATOMIC_RELAXED) & UMPV_DISCARDED) {
		return false;
	}
	__atomic_fetch_add(&um_pmap_marked.n, 1, __ATOMIC_RELAXED);
	return true;
}

/* cache attributes: recorded per page, no effect on the host (all RAM is write-back) */
unsigned int
pmap_cache_attributes(ppnum_t pn)
{
	struct umpv_head *h = um_pvhead(pn);
	unsigned int a = h ? (h->attrs & UMPV_CACHE_MASK) >> UMPV_CACHE_SHIFT : 0;
	return a ? a : VM_WIMG_COPYBACK;
}

void
pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr)
{
	struct umpv_head *h;

	UM_LOCK();
	if ((h = um_pvhead(pn)) != NULL) {
		h->attrs = (h->attrs & ~UMPV_CACHE_MASK) | (((cacheattr & VM_WIMG_MASK) << UMPV_CACHE_SHIFT) & UMPV_CACHE_MASK);
	}
	UM_UNLOCK();
}

void
pmap_batch_set_cache_attributes(
	const unified_page_list_t *page_list,
	unsigned int cacheattr)
{
	unified_page_list_iterator_t iter;

	for (unified_page_list_iterator_init(page_list, &iter);
	    !unified_page_list_iterator_end(&iter);
	    unified_page_list_iterator_next(&iter)) {
		bool is_fictitious = false;
		const ppnum_t pn = unified_page_list_iterator_page(&iter, &is_fictitious);
		if (!is_fictitious) {
			pmap_set_cache_attributes(pn, cacheattr);
		}
	}
}

unsigned int
pmap_get_cache_attributes(ppnum_t pn, boolean_t is_ept);
unsigned int
pmap_get_cache_attributes(ppnum_t pn, boolean_t is_ept)
{
	(void)pn;
	(void)is_ept;
	return 0;
}

void
pmap_sync_page_data_phys(__unused ppnum_t pa)
{
}

void
pmap_sync_page_attributes_phys(ppnum_t pa)
{
	(void)pa;
}

/* ======================================================================================
 * queries
 * ====================================================================================== */
ppnum_t
pmap_find_phys(pmap_t pmap, addr64_t va)
{
	return (ppnum_t)atop_64(um_translate(pmap, va));
}

ppnum_t
pmap_find_phys_nofault(pmap_t pmap, addr64_t va)
{
	return pmap_find_phys(pmap, va);
}

pmap_paddr_t
pmap_find_pa(pmap_t pmap, addr64_t va)
{
	return (pmap_paddr_t)um_translate(pmap, va);
}

addr64_t
kvtophys(vm_offset_t addr)
{
	return (addr64_t)um_translate(kernel_pmap, addr);
}

vm_size_t
pmap_query_pagesize(
	pmap_t          pmap,
	vm_map_offset_t vaddr)
{
	return um_translate(pmap, vaddr) != 0 ? PAGE_SIZE : 0;
}

kern_return_t
pmap_get_prot(pmap_t pmap, addr64_t va, vm_prot_t *protp)
{
	struct um_pmap_ext *x = um_ext(pmap), *owner;
	umpt_entry_t *slot;
	kern_return_t kr = KERN_FAILURE;

	if (x->is_kernel && um_in_image(va)) {
		*protp = VM_PROT_READ | (kernel_text_contains((vm_offset_t)va) ? VM_PROT_EXECUTE : VM_PROT_WRITE);
		return KERN_SUCCESS;
	}
	UM_LOCK();
	slot = um_lookup_slot_locked(x, trunc_page_64(va), &owner);
	if (slot != NULL) {
		*protp = um_ump_to_vmprot(umpt_prot(*slot));
		kr = KERN_SUCCESS;
	}
	UM_UNLOCK();
	return kr;
}

kern_return_t
pmap_query_page_info(
	pmap_t          pmap,
	vm_map_offset_t va,
	int             *disp_p)
{
	struct um_pmap_ext *x, *owner;
	umpt_entry_t *slot, e = 0;
	int disp = 0;
	bool sh;

	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		*disp_p = 0;
		return KERN_INVALID_ARGUMENT;
	}
	x = um_ext(pmap);
	/* a hot path (very many exclusive takes per GUI boot); a read of x's slot (and of a subord's, which only changes
	   exclusive) needs only the shared lock plus x's, as um_pmap_user_enter */
	sh = um_pmlock_split && x->grands == NULL;
	if (sh) {
		UM_LOCK_SH(x);
	} else {
		UM_LOCK();
	}
	owner = x;
	if (x->nnest != 0) {
		int i = umnest_find(x->nest, x->nnest, va);
		if (i >= 0) {
			owner = x->nest[i].subord;
		}
	}
	slot = (owner->pt.root != NULL) ? umpt_slot(&owner->pt, trunc_page_64(va), false) : NULL;
	if (slot != NULL) {
		e = *slot;
	}
	if (e & UMPT_VALID) {
		struct umpv_head *h = um_pvhead((ppnum_t)atop_64(umpt_pa(e)));
		disp |= PMAP_QUERY_PAGE_PRESENT;
		if (h != NULL && (h->attrs & UMPV_MANAGED)) {
			if (e & UMPT_ALTACCT) {
				disp |= PMAP_QUERY_PAGE_ALTACCT;
			} else if (h->attrs & UMPV_REUSABLE) {
				disp |= PMAP_QUERY_PAGE_REUSABLE;
			} else if (h->attrs & UMPV_INTERNAL) {
				disp |= PMAP_QUERY_PAGE_INTERNAL;
			}
		}
	} else if (e & UMPT_COMPRESSED) {
		disp |= PMAP_QUERY_PAGE_COMPRESSED;
		if (e & UMPT_ALTACCT) {
			disp |= PMAP_QUERY_PAGE_COMPRESSED_ALTACCT;
		}
	}
	if (sh) {
		UM_UNLOCK_SH(x);
	} else {
		UM_UNLOCK();
	}
	*disp_p = disp;
	return KERN_SUCCESS;
}

struct um_resident_ctx {
	mach_vm_size_t resident, compressed;
};

static int
um_resident_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct um_resident_ctx *c = ctx;
	(void)va;
	if (*slot & UMPT_VALID) {
		c->resident += PAGE_SIZE;
	} else if (*slot & UMPT_COMPRESSED) {
		c->compressed += PAGE_SIZE;
	}
	return 0;
}

mach_vm_size_t
pmap_query_resident(
	pmap_t          pmap,
	addr64_t        s64,
	addr64_t        e64,
	mach_vm_size_t  *compressed_bytes_p)
{
	struct um_resident_ctx c = { 0, 0 };

	if (pmap == PMAP_NULL || pmap == kernel_pmap || s64 == e64) {
		if (compressed_bytes_p) {
			*compressed_bytes_p = 0;
		}
		return 0;
	}
	struct um_pmap_ext *x = um_ext(pmap);
	UM_LOCK();
	if (x->pt.root != NULL) {
		(void)umpt_visit(&x->pt, s64, e64, um_resident_cb, &c);
	}
	UM_UNLOCK();
	if (compressed_bytes_p) {
		*compressed_bytes_p = c.compressed;
	}
	return c.resident;
}

boolean_t
pmap_is_empty(pmap_t pmap, vm_map_offset_t va_start, vm_map_offset_t va_end)
{
	struct um_resident_ctx c = { 0, 0 };
	struct um_pmap_ext *x;

	if (pmap == PMAP_NULL || va_start == va_end) {
		return TRUE;
	}
	x = um_ext(pmap);
	UM_LOCK();
	if (x->pt.root != NULL) {
		(void)umpt_visit(&x->pt, va_start, va_end, um_resident_cb, &c);
	}
	UM_UNLOCK();
	return c.resident == 0 ? TRUE : FALSE;
}

kern_return_t
pmap_dump_page_tables(pmap_t pmap __unused, void *bufp __unused, void *buf_end __unused,
    unsigned int level_mask __unused, size_t *bytes_copied __unused)
{
	return KERN_NOT_SUPPORTED;
}

uintptr_t
pmap_verify_noncacheable(uintptr_t vaddr)
{
	return (uintptr_t)kvtophys((vm_offset_t)vaddr);
}

/* ======================================================================================
 * nesting (shared region)
 * ====================================================================================== */
uint64_t
pmap_shared_region_size_min(__unused pmap_t pmap)
{
	return NBPDE;
}

uint64_t
pmap_commpage_size_min(__unused pmap_t pmap)
{
	return NBPDE;
}

void
pmap_set_shared_region(
	pmap_t grand __unused,
	pmap_t subord __unused,
	addr64_t vstart __unused,
	uint64_t size __unused)
{
}

kern_return_t
pmap_fork_nest(
	pmap_t old_pmap __unused,
	pmap_t new_pmap __unused)
{
	return KERN_SUCCESS;
}

void
pmap_trim(__unused pmap_t grand, __unused pmap_t subord, __unused addr64_t vstart, __unused uint64_t size)
{
}

static uint32_t
um_nest_count(struct um_pmap_ext *g, struct um_pmap_ext *s)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < g->nnest; i++) {
		n += (g->nest[i].subord == s);
	}
	return n;
}

/* drop the grand link s -> g if g no longer nests s; the link goes to *freelist */
static void
um_link_gc_locked(struct um_pmap_ext *g, struct um_pmap_ext *s, struct um_grand_link **freelist)
{
	if (um_nest_count(g, s) != 0) {
		return;
	}
	for (struct um_grand_link **pp = &s->grands; *pp != NULL; pp = &(*pp)->next) {
		if ((*pp)->grand == g) {
			struct um_grand_link *l = *pp;
			*pp = l->next;
			l->next = *freelist;
			*freelist = l;
			return;
		}
	}
}

/* host-unmap whatever subord mappings are mirrored into g over [s, e) */
static void
um_unmirror_locked(struct um_pmap_ext *g, struct um_pmap_ext *sub, uint64_t s, uint64_t e)
{
	(void)sub;
	if (g->as_valid && s < e) {
		um_q_push_locked(g, UMQ_OP_UNMAP, s, 0, e - s, 0);
	}
}

static void
um_unnest_all_locked(struct um_pmap_ext *g, struct um_grand_link **freelist)
{
	um_nest_wbegin(g);
	while (g->nnest != 0) {
		struct umnest_range r = g->nest[g->nnest - 1];
		g->nnest--;
		um_unmirror_locked(g, r.subord, r.start, r.end);
		um_link_gc_locked(g, r.subord, freelist);
	}
	um_nest_wend(g);
	um_q_sync_locked(g);
}

static inline uint32_t
um_nest_cap(const struct um_pmap_ext *g)
{
	return g->nestcap != 0 ? g->nestcap : UM_NEST_INLINE;
}

/*
 * Return with UM_LOCK held and room for at least `extra` more ranges in g's nest table. Allocation cannot happen
 * under the spin lock: drop it, allocate, retake it and check again (another thread may have grown or changed it).
 */
static void
um_nest_reserve_lock(struct um_pmap_ext *g, uint32_t extra)
{
	for (;;) {
		UM_LOCK();
		uint32_t need = g->nnest + extra, cap = um_nest_cap(g);
		if (need <= cap) {
			return;
		}
		UM_UNLOCK();
		uint32_t ncap = cap * 2;
		while (ncap < need) {
			ncap *= 2;
		}
		struct umnest_range *a = kalloc_data(ncap * sizeof(*a), Z_WAITOK | Z_ZERO | Z_NOFAIL);
		struct umnest_range *old = NULL;
		uint32_t oldcap = 0;
		UM_LOCK();
		if (um_nest_cap(g) < ncap && g->nnest <= ncap) {
			um_nest_wbegin(g);
			memcpy(a, g->nest, g->nnest * sizeof(*a));
			old = g->nestcap != 0 ? g->nest : NULL;
			oldcap = g->nestcap;
			__atomic_store_n(&g->nest, a, __ATOMIC_RELEASE);
			g->nestcap = ncap;
			um_nest_wend(g);
			a = NULL;
		}
		UM_UNLOCK();
		if (a != NULL) {
			kfree_data(a, ncap * sizeof(*a));
		}
		if (old != NULL) {
			kfree_data(old, oldcap * sizeof(*old));
		}
	}
}

kern_return_t
pmap_nest(pmap_t grand, pmap_t subord, addr64_t va_start, uint64_t size)
{
	struct um_pmap_ext *g, *s;
	struct um_grand_link *nl;
	kern_return_t kr = KERN_SUCCESS;

	if ((size & (pmap_shared_region_size_min(grand) - 1)) ||
	    (va_start & (pmap_shared_region_size_min(grand) - 1)) ||
	    ((size >> 28) > 65536)) {
		return KERN_INVALID_VALUE;
	}
	if (size == 0) {
		panic("pmap_nest: size is invalid - %016llX", size);
	}
	if (grand == kernel_pmap || subord == kernel_pmap || grand == subord) {
		return KERN_INVALID_ARGUMENT;
	}
	g = um_ext(grand);
	s = um_ext(subord);
	nl = kalloc_type(struct um_grand_link, Z_WAITOK | Z_ZERO | Z_NOFAIL);

	um_nest_reserve_lock(g, 1);
	um_nest_wbegin(g);
	int add = umnest_add(g->nest, &g->nnest, um_nest_cap(g), va_start, va_start + size, s);
	um_nest_wend(g);
	if (add != 0) {
		kr = KERN_NO_SPACE;
	} else {
		struct um_grand_link *l;
		for (l = s->grands; l != NULL && l->grand != g; l = l->next) {
		}
		if (l == NULL) {
			nl->grand = g;
			nl->next = s->grands;
			s->grands = nl;
			nl = NULL;
		}
		/* mirror the subord's current mappings of the range into the grand's AS */
		if (g->as_valid && s->pt.root != NULL && !um_nest_lazy) {
			struct um_replay_ctx c = { .dst = g };
			(void)umpt_visit(&s->pt, va_start, va_start + size, um_replay_cb, &c);
		}
	}
	UM_UNLOCK();
	if (nl != NULL) {
		kfree_type(struct um_grand_link, nl);
	}
	if (kr != KERN_SUCCESS) {
		printf("xnu-um pmap_nest(%p, %p, 0x%llx, 0x%llx) failed: %d\n", grand, subord, va_start, size, kr);
	}
	return kr;
}

kern_return_t
pmap_unnest(pmap_t grand, addr64_t vaddr, uint64_t size)
{
	struct um_pmap_ext *g;
	struct um_grand_link *fl = NULL;
	uint64_t s, e;

	if ((size & (pmap_shared_region_size_min(grand) - 1)) ||
	    (vaddr & (pmap_shared_region_size_min(grand) - 1))) {
		panic("pmap_unnest(%p,0x%llx,0x%llx): unaligned...", grand, vaddr, size);
	}
	g = um_ext(grand);
	s = vaddr;
	e = vaddr + size;

	/* ranges never overlap, so at most one range strictly contains [s, e): one split, one more entry */
	um_nest_reserve_lock(g, 1);
	/* one subord at a time, so its grand link can be dropped as soon as g no longer nests it */
	for (;;) {
		struct um_pmap_ext *sub = NULL;
		for (uint32_t i = 0; i < g->nnest; i++) {
			if (s < g->nest[i].end && g->nest[i].start < e) {
				sub = g->nest[i].subord;
				break;
			}
		}
		if (sub == NULL) {
			break;
		}
		for (uint32_t i = 0; i < g->nnest; i++) {
			if (g->nest[i].subord == sub) {
				uint64_t a = MAX(g->nest[i].start, s), b = MIN(g->nest[i].end, e);
				if (a < b) {
					um_unmirror_locked(g, sub, a, b);
				}
			}
		}
		um_nest_wbegin(g);
		int rm = umnest_remove_sub(g->nest, &g->nnest, um_nest_cap(g), s, e, sub);
		um_nest_wend(g);
		if (rm < 0) {
			/* cannot happen: room for the one split was reserved above */
			UM_UNLOCK();
			panic("pmap_unnest(%p,0x%llx,0x%llx): nest table full after reserve", grand, vaddr, size);
		}
		um_link_gc_locked(g, sub, &fl);
	}
	um_q_sync_locked(g);
	UM_UNLOCK();
	while (fl != NULL) {
		struct um_grand_link *n = fl->next;
		kfree_type(struct um_grand_link, fl);
		fl = n;
	}
	return KERN_SUCCESS;
}

kern_return_t
pmap_unnest_options(
	pmap_t grand,
	addr64_t vaddr,
	__unused uint64_t size,
	__unused unsigned int options)
{
	return pmap_unnest(grand, vaddr, size);
}

boolean_t
pmap_adjust_unnest_parameters(pmap_t p, vm_map_offset_t *s, vm_map_offset_t *e)
{
	(void)p;
	(void)s;
	(void)e;
	return FALSE;           /* unnest granularity = pmap_shared_region_size_min (2 MiB) */
}

/* ======================================================================================
 * physical copies (phys.c)
 * ====================================================================================== */
void
pmap_zero_page(ppnum_t pn)
{
	assert(pn != vm_page_fictitious_addr);
	assert(pn != vm_page_guard_addr);
	bzero(um_phystokv(ptoa_64(pn)), PAGE_SIZE);
}

void
pmap_zero_page_with_options(ppnum_t pn, __unused int options)
{
	pmap_zero_page(pn);
}

void
pmap_zero_part_page(ppnum_t pn, vm_offset_t offset, vm_size_t len)
{
	assert(offset + len <= PAGE_SIZE);
	bzero((char *)um_phystokv(ptoa_64(pn)) + offset, len);
}

void
pmap_copy_page(ppnum_t src, ppnum_t dst, int options __unused)
{
	memcpy(um_phystokv(ptoa_64(dst)), um_phystokv(ptoa_64(src)), PAGE_SIZE);
}

void
pmap_copy_part_page(ppnum_t psrc, vm_offset_t src_offset, ppnum_t pdst, vm_offset_t dst_offset, vm_size_t len)
{
	assert(src_offset + len <= PAGE_SIZE && dst_offset + len <= PAGE_SIZE);
	memcpy((char *)um_phystokv(ptoa_64(pdst)) + dst_offset, (char *)um_phystokv(ptoa_64(psrc)) + src_offset, len);
}

void pmap_copy_part_lpage(vm_offset_t src, ppnum_t pdst, vm_offset_t dst_offset, vm_size_t len);
void
pmap_copy_part_lpage(__unused vm_offset_t src, __unused ppnum_t pdst, __unused vm_offset_t dst_offset,
    __unused vm_size_t len)
{
}

void pmap_copy_part_rpage(ppnum_t psrc, vm_offset_t src_offset, vm_offset_t dst, vm_size_t len);
void
pmap_copy_part_rpage(__unused ppnum_t psrc, __unused vm_offset_t src_offset, __unused vm_offset_t dst,
    __unused vm_size_t len)
{
}

__private_extern__ int
ml_copy_phys(addr64_t src64, addr64_t dst64, vm_size_t bytes)
{
	if (!um_pa_is_ram(src64) || !um_pa_is_ram(dst64) ||
	    (src64 & PAGE_MASK) + bytes > PAGE_SIZE || (dst64 & PAGE_MASK) + bytes > PAGE_SIZE) {
		return 1;       /* KERN_FAILURE: no debugger window onto non-RAM in xnu-um */
	}
	void *s = um_phystokv(src64), *d = um_phystokv(dst64);
	switch (bytes) {
	case 2:
		*(volatile uint16_t *)d = *(volatile uint16_t *)s;
		break;
	case 4:
		*(volatile uint32_t *)d = *(volatile uint32_t *)s;
		break;
	case 8:
		*(volatile uint64_t *)d = *(volatile uint64_t *)s;
		break;
	default:
		memmove(d, s, bytes);
		break;
	}
	return 0;
}

void *
pmap_map_compressor_page(ppnum_t pn)
{
	return um_phystokv(ptoa_64(pn));
}

void
pmap_unmap_compressor_page(ppnum_t pn __unused, void *kva __unused)
{
}

/* ======================================================================================
 * kernel-image protections
 * ====================================================================================== */
void
pmap_mark_range(pmap_t npmap, uint64_t sv, uint64_t nxrosz, boolean_t NX, boolean_t ro)
{
	uint32_t prot = UMP_R | (ro ? 0 : UMP_W) | (NX ? 0 : UMP_X);

	if (npmap != kernel_pmap || nxrosz == 0) {
		return;
	}
	assert(((sv & PAGE_MASK) | (nxrosz & PAGE_MASK)) == 0);
	if (um_in_image(sv) && um_in_image(sv + nxrosz - 1)) {
		um_kernel_host_protect(sv, nxrosz, prot);
		return;
	}
	/* kmem mappings: update the recorded protections, then the host */
	UM_LOCK();
	for (uint64_t va = sv; va < sv + nxrosz; va += PAGE_SIZE) {
		umpt_entry_t *slot = umpt_slot(&um_kernel_ext.pt, va, false);
		if (slot != NULL && (*slot & UMPT_VALID)) {
			*slot = umpt_set_hwprot(umpt_set_prot(*slot, prot), prot);
			if (um_pa_is_ram(umpt_pa(*slot))) {
				um_kernel_host_protect(va, PAGE_SIZE, prot);
			}
		}
	}
	UM_UNLOCK();
}

void
x86_64_protect_data_const(void)
{
	boolean_t doconstro = TRUE;
#if DEVELOPMENT || DEBUG
	(void) PE_parse_boot_argn("dataconstro", &doconstro, sizeof(doconstro));
#endif
	if (doconstro && econst > sconst && !(sconst & PAGE_MASK)) {
		kprintf("Marking const DATA read-only\n");
		pmap_mark_range(kernel_pmap, sconst, round_page_64(econst) - sconst, TRUE, TRUE);
	}
}

/* dyn_dblmap (i386_init.c) aliases: no x86 double map in xnu-um */
void
pmap_alias(
	vm_offset_t ava,
	vm_map_offset_t start_addr,
	vm_map_offset_t end_addr,
	vm_prot_t prot,
	unsigned int eoptions)
{
	static bool warned;
	(void)prot;
	(void)eoptions;
	if (!warned) {
		warned = true;
		kprintf("xnu-um pmap_alias(0x%lx, 0x%llx..0x%llx) ignored (no doublemap)\n",
		    ava, (uint64_t)start_addr, (uint64_t)end_addr);
	}
}

kern_return_t
pmap_permissions_verify(pmap_t ipmap, vm_map_t ivmmap, vm_offset_t sv, vm_offset_t ev)
{
	(void)ipmap;
	(void)ivmmap;
	(void)sv;
	(void)ev;
	return KERN_SUCCESS;
}

/* ======================================================================================
 * TLB / PCID / CR3 (no hardware TLB: all bookkeeping)
 * ====================================================================================== */
void
pmap_update_interrupt(void)
{
}

void
pmap_flush_context_init(pmap_flush_context *pfc)
{
	pfc->pfc_cpus = 0;
	pfc->pfc_invalid_global = 0;
}

void
pmap_flush(pmap_flush_context *pfc)
{
	/* every downgrade is already flushed to the host before the pmap call returns */
	(void)pfc;
}

void
pmap_tlbi_range(uint64_t startv, uint64_t endv, bool global, uint16_t pcid)
{
	(void)startv;
	(void)endv;
	(void)global;
	(void)pcid;
}

void
pmap_pcid_activate(pmap_t tpmap, int ccpu, boolean_t nopagezero, boolean_t copyio)
{
	(void)tpmap;
	(void)ccpu;
	(void)nopagezero;
	(void)copyio;
}

pcid_t
pcid_for_pmap_cpu_tuple(pmap_t cpmap, thread_t cthread, int ccpu)
{
	(void)cpmap;
	(void)cthread;
	(void)ccpu;
	return 0;
}

void
x86_filter_TLB_coherency_interrupts(boolean_t dofilter)
{
	(void)dofilter;
}

/* ======================================================================================
 * policy / misc
 * ====================================================================================== */
void
pmap_disable_NX(__unused pmap_t pmap)
{
#if DEVELOPMENT || DEBUG
	pmap->nx_enabled = 0;
#endif
}

void
pmap_advise_pagezero_range(pmap_t lpmap, uint64_t low_bound)
{
	(void)low_bound;
	/* the host never maps page zero into a stub; no CR3 switching for copyio either */
	lpmap->pagezero_accessible = FALSE;
}

void
pmap_set_process(pmap_t pmap, int pid, char *procname)
{
#if MACH_ASSERT
	if (pmap == NULL || pmap->pmap_pid == -1) {
		return;
	}
	pmap->pmap_pid = pid;
	strlcpy(pmap->pmap_procname, procname, sizeof(pmap->pmap_procname));
#else
	(void)pmap;
	(void)pid;
	(void)procname;
#endif
}

bool
pmap_get_vm_map_cs_enforced(pmap_t pmap)
{
	if (cs_process_enforcement_enable) {
		return true;
	}
	return pmap->pm_vm_map_cs_enforced;
}

void
pmap_set_vm_map_cs_enforced(pmap_t pmap, bool new_value)
{
	pmap->pm_vm_map_cs_enforced = new_value;
}

bool
pmap_supported_feature(pmap_t pmap, pmap_feature_flags_t feat)
{
	(void)pmap;
	(void)feat;
	return false;
}

bool
pmap_has_prot_policy(__unused pmap_t pmap, __unused bool translated_allow_execute, __unused vm_prot_t prot)
{
	return false;
}

bool
pmap_get_jit_entitled(__unused pmap_t pmap)
{
	return false;
}

void
pmap_set_jit_entitled(__unused pmap_t pmap)
{
}

bool
pmap_get_tpro(__unused pmap_t pmap)
{
	return false;
}

void
pmap_set_tpro(__unused pmap_t pmap)
{
}

bool
pmap_in_ppl(void)
{
	return false;
}

bool
pmap_is_page_restricted(__unused ppnum_t pn)
{
	return false;
}

uint32_t
pmap_kernel_va_bits(void)
{
	return 48;
}

uint32_t
pmap_user_va_bits(pmap_t pmap __unused)
{
	return 48;
}

uint64_t
pmap_release_pages_fast(void)
{
	return 0;
}

boolean_t
coredumpok(vm_map_t map, mach_vm_offset_t va)
{
	if (vm_map_entry_has_device_pager(map, va)) {
		return FALSE;
	}
	return TRUE;
}

extern kern_return_t dtrace_copyio_preflight(addr64_t);
extern kern_return_t dtrace_copyio_postflight(addr64_t);

kern_return_t
dtrace_copyio_preflight(__unused addr64_t va)
{
	thread_t thread = current_thread();
	if (current_map() == kernel_map || thread == THREAD_NULL) {
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
}

kern_return_t
dtrace_copyio_postflight(__unused addr64_t va)
{
	return KERN_SUCCESS;
}

void
flush_dcache(__unused vm_offset_t addr, __unused unsigned count, __unused int phys)
{
}

void
invalidate_icache(__unused vm_offset_t addr, __unused unsigned cnt, __unused int phys)
{
}

#if DEVELOPMENT || DEBUG
kern_return_t
pmap_test_text_corruption(pmap_paddr_t pa)
{
	(void)pa;
	return KERN_FAILURE;
}
#endif

/* hibernation is not supported by xnu-um */
void
pal_hib_teardown_pmap_structs(addr64_t *unneeded_start, addr64_t *unneeded_end)
{
	*unneeded_start = *unneeded_end = 0;
}

void
pal_hib_rebuild_pmap_structs(void)
{
}

/*
 * osfmk/vm/pmap_cs.h KPI that Apple's BootKC AppleMobileFileIntegrity imports (Private.exports). They hand
 * CoreEntitlements an acceleration buffer when it runs inside the PPL; x86_64 has no PPL, so they are never
 * reached there and only have to resolve: no buffer, nothing to free.
 */
uint8_t *pmap_ce_allocate_acceleration_buffer(size_t size);
void pmap_ce_free_acceleration_buffer(uint8_t *data, size_t size);

uint8_t *
pmap_ce_allocate_acceleration_buffer(size_t size)
{
	(void)size;
	return NULL;
}

void
pmap_ce_free_acceleration_buffer(uint8_t *data, size_t size)
{
	(void)data;
	(void)size;
}

/*
 * Test builds only, boot-arg um_nest_selftest=1: regression test for the nest table (the panic "too many nested
 * fragments").
 * Nests a 1 GiB range of one subord into a grand, unnests every other 2 MiB piece (256 pieces, so 256 fragments
 * and table growth well past UM_NEST_INLINE), checks every piece with the lookup, unnests the rest and destroys
 * both pmaps (grand links must be gone). Prints one PASS/FAIL line. Runs once at STARTUP(LOCKDOWN).
 */
#if XNU_UM_TESTS
static TUNABLE(bool, um_nest_selftest, "um_nest_selftest", false);

static void
um_nest_selftest_run(void)
{
	const uint64_t M2 = 0x200000, base = 0x7ff800000000ull, npieces = 512;
	pmap_t g = pmap_create_options(LEDGER_NULL, 0, PMAP_CREATE_64BIT);
	pmap_t sub = pmap_create_options(LEDGER_NULL, 0, PMAP_CREATE_64BIT);
	uint32_t bad = 0, maxn = 0, cap = 0;

	if (g == PMAP_NULL || sub == PMAP_NULL) {
		printf("xnu-um pmap: nest selftest FAIL: pmap_create\n");
		return;
	}
	struct um_pmap_ext *gx = um_ext(g), *sx = um_ext(sub);
	if (pmap_nest(g, sub, base, npieces * M2) != KERN_SUCCESS) {
		bad++;
	}
	for (uint64_t i = 1; i < npieces; i += 2) {
		(void)pmap_unnest(g, base + i * M2, M2);
	}
	UM_LOCK();
	maxn = gx->nnest;
	cap = um_nest_cap(gx);
	for (uint64_t i = 0; i < npieces; i++) {
		int k = umnest_find(gx->nest, gx->nnest, base + i * M2 + 0x1000);
		bool nested = (i & 1) == 0;
		if ((k >= 0) != nested || (k >= 0 && gx->nest[k].subord != sx)) {
			bad++;
		}
	}
	bool linked = sx->grands != NULL && sx->grands->grand == gx;
	UM_UNLOCK();
	if (maxn != npieces / 2 || !linked) {
		bad++;
	}
	(void)pmap_unnest(g, base, npieces * M2);
	UM_LOCK();
	if (gx->nnest != 0 || sx->grands != NULL) {
		bad++;
	}
	UM_UNLOCK();
	pmap_destroy(g);
	pmap_destroy(sub);
	printf("xnu-um pmap: nest selftest %s: %u fragments (table capacity %u), %u problem(s)\n",
	    bad == 0 ? "PASS" : "FAIL", maxn, cap, bad);
}

static void
um_nest_selftest_init(void)
{
	if (um_nest_selftest) {
		um_nest_selftest_run();
	}
}
STARTUP(LOCKDOWN, STARTUP_RANK_LAST, um_nest_selftest_init);
#endif /* XNU_UM_TESTS */

/*
 * machdep.um.ptcensus (diagnostic, read-only): the tables of every
 * task pmap and of every subord they nest (each once), walked under UM_LOCK one pmap at a time. Leaf tables are told
 * apart by their address (a leaf slot's table is its page). Per leaf table: valid entries, and whether they are all DAX
 * window pages (droppable if pmap_extract and faults answered DAX from the map), all RAM, or mixed.
 */
#define UM_PTC_SUBS 64u
#define UM_PTC_PMAPS 4096u
struct um_ptc {
	uint64_t pmaps, subs, skipped, tables, leaftables, valid, ram, dax, other, nonvalid, hw, wired;
	uint64_t t_dax, t_ram, t_mixed, t_none, e_daxonly, sub_tables, sub_valid;
	uint64_t occ[6];
	uintptr_t cur;
	uint32_t cv, cd, cr;
};

static void
um_ptc_close(struct um_ptc *c)
{
	uint32_t v = c->cv;

	if (c->cur == 0) {
		return;
	}
	c->leaftables++;
	c->occ[v == 0 ? 0 : v == 1 ? 1 : v < 8 ? 2 : v < 64 ? 3 : v < 256 ? 4 : 5]++;
	if (v == 0) {
		c->t_none++;
	} else if (c->cd == v) {
		c->t_dax++;
		c->e_daxonly += v;
	} else if (c->cr == v) {
		c->t_ram++;
	} else {
		c->t_mixed++;
	}
	c->cur = 0;
	c->cv = c->cd = c->cr = 0;
}

static int
um_ptc_cb(void *ctx, uint64_t va __unused, umpt_entry_t *slot)
{
	struct um_ptc *c = ctx;
	uintptr_t t = (uintptr_t)slot & ~(uintptr_t)PAGE_MASK;
	umpt_entry_t e = *slot;
	uint64_t pa;

	if (t != c->cur) {
		um_ptc_close(c);
		c->cur = t;
	}
	if (!(e & UMPT_VALID)) {
		c->nonvalid++;
		return 0;
	}
	pa = umpt_pa(e);
	c->valid++;
	c->cv++;
	if (umpt_hwprot(e) != 0) {
		c->hw++;
	}
	if (e & UMPT_WIRED) {
		c->wired++;
	}
	if (um_pa_is_dax(pa)) {
		c->dax++;
		c->cd++;
	} else if (atop_64(pa) >= um_pvh_base && atop_64(pa) < (uint64_t)um_pvh_base + um_pvh_n) {
		c->ram++;
		c->cr++;
	} else {
		c->other++;
	}
	return 0;
}

static void
um_ptc_walk(struct um_ptc *c, struct um_pmap_ext *x)
{
	c->tables += x->pt.ntables;
	(void)umpt_visit(&x->pt, 0, ~0ull, um_ptc_cb, c);
	um_ptc_close(c);
}

int um_ptcensus(char *buf, size_t len);
int
um_ptcensus(char *buf, size_t len)
{
	pmap_t *pm = kalloc_data(UM_PTC_PMAPS * sizeof(pmap_t), Z_WAITOK | Z_ZERO);
	struct um_pmap_ext *subs[UM_PTC_SUBS];
	struct um_ptc *c = kalloc_type(struct um_ptc, Z_WAITOK | Z_ZERO);
	uint32_t np = 0, ns = 0;
	task_t t;
	int n;

	if (pm == NULL || c == NULL) {
		kfree_data(pm, UM_PTC_PMAPS * sizeof(pmap_t));
		kfree_type(struct um_ptc, c);
		return scnprintf(buf, len, "no memory");
	}
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		pmap_t p = get_task_pmap(t);
		if (p == PMAP_NULL || p == kernel_pmap) {
			continue;
		}
		if (np == UM_PTC_PMAPS) {
			c->skipped++;
			continue;
		}
		pmap_reference(p);
		pm[np++] = p;
	}
	lck_mtx_unlock(&tasks_threads_lock);
	for (uint32_t i = 0; i < np; i++) {
		struct um_pmap_ext *x = um_ext(pm[i]);
		UM_LOCK();
		if (x != NULL && !x->destroying) {
			um_ptc_walk(c, x);
			c->pmaps++;
			for (uint32_t k = 0; k < x->nnest; k++) {
				struct um_pmap_ext *s = x->nest[k].subord;
				uint32_t j;
				for (j = 0; j < ns && subs[j] != s; j++) {
				}
				if (j < ns || ns == UM_PTC_SUBS) {
					continue;
				}
				subs[ns++] = s;
				uint64_t t0 = c->tables, v0 = c->valid;
				um_ptc_walk(c, s);
				c->subs++;
				c->sub_tables += c->tables - t0;
				c->sub_valid += c->valid - v0;
			}
		}
		UM_UNLOCK();
		pmap_destroy(pm[i]);
	}
	n = scnprintf(buf, len, "pmaps:%llu subs:%llu skipped:%llu tables:%llu (%llu KiB) leaftables:%llu valid:%llu ram:%llu "
	    "dax:%llu other:%llu nonvalid:%llu hw:%llu wired:%llu leaf_daxonly:%llu (%llu entries) leaf_ramonly:%llu "
	    "leaf_mixed:%llu leaf_novalid:%llu occ(0/1/2-7/8-63/64-255/256+):%llu/%llu/%llu/%llu/%llu/%llu "
	    "sub_tables:%llu sub_valid:%llu",
	    c->pmaps, c->subs, c->skipped, c->tables, c->tables * (PAGE_SIZE / 1024), c->leaftables, c->valid, c->ram, c->dax,
	    c->other, c->nonvalid, c->hw, c->wired, c->t_dax, c->e_daxonly, c->t_ram, c->t_mixed, c->t_none,
	    c->occ[0], c->occ[1], c->occ[2], c->occ[3], c->occ[4], c->occ[5], c->sub_tables, c->sub_valid);
	kfree_data(pm, UM_PTC_PMAPS * sizeof(pmap_t));
	kfree_type(struct um_ptc, c);
	return n;
}

#if XNU_UM_TESTS
/* the checker: the file ranges, by address (at most max), the address space, and how many were ever made. Ops still queued are sent first. How many
   there are */
uint32_t
um_pmap_fs_list(pmap_t pmap, struct um_fs_map *out, uint32_t max, um_as_t *as, uint64_t *gen)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t n = 0;

	*as = 0;
	UM_LOCK();
	*gen = x->fs_gen;
	if (x->ip && x->as_valid && !x->destroying) {
		um_q_flush_locked(x);
		*as = x->as;
		for (uint32_t i = 0; i < x->nr.n; i++) {
			const struct umnr *r = &x->nr.r[i];
			if (!(r->flags & UMNR_FILE)) {
				continue;
			}
			if (n < max) {
				/* a private one: which file and where is not in the record; the host names it by its address too */
				out[n] = (struct um_fs_map){ .va = r->va, .end = r->end, .pa = um_nr_shfile(r) ? r->pa : UM_FS_PA | UM_FS_PRIV | r->va,
					.prot = ((r->hw & UMP_R) ? UM_PROT_READ : 0) | ((r->hw & UMP_W) ? UM_PROT_WRITE : 0) };
			}
			n++;
		}
	}
	UM_UNLOCK();
	return n;
}
#endif /* XNU_UM_TESTS */

/* ---- one page handed over (um_hand.c): a written private copy of a shared-region page goes to its process's host process ---- */
int64_t (*um_hand_give_op)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa);         /* um_hand_enable; NULL: off */

/* one page of internal memory as um_account charges its leaf: n = 1 credit, -1 debit */
void
um_pmap_hand_acct(pmap_t p, int n)
{
	if (p == PMAP_NULL || p->ledger == LEDGER_NULL) {
		return;
	}
	/* the per-CPU (scalable) ledger entries want preemption off, as under the pmap lock; the take-back runs with it on */
	disable_preemption();
	if (n > 0) {
		pmap_ledger_credit(p, task_ledgers.phys_mem, PAGE_SIZE);
	} else {
		pmap_ledger_debit(p, task_ledgers.phys_mem, PAGE_SIZE);
	}
	if (um_ledgers) {
		um_ledger_cat(p, UM_ACCT_INT, false, n);
	}
	enable_preemption();
}

/* room for a split of a host-owned range; may wait for memory (no VM lock held) */
bool
um_pmap_hand_room(pmap_t pmap)
{
	return pmap != PMAP_NULL && pmap != kernel_pmap && um_nr_room(um_ext(pmap), true);
}

/*
 * The page of pmap at va - XNU page pa, mapped read/write by a leaf of this pmap and by nothing else - becomes fresh private memory of
 * the pmap's host process with the content it has once the leaf is gone, and [va, va + 4K) a host-owned range with cookie, which
 * carries the leaf's charge. The caller is a thread of the pmap's own task, running in that process, with va's map entry locked and
 * the page's object locked exclusive: nobody enters, removes or protects va meanwhile, and no fault reaches the page.
 * KERN_SUCCESS: done, the caller frees the page. Else the page is XNU's as before: KERN_INVALID_ARGUMENT not such a leaf (nothing
 * changed); KERN_ABORTED or KERN_RESOURCE_SHORTAGE (no room, or the host said no): only the leaf is gone, the next touch faults.
 */
kern_return_t
um_pmap_hand_give(pmap_t pmap, uint64_t va, uint64_t pa, uint64_t cookie)
{
	struct um_pmap_ext *x;
	uint64_t st[UMNR_ST] = { 0 };

	if (pmap == PMAP_NULL || pmap == kernel_pmap || ((va | pa | cookie) & PAGE_MASK) != 0 || cookie < UM_HOSTED_PA ||
	    um_hand_give_op == NULL || um_hosted_take_op == NULL || um_ip_self == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	x = um_ext(pmap);
	if (!um_nr_room(x, false)) {
		return KERN_RESOURCE_SHORTAGE;
	}
	/* 1. the leaf goes. The unlock sends its unmap and waits for any lockless copy that found it (um_cio_quiesce) */
	UM_LOCK();
	umpt_entry_t *slot = x->pt.root != NULL ? umpt_slot(&x->pt, va, false) : NULL;
	const umpt_entry_t e = slot != NULL ? *slot : 0;
	const struct umpv_head *h = (e & UMPT_VALID) ? um_pvhead((ppnum_t)atop_64(umpt_pa(e))) : NULL;
	const uint32_t i0 = umnr_first(&x->nr, va);
	const bool ok = !x->is_kernel && x->ip && x->as_valid && !x->destroying && x->grands == NULL && (e & UMPT_VALID) &&
	    umpt_pa(e) == pa && !(e & (UMPT_WIRED | UMPT_ALTACCT | UMPT_LAZY)) && (umpt_prot(e) & UMP_W) && !(umpt_prot(e) & UMP_X) &&
	    umpt_acct(e) == UM_ACCT_INT && h != NULL && h->nmap == 1 && h->first != NULL && h->first->pmap == (void *)x &&
	    h->first->va == va && (i0 >= x->nr.n || x->nr.r[i0].va >= va + PAGE_SIZE) && um_ip_self(x->as) == 1;
	if (!ok) {
		UM_UNLOCK();
		return KERN_INVALID_ARGUMENT;
	}
	um_remove_range_locked(x, va, va + PAGE_SIZE, false);
	um_flush_tree_locked(x);
	UM_UNLOCK();
	/* 2. copy, map privately (one host step), record the range: all under one hold, so nobody sees the range without the memory */
	UM_LOCK();
	slot = x->pt.root != NULL ? umpt_slot(&x->pt, va, false) : NULL;
	const uint32_t i1 = umnr_first(&x->nr, va);
	if (!x->as_valid || x->destroying || (slot != NULL && (*slot & UMPT_VALID)) || (i1 < x->nr.n && x->nr.r[i1].va < va + PAGE_SIZE) ||
	    x->nr.n >= x->nr.cap) {
		UM_UNLOCK();
		return KERN_ABORTED;
	}
	um_q_flush_locked(x);
	if (um_hand_give_op(x->as, va, PAGE_SIZE, &pa) != 1) {
		UM_UNLOCK();
		return KERN_RESOURCE_SHORTAGE;
	}
	(void)umnr_add_fl(&x->nr, va, va + PAGE_SIZE, cookie, UMP_R | UMP_W, UMNR_HOSTED, um_nr_op_none, x, st);   /* room and no overlap: checked */
	x->nr_ever = true;
	um_pmap_hand_acct(pmap, 1);
	UM_UNLOCK();
	__atomic_fetch_add(&um_nr_st[0], st[0], __ATOMIC_RELAXED);
	return KERN_SUCCESS;
}
