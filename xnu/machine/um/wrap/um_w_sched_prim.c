/*
 * xnu-um wrapper TU (shape D PROTOTYPE): unmodified osfmk/kern/sched_prim.c with thread_wait and
 * thread_stop renamed to stock helpers, and new thread_wait / thread_stop that first recall a released target
 * (um_urel.c um_urel_recall: interrupt its stub and wait until its user state is in its saved state), so
 * thread_suspend / task_suspend + thread_get_state see the current user state within microseconds instead of the
 * 10 ms wait tick. Without um_user_release they are the stock functions plus one test.
 * Replaces sched_prim.o (auto-exclusion: same symbols).
 *
 * Shape B kernel halves (prototype, off by default; um_kb.h): thread_setrun,
 * thread_block_reason, thread_run and thread_allowed_for_handoff calls (inside this file too) go through hooks that,
 * for a thread paired with a host thread, wake that host thread / park it instead of using a run queue and a vCPU.
 * Without the boot-arg um_kb: one load and a branch per call, then the stock function.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: sched_prim.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include <kern/sched_prim.h>

#include <vm/vm_map_xnu.h>
#include "um_kb.h"
/* calls -> the um_kb hooks; the definitions (first parameter type thread_t / thread_continue_t) keep stock names */
#define thread_setrun(a, b)                 UM_KB_PICK(um_kb_setrun_, UM_KB_PROBE_ ## a)(a, b)
#define um_kb_setrun_1                      um_thread_setrun_stock
#define um_kb_setrun_0                      um_kb_thread_setrun
#define thread_block_reason(a, b, c)        UM_KB_PICK(um_kb_block_, UM_KB_PROBE_ ## a)(a, b, c)
#define um_kb_block_1                       um_thread_block_reason_stock
#define um_kb_block_0                       um_kb_thread_block_reason
#define thread_run(a, b, c, d)              UM_KB_PICK(um_kb_run_, UM_KB_PROBE_ ## a)(a, b, c, d)
#define um_kb_run_1                         um_thread_run_stock
#define um_kb_run_0                         um_kb_thread_run
#define thread_allowed_for_handoff(a)       UM_KB_PICK(um_kb_afh_, UM_KB_PROBE_ ## a)(a)
#define um_kb_afh_1                         um_thread_allowed_for_handoff_stock
#define um_kb_afh_0                         um_kb_thread_allowed_for_handoff
void          um_thread_setrun_stock(thread_t thread, sched_options_t options);
void          um_kb_thread_setrun(thread_t thread, sched_options_t options);
wait_result_t um_thread_block_reason_stock(thread_continue_t continuation, void *parameter, ast_t reason);
wait_result_t um_kb_thread_block_reason(thread_continue_t continuation, void *parameter, ast_t reason);
int           um_thread_run_stock(thread_t self, thread_continue_t continuation, void *parameter, thread_t new_thread);
int           um_kb_thread_run(thread_t self, thread_continue_t continuation, void *parameter, thread_t new_thread);
boolean_t     um_thread_allowed_for_handoff_stock(thread_t thread);
boolean_t     um_kb_thread_allowed_for_handoff(thread_t thread);

#define thread_wait um_thread_wait_stock
#define thread_stop um_thread_stop_stock
#define sysctl_thread_bind_cpuid um_sysctl_thread_bind_cpuid_stock
void      um_thread_wait_stock(thread_t thread, boolean_t until_not_runnable);
boolean_t um_thread_stop_stock(thread_t thread, boolean_t until_not_runnable);
#include <kern/sched_prim.c>
#undef thread_wait
#undef thread_setrun
#undef thread_block_reason
#undef thread_run
#undef thread_allowed_for_handoff
#undef thread_stop
#undef sysctl_thread_bind_cpuid

extern bool um_urel_on;
extern void um_urel_stop_hook(thread_t th);   /* x86_64/um_trap.c */

void
thread_wait(thread_t thread, boolean_t until_not_runnable)
{
	if (__improbable(um_urel_on)) {
		um_urel_stop_hook(thread);
	}
	um_thread_wait_stock(thread, until_not_runnable);
}

boolean_t
thread_stop(thread_t thread, boolean_t until_not_runnable)
{
	if (__improbable(um_urel_on)) {
		um_urel_stop_hook(thread);
	}
	return um_thread_stop_stock(thread, until_not_runnable);
}

/* ===================== shape B: kernel halves (um_kb.h) ===================== */
#include <i386/cpu_data.h>
#include <i386/thread.h>
#include "um_private.h"
#include <um/hostops_b.h>
#include "um_slot.h"
#if defined(__x86_64__)
#include "um_shm.h"
#include "um_hosted.h"
#include "um_fs.h"
#include "um_hand.h"
void um_ip_reuse_enable(const struct um_slot_ops_b1 *ops);      /* um_pmap.c */
#endif

void
thread_setrun(thread_t thread, sched_options_t options)
{
	um_kb_thread_setrun(thread, options);
}

wait_result_t
thread_block_reason(thread_continue_t continuation, void *parameter, ast_t reason)
{
	return um_kb_thread_block_reason(continuation, parameter, reason);
}

int
thread_run(thread_t self, thread_continue_t continuation, void *parameter, thread_t new_thread)
{
	return um_kb_thread_run(self, continuation, parameter, new_thread);
}

boolean_t
thread_allowed_for_handoff(thread_t thread)
{
	return um_kb_thread_allowed_for_handoff(thread);
}

/*
 * A pair: one XNU kernel thread T, one host thread H (kb_thread_create) that is the only CPU T ever runs on.
 *   - start: T is at the top of its thread_call worker loop (T->continuation == thread_call_thread: just created, or
 *     woken from its idle wait) when thread_setrun is called for it; the hook pairs it instead of queueing it (once).
 *   - run: H claims a slot (UM_SLOT_LOCKED), makes it T's CPU (%gs, cpu_active_thread, the kernel stack fields that
 *     Switch_context would set, processor->active_thread) and runs T on T's own kernel stack (call_continuation).
 *     The slot's CPU is never started, so the scheduler never chooses it and IPIs to it are dropped (i386_signal_cpu
 *     tests cpu_running); nothing preempts T there: it runs until it blocks.
 *   - block: thread_block_reason on T does what thread_dispatch does for a thread that stopped waiting (under
 *     wake_lock + thread_lock: TH_RUN off, run count, SCHED_CALL_BLOCK, wake_active), reads the run generation, gives
 *     the slot back and parks H on the generation word, still on T's stack. No context switch: T's frames stay where
 *     they are; a continuation, if any, is called on resume (call_continuation resets the stack).
 *   - wake: thread_setrun(T) (thread_unblock already set TH_RUN, T locked) adds 1 to the generation and wakes H if it
 *     is parked. Only H ever runs T, so a wake can never put T on two CPUs.
 *   - terminate: the waiting branch with TH_TERMINATE leaves T's stack first (longjmp to H's own stack), then
 *     thread_terminate_enqueue(T), slot release, H exits.
 *   - unpair (T bound to a processor: thread_bind + thread_block): T's registers are saved as Switch_context saves
 *     them, H leaves T's stack, makes T runnable for the stock scheduler and exits; a vCPU later switches to T, which
 *     returns from the save and finishes like thread_invoke (thread_dispatch of the previous thread).
 */
#define UM_KB_BUCKETS     2048u
#define UM_KB_EXIT_TERM   1u
#define UM_KB_EXIT_UNPAIR 2u
#define UM_KB_EXIT_IDLE   3u     /* um_kb_idle: T left its half while waiting at a continuation */
static uint32_t um_kb_idle;      /* boot-arg um_kb_idle=S: idle unpair after S backstops without work (0 = off) */
static uint64_t um_kb_clat_n, um_kb_clat_sum, um_kb_clat_max;   /* pair start latency, abstime (ns on x86) */

struct um_kb_pair {
	thread_t          th;           /* NULL: free */
	struct um_kb_pair *hnext;       /* the bucket's list, or the free list */
	uint32_t          idx;          /* its place in the table, never changes */
	uint32_t          hashed;       /* on a bucket's list */
	volatile uint32_t word;         /* run generation: thread_setrun adds 1, the parked host thread waits for a change */
	volatile uint32_t parked;       /* the host thread is in (or about to enter) kb_futex_wait: the waker must wake */
	uint32_t          slot;         /* the slot while T runs */
	uint32_t          exit;         /* UM_KB_EXIT_*: why the host thread left T's stack for good */
	uint64_t          wake_abs;     /* mach_absolute_time of the last thread_setrun (wake-to-run latency, LATE) */
	void             *home[5];      /* __builtin_setjmp buffer on the host thread's own stack */
	/* user halves: user = T is a user thread (um_kb_user); in_user = H is in (or about to enter)
	   the host call that runs T's user code, holding no slot: an AST poster must kick ut (Dekker with T->ast) */
	uint32_t          user;
	volatile uint32_t in_user;
	uint64_t          ut;
	uint32_t          idle_lim;     /* um_kb_idle: backstops without work before T leaves (0 = never) */
	uint64_t          t_create;     /* mach_absolute_time at try_pair (pair start latency) */
	uint64_t          ip_as;        /* in-process mode: the guest process the host thread runs in, 0 = the first process */
	void *volatile    off_fp;       /* a frame of T while it is parked or in a host call, else NULL */
	volatile uint32_t turn;         /* odd: T waits for a slot; 2 more for each slot it got */
	uint32_t          seen;         /* um_kb_look: turn at the last look, and since when it is that */
	uint64_t          seen_abs;
	/* um_kb_keep: mean of the user runs (weight 1/8, ns); the row of kept slots (runs, start, end of the last run) */
	uint64_t          run_avg_ns, kstreak_t0, last_end_ns;
	uint32_t          kstreak;
	/* um_kb_light: snapshots at the keep, and what must not have changed at the reclaim */
	uint32_t          k_smode;
	struct recount_snap k_last, k_at;
	processor_t       k_bound;
	int16_t           k_spri;
	/* written by the pair's own thread only, summed by the snapshot: kept and got back, taken, not kept, light, light but
	   bound again, runs of a light bind */
	uint64_t          k_hit, k_lost, k_skip, k_light, k_lfall, k_uruns;
};

