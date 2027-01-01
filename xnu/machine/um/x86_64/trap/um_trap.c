/*
 * xnu-um x86_64: the return-to-user loop (replaces locore.s thread_exception_return /
 * thread_bootstrap_return and the user half of osfmk/x86_64/idt64.s).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Bare metal: a trap from user saves the registers into thread->machine.iss (the PCB), runs a C
 * handler on the thread's kernel stack and leaves through return_from_trap / ret_to_user (idt64.s
 * 1541-1580, 1406-1436): AST check (with the PFZ deferral after an interrupt), recount_enter_user,
 * iretq/sysretq. Here a user thread is a host stub thread: "returning to user" is one
 * ops->uthread_run() call, and its um_uevent is the next trap. The canonical user state stays where
 * XNU keeps it (iss, ifps, cthread_self), so every stock consumer (unix_syscall64, sendsig, thread
 * get/set_state, exception delivery, core dumps) works unchanged; struct um_uregs is only transport.
 *
 *   thread_exception_return()   resets rsp to the top of the thread's kernel stack (what the
 *                               hardware does on the next trap) and enters um_user_loop(), which
 *                               never returns: every syscall handler ends in thread_exception_return
 *                               again (bsd_i386.c, systemcalls.c), user_trap() returns to the loop.
 *
 * Per-thread host state (the host uthread and the address space it was created in) lives in a side
 * table keyed by thread pointer (struct machine_thread must keep its stock layout).
 */
#include "um_pv.h"
#include <mach/mach_types.h>
#include <mach/exception_types.h>
#include <mach/i386/syscall_sw.h>
#include <kern/kern_types.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/ast.h>
#include <kern/recount.h>
#include <kern/kalloc.h>
#include <kern/simple_lock.h>
#include <kern/sched_prim.h>
#include <kern/policy_internal.h>
#include <kern/cpu_data.h>
#include <vm/vm_map_xnu.h>
#include <i386/cpu_data.h>
#include <i386/thread.h>
#include <i386/seg.h>
#include <i386/trap.h>
#include <i386/trap_internal.h>
#include <i386/machdep_call.h>
#include <i386/Diagnostics.h>
#include <i386/commpage/commpage.h>
#include <config_dtrace.h>
#include <sys/signal.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <i386/eflags.h>
#include "um_private.h"
#include "um_x86.h"

typedef x86_saved_state64_t um_x86_ss64_t;
#define UM_REGCONV_HAVE_SS64 1
#include "um_regconv.h"
#include "um_trap_core.h"
#include "um_hostops_d.h"
#include "um_urel.h"
#include "um_kb.h"
#include "um_shm.h"
#include "um_hosted.h"
#include "um_ho_adopt.h"
#include "um_pcislot.h"
#include "um_fs.h"
#include "um_hand.h"

/* host-op results are -(Darwin errno) (hostops.h); osfmk has no <sys/errno.h> */
#define UM_EINVAL 22
#define UM_EBUSY  16

/* ---- layout checks: um_regconv.h's mirror (tests/test_regconv.c) against the real types ---- */
_Static_assert(offsetof(x86_saved_state64_t, rdi) == 0, "ss64 rdi");
_Static_assert(offsetof(x86_saved_state64_t, r10) == 24, "ss64 r10");
_Static_assert(offsetof(x86_saved_state64_t, cr2) == 48, "ss64 cr2");
_Static_assert(offsetof(x86_saved_state64_t, rax) == 120, "ss64 rax");
_Static_assert(offsetof(x86_saved_state64_t, gs) == 128, "ss64 gs");
_Static_assert(offsetof(x86_saved_state64_t, isf) == 144, "ss64 isf");
_Static_assert(offsetof(x86_saved_state64_t, isf.trapno) == 144, "isf trapno");
_Static_assert(offsetof(x86_saved_state64_t, isf.err) == 160, "isf err");
_Static_assert(offsetof(x86_saved_state64_t, isf.rip) == 168, "isf rip");
_Static_assert(offsetof(x86_saved_state64_t, isf.rsp) == 192, "isf rsp");
_Static_assert(sizeof(x86_saved_state64_t) == 208, "x86_saved_state64 size");
_Static_assert(UM_DARWIN_USER64_CS == USER64_CS && UM_DARWIN_USER_DS == USER_DS, "selectors");
_Static_assert(UM_T_PAGE_FAULT == T_PAGE_FAULT && UM_T_GENERAL_PROTECTION == T_GENERAL_PROTECTION &&
    UM_T_INVALID_OPCODE == T_INVALID_OPCODE && UM_T_INT3 == T_INT3 && UM_T_DEBUG == T_DEBUG &&
    UM_T_SSE_FLOAT_ERROR == T_SSE_FLOAT_ERROR && UM_T_FLOATING_POINT_ERROR == T_FLOATING_POINT_ERROR, "trap numbers");
_Static_assert(UM_X86_PF_W == T_PF_WRITE && UM_X86_PF_U == T_PF_USER && UM_X86_PF_I == T_PF_EXECUTE, "PF bits");
_Static_assert(UM_SYSCALL_CLASS_SHIFT == SYSCALL_CLASS_SHIFT && UM_SYSCALL_CLASS_MASK == SYSCALL_CLASS_MASK &&
    UM_SYSCALL_CLASS_MACH == SYSCALL_CLASS_MACH && UM_SYSCALL_CLASS_UNIX == SYSCALL_CLASS_UNIX &&
    UM_SYSCALL_CLASS_MDEP == SYSCALL_CLASS_MDEP && UM_SYSCALL_CLASS_DIAG == SYSCALL_CLASS_DIAG, "classes");

/* ---- other machine-layer files ---- */
/* pmap helper (um_pmap.c) */
extern void um_pmap_flush(struct pmap *pmap);          /* apply queued as_* ops to the host AS */
extern void um_pmap_activate_user(struct pmap *pmap);  /* this vCPU now runs user code of pmap */
uint64_t um_stat_fast_faults, um_stat_vm_faults;       /* machdep.um.stats (um_sysctl.c) */
#define UM_FAULT_REC_MAX 32
uint32_t um_fault_log;                                  /* machdep.um.fault_log: record the next N user vm faults */
uint32_t um_fault_nrec;
uint64_t um_fault_rec[UM_FAULT_REC_MAX][3];             /* pid, va, access | not_present << 8 */
extern int proc_selfpid(void);
extern uint32_t um_fault_around(vm_map_t map, pmap_t pmap, uint64_t va, uint32_t write);   /* um_faultaround.c */
extern uint32_t um_fmap_ahead(void);    /* um_dax.c */
extern bool um_fwatch_on;                                                 /* um_fwatch.c */
extern void um_fwatch_trap(bool fast, uint64_t ns, uint64_t fa_ns, uint32_t fa_pages);
extern void um_fwatch_trap_begin(void);
extern void um_pmap_user_enter(struct pmap *pmap);     /* about to uthread_run on pmap: count + flush */
extern void um_pmap_user_exit(struct pmap *pmap);      /* uthread_run on pmap returned */
/* x86_64/um_fpu.c (generated from osfmk/i386/fpu.c) */
extern uint32_t um_fpu_xfer_size(void);
extern uint32_t um_fpu_area_bytes(void);
extern void    *um_fpu_thread_image(thread_t thread);  /* ensures ifps (may block) */
extern void     um_fpu_prepare_send(uint8_t *img, uint32_t size);
extern uint32_t um_fpu_import_image(void *ifps, const uint8_t *img, uint32_t n);
/* stock handlers (no prototypes in headers visible to osfmk) */
extern void unix_syscall64(x86_saved_state_t *state) __dead2;
extern void mach_call_munger64(x86_saved_state_t *state) __dead2;
extern void psignal(void *p, int signum);
extern void *get_bsdtask_info(task_t t);

/* exported for um_fpu.c and um_w_pcb_native.c (machine_thread_destroy) */
void um_trap_fp_changed(thread_t thread);
void um_trap_thread_gone(thread_t thread);
void um_trap_fp_sync(thread_t thread);
__attribute__((noreturn)) void um_user_loop(void);
__attribute__((noreturn)) void um_trap_enter_loop(uint64_t stack_top);  /* asm below */

/* ======================= side table: thread -> host uthread ======================= */

static _Atomic uint64_t um_stat_fp_syncs;
struct um_uthr {
	struct um_uthr *next;
	thread_t        thread;
	um_uthread_t    ut;             /* 0 = none */
	um_as_t         as;             /* address space ut was created in */
	struct pmap    *pmap;           /* pmap whose AS that is */
	uint32_t        fp_dirty;       /* ifps changed by the kernel: send it with the next run */
	_Atomic uint32_t fp_live;       /* um_sysrw: 1 = the last event left FP in the host thread, ifps is stale; 2 = being fetched */
	uint32_t        dead;           /* stub died / uthread_create failed */
	uint32_t        kill_sent;
	uint32_t        sc_kind;        /* um_sctrace: 1 unix, 2 mach call awaiting its result, 0 none */
	int32_t         sc_num;
	uint64_t        sc_arg[5];
	uint32_t        sc_msg[6];      /* mach_msg2: header words sent (bits, size, remote, local, voucher, id) */
	struct um_urel_slot urel;       /* shape D (um_urel.c): cookie and wait event while its stub runs released */
	struct pmap    *kb_tried;       /* user halves: adoption checked for this address space */
	uint32_t        kb_idle_n;      /* um_kb_idle: idle detaches within 120 s of each other (backoff shift) */
	uint64_t        kb_idle_at;     /* mach_absolute_time of the last idle detach */
	uint64_t        let;            /* the page whose last fault was let through as already mapped (um_add_spurious) */
};

/*
 * Boot-arg um_sctrace=<process name> logs that process's failed system calls when they return to
 * user (BSD: carry set, errno in rax; Mach traps: nonzero kern_return_t). um_sctrace_all=1 logs the
 * successful ones too. "*" matches every process; um_sctrace=a,b,c traces several.
 */
static char um_sctrace_name[128];   /* one name or a comma-separated list */
static uint32_t um_sctrace_all;
extern bool um_sctrace_match(const char *name, char *who, size_t len);     /* um_pslog.c */

static void
um_sctrace_record(struct um_uthr *e, x86_saved_state64_t *ss, uint32_t kind)
{
	e->sc_kind = kind;
	e->sc_num = (int32_t)(ss->rax & 0xffffff);
	e->sc_arg[0] = ss->rdi;
	e->sc_arg[1] = ss->rsi;
	e->sc_arg[2] = ss->rdx;
	e->sc_arg[3] = ss->r10;
	e->sc_arg[4] = ss->r8;
}

/* Hex-dump len bytes of a user buffer, 64 bytes per console line (printf truncates long lines) */
static void
um_sctrace_hexdump(const char *who, const char *tag, user_addr_t ua, uint32_t len)
{
	uint8_t buf[512];
	char hex[2 * 64 + 1];

	if (len > sizeof(buf)) {
		len = sizeof(buf);
	}
	if (copyin(ua, buf, len) != 0) {
		return;
	}
	for (uint32_t off = 0; off < len; off += 64) {
		uint32_t n = MIN(64u, len - off);

		for (uint32_t i = 0; i < n; i++) {
			hex[2 * i] = "0123456789abcdef"[buf[off + i] >> 4];
			hex[2 * i + 1] = "0123456789abcdef"[buf[off + i] & 15];
		}
		hex[2 * n] = 0;
		printf("xnu-um sctrace: %s %s +%u %s\n", who, tag, off, hex);
	}
}

/* mach_msg2_trap(data, options, bits|send_size, remote|local, voucher|id, ...): the header words sent */
static void
um_sctrace_msg_in(struct um_uthr *e)
{
	e->sc_msg[0] = (uint32_t)e->sc_arg[2];          /* msgh_bits_and_send_size */
	e->sc_msg[1] = (uint32_t)(e->sc_arg[2] >> 32);
	e->sc_msg[2] = (uint32_t)e->sc_arg[3];
	e->sc_msg[3] = (uint32_t)(e->sc_arg[3] >> 32);
	e->sc_msg[4] = (uint32_t)e->sc_arg[4];
	e->sc_msg[5] = (uint32_t)(e->sc_arg[4] >> 32);
}