bool um_kb_on;
static uint32_t um_kb_mask;
static const struct um_slot_ops_b1 *um_kb_ops;
extern const thread_continue_t um_kb_tc_fn;      /* um_w_thread_call.c: thread_call_thread */
extern const thread_continue_t um_kb_mpsc_fn;    /* um_w_mpsc_queue.c: _mpsc_queue_thread_continue */
static struct um_kb_pair *um_kb_ch[UM_KB_NCHUNK];
static uint32_t um_kb_cap;                       /* pairs in the chunks so far */
static struct um_kb_pair *um_kb_freel;           /* free pairs, by hnext */
/* paired threads by thread address. Readers take no lock: a pair's memory is never given back, and um_kb_seq tells a
   reader that found nothing that a list changed meanwhile (odd: it is changing) */
static struct um_kb_pair *um_kb_hash[UM_KB_BUCKETS];
static uint32_t um_kb_seq;
static uint64_t um_kb_grow_fail;
/* in-process mode: places (um_kb.h) */
static uint32_t um_kb_high = 4096;               /* from this many places on, programs start on the ring */
static uint32_t um_kb_max = 14000;               /* thread creation fails above; the host has room for 16,384 with its helpers */
static uint32_t um_kb_res, um_kb_ulive;          /* places taken; live pairs of user threads */
static uint64_t um_kb_ringed, um_kb_refused;
static uint64_t um_kb_nohost_abs;                /* last time the host had no thread to give */
/* boot-arg um_kb_keep=1: a short user run keeps the slot instead of giving it back and claiming one again. Short: the mean of
   the thread's runs is below um_kb_keep_us; and not more than so many runs, or so long, in a row (the slot is given back once,
   so that a waiter gets its turn and the time is charged). um_kb_light=1 (needs it): nothing is charged and nothing bound
   when the slot was not taken and nothing about the thread changed */
#define UM_KB_KEEP_STREAK_MAX 64u
#define UM_KB_KEEP_STREAK_NS  1000000ull
#define UM_KB_LIGHT_FLUSH_NS  1000000ull         /* after a longer user run the row is charged at once */
static uint32_t um_kb_keep_us = 50;
static bool     um_kb_keep_on, um_kb_light_on;

static inline struct um_kb_pair *
um_kb_at(uint32_t idx)
{
	return &um_kb_ch[idx / UM_KB_CHUNK][idx % UM_KB_CHUNK];
}

static struct um_kb_pair *um_kb_slot_pair[UM_MAX_CPUS];
static uint32_t um_kb_live;
decl_simple_lock_data(static, um_kb_lock);       /* pair table writers; leaf (taken under a thread lock) */

enum { KB_PAIRS, KB_RUNS, KB_PARKS, KB_WAKES, KB_FWAKES, KB_YIELDS, KB_UNPAIRS, KB_TERMS, KB_CFAIL, KB_NOSTACK,
       KB_FULL, KB_INTR, KB_HANDOFF, KB_STAY, KB_EXPIRED, KB_LATE, KB_SMRSTALL, KB_P_TC, KB_P_IOWL, KB_P_MPSC,
       KB_EXPWORK, KB_P_USER, KB_URUNS, KB_UABORT, KB_UKICKS, KB_UERR, KB_ADOPT_TRY, KB_ADOPTED, KB_ADOPT_MISS,
       KB_ADOPT_NOTC, KB_IDLE, KB_IDLE_KEEP, KB_IDLE_RACE, KB_REPAIR, KB_ADOPT_LATE, KB_HOSTC, KB_NST };
/* a parked host thread re-checks every UM_KB_BACKSTOP_NS (KB_EXPIRED: word unchanged, waits again). LATE: a wake
   (word bumped) that took more than UM_KB_LATE_NS to resume T: only a lost futex wake rescued by the backstop can
   take that long. Must stay 0. Wake-to-run latency histogram: um_kb_wlat (log2 ns). */
#define UM_KB_BACKSTOP_NS (1000ull * NSEC_PER_MSEC)
#define UM_KB_LATE_NS     (500ull * NSEC_PER_MSEC)
static uint64_t um_kb_wlat[28];
static uint64_t um_kb_hoff;      /* host now_ns - mach_absolute_time at um_kb_enable */
static uint64_t um_kb_st[KB_NST];
#define KB_INC(i) os_atomic_inc(&um_kb_st[i], relaxed)

static inline uint32_t
um_kb_h(thread_t t)
{
	return (uint32_t)((((uint64_t)(uintptr_t)t >> 4) * 0x9E3779B97F4A7C15ull) >> 53) & (UM_KB_BUCKETS - 1);
}

static struct um_kb_pair *
um_kb_lookup(thread_t t)
{
	for (;;) {
		uint32_t s = os_atomic_load(&um_kb_seq, acquire);
		for (struct um_kb_pair *p = os_atomic_load(&um_kb_hash[um_kb_h(t)], acquire); p != NULL;
		    p = os_atomic_load(&p->hnext, acquire)) {
			if (os_atomic_load(&p->th, acquire) == t && os_atomic_load(&p->hashed, relaxed)) {
				return p;
			}
			if (os_atomic_load(&um_kb_seq, relaxed) != s) {
				break;          /* p may have moved to another list */
			}
		}
		os_atomic_thread_fence(acquire);
		if (!(s & 1) && os_atomic_load(&um_kb_seq, relaxed) == s) {
			return NULL;
		}
		__builtin_ia32_pause();
	}
}