static void
um_sctrace_report(struct um_uthr *e, x86_saved_state64_t *ss)
{
	char who[48];
	/* Mach traps that return a port name, not a kern_return_t: mach_reply_port, thread/task/host_self,
	 * thread_get_special_reply_port, mk_timer_create */
	bool name_trap = e->sc_kind == 2 && (e->sc_num == 26 || e->sc_num == 27 || e->sc_num == 28 ||
	    e->sc_num == 29 || e->sc_num == 50 || e->sc_num == 91);
	bool fail = e->sc_kind == 1 ? (ss->isf.rflags & EFL_CF) != 0 : (!name_trap && (int32_t)ss->rax != 0);

	if ((fail || um_sctrace_all) && um_sctrace_match(um_sctrace_name, who, sizeof(who))) {
		char path[96];
		int pa = -1;
		size_t done;

		if (e->sc_kind == 1) {
			switch (e->sc_num) {
			case 5: case 33: case 136: case 188: case 220: case 338: case 340: case 344: case 381: case 398:
				pa = 0;         /* open access mkdir stat getattrlist stat64 lstat64 getdirentries64 */
				break;
			case 463: case 466: case 469: case 472: case 476:
				pa = 1;         /* openat faccessat fstatat64 mkdirat getattrlistat */
				break;
			}
		}
		path[0] = 0;
		if (pa >= 0 && copyinstr(e->sc_arg[pa], path, sizeof(path), &done) != 0) {
			strlcpy(path, "?", sizeof(path));
		}
		if (e->sc_kind == 1 && (e->sc_num == 169 || e->sc_num == 170) && !fail) {
			uint32_t v[2] = { 0, 0 };

			(void)copyin(e->sc_arg[2], v, MIN(sizeof(v), (size_t)e->sc_arg[3]));
			printf("xnu-um sctrace: %s csops pid %lld op %lld -> 0x%x 0x%x\n", who,
			    (long long)e->sc_arg[0], (long long)e->sc_arg[1], v[0], v[1]);
		}
		if (e->sc_kind == 2 && e->sc_num == 47) {
			uint32_t rh[64];

			bzero(rh, sizeof(rh));
			(void)copyin(e->sc_arg[0], rh, sizeof(rh));
			printf("xnu-um sctrace: %s mach_msg2 sent bits 0x%x remote 0x%x local 0x%x voucher 0x%x id %u;"
			    " buffer now bits 0x%x size %u remote 0x%x local 0x%x id %u w6 0x%x w7 0x%x w8 0x%x w9 0x%x\n",
			    who, e->sc_msg[0], e->sc_msg[2], e->sc_msg[3], e->sc_msg[4], e->sc_msg[5],
			    rh[0], rh[1], rh[2], rh[3], rh[5], rh[6], rh[7], rh[8], rh[9]);
			if (um_sctrace_all > 1 && (e->sc_arg[1] & 2) && rh[1] >= 24) {      /* MACH64_RCV_MSG */
				um_sctrace_hexdump(who, "mach_msg2 rcv", e->sc_arg[0], rh[1]);
			}
		}
		printf("xnu-um sctrace: %s tid %llu %s %d (0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) -> %s %lld%s%s\n", who,
		    thread_tid(e->thread), e->sc_kind == 1 ? "unix" : "mach", e->sc_kind == 1 ? e->sc_num : -e->sc_num,
		    e->sc_arg[0], e->sc_arg[1], e->sc_arg[2], e->sc_arg[3], e->sc_arg[4], fail ? "ERR" : "ok",
		    (long long)ss->rax,
		    path[0] ? " " : "", path);
	}
	e->sc_kind = 0;
}

static void
um_sctrace_init(void)
{
	PE_parse_boot_argn("um_sctrace", um_sctrace_name, sizeof(um_sctrace_name) - 1);
	PE_parse_boot_argn("um_sctrace_all", &um_sctrace_all, sizeof(um_sctrace_all));
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, um_sctrace_init);

#define UM_UTHR_BUCKETS 512u
static struct um_uthr *um_uthr_hash[UM_UTHR_BUCKETS];
SIMPLE_LOCK_DECLARE(um_uthr_lock, 0);

/*
 * return_from_trap (um_user_loop) looks threads up with interrupts masked, and every other path took this lock
 * with them enabled. On xnu-um the debugger "NMI" is an ordinary interrupt: a holder that took the mp_kdp_enter
 * interrupt parked in its handler with the lock held, a vCPU spinning on it with interrupts masked never acked, and the
 * debugger entry timed out ("Spinlock[um_uthr_lock] timeout" and "expected 3 acks but received 2"). As for
 * um_pmap_lock: every acquisition masks interrupts first and restores the caller's state after the release.
 * Nothing under the lock blocks or allocates.
 * Repro knob, test builds only (XNU_UM_TESTS=1): um_uthr_hold_us=N holds the lock N us on every acquisition made with
 * interrupts enabled by the caller, which widens the window from a few ns to N us.
 */
/* syscall rewrite support (kernel side), boot-arg um_sysrw [0]: 0 = the plain run path (no UM_UREGS_FPOK, no fp_live) */
extern bool um_sysrw_on;
TUNABLE(bool, um_sysrw_on, "um_sysrw", false);
#if XNU_UM_TESTS
static TUNABLE(uint32_t, um_uthr_hold_us, "um_uthr_hold_us", 0);
#endif /* XNU_UM_TESTS */

static inline boolean_t
um_uthr_lock_take(void)
{
	boolean_t ie = ml_set_interrupts_enabled(FALSE);

	simple_lock(&um_uthr_lock, LCK_GRP_NULL);
#if XNU_UM_TESTS
	if (__improbable(um_uthr_hold_us != 0) && ie) {
		uint64_t end, d;
		nanoseconds_to_absolutetime((uint64_t)um_uthr_hold_us * 1000u, &d);
		end = mach_absolute_time() + d;
		while (mach_absolute_time() < end) {
			__builtin_ia32_pause();
		}
	}
#endif /* XNU_UM_TESTS */
	return ie;
}

static inline void
um_uthr_lock_drop(boolean_t ie)
{
	simple_unlock(&um_uthr_lock);
	(void)ml_set_interrupts_enabled(ie);
}

/* transport buffers: used only between conversion and uthread_run with the soft mask set */
static struct um_uregs um_cpu_uregs[UM_MAX_CPUS];
static struct um_uevent um_cpu_uev[UM_MAX_CPUS];
/* shape B user halves (um_kb_user): per pair, the slot can change across the host call */
struct um_kb_xfer { struct um_uregs regs; struct um_uevent ev; };
static struct um_kb_xfer *um_kb_xfer[UM_KB_NCHUNK];

bool
um_kb_trap_grow(uint32_t chunk)
{
	struct um_kb_xfer *x = kalloc_data(sizeof(*x) * UM_KB_CHUNK, Z_WAITOK | Z_ZERO);

	if (x != NULL && ((uintptr_t)x & 63) != 0) {    /* the vector state in um_uregs needs it */
		kfree_data(x, sizeof(*x) * UM_KB_CHUNK);
		x = NULL;
	}
	um_kb_xfer[chunk] = x;
	return x != NULL;
}

static inline uint32_t
um_uthr_bucket(thread_t th)
{
	return (uint32_t)((((uintptr_t)th >> 4) * 0x9E3779B97F4A7C15ull) >> 55) & (UM_UTHR_BUCKETS - 1);
}

static struct um_uthr *
um_uthr_find_locked(thread_t th)
{
	struct um_uthr *e = um_uthr_hash[um_uthr_bucket(th)];
	while (e != NULL && e->thread != th) {
		e = e->next;
	}
	return e;
}

static struct um_uthr *
um_uthr_find(thread_t th)
{
	struct um_uthr *e;
	boolean_t ie;

	ie = um_uthr_lock_take();
	e = um_uthr_find_locked(th);
	um_uthr_lock_drop(ie);
	return e;   /* only th itself and its destroyer remove entries */
}

static struct um_uthr *
um_uthr_unlink(thread_t th)
{
	struct um_uthr **pp, *e;
	boolean_t ie;

	ie = um_uthr_lock_take();
	pp = &um_uthr_hash[um_uthr_bucket(th)];
	while ((e = *pp) != NULL && e->thread != th) {
		pp = &e->next;
	}
	if (e != NULL) {
		*pp = e->next;
	}
	um_uthr_lock_drop(ie);
	return e;
}

static void
um_uthr_release_host(struct um_uthr *e)
{
	if (e->ut != 0) {
		/* a dead stub is not an error here; a stale handle (EINVAL from hostops) is a kernel bug */
		if (__improbable(um_ops->uthread_destroy(e->ut) == -UM_EINVAL)) {
			panic("xnu-um: uthread_destroy(%llu): stale handle", (unsigned long long)e->ut);
		}
		e->ut = 0;
	}
	e->as = 0;
	e->pmap = NULL;
}

void
um_trap_fp_changed(thread_t thread)
{
	struct um_uthr *e;
	boolean_t ie;

	ie = um_uthr_lock_take();
	e = um_uthr_find_locked(thread);
	if (e != NULL) {
		e->fp_dirty = 1;
		if (um_sysrw_on) {
			__c11_atomic_store(&e->fp_live, 0, __ATOMIC_RELEASE);   /* ifps is the valid copy now */
		}
	}
	um_uthr_lock_drop(ie);
	/* no entry: the next uthread_create sends the image anyway */
}

/*
 * Syscall rewrite: before anyone reads (or changes a part of) thread's ifps. A rewritten syscall leaves the vector state live in the
 * host thread (xsave_size 0 at the event). thread is the current one or is stopped in the kernel, as XNU's callers of
 * fpu_get_fxstate / fpu_set_fxstate guarantee.
 */