/* thread context, may block: one more chunk. False: no memory, or the table has its largest size */
static bool
um_kb_grow(void)
{
	static uint32_t busy;
	bool ok = false;

	if (!os_atomic_cmpxchg(&busy, 0, 1, acquire)) {
		/* another thread does it and may need this CPU: sleep, then the caller looks again */
		assert_wait_timeout((event_t)&busy, THREAD_UNINT, 1, NSEC_PER_MSEC);
		if (os_atomic_load(&busy, acquire) == 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
		return true;
	}
	uint32_t n = um_kb_cap / UM_KB_CHUNK;
	struct um_kb_pair *c = n < UM_KB_NCHUNK ? kalloc_type(struct um_kb_pair, UM_KB_CHUNK, Z_WAITOK | Z_ZERO) : NULL;
	if (c != NULL && !um_kb_trap_grow(n)) {
		kfree_type(struct um_kb_pair, UM_KB_CHUNK, c);
		c = NULL;
	}
	if (c != NULL) {
		boolean_t ie = ml_set_interrupts_enabled(FALSE);
		simple_lock(&um_kb_lock, LCK_GRP_NULL);
		um_kb_ch[n] = c;
		for (uint32_t i = UM_KB_CHUNK; i-- != 0;) {
			c[i].idx = n * UM_KB_CHUNK + i;
			c[i].hnext = um_kb_freel;
			um_kb_freel = &c[i];
		}
		os_atomic_store(&um_kb_cap, (n + 1) * UM_KB_CHUNK, release);
		simple_unlock(&um_kb_lock);
		(void)ml_set_interrupts_enabled(ie);
		ok = true;
		if (n > 1 && (n & (n - 1)) == 0) {
			printf("xnu-um: pair table grown to %u threads (%lu bytes each here)\n", um_kb_cap,
			    (unsigned long)sizeof(*c));
		}
	} else {
		um_kb_grow_fail++;
	}
	os_atomic_store(&busy, 0, release);
	thread_wakeup((event_t)&busy);
	return ok;
}

static bool
um_kb_ip_reserve(thread_t th, uint32_t limit)
{
	if (th->machine.specFlags & UM_KB_RES) {
		return true;
	}
	if (os_atomic_inc(&um_kb_res, relaxed) > limit) {
		os_atomic_dec(&um_kb_res, relaxed);
		return false;
	}
	th->machine.specFlags |= UM_KB_RES;
	return true;
}

void
um_kb_ip_unreserve(thread_t th)
{
	if (th->machine.specFlags & UM_KB_RES) {
		th->machine.specFlags &= ~UM_KB_RES;
		os_atomic_dec(&um_kb_res, relaxed);
	}
}

/* pairs that places can count on: all but those that kernel threads have now (um_kb_pair_new gives them no reserved one) */
static uint32_t
um_kb_ip_pairs(void)
{
	return um_kb_cap - (um_kb_live - um_kb_ulive);
}

/* a creator takes its place only later (um_kb_ip_refuse, under a lock), so many can pass here on the same free places while
   one of them grows the table: keep this many ahead */
#define UM_KB_IP_AHEAD 128u
static void
um_kb_ip_grow(void)
{
	while (um_kb_res + UM_KB_IP_AHEAD > um_kb_ip_pairs() && um_kb_grow()) {
	}
}

bool
um_kb_ip_prepare(task_t task)
{
	if (__improbable(um_kb_ip_create != NULL) && task != kernel_task && task->map != NULL &&
	    um_pmap_ip_any(vm_map_pmap(task->map))) {
		um_kb_ip_grow();
		return true;
	}
	return false;
}

bool
um_kb_ip_refuse(thread_t th, task_t task)
{
	if (__probable(um_kb_ip_create == NULL) || task == kernel_task || !um_pmap_ip_any(vm_map_pmap(task->map))) {
		return false;
	}
	uint32_t p = um_kb_ip_pairs();
	if (um_kb_ip_reserve(th, um_kb_max < p ? um_kb_max : p)) {
		return false;
	}
	uint64_t n = os_atomic_inc(&um_kb_refused, relaxed);
	if ((n & (n - 1)) == 0) {
		printf("xnu-um: inproc: %u threads (um_kb_max=%u, pairs %u): a thread creation failed (%llu so far)\n",
		    um_kb_res, um_kb_max, p, n);
	}
	return true;
}

uint32_t
um_kb_places(void)
{
	return os_atomic_load(&um_kb_res, relaxed);
}

bool
um_kb_ip_spare(void)
{
	um_kb_ip_grow();
	return os_atomic_load(&um_kb_res, relaxed) < um_kb_high;
}

bool
um_kb_ip_room(void)
{
	um_kb_ip_grow();
	if (um_kb_ip_reserve(current_thread(), um_kb_high)) {
		return true;
	}
	uint64_t n = os_atomic_inc(&um_kb_ringed, relaxed);
	if ((n & (n - 1)) == 0) {
		printf("xnu-um: inproc: %u threads in-process (um_kb_high=%u): a program starts on the ring (%llu so far)\n",
		    um_kb_res, um_kb_high, n);
	}
	return false;
}

/* splsched, th locked */
static struct um_kb_pair *
um_kb_pair_new(thread_t th, uint32_t user)
{
	simple_lock(&um_kb_lock, LCK_GRP_NULL);
	struct um_kb_pair *p = um_kb_freel;
	/* the last pairs are for the places; a kernel thread can stay on the vCPUs */
	if (p == NULL || (!user && (int)(um_kb_cap - um_kb_live) <= (int)(um_kb_res - um_kb_ulive))) {
		simple_unlock(&um_kb_lock);
		KB_INC(KB_FULL);
		return NULL;
	}
	os_atomic_inc(&um_kb_seq, acq_rel);
	um_kb_freel = p->hnext;
	p->word = 0;
	p->parked = 0;
	p->exit = 0;
	p->slot = UM_SLOT_NONE;
	p->user = user;
	p->in_user = 0;
	p->off_fp = NULL;
	p->ut = 0;
	p->ip_as = 0;
	p->run_avg_ns = 0;
	p->kstreak = 0;
	struct um_kb_pair **b = &um_kb_hash[um_kb_h(th)];
	os_atomic_store(&p->hnext, *b, release);
	os_atomic_store(&p->hashed, 1, relaxed);
	os_atomic_store(&p->th, th, release);
	os_atomic_store(b, p, release);
	um_kb_live++;
	um_kb_ulive += user != 0;
	os_atomic_inc(&um_kb_seq, acq_rel);
	simple_unlock(&um_kb_lock);
	return p;
}

/* um_kb_lock held */
static void
um_kb_unhash_locked(struct um_kb_pair *p)
{
	if (!p->hashed) {
		return;
	}
	os_atomic_store(&p->hashed, 0, relaxed);
	struct um_kb_pair **b = &um_kb_hash[um_kb_h(p->th)];
	while (*b != p) {
		b = &(*b)->hnext;
	}
	os_atomic_store(b, p->hnext, release);
}

/* splsched, p->th locked: lookups (thread_setrun) stop finding p; the entry stays allocated (um_kb_pair_free) */
static void
um_kb_pair_unpublish(struct um_kb_pair *p)
{
	simple_lock(&um_kb_lock, LCK_GRP_NULL);
	os_atomic_inc(&um_kb_seq, acq_rel);
	um_kb_unhash_locked(p);
	os_atomic_inc(&um_kb_seq, acq_rel);
	simple_unlock(&um_kb_lock);
}

/* splsched; nothing can thread_setrun p->th any more (terminating, or runnable and not yet handed over) */
static void
um_kb_pair_free(struct um_kb_pair *p)
{
	simple_lock(&um_kb_lock, LCK_GRP_NULL);
	os_atomic_inc(&um_kb_seq, acq_rel);
	um_kb_unhash_locked(p);
	os_atomic_store(&p->th, THREAD_NULL, release);
	p->hnext = um_kb_freel;
	um_kb_freel = p;
	um_kb_live--;
	um_kb_ulive -= p->user != 0;
	os_atomic_inc(&um_kb_seq, acq_rel);
	simple_unlock(&um_kb_lock);
}

/* the paired thread running on this CPU, or NULL (every vCPU, host-originated slot entries) */
static inline struct um_kb_pair *
um_kb_self(void)
{
	uint32_t cpu = (uint32_t)cpu_number();

	if (cpu < um_ncpus) {
		return NULL;
	}
	struct um_kb_pair *p = um_kb_slot_pair[cpu];
	return (p != NULL && p->th == current_thread()) ? p : NULL;
}

/* makes the claimed slot T's CPU (interrupts masked) */
static void
um_kb_bind_slot(struct um_kb_pair *p, uint32_t slot)
{
	cpu_data_t *cdp = cpu_datap((int)slot);
	thread_t th = p->th;
	processor_t pr = cdp->cpu_processor;

	um_recount_slot_on();

	cdp->cpu_active_thread = th;
	cdp->cpu_active_stack = th->kernel_stack;
	cdp->cpu_kernel_stack = (vm_offset_t)STACK_IKS(th->kernel_stack);
	p->slot = slot;
	um_kb_slot_pair[slot] = p;
	thread_lock(th);            /* the waker (thread_unblock + thread_setrun under this lock) is done */
	pr->active_thread = th;
	th->last_processor = pr;
	th->chosen_processor = pr;
	ast_context(th);
	thread_unlock(th);
	KB_INC(KB_RUNS);
}

/* the host thread takes a slot and makes it T's CPU (interrupts masked: a slot is released masked) */
static void
um_kb_bind(struct um_kb_pair *p)
{
	p->turn++;
	const uint32_t slot = um_slot_kb_claim();
	p->turn++;
	um_kb_bind_slot(p, slot);
}

static void
um_kb_unbind(struct um_kb_pair *p)
{
	uint32_t slot = p->slot;
	cpu_data_t *cdp = cpu_datap((int)slot);

	um_recount_slot_off(p->th);
	um_kb_slot_pair[slot] = NULL;
	cdp->cpu_processor->active_thread = THREAD_NULL;
	p->slot = UM_SLOT_NONE;
	um_slot_kb_release(slot);   /* %gs = 0: no XNU code until the next bind */
}

static void um_kb_go_home(void *arg);
extern void     um_slot_kb_park(uint32_t slot);        /* x86_64/um_slot.c */
extern uint32_t um_slot_parked_bad(uint32_t *n);
extern void um_trap_kb_idle_detached(thread_t th);     /* x86_64/um_trap.c: re-adopt at the next return to user */

/* um_kb_idle: the half (unbound, interrupts masked) saw no work for idle_lim backstops. 0: a wake came meanwhile
   (now bound: resume T). 1: T is not at a continuation (unbound again: keep waiting, never try again). Detached:
   does not return (um_kb_leave, UM_KB_EXIT_IDLE, with T still locked). */
static int
um_kb_idle_detach(struct um_kb_pair *p, uint32_t gen)
{
	thread_t th = p->th;

	um_kb_bind(p);
	thread_lock(th);
	if (os_atomic_load(&p->word, seq_cst) != gen) {
		thread_unlock(th);
		KB_INC(KB_IDLE_RACE);
		return 0;
	}
	if (th->continuation == NULL || th->bound_processor != PROCESSOR_NULL || th->kernel_stack == 0 ||
	    th->kernel_stack == th->reserved_stack || (th->state & (TH_WAIT | TH_RUN | TH_TERMINATE)) != TH_WAIT) {
		thread_unlock(th);
		KB_INC(KB_IDLE_KEEP);
		um_kb_unbind(p);
		return 1;
	}
	um_kb_pair_unpublish(p);    /* a thread_setrun after the unlock takes the stock path */
	p->exit = UM_KB_EXIT_IDLE;
	um_kb_go_home(p);           /* T stays locked until the half is off T's stack and T's stack is freed */
	__builtin_unreachable();
}

/*
 * What the stock scheduler does whenever it handles a thread, and a thread on its own host thread would miss: thread_setrun
 * and thread_select age its CPU usage once per scheduler tick and recompute the priority (also the release of the
 * fail-safe). th locked, splsched, not on a run queue. The common case is one compare of the tick.
 */
static inline void
um_kb_update_priority(thread_t th)
{
	if (SCHED(can_update_priority)(th)) {
		SCHED(update_priority)(th);
	}
}

static void
um_kb_park(struct um_kb_pair *p, uint32_t gen)
{
	um_kb_unbind(p);
	KB_INC(KB_PARKS);
	/* unbound (%gs = 0): only host calls here (um_ops->now_ns is a host function behind a TLS host-stack thunk) */
	uint64_t tret = 0;      /* host ns of the last futex return */
	uint32_t idle = 0;
	for (;;) {
		os_atomic_store(&p->parked, 1, seq_cst);
		if (os_atomic_load(&p->word, seq_cst) != gen) {
			break;
		}
		int r = um_kb_ops->kb_futex_wait(&p->word, gen, um_ops->now_ns() + UM_KB_BACKSTOP_NS);
		tret = um_ops->now_ns();
		if (r != 0) {
			KB_INC(KB_EXPIRED);
			if (os_atomic_load(&p->word, seq_cst) != gen) {
				KB_INC(KB_EXPWORK);     /* the deadline, not a futex wake, found the run: a lost or late wake */
			} else if (p->idle_lim != 0 && ++idle >= p->idle_lim) {
				os_atomic_store(&p->parked, 0, relaxed);
				if (um_kb_idle_detach(p, gen) == 0) {
					goto bound;             /* a wake raced the detach: run T */
				}
				p->idle_lim = 0;                /* not at a continuation: stay paired */
			}
		}
	}
	os_atomic_store(&p->parked, 0, relaxed);
	um_kb_bind(p);
bound:;
	uint64_t w = os_atomic_load(&p->wake_abs, relaxed), now = mach_absolute_time(), d = now > w ? now - w : 0;
	uint32_t b = d ? 64u - (uint32_t)__builtin_clzll(d) : 0;    /* x86 abstime is ns */
	os_atomic_inc(&um_kb_wlat[b < 27 ? b : 27], relaxed);
	p->th->computation_epoch = now;         /* as thread_dispatch: the wait is not computation (thread_poll_yield) */
	/* LATE: the futex returned more than UM_KB_LATE_NS after the wake (host clock; abstime + boot offset) */
	if (tret != 0 && tret > w + um_kb_hoff + UM_KB_LATE_NS) {
		KB_INC(KB_LATE);
	}
}

static void __attribute__((noinline, noreturn))
um_kb_go_home(void *arg)
{
	struct um_kb_pair *p = arg;
	__builtin_longjmp(p->home, 1);
}

/* save T's callee-saved registers where Switch_context saves them (struct x86_kernel_state at the stack top) with
   the return address as k_rip, then call fn(arg) (which never returns) below the saved frame. A later
   Switch_context to T "returns" from here with the previous thread in %rax. */
thread_t um_kb_save_switch(struct x86_kernel_state *kss, void (*fn)(void *), void *arg);
_Static_assert(offsetof(struct x86_kernel_state, k_rbx) == 0 && offsetof(struct x86_kernel_state, k_rsp) == 8 &&
    offsetof(struct x86_kernel_state, k_rbp) == 16 && offsetof(struct x86_kernel_state, k_r12) == 24 &&
    offsetof(struct x86_kernel_state, k_r13) == 32 && offsetof(struct x86_kernel_state, k_r14) == 40 &&
    offsetof(struct x86_kernel_state, k_r15) == 48 && offsetof(struct x86_kernel_state, k_rip) == 56,
    "x86_kernel_state layout (cswitch.s KSS_*)");
__asm__(
	".text\n"
	".p2align 4\n"
	"_um_kb_save_switch:\n"
	"	popq %rax\n"
	"	movq %rbx, 0(%rdi)\n"
	"	movq %rsp, 8(%rdi)\n"
	"	movq %rbp, 16(%rdi)\n"
	"	movq %r12, 24(%rdi)\n"
	"	movq %r13, 32(%rdi)\n"
	"	movq %r14, 40(%rdi)\n"
	"	movq %r15, 48(%rdi)\n"
	"	movq %rax, 56(%rdi)\n"
	"	movq %rdx, %rdi\n"
	"	callq *%rsi\n"
	"	ud2\n");

/* act_set_ast_reset_pcs on a paired thread (um_w_thread_act.c) asks for an ack as for a running thread; T acks on
   its half (interrupts masked, T current) as ast_check / thread_dispatch do on a vCPU */
static inline void
um_kb_rr_ack(thread_t th)
{
	thread_rr_state_t s;

	s.trr_value = os_atomic_load(&th->t_rr_state.trr_value, relaxed);
	if (__improbable(s.trr_ipi_ack_pending != 0)) {
		thread_lock(th);
		thread_reset_pcs_ack_IPI(th);
		thread_unlock(th);
	}
}

/* T (runnable, interrupts masked) leaves its half for the stock scheduler; returns on a vCPU. p is gone after. */
static void
um_kb_unpair(struct um_kb_pair *p)
{
	thread_t self = p->th;

	if (__improbable((uint32_t)self->bound_processor->cpu_id >= um_ncpus)) {
		/* a slot's processor is never started: T would never run again (sysctl_thread_bind_cpuid refuses slots) */
		panic("xnu-um kernel half: thread %p bound to slot processor %d", self, self->bound_processor->cpu_id);
	}
	p->exit = UM_KB_EXIT_UNPAIR;
	thread_t prev = um_kb_save_switch(STACK_IKS(self->kernel_stack), um_kb_go_home, p);
	/* resumed by Switch_context in thread_invoke on a vCPU: what thread_invoke does after machine_switch_context */
	thread_dispatch(prev, self);
	um_kb_rr_ack(self);         /* a reset-pcs ack asked while T ran on its half (um_kb_running_locked) */
}

/*
 * The current thread, unbound, a user thread on its half in return to user (interrupts masked, preemption 0, runnable, no
 * rw lock or floor), leaves its half for the vCPUs as um_kb_unpair does for a bound thread. 1: moved, it now runs on a vCPU
 * and the pair is gone. 0: not on a half, or not in a state to move.
 */
static int
um_kb_user_to_ring(void)
{
	struct um_kb_pair *p = um_kb_self();

	if (p == NULL || !p->user) {
		return 0;
	}
	thread_t self = p->th;
	if (self->bound_processor != PROCESSOR_NULL || self->rwlock_count != 0 || self->priority_floor_count != 0 ||
	    get_preemption_level() != 0 || (self->state & (TH_WAIT | TH_SUSP | TH_TERMINATE)) != 0) {
		return 0;
	}
	spl_t s = splsched();
	ast_off(AST_SCHEDULING);        /* stock picks again on the vCPU */
	wake_lock(self);
	thread_lock(self);
	thread_reset_pcs_ack_IPI(self);
	thread_unlock(self);
	wake_unlock(self);
	p->exit = UM_KB_EXIT_UNPAIR;
	thread_t prev = um_kb_save_switch(STACK_IKS(self->kernel_stack), um_kb_go_home, p);
	/* resumed by Switch_context in thread_invoke on a vCPU, as in um_kb_unpair */
	thread_dispatch(prev, self);
	um_kb_rr_ack(self);
	splx(s);
	return 1;
}

static wait_result_t
um_kb_block(struct um_kb_pair *p, thread_continue_t continuation, void *parameter, ast_t reason)
{
	thread_t self = p->th;
	spl_t s = splsched();

	if (get_preemption_level() != 0) {
		panic("xnu-um kernel half: thread_block at preemption level %d", get_preemption_level());
	}
	ast_off(AST_SCHEDULING);
	/* as thread_dispatch for any thread that leaves its CPU: sleepable SMR sections move from this CPU's queue to
	   the stall queue (else the next owner of this slot inherits them and T's smr_leave_sleepable would clear
	   another CPU's sequence after a resume elsewhere); then the rw-lock / floor promotions of a blocked holder */
	if (__improbable(self->rwlock_count != 0)) {
		KB_INC(KB_SMRSTALL);
		smr_mark_active_trackers_stalled(self);
	}
	wake_lock(self);
	thread_lock(self);
	thread_reset_pcs_ack_IPI(self);
	if (__improbable(self->rwlock_count != 0)) {
		lck_rw_set_promotion_locked(self);
	}
	if (__improbable(self->priority_floor_count != 0)) {
		thread_floor_boost_set_promotion_locked(self);
	}
	if (!(self->state & TH_WAIT)) {
		/* still runnable (a yield, a preemption AST, a wakeup that beat the block): stock selects it again */
		um_kb_update_priority(self);
		thread_unlock(self);
		wake_unlock(self);
		if (self->bound_processor != PROCESSOR_NULL) {
			um_kb_unpair(p);        /* now on a vCPU; p is gone */
		} else {
			KB_INC(KB_STAY);
			if ((reason & AST_YIELD) && um_kb_ops->host_yield != NULL) {
				KB_INC(KB_YIELDS);
				um_kb_ops->host_yield();
			}
		}
		if (continuation != NULL) {
			call_continuation(continuation, parameter, self->wait_result, TRUE);
		}
		splx(s);
		return self->wait_result;
	}

	/* thread_dispatch's waiting branch, for this thread */
	bool should_terminate = false;
	int state = self->state;
	uint64_t now = mach_absolute_time();

	if ((state & (TH_TERMINATE | TH_TERMINATE2)) == TH_TERMINATE) {
		should_terminate = true;
		state |= TH_TERMINATE2;
	}
	self->last_run_time = now;      /* as in thread_invoke; sched_call below takes it as the time of the block */
	timer_stop(&self->runnable_timer, now);
	state &= ~TH_RUN;
	self->state = state;
	self->last_made_runnable_time = self->last_basepri_change_time = THREAD_NOT_RUNNABLE;
	self->chosen_processor = PROCESSOR_NULL;
	(void)SCHED(run_count_decr)(self);
	machine_thread_going_off_core(self, should_terminate, now, FALSE);
	if (state & TH_WAIT_REPORT) {
		(*self->sched_call)(SCHED_CALL_BLOCK, self);
	}
	self->continuation = continuation;     /* as stock while blocked (observers); cleared on resume */
	self->parameter = parameter;
	uint32_t gen = os_atomic_load(&p->word, relaxed);    /* under the thread lock: a wake bumps it under the lock */
	if (self->wake_active) {
		self->wake_active = FALSE;
		thread_unlock(self);
		thread_wakeup(&self->wake_active);
	} else {
		thread_unlock(self);
	}
	wake_unlock(self);
	if (should_terminate) {
		p->exit = UM_KB_EXIT_TERM;
		um_kb_go_home(p);
	}

	p->off_fp = __builtin_frame_address(0);
	um_kb_park(p, gen);
	p->off_fp = NULL;

	self->continuation = NULL;
	self->parameter = NULL;
	if (self->bound_processor != PROCESSOR_NULL) {
		um_kb_unpair(p);                /* bound while waiting: run it where it is bound */
	}
	if (continuation != NULL) {
		call_continuation(continuation, parameter, self->wait_result, TRUE);
	}
	splx(s);
	return self->wait_result;
}

bool um_kb_host_gives;

struct um_kb_pair *
um_kb_host_begin(void *frame)
{
	struct um_kb_pair *p;

	if (!um_kb_on || get_preemption_level() != 0) {
		return NULL;
	}
	if (!ml_set_interrupts_enabled(FALSE)) {
		return NULL;
	}
	if ((p = um_kb_self()) == NULL) {
		(void)ml_set_interrupts_enabled(TRUE);
		return NULL;
	}
	p->off_fp = frame;
	if (!um_kb_host_gives) {
		(void)ml_set_interrupts_enabled(TRUE);
		return p;
	}
	KB_INC(KB_HOSTC);
	/* as in um_kb_block: T can come back on another slot */
	if (__improbable(p->th->rwlock_count != 0)) {
		KB_INC(KB_SMRSTALL);
		smr_mark_active_trackers_stalled(p->th);
	}
	um_kb_unbind(p);            /* interrupts stay masked until the bind: a slot is given and taken that way */
	return p;
}

void
um_kb_host_end(struct um_kb_pair *p)
{
	if (p == NULL) {
		return;
	}
	if (p->slot == UM_SLOT_NONE) {
		um_kb_bind(p);          /* also takes the ASTs that came meanwhile (ast_context) */
		p->off_fp = NULL;
		(void)ml_set_interrupts_enabled(TRUE);
	} else {
		p->off_fp = NULL;
	}
}

void
um_kb_host_mark(void *frame)
{
	struct um_kb_pair *p = um_kb_on ? um_kb_self() : NULL;

	if (p != NULL) {
		p->off_fp = frame;
	}
}

bool
um_kb_look(thread_t t, uint64_t now, struct um_kb_look *l)
{
	struct um_kb_pair *p = um_kb_on ? um_kb_lookup(t) : NULL;
	uint32_t turn;

	if (p == NULL) {
		return false;
	}
	turn = os_atomic_load(&p->turn, acquire);
	if (p->seen != turn) {
		p->seen = turn;
		p->seen_abs = now;
	}
	l->wants = (turn & 1) != 0;
	l->since = MIN(p->seen_abs, now);
	l->slot = *(volatile uint32_t *)&p->slot;
	l->frame = p->off_fp;
	if (os_atomic_load(&p->in_user, relaxed) != 0 && !l->wants) {
		l->slot = UM_KB_NO_SLOT;        /* kept for the program's run, but anyone may take it */
	}
	return true;
}

static void __attribute__((noreturn))
um_kb_first_run(struct um_kb_pair *p)
{
	thread_t th = p->th;

	um_kb_bind(p);
	th->computation_epoch = mach_absolute_time();
	if (p->t_create != 0) {
		uint64_t d = mach_absolute_time() - p->t_create;
		os_atomic_inc(&um_kb_clat_n, relaxed);
		os_atomic_add(&um_kb_clat_sum, d, relaxed);
		if (d > um_kb_clat_max) {
			um_kb_clat_max = d;
		}
	}
	thread_lock(th);
	thread_continue_t cont = th->continuation;
	void *param = th->parameter;
	wait_result_t wr = th->wait_result;
	th->continuation = NULL;
	th->parameter = NULL;
	thread_unlock(th);
	call_continuation(cont, param, wr, TRUE);
}

/* back on the host thread's own stack, still on T's slot, interrupts masked */
static void
um_kb_leave(struct um_kb_pair *p)
{
	thread_t th = p->th;
	uint32_t slot = p->slot, why = p->exit;
	cpu_data_t *cdp = cpu_datap((int)slot);

	um_recount_slot_off(th);
	um_kb_slot_pair[slot] = NULL;
	cdp->cpu_processor->active_thread = THREAD_NULL;
	um_kb_pair_free(p);
	um_slot_kb_park(slot);      /* th may be freed or run elsewhere from here on */
	if (why == UM_KB_EXIT_TERM) {
		KB_INC(KB_TERMS);
		thread_terminate_enqueue(th);
	} else if (why == UM_KB_EXIT_IDLE) {
		/* T is locked (um_kb_idle_detach), waiting at its continuation: as thread_dispatch for such a thread,
		   discard its stack; then the stock scheduler owns it */
		KB_INC(KB_IDLE);
		stack_free(th);
		um_trap_kb_idle_detached(th);
		thread_unlock(th);
	} else {
		KB_INC(KB_UNPAIRS);
		wake_lock(th);
		thread_lock(th);
		um_thread_setrun_stock(th, SCHED_PREEMPT | SCHED_TAILQ);
		/* as thread_dispatch for a thread that leaves its CPU still runnable: wake a thread_wait / thread_stop */
		if (th->wake_active) {
			th->wake_active = FALSE;
			thread_unlock(th);
			thread_wakeup(&th->wake_active);
		} else {
			thread_unlock(th);
		}
		wake_unlock(th);
	}
	um_slot_kb_release(slot);
}

static void
um_kb_half_main(void *arg)
{
	struct um_kb_pair *volatile p = arg;

	if (__builtin_setjmp(p->home) == 0) {
		um_kb_first_run(p);
	}
	um_kb_leave(p);
}

/* ---- user halves (boot-arg um_kb_user=NAME[,NAME...] or *: off unless given) ---- */
extern void *get_bsdtask_info(task_t t);
bool um_kb_user_on;
static int32_t um_kb_dbg;       /* boot-arg um_kb_dbg=N: kprintf the first N um_kb debug events (0 = off) */

#define KB_DBG(...) do { if (__improbable(um_kb_dbg > 0) && os_atomic_dec_orig(&um_kb_dbg, relaxed) > 0) kprintf(__VA_ARGS__); } while (0)
static const char *
um_kb_tname(thread_t th)
{
	void *bp = get_bsdtask_info(get_threadtask(th));
	return bp ? proc_best_name((struct proc *)bp) : "?";
}
static char um_kb_user_name[64];
static int64_t (*um_kb_urun)(um_uthread_t, struct um_uregs *, struct um_uevent *, uint32_t);

/* th's task's process name is in the um_kb_user list (th locked, splsched: no allocation, no lock) */
static bool
um_kb_user_match(thread_t th)
{
	if (um_kb_user_name[0] == '*') {
		return true;
	}
	void *bp = get_bsdtask_info(get_threadtask(th));
	if (bp == NULL) {
		return false;
	}
	const char *n = proc_best_name((struct proc *)bp), *l = um_kb_user_name;
	size_t nl = strnlen(n, 64);
	while (*l != 0) {
		const char *c = l;
		while (*c != 0 && *c != ',') {
			c++;
		}
		if ((size_t)(c - l) == nl && strncmp(l, n, nl) == 0) {
			return true;
		}
		l = *c ? c + 1 : c;
	}
	return false;
}

/*
 * User-half adoption (exec'd main threads, any user thread that predates the filter match): T, running on a vCPU in thread
 * context, waits on a private event with continuation um_kb_adopt_cont, and a thread_call fires 50 us later and wakes
 * it. The wakeup's thread_setrun finds T off its vCPU at that continuation and pairs it (um_kb_try_pair); its half
 * calls the continuation, which returns to user through um_user_loop on the half. If the wakeup comes before the block
 * (T still on the vCPU), T just continues there (ADOPT_MISS); the caller does not retry for that address space.
 * T also has a wait timeout: a delayed call that is late (KB_ADOPT_LATE) must not keep its slot and T for good. T then
 * takes the call back and goes on where it is, and later adoptions use the other thread-call group.
 */
#define UM_KB_ADOPT_N 16u
#define UM_KB_ADOPT_LATE_MS 1000u
static thread_call_t um_kb_adopt_tc[2][UM_KB_ADOPT_N];           /* [0] high, [1] kernel priority group */
static uint32_t um_kb_adopt_grp;
static thread_t um_kb_adopt_own[UM_KB_ADOPT_N];  /* who waits in slot i (compared only) */
static uint32_t um_kb_adopt_busy;               /* bit i: um_kb_adopt_tc[i] (and its event) in use */

static void __attribute__((noreturn))
um_kb_adopt_cont(void *param, wait_result_t wr)
{
	if (__improbable(wr == THREAD_TIMED_OUT)) {
		uint32_t i = ((uint32_t)(uintptr_t)param >> 8) & 0xff, g = ((uint32_t)(uintptr_t)param >> 16) & 1;
		/* another owner: the call ran after the timeout and the slot was given away. Cancel false: the call runs
		   now and frees the slot. Test and cancel are two steps: if the call runs in between and another thread takes
		   slot i, that thread's call is cancelled. Its own timeout repairs it, as one more late adoption */
		if (os_atomic_load(&um_kb_adopt_own[i], relaxed) == current_thread() &&
		    thread_call_cancel(um_kb_adopt_tc[g][i])) {
			os_atomic_andnot(&um_kb_adopt_busy, 1u << i, release);
		}
		os_atomic_store(&um_kb_adopt_grp, !g, relaxed);
		uint64_t l = KB_INC(KB_ADOPT_LATE);
		if ((l & (l - 1)) == 0) {
			printf("xnu-um: WARNING: %llu user-half adoption calls late by %u ms, now using thread-call group %u\n", l,
			    UM_KB_ADOPT_LATE_MS, !g);
		}
	}
	boolean_t ie = ml_set_interrupts_enabled(FALSE);
	bool got = um_kb_user_cur() >= 0;
	KB_INC(got ? KB_ADOPTED : KB_ADOPT_MISS);
	if (__improbable(um_kb_ip_create != NULL) && current_thread()->reserved_stack != 0) {   /* um_kb_user_adopt */
		stack_free_reserved(current_thread());
		current_thread()->reserved_stack = 0;
	}
	KB_DBG("um_kb dbg: adopt cont tid %llu %s pair %d\n", thread_tid(current_thread()), um_kb_tname(current_thread()), um_kb_user_cur());
	(void)ml_set_interrupts_enabled(ie);
	if (!got) {
		/* the thread runs on vCPUs (ring path): say so at 1, 2, 4, 8 ... misses (thread context, interrupts on) */
		uint64_t m = um_kb_st[KB_ADOPT_MISS];
		if ((m & (m - 1)) == 0) {
			printf("xnu-um: user-half adoption miss %llu (no free pair %llu, pairs %u, live %u, host gave no thread %llu, "
			    "no kernel stack %llu, interrupt %llu, no timer slot %llu)\n", m, um_kb_st[KB_FULL], um_kb_cap,
			    um_kb_live, um_kb_st[KB_CFAIL], um_kb_st[KB_NOSTACK], um_kb_st[KB_INTR], um_kb_st[KB_ADOPT_NOTC]);
		}
	}
	thread_exception_return();
}

static void
um_kb_adopt_fire(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t i = (uint32_t)(uintptr_t)p0;
	thread_wakeup_one((event_t)&um_kb_adopt_tc[0][i]);
	os_atomic_andnot(&um_kb_adopt_busy, 1u << i, release);
}

bool
um_kb_user_all(void)
{
	return um_kb_user_on && um_kb_user_name[0] == '*';
}

/* th's program is a guest process: th can run on a half only, also as a realtime thread */
static bool
um_kb_ip_only(thread_t th)
{
	return __improbable(um_kb_ip_create != NULL) && um_pmap_ip(vm_map_pmap(th->map)) != 0;
}

/* th (current, in user-return with interrupts masked) should move to a half: named task, unbound, not realtime */
bool
um_kb_user_want(thread_t th)
{
	return um_kb_user_on && get_threadtask(th) != kernel_task && th->bound_processor == PROCESSOR_NULL &&
	       (th->sched_mode != TH_MODE_REALTIME || um_kb_ip_only(th)) && um_kb_user_match(th);
}

/* interrupts enabled, preemption 0, thread context on a vCPU. Does not return when the block happens. */
void
um_kb_user_adopt(uint32_t shift)
{
	uint32_t i, b;

	for (i = 0; i < UM_KB_ADOPT_N; i++) {
		b = os_atomic_load(&um_kb_adopt_busy, relaxed);
		if (!(b & (1u << i)) && os_atomic_cmpxchg(&um_kb_adopt_busy, b, b | (1u << i), acquire)) {
			break;
		}
	}
	if (i == UM_KB_ADOPT_N) {
		KB_INC(KB_ADOPT_NOTC);
		if (um_kb_ip_create != NULL) {          /* the caller tries again: not in a tight loop */
			assert_wait_timeout((event_t)&um_kb_adopt_busy, THREAD_UNINT, 1, NSEC_PER_MSEC);
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
		return;
	}
	uint32_t g = os_atomic_load(&um_kb_adopt_grp, relaxed);
	if (um_kb_adopt_tc[g][i] == NULL) {
		um_kb_adopt_tc[g][i] = thread_call_allocate_with_priority(um_kb_adopt_fire, (thread_call_param_t)(uintptr_t)i,
		    g ? THREAD_CALL_PRIORITY_KERNEL : THREAD_CALL_PRIORITY_HIGH);
	}
	KB_INC(KB_ADOPT_TRY);
	KB_DBG("um_kb dbg: adopt try tid %llu %s tc %u\n", thread_tid(current_thread()), um_kb_tname(current_thread()), i);
	/* a thread of an in-process program can run nowhere else: make room for it. Without memory or a host thread it tries
	   again every 20 ms: others leave, and it uses next to no CPU meanwhile */
	bool room = um_kb_freel != NULL || um_kb_grow();
	uint64_t dl, late, hold, nh = um_kb_nohost_abs;
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &hold);
	clock_interval_to_deadline(!room || (nh != 0 && mach_absolute_time() - nh < hold) ? 20000 : 50, NSEC_PER_USEC, &dl);
	if (um_kb_ip_create != NULL && current_thread()->reserved_stack == 0) {
		current_thread()->reserved_stack = current_thread()->kernel_stack;      /* the wakeup finds a stack for sure */
	}
	nanoseconds_to_absolutetime(UM_KB_ADOPT_LATE_MS * NSEC_PER_MSEC, &late);
	assert_wait_deadline((event_t)&um_kb_adopt_tc[0][i], THREAD_UNINT, dl + late);
	os_atomic_store(&um_kb_adopt_own[i], current_thread(), relaxed);
	thread_call_enter1_delayed(um_kb_adopt_tc[g][i], NULL, dl);
	/* try_pair reads the low byte */
	thread_block_parameter((thread_continue_t)um_kb_adopt_cont,
	    (void *)(uintptr_t)(MIN(shift, 255u) | i << 8 | g << 16));
	/* NOTREACHED */
}

/* um_trap.c: an adoption of a thread that left its half before (um_kb_idle) */
void
um_kb_note_repair(void)
{
	KB_INC(KB_REPAIR);
}

int64_t (*um_kb_ip_create)(uint64_t *);
int64_t (*um_ip_unmap_lazy)(void *va, uint64_t size);
void (*um_ip_map_wait)(uint64_t va, uint64_t size);

/* interrupts masked, T current on its half idx: true = T was moved to a vCPU (it now runs there) */
bool
um_kb_ip_leave(int idx)
{
	struct um_kb_pair *p = um_kb_at((uint32_t)idx);

	if (p->ip_as == um_pmap_ip(vm_map_pmap(p->th->map))) {
		return false;
	}
	/* um_kb_unpair is for bound threads only (it reads bound_processor) */
	if (p->th->bound_processor != PROCESSOR_NULL) {
		um_kb_unpair(p);
	} else if (!um_kb_user_to_ring()) {
		panic("xnu-um: inproc: thread %p cannot leave the process of its old address space", p->th);
	}
	return true;
}

/* the current thread's pair index if it is a paired user thread on its half, else -1 (interrupts masked) */
int
um_kb_user_cur(void)
{
	struct um_kb_pair *p = um_kb_self();
	return (p != NULL && p->user) ? (int)p->idx : -1;
}

/* um_kb_keep, before a user run: keep the slot for it? */
static bool
um_kb_keep_want(struct um_kb_pair *p)
{
	if (p->run_avg_ns >= (uint64_t)um_kb_keep_us * 1000 || p->kstreak >= UM_KB_KEEP_STREAK_MAX ||
	    (p->kstreak != 0 && p->last_end_ns - p->kstreak_t0 >= UM_KB_KEEP_STREAK_NS)) {
		p->k_skip++;
		return false;
	}
	return true;
}

static void
um_kb_keep_slot(struct um_kb_pair *p, bool light)
{
	thread_t th = p->th;

	if (light) {
		/* the kernel time [k_last, k_at] stays with the pair until the shift, the settle or the next slot_off */
		um_recount_light_keep(&p->k_last, &p->k_at);
		p->k_spri = th->sched_pri;
		p->k_smode = (uint32_t)th->sched_mode;
		p->k_bound = th->bound_processor;
	} else {
		um_recount_slot_off(th);
	}
	um_slot_kb_keep(p->slot, !light);       /* the link pair <-> slot and cpu_data stay */
}

/* after the user run: the slot back, or another one */
static void
um_kb_keep_back(struct um_kb_pair *p, bool light, uint64_t t0, uint64_t user_ns)
{
	const uint32_t slot = p->slot;
	thread_t th = p->th;

	if (!um_slot_kb_reclaim(slot, !light)) {
		/* taken: cpu_data and the link of that slot are the taker's */
		p->k_lost++;
		p->slot = UM_SLOT_NONE;
		um_kb_bind(p);
		if (light) {
			um_recount_light_settle(th, &p->k_last, &p->k_at);
		}
	} else if (!light) {
		p->k_hit++;
		um_kb_bind_slot(p, slot);
	} else {
		p->k_hit++;
		um_recount_light_shift(&p->k_at);       /* the user run is not T's kernel time */
		/* th->ast after in_user = 0 and a fence (um_kb_user_kick); a change of its scheduling needs the bind's ast_context */
		if (__probable(um_kb_slot_pair[slot] == p && (os_atomic_load(&th->ast, seq_cst) & AST_PER_THREAD) == 0 &&
		    (cpu_datap((int)slot)->cpu_pending_ast & AST_PER_THREAD) == 0 && th->sched_pri == p->k_spri &&
		    (uint32_t)th->sched_mode == p->k_smode && th->bound_processor == p->k_bound && th->state == TH_RUN)) {
			p->k_light++;
			if (user_ns > UM_KB_LIGHT_FLUSH_NS || p->kstreak + 1 >= UM_KB_KEEP_STREAK_MAX) {
				um_recount_slot_off(th);
				um_recount_slot_on();
			}
		} else {
			p->k_lfall++;
			um_recount_slot_off(th);        /* charge before the bind takes a new snapshot */
			um_kb_bind_slot(p, slot);
		}
	}
	if (p->kstreak++ == 0) {
		p->kstreak_t0 = t0;
	}
}

/*
 * return_to_user on the half, interrupts masked, the user state in regs: give the slot
 * back, run T's user code on its stub (no vCPU, no spin), claim a slot again. Returns 1 without running when a
 * per-thread AST arrived after the caller's check (the caller re-checks), else the run's result (0 or -errno).
 * *user_ns = the wall time of the host call (T's user time: no XNU processor ran meanwhile).
 */
int64_t
um_kb_user_run(int idx, uint64_t ut, struct um_uregs *regs, struct um_uevent *ev, uint64_t *user_ns)
{
	struct um_kb_pair *p = um_kb_at((uint32_t)idx);
	thread_t th = p->th;

	p->ut = ut;
	um_kb_rr_ack(th);           /* the AST that came with it is set: the check below makes the caller take it */
	os_atomic_store(&p->in_user, 1, seq_cst);
	/* Dekker with um_kb_user_kick: the poster sets th->ast, fences, then reads in_user */
	if (__improbable((os_atomic_load(&th->ast, seq_cst) & AST_PER_THREAD) != 0)) {
		os_atomic_store(&p->in_user, 0, relaxed);
		KB_INC(KB_UABORT);
		return 1;
	}
	const bool keep = __improbable(um_kb_keep_on) && um_kb_keep_want(p), light = keep && um_kb_light_on;
	if (light) {
		p->k_uruns++;
	} else {
		KB_INC(KB_URUNS);
	}
	/* %gs = 0: only host calls until the bind */
	if (keep) {
		um_kb_keep_slot(p, light);
	} else {
		um_kb_unbind(p);
	}
	uint64_t t0 = um_ops->now_ns();
	int64_t r = um_kb_urun != NULL ? um_kb_urun((um_uthread_t)ut, regs, ev, 0) :
	    um_ops->uthread_run((um_uthread_t)ut, regs, ev);
	*user_ns = um_ops->now_ns() - t0;
	os_atomic_store(&p->in_user, 0, release);
	if (keep) {
		os_atomic_thread_fence(seq_cst);        /* in_user before th->ast: a light bind does not take the thread's lock */
		um_kb_keep_back(p, light, t0, *user_ns);
	} else {
		p->kstreak = 0;
		um_kb_bind(p);
	}
	if (__improbable(um_kb_keep_on)) {
		p->last_end_ns = t0 + *user_ns;
		p->run_avg_ns = (uint64_t)((int64_t)p->run_avg_ns + ((int64_t)*user_ns - (int64_t)p->run_avg_ns) / 8);
	}
	um_kb_rr_ack(th);           /* asked (and kicked) during the run */
	if (__improbable(r < 0)) {
		KB_INC(KB_UERR);
	}
	if (__improbable(r != 0 || ev->kind == 0)) {
		KB_DBG("um_kb dbg: urun tid %llu %s r %lld ev %u\n", thread_tid(th), um_kb_tname(th), (long long)r, (unsigned)ev->kind);
	}
	return r;
}

/* um_w_thread_act.c: a per-thread AST was just set on t (t locked at splsched, t != current_thread()). If t's user code
   runs on its half's host call, kick its stub (sticky: a kick before the stub resumes makes the run return at once). */
void
um_kb_user_kick(thread_t t)
{
	os_atomic_thread_fence(seq_cst);
	struct um_kb_pair *p = um_kb_lookup(t);
	if (p != NULL && p->user && os_atomic_load(&p->in_user, seq_cst) != 0) {
		KB_INC(KB_UKICKS);
		um_ops->uthread_kick((um_uthread_t)p->ut);
	}
}

bool
um_kb_in_program(thread_t t)
{
	struct um_kb_pair *p = um_kb_on ? um_kb_lookup(t) : NULL;
	return p != NULL && os_atomic_load(&p->in_user, relaxed) != 0;
}

/* um_w_thread_act.c (act_set_ast_reset_pcs): t (locked, splsched, not current) is paired and runnable, so it runs
   or is about to run on its half (a slot or its stub) */
bool um_kb_running_locked(thread_t t);
bool
um_kb_running_locked(thread_t t)
{
	return (t->state & TH_RUN) != 0 && um_kb_lookup(t) != NULL;
}

#if DEVELOPMENT || DEBUG
/* sysctl kern.sched_thread_bind_cpu: stock checks MAX_CPUS and a NULL processor only; a slot's processor exists but
   is never started, so a thread bound there would never run. Off (no slot processors): stock. */
kern_return_t sysctl_thread_bind_cpuid(int32_t cpuid);
kern_return_t
sysctl_thread_bind_cpuid(int32_t cpuid)
{
	if (cpuid >= 0 && cpuid < MAX_CPUS && (uint32_t)cpuid >= um_ncpus && processor_array[cpuid] != PROCESSOR_NULL) {
		return KERN_INVALID_VALUE;
	}
	return um_sysctl_thread_bind_cpuid_stock(cpuid);
}
#endif

extern void um_slot_lq_init(void);   /* x86_64/um_slot.c */

/* thread_setrun hook body for a thread that is not paired yet (th locked, splsched) */
static bool
um_kb_try_pair(thread_t th)
{
	/* which kernel threads (um_kb mask bits): all are parked at a continuation, so H can start them with
	   call_continuation on their own stack; IOWorkLoops with kPreciousStack block without one and stay on vCPUs */
	int kind;
	if ((um_kb_mask & UM_KB_THREAD_CALL) && th->continuation == um_kb_tc_fn) {
		kind = KB_P_TC;
	} else if (um_kb_user_on && th->continuation == (thread_continue_t)thread_bootstrap_return &&
	    get_threadtask(th) != kernel_task && um_kb_user_match(th) &&
	    (__probable(um_kb_ip_create == NULL) || um_kb_ip_only(th))) {
		kind = KB_P_USER;       /* user half: a new user thread of a task um_kb_user names, before its first run */
	} else if (um_kb_user_on && th->continuation == (thread_continue_t)um_kb_adopt_cont &&
	    get_threadtask(th) != kernel_task) {
		kind = KB_P_USER;       /* user half: adoption (um_kb_user_adopt) */
	} else if ((um_kb_mask & UM_KB_MPSC) && th->continuation == um_kb_mpsc_fn) {
		kind = KB_P_MPSC;
	} else if ((um_kb_mask & UM_KB_IOWL) && th->continuation != NULL &&
	    (thread_get_tag_internal(th) & THREAD_TAG_IOWORKLOOP)) {
		kind = KB_P_IOWL;
	} else {
		return false;
	}
	if (th->bound_processor != PROCESSOR_NULL ||
	    (th->sched_mode == TH_MODE_REALTIME && !(kind == KB_P_USER && um_kb_ip_only(th))) ||
	    (kind != KB_P_USER && get_threadtask(th) != kernel_task)) {
		return false;
	}
	if (ml_at_interrupt_context()) {
		KB_INC(KB_INTR);
		if (kind == KB_P_USER) {
			KB_DBG("um_kb dbg: pair user refused (KB_INTR) tid %llu %s\n", thread_tid(th), um_kb_tname(th));
		}        /* no host thread creation from an interrupt handler; paired at a later wakeup */
		return false;
	}
	if (th->kernel_stack == 0 && !stack_alloc_try(th)) {
		KB_INC(KB_NOSTACK);
		if (kind == KB_P_USER) {
			KB_DBG("um_kb dbg: pair user refused (KB_NOSTACK) tid %llu %s\n", thread_tid(th), um_kb_tname(th));
		}
		return false;
	}
	uint32_t shift = th->continuation == (thread_continue_t)um_kb_adopt_cont ? (uint32_t)(uintptr_t)th->parameter & 0xff : 0;
	struct um_kb_pair *p = um_kb_pair_new(th, kind == KB_P_USER);
	if (p == NULL) {
		return false;
	}
	p->idle_lim = (kind == KB_P_USER && um_kb_idle != 0) ? um_kb_idle << (shift < 5 ? shift : 5) : 0;
	p->t_create = mach_absolute_time();
	th->chosen_processor = master_processor;
	if (kind == KB_P_USER && um_kb_ip_only(th)) {
		p->ip_as = um_pmap_ip(vm_map_pmap(th->map));
		p->idle_lim = 0;        /* its user code runs only in that process */
	}
	if ((p->ip_as != 0 ? um_kb_ops->kb_thread_create_as(um_kb_half_main, p, (um_as_t)p->ip_as) :
	    um_kb_ops->kb_thread_create(um_kb_half_main, p)) != 0) {
		um_kb_pair_free(p);
		um_kb_nohost_abs = mach_absolute_time();
		KB_INC(KB_CFAIL);
		return false;
	}
	KB_INC(KB_PAIRS);
	KB_INC(kind);
	if (kind == KB_P_USER) {
		KB_DBG("um_kb dbg: pair user tid %llu %s via %s\n", thread_tid(th), um_kb_tname(th),
		    th->continuation == (thread_continue_t)um_kb_adopt_cont ? "adopt" : "bootstrap");
	}
	return true;
}

void
um_kb_thread_setrun(thread_t thread, sched_options_t options)
{
	if (__improbable(um_kb_on)) {
		struct um_kb_pair *p = um_kb_lookup(thread);
		if (p != NULL) {
			um_kb_update_priority(thread);
			thread->chosen_processor = thread->last_processor;
			os_atomic_store(&p->wake_abs, mach_absolute_time(), relaxed);
			os_atomic_inc(&p->word, seq_cst);
			KB_INC(KB_WAKES);
			if (os_atomic_load(&p->parked, seq_cst)) {
				KB_INC(KB_FWAKES);
				um_kb_ops->kb_futex_wake(&p->word, 1);
			}
			return;
		}
		if (um_kb_try_pair(thread)) {
			um_kb_update_priority(thread);  /* its host thread waits for the thread lock (um_kb_bind_slot) */
			return;
		}
	}
	um_thread_setrun_stock(thread, options);
}

wait_result_t
um_kb_thread_block_reason(thread_continue_t continuation, void *parameter, ast_t reason)
{
	if (__improbable(um_kb_on)) {
		struct um_kb_pair *p = um_kb_self();
		if (p != NULL) {
			return um_kb_block(p, continuation, parameter, reason);
		}
	}
	return um_thread_block_reason_stock(continuation, parameter, reason);
}

int
um_kb_thread_run(thread_t self, thread_continue_t continuation, void *parameter, thread_t new_thread)
{
	if (__improbable(um_kb_on)) {
		struct um_kb_pair *p = um_kb_self();
		if (p != NULL && p->th == self) {
			/* no direct switch on a half: new_thread (runnable, not queued) goes to the scheduler, T blocks */
			KB_INC(KB_HANDOFF);
			thread_lock(new_thread);
			um_kb_thread_setrun(new_thread, SCHED_PREEMPT | SCHED_TAILQ);
			thread_unlock(new_thread);
			return (int)um_kb_block(p, continuation, parameter, AST_HANDOFF);
		}
	}
	return um_thread_run_stock(self, continuation, parameter, new_thread);
}

boolean_t
um_kb_thread_allowed_for_handoff(thread_t thread)
{
	if (__improbable(um_kb_on) && (um_kb_self() != NULL || um_kb_lookup(thread) != NULL)) {
		return FALSE;
	}
	return um_thread_allowed_for_handoff_stock(thread);
}

static TUNABLE(bool, um_ip_lazy, "um_ip_lazy", true);           /* 0: every kernel unmap at once, in all processes */
static TUNABLE(bool, um_ip_prewait, "um_ip_prewait", true);     /* 0: the wait stays under the pmap lock */

/* The heap file asks this long before um_ip_enable does, so nothing here may depend on what is set up in between */
const char *
um_ip_refusal(void)
{
	const struct um_slot_ops_b1 *ops = um_slot_ops;
	uint32_t want = 0, pvlock = 0;
	char user[4] = "";

	(void)PE_parse_boot_argn("um_inproc", &want, sizeof(want));
	(void)PE_parse_boot_argn("um_pvlock", &pvlock, sizeof(pvlock));
	(void)PE_parse_boot_arg_str("um_kb_user", user, sizeof(user));
	return want == 0 ? "it needs um_inproc=1" :
	       um_shape_b < UM_SHAPE_B1 || ops == NULL ? "it needs um_shape_b=2 and a host with XNU_UM_SHAPE_B=1" :
	       user[0] == '\0' ? "it needs um_kb_user" :
	       pvlock != 0 ? "not together with um_pvlock=1 (lost lock wakes)" :
	       !UM_SLOT_OPS_HAS(ops, kb_thread_create) || !UM_SLOT_OPS_HAS(ops, kb_futex_wait) || !UM_SLOT_OPS_HAS(ops, kb_futex_wake) ||
	       !UM_SLOT_OPS_HAS(ops, ip_as_create) || !UM_SLOT_OPS_HAS(ops, kb_thread_create_as) ? "the host has no XNU_UM_INPROC=1" : NULL;
}

#if defined(__x86_64__)
extern void um_fmap_enable(void);       /* um_dax.c */
#endif
/* boot-arg um_inproc=1: the in-process mode, if the host has it (XNU_UM_INPROC=1). Before any program runs. A refusal is
   printed by um_slot_cpus_registered, which runs in every boot */
static void
um_ip_enable(uint32_t *mask, const struct um_slot_ops_b1 *ops)
{
	if (um_ip_refusal() != NULL) {
		return;
	}
#if defined(__x86_64__)
	/* a kernel thread woken by a guest process would get its host thread there: pthread_create crashes in any process but the
	   first. Goes when the host makes such threads in the first process on x86_64 too */
	if (*mask != 0) {
		printf("xnu-um: um_kb=0x%x refused: not together with um_inproc=1; kernel threads stay on vCPUs\n", *mask);
		*mask = 0;
	}
#endif
	(void)PE_parse_boot_argn("um_kb_high", &um_kb_high, sizeof(um_kb_high));
	(void)PE_parse_boot_argn("um_kb_max", &um_kb_max, sizeof(um_kb_max));
	if (um_ip_lazy && UM_SLOT_OPS_HAS(ops, ip_kmem_unmap_lazy)) {
		um_ip_unmap_lazy = ops->ip_kmem_unmap_lazy;
	}
	if (um_ip_prewait && UM_SLOT_OPS_HAS(ops, ip_kmem_map_wait)) {
		um_ip_map_wait = ops->ip_kmem_map_wait;
	}
	um_kb_ip_create = ops->ip_as_create;
	um_pmap_ip_waits(ops);
	um_ip_on = 1;
	printf("xnu-um: inproc on: tasks %s run with this kernel mapped (WEAK isolation, development only)\n", um_kb_user_name);
	/* parts that build on this mode are switched on here, one line each: um_<part>_enable(ops) */
#if defined(__x86_64__)
	um_hosted_enable(ops);
	um_shm_enable(ops);             /* after um_hosted_enable: its low-memory rule bounds this memory, too */
	um_hand_enable(ops);
	um_ip_reuse_enable(ops);
	um_fs_enable(ops);              /* after um_hosted_enable: its private kind builds on that */
	um_fmap_enable();
#endif
}

void
um_kb_enable(uint32_t mask, const struct um_slot_ops_b1 *ops)
{
	for (uint32_t i = um_ncpus; i < um_nslots; i++) {
		if (cpu_datap((int)i) == NULL || cpu_datap((int)i)->cpu_processor == PROCESSOR_NULL) {
			printf("xnu-um: shape B: slot %u has no processor; kernel halves off\n", i);
			return;
		}
	}
	simple_lock_init(&um_kb_lock, 0);
	um_slot_lq_init();
	um_kb_hoff = um_ops->now_ns() - mach_absolute_time();
	um_kb_ops = ops;
	if (!PE_parse_boot_argn("um_kb_dbg", &um_kb_dbg, sizeof(um_kb_dbg))) {
		um_kb_dbg = 0;
	}
	if (!PE_parse_boot_argn("um_kb_idle", &um_kb_idle, sizeof(um_kb_idle)) || um_kb_idle > 3600) {
		um_kb_idle = 0;
	}
	if (PE_parse_boot_arg_str("um_kb_user", um_kb_user_name, sizeof(um_kb_user_name)) && um_kb_user_name[0] != 0) {
		um_kb_urun = UM_SLOT_OPS_HAS(ops, uthread_run_b) ? ops->uthread_run_b : NULL;
		um_kb_user_on = true;
		printf("xnu-um: shape B B2 user halves on (um_kb_user=%s): new threads of those tasks run on host threads%s\n",
		    um_kb_user_name, um_kb_urun ? "" : " (host has no uthread_run_b: the vCPU spin applies)");
	}
	uint32_t keep = 0, light = 0;
	(void)PE_parse_boot_argn("um_kb_keep", &keep, sizeof(keep));
	(void)PE_parse_boot_argn("um_kb_keep_us", &um_kb_keep_us, sizeof(um_kb_keep_us));
	(void)PE_parse_boot_argn("um_kb_light", &light, sizeof(light));
	if (keep != 0 || light != 0) {
		um_kb_keep_on = keep != 0 && UM_SLOT_OPS_HAS(ops, slot_reclaim) && UM_SLOT_OPS_HAS(ops, slot_keep);
		um_kb_light_on = light != 0 && um_kb_keep_on;
		printf("xnu-um: a slot is kept over user runs below %u us: %s; light bind %s\n", um_kb_keep_us,
		    um_kb_keep_on ? "on" : keep != 0 ? "off, the host cannot do it" : "off",
		    um_kb_light_on ? "on" : light != 0 ? "off, it needs um_kb_keep=1" : "off");
	}
	um_ip_enable(&mask, ops);
	um_kb_host_enable();
	um_kb_mask = mask;
	(void)um_kb_grow();             /* 64 pairs to begin with */
	(void)um_kb_grow();
	os_atomic_store(&um_kb_on, true, release);
	printf("xnu-um: shape B kernel halves on (um_kb=0x%x): thread_call workers move to host threads at their "
	    "next wakeup\n", mask);
}

/* appends " b:count..." of um_kb_wlat after what buf already holds */
static int
um_kb_hist(char *buf, int len)
{
	int n0 = (int)strnlen(buf, (size_t)len), n = n0;

	for (uint32_t b = 0; b < 28 && n < len; b++) {
		if (um_kb_wlat[b] != 0) {
			n += snprintf(buf + n, len - n, " %u:%llu", b, um_kb_wlat[b]);
		}
	}
	if (n < len) {
		n += snprintf(buf + n, len - n, " ");
	}
	return n - n0;
}

int
um_kb_snapshot(char *buf, int len)
{
	if (!um_kb_on) {
		return snprintf(buf, len, "kb off ");
	}
	uint32_t pn, pb = um_slot_parked_bad(&pn);
	int n = snprintf(buf, len, "parked %u bad %u kb mask 0x%x live %u pairs %llu runs %llu parks %llu wakes %llu fwakes %llu stay %llu "
	    "yields %llu unpairs %llu terms %llu cfail %llu nostack %llu full %llu intr %llu handoff %llu expired %llu "
	    "expwork %llu LATE %llu smrstall %llu kinds %llu/%llu/%llu user %llu uruns %llu uabort %llu ukicks %llu "
	    "uerr %llu adopt %llu/%llu/%llu/%llu idle %llu/%llu/%llu repair %llu alate %llu cap %u growfail %llu "
	    "hostcalls %llu clat_us %llu/%llu wlat",
	    pn, pb, um_kb_mask, um_kb_live, um_kb_st[KB_PAIRS], um_kb_st[KB_RUNS], um_kb_st[KB_PARKS], um_kb_st[KB_WAKES],
	    um_kb_st[KB_FWAKES], um_kb_st[KB_STAY], um_kb_st[KB_YIELDS], um_kb_st[KB_UNPAIRS], um_kb_st[KB_TERMS],
	    um_kb_st[KB_CFAIL], um_kb_st[KB_NOSTACK], um_kb_st[KB_FULL], um_kb_st[KB_INTR], um_kb_st[KB_HANDOFF],
	    um_kb_st[KB_EXPIRED], um_kb_st[KB_EXPWORK], um_kb_st[KB_LATE], um_kb_st[KB_SMRSTALL], um_kb_st[KB_P_TC],
	    um_kb_st[KB_P_IOWL], um_kb_st[KB_P_MPSC], um_kb_st[KB_P_USER], um_kb_st[KB_URUNS], um_kb_st[KB_UABORT],
	    um_kb_st[KB_UKICKS], um_kb_st[KB_UERR], um_kb_st[KB_ADOPT_TRY], um_kb_st[KB_ADOPTED], um_kb_st[KB_ADOPT_MISS],
	    um_kb_st[KB_ADOPT_NOTC], um_kb_st[KB_IDLE], um_kb_st[KB_IDLE_KEEP], um_kb_st[KB_IDLE_RACE],
	    um_kb_st[KB_REPAIR], um_kb_st[KB_ADOPT_LATE], um_kb_cap, um_kb_grow_fail, um_kb_st[KB_HOSTC],
	    um_kb_clat_n ? um_kb_clat_sum / um_kb_clat_n / 1000 : 0, um_kb_clat_max / 1000);
	if (n > 0 && n < len) {
		n += um_kb_hist(buf, len);
	}
	if (um_kb_keep_on && n > 0 && n < len) {
		uint64_t k[6] = { 0 };
		for (uint32_t i = 0; i < um_kb_cap; i++) {
			const struct um_kb_pair *p = um_kb_at(i);
			k[0] += p->k_hit;
			k[1] += p->k_lost;
			k[2] += p->k_skip;
			k[3] += p->k_light;
			k[4] += p->k_lfall;
			k[5] += p->k_uruns;
		}
		n += snprintf(buf + n, len - n, "keep hit %llu lost %llu skip %llu light %llu fall %llu luruns %llu ", k[0], k[1], k[2],
		    k[3], k[4], k[5]);
	}
	return n;
}