void
um_trap_fp_sync(thread_t thread)
{
	struct um_uthr *e;
	uint32_t want = 1;

	if (!um_sysrw_on) {
		return;
	}
	e = um_uthr_find(thread);
	if (e == NULL || __c11_atomic_load(&e->fp_live, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	if (__c11_atomic_compare_exchange_strong(&e->fp_live, &want, 2, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		boolean_t ie = um_irq_set_enabled(false);
		uint32_t cpu = (uint32_t)cpu_number();
		struct um_uregs *regs = &um_cpu_uregs[cpu];     /* free while this vCPU is in the kernel, interrupts off */
		int64_t r;

		regs->flags = 1u;       /* UM_UREGS_FPSYNC */
		regs->xsave_size = 0;
		r = e->ut != 0 ? um_ops->uthread_run(e->ut, regs, &um_cpu_uev[cpu]) : -1;
		regs->flags = 0;
		if (r == 0 && regs->xsave_size != 0 && thread->machine.ifps != NULL) {
			(void)um_fpu_import_image(thread->machine.ifps, regs->xsave, regs->xsave_size);
			__c11_atomic_fetch_add(&um_stat_fp_syncs, 1, __ATOMIC_RELAXED);
		}
		__c11_atomic_store(&e->fp_live, 0, __ATOMIC_RELEASE);
		(void)um_irq_set_enabled(ie);
	} else {
		while (__c11_atomic_load(&e->fp_live, __ATOMIC_ACQUIRE) == 2) {
			__builtin_ia32_pause();
		}
	}
}

/* thread is being destroyed (never runs again): free its host uthread */
/* um_kb_idle: th (locked, waiting at a continuation) left its half: re-adopt at its next return to user; a detach
   within 120 s of the previous one raises its idle limit (backoff), a later one starts over */
void um_trap_kb_idle_detached(thread_t th);
void
um_trap_kb_idle_detached(thread_t th)
{
	struct um_uthr *e = um_uthr_find(th);
	uint64_t now = mach_absolute_time();

	if (e == NULL) {
		return;
	}
	e->kb_tried = NULL;
	e->kb_idle_n = (e->kb_idle_n != 0 && now - e->kb_idle_at < 120ull * NSEC_PER_SEC) ? e->kb_idle_n + 1 : 1;
	e->kb_idle_at = now;
}

void
um_trap_thread_gone(thread_t thread)
{
	struct um_uthr *e = um_uthr_unlink(thread);

	if (e != NULL) {
		um_uthr_release_host(e);
		kfree_type(struct um_uthr, e);
	}
}

/* um_private.h: the current thread terminates (bsd thread_terminate / exit) */
void
um_thread_terminate_self(struct thread *thread)
{
	um_trap_thread_gone(thread);
}

/* um_private.h: thread returns from a successful execve into a new address space */
void
um_execve_return(struct thread *thread)
{
	struct um_uthr *e = um_uthr_find(thread);

	if (e != NULL) {
		um_uthr_release_host(e);   /* recreated in the new task's AS on the way out */
		if (um_sysrw_on) {
			__c11_atomic_store(&e->fp_live, 0, __ATOMIC_RELEASE);
		}
		e->fp_dirty = 1;
		e->dead = 0;
		e->kill_sent = 0;
	}
}

/* ======================= entry points replacing locore.s ======================= */

/*
 * Switch to the top of the current thread's kernel stack and run um_user_loop (never returns).
 * rdi = new rsp (16-byte aligned); the call pushes the return address like a trap entry would
 * leave the C handler's frame.
 */
__asm__ (
	".text\n"
	".p2align 4\n"
	".globl _um_trap_enter_loop\n"
	"_um_trap_enter_loop:\n"
	"	movq	%rdi, %rsp\n"
	"	xorl	%ebp, %ebp\n"
	"	callq	_um_user_loop\n"
	"	ud2\n");

static __attribute__((noreturn)) void
um_trap_reset_and_loop(void)
{
	thread_t th = current_thread();

	(void)um_irq_set_enabled(false);                /* locore.s: cli */
	um_trap_enter_loop(um_trap_stack_top(th->kernel_stack, kernel_stack_size,
	    sizeof(struct thread_kernel_state)));
}

void
thread_exception_return(void)
{
	um_trap_reset_and_loop();
}

void
thread_bootstrap_return(void)
{
#if CONFIG_DTRACE
	dtrace_thread_bootstrap();
#endif
	um_trap_reset_and_loop();
}

/* ======================= the loop ======================= */

static uint64_t um_trap_dead_events, um_trap_bad_events;

/* TASK_VTIMER_CHECK (rtclock_asm.h): active virtual timers -> AST_BSD on entry from user */
static inline void
um_trap_entry_common(thread_t th)
{
	th->iotier_override = THROTTLE_LEVEL_NONE;
	if (__improbable(get_threadtask(th)->vtimers != 0)) {
		ast_on(AST_BSD);
		thread_ast_set(th, AST_BSD);
	}
}

/* Kill the task whose stub vanished (UM_UEV_DEAD) or could not get a host thread. */
static void
um_trap_kill_task(thread_t th, struct um_uthr *e)
{
	task_t task = get_threadtask(th);
	void *p = get_bsdtask_info(task);

	if (e->kill_sent++ == 0 && p != NULL) {
		printf("xnu-um: user stub of task %p (thread %p) died, sending SIGKILL\n", task, th);
		psignal(p, SIGKILL);          /* delivered by ast_taken_user below */
		return;
	}
	if (e->kill_sent > 4) {
		panic("xnu-um: thread %p of task %p survives the death of its user stub", th, task);
	}
	/* signal did not end the thread (or no proc): terminate the thread directly (AST_APC) */
	(void)thread_terminate(th);
}

/*
 * Make sure the thread has an FP image and a live host uthread in its task's address space.
 * Interrupts enabled; may block. Returns the entry.
 */
static struct um_uthr *
um_trap_setup(thread_t th)
{
	struct pmap *pmap = vm_map_pmap(th->map);
	um_as_t as = um_pmap_as(pmap);
	struct um_uthr *e;

	(void)um_fpu_thread_image(th);

	e = um_uthr_find(th);
	if (e == NULL) {
		struct um_uthr *n = kalloc_type(struct um_uthr, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		n->thread = th;
		boolean_t ie = um_uthr_lock_take();
		e = um_uthr_find_locked(th);
		if (e == NULL) {
			uint32_t b = um_uthr_bucket(th);
			n->next = um_uthr_hash[b];
			um_uthr_hash[b] = n;
			e = n;
			n = NULL;
		}
		um_uthr_lock_drop(ie);
		if (n != NULL) {
			kfree_type(struct um_uthr, n);
		}
	}
	if (e->ut != 0 && (e->pmap != pmap || e->as != as)) {
		um_uthr_release_host(e);      /* exec: the task got a new address space */
	}
	if (e->ut == 0 && !e->dead) {
		um_uthread_t ut = 0;
		int64_t r = (as != 0) ? um_ops->uthread_create(as, &ut) : -1;
		if (r < 0 || ut == 0) {
			printf("xnu-um: uthread_create(as=0x%llx) failed: %lld\n", as, r);
			e->dead = 1;
		} else {
			e->ut = ut;
			e->as = as;
			e->pmap = pmap;
			if (um_sysrw_on) {
				__c11_atomic_store(&e->fp_live, 0, __ATOMIC_RELEASE);
			}
			e->fp_dirty = 1;              /* fresh stub thread: always send the image */
			e->urel.nice = 0;
		}
	}
	return e;
}

/*
 * Shape D: the stub's host nice for th's QoS (um_urel_nice). Raising it is setpriority; lowering it needs RLIMIT_NICE
 * (container --ulimit nice=20:20). Without that: true = recreate the stub (a fresh one is at nice 0; the next run
 * sends the full image, as after exec). Interrupts masked.
 */
static bool
um_trap_urel_nice(thread_t th, struct um_uthr *e)
{
	int want = um_urel_nice(th);

	if (want < 0 || (uint32_t)want == e->urel.nice) {
		return false;
	}
	if (UM_OPS_D->uthread_set_nice(e->ut, want) == 0) {
		e->urel.nice = (uint32_t)want;
		um_urel_note(UM_UREL_NICE_SET);
		return false;
	}
	return (uint32_t)want < e->urel.nice;
}

/*
 * Shape D (um_urel.c): uthread_run2 released the user run. Block until its event is popped (or the thread must stop),
 * then collect it into the transport buffers of the vCPU we woke up on. Called and returns with interrupts masked.
 */
static int64_t
um_trap_urel_wait(thread_t th, struct um_uthr *e, uint32_t *cpup)
{
	uint64_t uns, user_ns = 0;

	um_urel_note(UM_UREL_RELEASES);
	um_urel_running(1);
	for (;;) {
		uint32_t flags = 0, cpu;
		struct um_uevent *ev;
		int64_t r;

		(void)um_irq_set_enabled(true);
		switch (um_urel_block(th, &e->urel)) {
		case UM_UREL_W_AGAIN:
			continue;
		case UM_UREL_W_STOP:
			flags = UM_COLLECT_WAIT;
			break;
		default:
			break;
		}
		(void)um_irq_set_enabled(false);
		if ((flags & UM_COLLECT_WAIT) && e->urel.nice != 0 && um_urel_stop_nice() &&
		    UM_OPS_D->uthread_set_nice(e->ut, 0) == 0) {
			e->urel.nice = 0;   /* the stub must get a host CPU to take the kick; the next run re-nices it */
			um_urel_note(UM_UREL_STOP_NICE);
		}
		cpu = (uint32_t)cpu_number();
		ev = &um_cpu_uev[cpu];
		__builtin_memset(ev, 0, sizeof(*ev));
		uns = 0;
		r = UM_OPS_D->uthread_collect(e->ut, &um_cpu_uregs[cpu], ev, flags, &uns);
		if (flags & UM_COLLECT_WAIT) {
			um_urel_recall_seen(&e->urel, 1);
		}
		if (r == -35) {             /* Darwin EAGAIN: no event yet (a stale pop): still released */
			um_urel_note(UM_UREL_AGAIN);
			continue;
		}
		if (r == 0) {
			user_ns += uns;
		}
		if (r == 0 && ev->kind == UM_UEV_RELEASED) {
			um_urel_note(UM_UREL_STALE);   /* resumed after a stale kick: released anew */
			continue;
		}
		um_urel_note(UM_UREL_COLLECTS);
		um_urel_credit(th, user_ns);       /* recount + ledgers: the user time it ran on a host CPU */
		um_urel_running(-1);
		*cpup = cpu;
		return r;
	}
}

/*
 * um_w_thread_act.c: a per-thread AST was posted to t (locked, at splsched, not the current thread). If t is blocked
 * in um_urel_block on its slot (its stub runs user code), clear that wait: it interrupts the stub and takes the AST
 * now instead of at the tick. Any other wait is left alone (the wait event must be t's own released slot).
 */
extern kern_return_t clear_wait_internal(thread_t thread, wait_result_t wresult);

void
um_urel_ast_kick(thread_t t)
{
	struct um_uthr *e;

	if ((t->state & (TH_WAIT | TH_WAKING | TH_TERMINATE)) != TH_WAIT || t->wait_event == NO_EVENT64) {
		return;
	}
	e = um_uthr_find(t);
	if (e == NULL || e->urel.released == 0 || t->wait_event != CAST_EVENT64_T(&e->urel)) {
		return;
	}
	if (clear_wait_internal(t, THREAD_INTERRUPTED) == KERN_SUCCESS) {
		um_urel_note(UM_UREL_AST_KICKS);
	}
}

/* um_w_sched_prim.c (thread_wait, thread_stop): bring a released th back into the kernel first */
void
um_urel_stop_hook(thread_t th)
{
	struct um_uthr *e;

	if (!um_urel_on || th == current_thread()) {
		return;
	}
	e = um_uthr_find(th);
	if (e != NULL) {
		um_urel_recall(th, &e->urel);
	}
}

static inline bool
um_trap_ready(thread_t th, struct um_uthr *e)
{
	return e != NULL && !e->dead && e->ut != 0 && e->pmap == vm_map_pmap(th->map) &&
	       th->machine.ifps != NULL;
}

void
um_user_loop(void)
{
	thread_t th = current_thread();
	x86_saved_state_t *state = th->machine.iss;
	x86_saved_state64_t *ss;
	bool check_pfz = false;     /* idt64.s: ecx = 1 only after an interrupt from user */
	bool skip_ast = false;      /* hndl_diag_scall64 success: straight to return_to_user */

	if (__improbable(state == NULL || !is_saved_state64(state))) {
		panic("xnu-um: return to user on thread %p without 64-bit saved state", th);
	}
	ss = saved_state64(state);

	for (;;) {
		struct um_uthr *e;
		uint64_t linger;
		bool rel_armed = false;
		int kbi;                    /* user halves: this thread's pair on its own half, -1 = vCPU (the default) */
		uint32_t cpu;
		struct um_uregs *regs;
		struct um_uevent *ev;
		struct pmap *pmap;
		int64_t r;
		void *ifps;

		/* ---- return_from_trap ---- */
		(void)um_irq_set_enabled(false);
		th->iotier_override = THROTTLE_LEVEL_NONE;
		kbi = __improbable(um_kb_user_on) ? um_kb_user_cur() : -1;
		if (kbi >= 0) {
			ast_propagate(th);      /* user halves: ASTs posted while th held no slot (or to its slot: IPIs dropped) */
		}
		if (!skip_ast && (*ast_pending() & AST_ALL) != 0) {
			if (check_pfz && commpage_is_in_pfz64(ss->isf.rip)) {
				/* "let the PFZ know we've pended an AST": movl %eax, R64_RBX(%r15) */
				ss->rbx = (ss->rbx & ~0xffffffffull) | 1u;
			} else {
				ast_taken_user();     /* enables interrupts, may not return */
				check_pfz = false;
				continue;
			}
		}
		check_pfz = false;
		skip_ast = false;

		e = um_uthr_find(th);
		if (__improbable(!um_trap_ready(th, e))) {
			(void)um_irq_set_enabled(true);
			e = um_trap_setup(th);
			if (e->dead) {
				um_trap_kill_task(th, e);
			}
			continue;               /* re-check ASTs with interrupts masked */
		}
		if (__improbable(um_urel_on) && um_trap_urel_nice(th, e)) {
			(void)um_irq_set_enabled(true);
			um_trap_fp_sync(th);
			um_uthr_release_host(e);        /* um_trap_setup makes a fresh one (nice 0) */
			um_urel_note(UM_UREL_NICE_RECREATE);
			continue;
		}

		if (__improbable(um_kb_ip_create != NULL)) {
			if (kbi >= 0) {
				if (um_kb_ip_leave(kbi)) {
					continue;       /* exec: now on a vCPU, start over there */
				}
			} else if (um_pmap_ip(e->pmap) != 0) {
				e->kb_tried = NULL;     /* an adoption missed: only a half can run this thread */
			} else if (e->kb_tried != e->pmap && um_kb_user_want(th)) {
				/* a program on the ring that should be a guest process, and can be while it has one thread */
				pmap = e->pmap;
				(void)um_irq_set_enabled(true);
				if (um_pmap_ip_no(pmap, get_threadtask(th)->thread_count > 1) || !um_kb_ip_room()) {
					(void)um_pmap_ip_no(pmap, true);
					e->kb_tried = pmap;
					continue;
				}
				um_uthr_release_host(e);
				if (!um_pmap_inproc(pmap)) {
					printf("xnu-um: inproc: no guest process for thread %llu: it stays on the ring\n",
					    thread_tid(th));
					(void)um_pmap_ip_no(pmap, true);
					e->kb_tried = pmap;
				}
				continue;
			}
		}
		if (__improbable(um_kb_user_on) && kbi < 0 && e->kb_tried != e->pmap) {
			/* user halves: first return to user in this address space (exec) on a vCPU: move to a half if named */
			e->kb_tried = e->pmap;
			if (um_kb_user_want(th)) {
				uint32_t shift = 0;
				if (e->kb_idle_n != 0) {
					um_kb_note_repair();
					shift = e->kb_idle_n - 1;
				}
				(void)um_irq_set_enabled(true);
				um_kb_user_adopt(shift);        /* returns only without an adoption slot */
				continue;
			}
		}

		/* ---- return_to_user ---- */
		if (__improbable(e->sc_kind != 0)) {
			(void)um_irq_set_enabled(true);
			um_sctrace_report(e, ss);
			(void)um_irq_set_enabled(false);
		}
		cpu = (uint32_t)cpu_number();
		if (__improbable(kbi >= 0)) {
			struct um_kb_xfer *x = &um_kb_xfer[(uint32_t)kbi / UM_KB_CHUNK][(uint32_t)kbi % UM_KB_CHUNK];

			regs = &x->regs;
			ev = &x->ev;
		} else {
			regs = &um_cpu_uregs[cpu];
			ev = &um_cpu_uev[cpu];
		}
		pmap = e->pmap;
		ifps = th->machine.ifps;

		um_x86_ss_to_uregs(ss, e->fp_dirty ? ifps : NULL, e->fp_dirty ? um_fpu_xfer_size() : 0,
		    th->machine.cthread_self, regs);
		if (um_sysrw_on) {
			regs->flags = 2u;       /* UM_UREGS_FPOK (syscall rewrite): on every way to run below */
		}
		if (regs->xsave_size != 0) {
			um_fpu_prepare_send(regs->xsave, regs->xsave_size);
		}
		__builtin_memset(ev, 0, sizeof(*ev));

		um_pmap_user_enter(pmap);                   /* counted as running pmap until user_exit */

		recount_enter_user();                       /* TIME_TRAP_UEXIT */
		if (kbi >= 0) {
			/* user halves: give the slot back around the user run on this half's own host thread (no vCPU) */
			uint64_t uns = 0;

			r = um_kb_user_run(kbi, e->ut, regs, ev, &uns);
			if (r == 1) {           /* a per-thread AST came in after the check: not run, state unchanged */
				um_pmap_user_exit(pmap);
				recount_leave_user();
				continue;
			}
			um_pmap_user_exit(pmap);
			recount_leave_user();
			um_urel_credit(th, uns);        /* the user time it ran on its host thread */
			cpu = (uint32_t)cpu_number();
			goto kb_ran;
		}
		um_x86_vregs[cpu].um_in_user = 1;
		um_vcpus[cpu].running_uthread = e->ut;
		/* shape D off (the default): one load of um_urel_on and the plain uthread_run, no call */
		linger = __improbable(um_urel_on) ? um_urel_linger(th) : UINT64_MAX;
		if (linger == UINT64_MAX) {
			r = um_ops->uthread_run(e->ut, regs, ev);
		} else {
			/* recall (um_urel_recall) waits from here until the event's state is in ss */
			um_urel_set_released(&e->urel, 1);
			rel_armed = true;
			r = UM_OPS_D->uthread_run2(e->ut, regs, ev, linger, (uint64_t)(uintptr_t)&e->urel);
			if (r == 0 && ev->kind == UM_UEV_RELEASED) {
				/* the stub runs on its own; the pmap stays counted as running (nrun) until the event */
				um_vcpus[cpu].running_uthread = 0;
				um_x86_vregs[cpu].um_in_user = 0;
				recount_leave_user();
				r = um_trap_urel_wait(th, e, &cpu);
				regs = &um_cpu_uregs[cpu];
				ev = &um_cpu_uev[cpu];
				recount_enter_user();       /* balances the leave below (the released time was credited) */
				um_x86_vregs[cpu].um_in_user = 1;
			} else {
				um_urel_note(UM_UREL_LINGERED);
			}
		}
		um_pmap_user_exit(pmap);
		um_vcpus[cpu].running_uthread = 0;
		um_x86_vregs[cpu].um_in_user = 0;
		recount_leave_user();                       /* TIME_TRAP_UENTRY */
kb_ran:

		if (__improbable(r == -UM_EINVAL || r == -UM_EBUSY)) {
			/* hostops: a stale handle (EINVAL) or a second uthread_run on one uthread (EBUSY) */
			panic("xnu-um: uthread_run(thread %p, uthread %llu, cpu %d) failed: %lld (%s): kernel bug",
			    th, (unsigned long long)e->ut, cpu, r, r == -UM_EINVAL ? "stale handle" : "concurrent run");
		}
		if (__improbable(r < 0)) {
			printf("xnu-um: uthread_run(thread %p) failed: %lld\n", th, r);
			ev->kind = UM_UEV_DEAD;
		} else {
			e->fp_dirty = 0;
			(void)um_x86_uregs_to_ss(regs, ss, NULL, 0);
			if (__improbable(um_sysrw_on)) {
				if (regs->xsave_size == 0) {
					__c11_atomic_store(&e->fp_live, 1, __ATOMIC_RELEASE);   /* um_sysrw: fetched on demand (um_trap_fp_sync) */
				} else if (__c11_atomic_load(&e->fp_live, __ATOMIC_RELAXED) != 0) {
					__c11_atomic_store(&e->fp_live, 0, __ATOMIC_RELEASE);
				}
			}
			if (regs->xsave_size != 0) {
				(void)um_fpu_import_image(ifps, regs->xsave, regs->xsave_size);
			}
		}
		if (rel_armed) {
			um_urel_set_released(&e->urel, 0);   /* user state is in ss: recallers may read it */
		}
		um_trap_entry_common(th);

		/* ---- dispatch (hndl_syscall / hndl_alltraps / hndl_allintrs from user) ---- */
		switch (um_trap_classify(ev->kind, ev->imm16, ss->rax)) {
		case UM_ACT_UNIX:
			th->syscalls_unix++;
			if (__improbable(um_sctrace_name[0] != 0)) {
				um_sctrace_record(e, ss, 1);
			}
			(void)um_irq_set_enabled(true);
			unix_syscall64(state);
		case UM_ACT_MACH:
			th->syscalls_mach++;
			if (__improbable(um_sctrace_name[0] != 0)) {
				um_sctrace_record(e, ss, 2);
			}
			(void)um_irq_set_enabled(true);
			if (__improbable(e->sc_kind == 2 && e->sc_num == 47)) {
				um_sctrace_msg_in(e);
				char swho[48];

				if (um_sctrace_all > 1 && (e->sc_arg[1] & 1) && (e->sc_msg[1] >= 24) &&
				    um_sctrace_match(um_sctrace_name, swho, sizeof(swho))) {        /* MACH64_SEND_MSG */
					printf("xnu-um sctrace: %s tid %llu mach_msg2 snd id 0x%x remote 0x%x size %u\n", swho,
					    thread_tid(e->thread), e->sc_msg[5], e->sc_msg[2], e->sc_msg[1]);
					um_sctrace_hexdump(swho, "mach_msg2 snd", e->sc_arg[0] + 24, e->sc_msg[1] - 24);
				}
			}
			mach_call_munger64(state);
		case UM_ACT_MDEP:
			(void)um_irq_set_enabled(true);
			machdep_syscall64(state);
			panic("xnu-um: machdep_syscall64 returned");
		case UM_ACT_DIAG:
			if (diagCall64(state)) {
				skip_ast = true;      /* "Normal return, do not check asts" */
				continue;
			}
			(void)um_irq_set_enabled(true);
			i386_exception(EXC_SYSCALL, 0x6000, 1);
			panic("xnu-um: i386_exception returned");
		case UM_ACT_EXC_SYSCALL:
			(void)um_irq_set_enabled(true);
			i386_exception(EXC_SYSCALL, (uint32_t)ss->rax, 1);
			panic("xnu-um: i386_exception returned");
		case UM_ACT_FAULT:
			if (um_pmap_fast_fault(pmap, ev->addr, ev->access, &e->let)) {
				__c11_atomic_fetch_add((_Atomic uint64_t *)&um_stat_fast_faults, 1, __ATOMIC_RELAXED);
				if (__improbable(um_fwatch_on)) {
					um_fwatch_trap(true, 0, 0, 0);
				}
				continue;
			}
			/* a user mapping of a device register window gets no host page while vm_fault says success:
			   without this the thread faults for ever. A memory exception instead. After the fast path, which never
			   succeeds on a window page (it needs a mirrorable pa), so it pays nothing. The same for the memory BAR:
			   an execute access (every mode), or any access once the slot is gone (fast mode). */
			if (__improbable(um_pcislot_on) && (um_pcislot_user_hit(pmap, ev->addr, false) ||
			    um_pcimem_user_hit(pmap, ev->addr, (ev->access & UM_PROT_EXEC) != 0))) {
				const uint64_t bva = ev->addr;
				ss->cr2 = bva;
				ss->isf.trapno = T_PAGE_FAULT;     /* as the normal path below: a handler or crash report sees this fault */
				ss->isf.err = um_x86_pf_errcode(ev->esr, ev->access, ev->not_present);
				(void)um_irq_set_enabled(true);
				i386_exception(EXC_BAD_ACCESS, KERN_PROTECTION_FAILURE, (mach_exception_subcode_t)bva);
				panic("xnu-um: i386_exception returned");
			}
			__c11_atomic_fetch_add((_Atomic uint64_t *)&um_stat_vm_faults, 1, __ATOMIC_RELAXED);
			if (__improbable(um_fault_log != 0)) {     /* no printf here: soft mask is set */
				uint32_t i = um_fault_nrec;
				if (i < UM_FAULT_REC_MAX) {
					um_fault_rec[i][0] = (uint64_t)proc_selfpid();
					um_fault_rec[i][1] = ev->addr;
					um_fault_rec[i][2] = ev->access | ((uint64_t)ev->not_present << 8);
					um_fault_nrec = i + 1;
				}
				um_fault_log--;
			}
			ss->cr2 = ev->addr;
			ss->isf.trapno = T_PAGE_FAULT;
			ss->isf.err = um_x86_pf_errcode(ev->esr, ev->access, ev->not_present);
			{
				/* ev is per-vCPU: user_trap may block and migrate */
				uint64_t fva = ev->addr;
				uint32_t facc = ev->access;
				uint32_t fwrite = (facc & UM_PROT_WRITE) != 0, fan = 0;
				uint64_t ft0 = 0, ft1 = 0;

				if (__improbable(um_shm_on)) {
					/* shared or purgeable memory that Linux owns. May sleep; what user_trap needs is in ss */
					(void)um_irq_set_enabled(true);
					if (um_shm_fault(th->map, fva, facc)) {
						continue;
					}
					(void)um_irq_set_enabled(false);
				}
				if (__improbable(um_fs_on)) {
					/* a mapping of an unsigned file: Linux may take the range over. May sleep; what user_trap needs is in ss */
					(void)um_irq_set_enabled(true);
					if (um_fs_fault(th->map, fva, facc)) {
						continue;
					}
					(void)um_irq_set_enabled(false);
				}
				if (__improbable(um_hosted_on)) {
					/* private memory that Linux comes to own on the first touch (um_ho_adopt_map.h). May sleep */
					(void)um_irq_set_enabled(true);
					if (um_hosted_touch(th->map, fva,
					    VM_PROT_READ | (facc & (UM_PROT_WRITE | UM_PROT_EXEC)))) {
						continue;       /* touch it again */
					}
					(void)um_irq_set_enabled(false);
				}
				if (__improbable(um_fwatch_on)) {
					ft0 = mach_absolute_time();
					um_fwatch_trap_begin();
				}
				user_trap(state);       /* unmasks interrupts itself (pal_sti) */
				if (__improbable(ft0 != 0)) {
					ft1 = mach_absolute_time();
				}
				if (pmap_find_phys(pmap, fva) != 0) {
					/* um_fmap: neighbours enter the region's table first, then this fault maps them */
					const bool late = __improbable(um_fmap_ahead() > 1);
					if (!late) {
						um_pmap_nested_fault_done(pmap, fva, facc);
					}
					fan = um_fault_around(th->map, pmap, fva, fwrite);
					if (late) {
						um_pmap_nested_fault_done(pmap, fva, facc);
					}
				}
				if (__improbable(um_hand_on) && fwrite) {
					um_hand_after_fault(th->map, fva);      /* um_hand.c */
				}
				if (__improbable(ft0 != 0)) {
					uint64_t ns, fns;

					absolutetime_to_nanoseconds(ft1 - ft0, &ns);
					absolutetime_to_nanoseconds(mach_absolute_time() - ft1, &fns);
					um_fwatch_trap(false, ns, fns, fan);
				}
			}
			continue;
		case UM_ACT_EXCEPTION: {
			/* DAX: SIGBUS (BUS_ADRERR) on a DAX page = the host file shrank under the mapping: Darwin's
			   answer to an access past EOF is EXC_BAD_ACCESS / KERN_MEMORY_ERROR (SIGBUS), this task only */
			extern bool um_dax_user_sigbus(pmap_t pmap, uint64_t va);
			if (ev->host_signo == 7 && ev->host_code == 2) {
				ss->cr2 = ev->esr;      /* si_addr of the program's handler: else that of the thread's last page fault */
			}
			if (ev->host_signo == 7 && ev->host_code == 2 && um_dax_user_sigbus(pmap, ev->esr)) {
				(void)um_irq_set_enabled(true);
				i386_exception(EXC_BAD_ACCESS, KERN_MEMORY_ERROR, (mach_exception_subcode_t)ev->esr);
				panic("xnu-um: i386_exception returned");
			}
			struct um_trap_exc_frame f = um_trap_exception_frame(ev->esr, ev->host_signo, ev->host_code);
			if (__improbable(um_fs_on) && ev->host_signo == 7 && ev->host_code == 2) {
				const uint64_t bva = ev->esr;   /* ev is per-vCPU: not after a sleep */
				(void)um_irq_set_enabled(true);
				const int k = um_fs_sigbus(th->map, bva);
				if (k == 1) {
					i386_exception(EXC_BAD_ACCESS, KERN_MEMORY_ERROR, (mach_exception_subcode_t)bva);
					panic("xnu-um: i386_exception returned");
				}
				if (k == 2) {
					continue;
				}
				(void)um_irq_set_enabled(false);
			}
			ss->isf.trapno = (uint16_t)f.trapno;
			ss->isf.err = f.err;
			user_trap(state);
			continue;
		}
		case UM_ACT_INTERRUPT:
			/* pending lines (timer/IPI/devices) are delivered by irq_poll while unmasking */
			(void)um_irq_set_enabled(true);
			check_pfz = true;           /* ast_from_interrupt_user */
			continue;
		case UM_ACT_DEAD:
			um_trap_dead_events++;
			um_uthr_release_host(e);
			e->dead = 1;
			(void)um_irq_set_enabled(true);
			um_trap_kill_task(th, e);
			continue;
		case UM_ACT_BAD_EVENT:
		default:
			um_trap_bad_events++;
			panic("xnu-um: uthread_run returned unknown event kind %u", ev->kind);
		}
	}
}
