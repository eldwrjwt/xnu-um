/*
 * xnu-um wrapper TU (part of the um_shape_b prototype): unmodified
 * osfmk/kern/smr.c plus what SMR needs once kernel code runs on a slot (a borrowed XNU CPU in [um_ncpus, um_nslots)
 * whose processor is never started):
 *   - smr_call on a slot. A slot's SMR worker stays detached (smr_cpu_init leaves detach_reason OFFLINE and nothing
 *     brings a never-started processor up), so the worker drains that slot's per-CPU queues from whatever vCPU it runs
 *     on, under the worker lock. Stock smr_call pushes with preemption disabled only (it relies on the worker being
 *     bound to that CPU) and asserts the worker is attached or IGNORED (__smr_cpu_lazy_up). On a slot the push, the
 *     advance and the dispatch are done under the worker lock instead (um_smr_call_slot), and the worker is woken when
 *     its queue was empty. kauth_cred_unref, proc / pgrp / coalition free and audit sessions call smr_call, so a
 *     callout on a half can reach it.
 *   - __smr_cpu_lazy_up_if_needed is a no-op for a slot's worker (smr_call / smr_barrier on a slot): it stays detached.
 *   - debug kernels (MACH_ASSERT): an SMR section entered on a slot that the scans do not cover (cpu >=
 *     zpercpu_count()) or that the caller does not own (um_slot_owned) panics.
 *   - um_smr_slot_release_check(): what a slot release must leave behind for SMR (no sleepable section on the slot's
 *     queue: the block hook moved it to the stall queue, as thread_dispatch does) and the "ack" of a section waiter
 *     (smr_ack_ipi: the maintenance IPI that __smr_wait_for_oncore sends to a slot is dropped).
 *   - a slot's worker never sleeps without a deadline while a barrier job is queued. Stock can (the waker finds the
 *     worker still draining, the worker takes its deadline before it finds the job) and relies on the next smr_cpu_tick /
 *     smr_cpu_leave of a running CPU, which a slot does not have: the job was never called and smr_barrier hung.
 *   - the dropped maintenance IPI also gave an order between "waiter posted" and "section left": a full fence stands in
 *     on the waiter's side (um_smr_maintenance_ipi) and at the slot release.
 *   - the targeted test (boot-arg um_kb_smrt=SECONDS, default 0, needs um_kb): SMR readers in thread_call callouts
 *     (kernel halves) against a vCPU writer that swaps, waits (smr_synchronize) and poisons, and against smr_call
 *     from the halves themselves; sleepable readers block inside their section (so they park and may resume on
 *     another slot). Must report bad 0 and calls == cbs after the final smr_barrier.
 * Off (no slots: every cpu_number() < um_ncpus): smr_call, the lazy-up, the worker's wait and the maintenance IPI are the
 * stock functions plus compares;
 * __smr_enter is stock plus one compare on debug kernels only.
 * Replaces smr.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <kern/smr.h>
#include "um_kb.h"

struct smr_worker;
struct smr_pcpu;
#define UM_KB_PROBE_smr_t   ~, 1,
#define UM_KB_PROBE_struct  ~, 1,
/* calls (first argument an expression) -> hooks; the definitions (first parameter type smr_t / struct) -> stock */
#define __smr_enter(a, b, c)            UM_KB_PICK(um_smr_enter_, UM_KB_PROBE_ ## a)(a, b, c)
#define um_smr_enter_1                  um_smr_enter_stock
#define um_smr_enter_0                  um_smr_enter_hook
#define __smr_cpu_lazy_up_if_needed(a)  UM_KB_PICK(um_smr_lazy_, UM_KB_PROBE_ ## a)(a)
#define um_smr_lazy_1                   um_smr_lazy_up_stock
#define um_smr_lazy_0                   um_smr_lazy_up_hook
static inline smr_seq_t um_smr_enter_hook(smr_t smr, struct smr_pcpu *pcpu, smr_seq_t sleepable);
static void             um_smr_lazy_up_hook(struct smr_worker *smrw);
/* smr.c never calls smr_call: rename the definition, the external smr_call below dispatches */
#define smr_call                        um_smr_call_stock
void um_smr_call_stock(smr_t smr, smr_node_t node, vm_size_t size, smr_cb_t cb);
/* smr_barrier: the definition (parameter type smr_t) -> stock; the call in smr_domain_free -> the external one */
#define smr_barrier(a)                  UM_KB_PICK(um_smr_barrier_, UM_KB_PROBE_ ## a)(a)
#define um_smr_barrier_1                um_smr_barrier_stock
#define um_smr_barrier_0                um_smr_barrier_ext
void um_smr_barrier_stock(smr_t smr);
static void um_smr_barrier_ext(smr_t smr);
#include <kern/waitq.h>
#include <kern/machine.h>
#include <kern/mpsc_queue.h>
static wait_result_t um_smr_worker_assert_wait(waitq_t wq, event64_t event, wait_interrupt_t intr,
    wait_timeout_urgency_t urgency, uint64_t deadline, uint64_t leeway, thread_t thread);
static void um_smr_maintenance_ipi(int cpu);
/* one call each in smr.c: __smr_worker_continue, __smr_wait_for_oncore */
#define waitq_assert_wait64_locked      um_smr_worker_assert_wait
#define cause_maintenance_ipi           um_smr_maintenance_ipi
#include <kern/smr.c>
#undef waitq_assert_wait64_locked
#undef cause_maintenance_ipi
#undef smr_call
#undef smr_barrier
#undef __smr_enter
#undef __smr_cpu_lazy_up_if_needed

#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <i386/cpu_data.h>
#include "um_private.h"

/* x86_64/um_slot.c: the slot is claimed (busy) and the calling thread is its active thread */
extern bool um_slot_owned(uint32_t cpu);

static inline bool
um_smr_on_slot(void)
{
	return (uint32_t)cpu_number() >= um_ncpus;
}

__attribute__((noinline))
static void
um_smr_enter_slot_check(uint32_t cpu, smr_t smr)
{
	if (cpu >= zpercpu_count() || !um_slot_owned(cpu)) {
		panic("xnu-um: SMR section (%s) entered on untracked slot %u (zpercpu_count %u, owned %d)",
		    smr->smr_name, cpu, zpercpu_count(), cpu < zpercpu_count() ? um_slot_owned(cpu) : 0);
	}
}

static inline smr_seq_t
um_smr_enter_hook(smr_t smr, smr_pcpu_t pcpu, smr_seq_t sleepable)
{
#if MACH_ASSERT
	uint32_t cpu = (uint32_t)cpu_number();
	if (__improbable(cpu >= um_ncpus)) {
		um_smr_enter_slot_check(cpu, smr);
	}
#endif
	return um_smr_enter_stock(smr, pcpu, sleepable);
}

static void
um_smr_lazy_up_hook(struct smr_worker *smrw)
{
	if (__improbable(smrw->processor != PROCESSOR_NULL && (uint32_t)smrw->processor->cpu_id >= um_ncpus)) {
		return;         /* a slot's worker stays detached (um_smr_call_slot) */
	}
	um_smr_lazy_up_stock(smrw);
}

static uint64_t um_smr_slot_calls, um_smr_slot_wakes, um_smr_late_jobs;

/*
 * The worker holds its lock from before the deadline was chosen until it waits. A job appended before the lock was taken
 * is visible here; the waker of a later one is blocked on that lock and then finds the worker waiting.
 */
static wait_result_t
um_smr_worker_assert_wait(waitq_t wq, event64_t event, wait_interrupt_t intr, wait_timeout_urgency_t urgency,
    uint64_t deadline, uint64_t leeway, thread_t thread)
{
	struct smr_worker *smrw = __container_of(wq.wq_q, struct smr_worker, waitq);

	/* slots only: a stopped vCPU's worker keeps the stock wait */
	if (deadline == TIMEOUT_WAIT_FOREVER && smrw->processor != PROCESSOR_NULL &&
	    (uint32_t)smrw->processor->cpu_id >= um_ncpus && smrw->detach_reason &&
	    os_atomic_load(&smrw->barrier_queue.mpqh_tail, relaxed) != &smrw->barrier_queue.mpqh_head) {    /* not empty */
		os_atomic_inc(&um_smr_late_jobs, relaxed);
		deadline = mach_absolute_time() + cpu_checkin_min_interval;
	}
	return waitq_assert_wait64_locked(wq, event, intr, urgency, deadline, leeway, thread);
}

/* the waiter has posted itself (sect_waiter) and reads the section's sequence next; pairs with um_smr_slot_release_check */
static void
um_smr_maintenance_ipi(int cpu)
{
	if (__improbable((uint32_t)cpu >= um_ncpus)) {
		os_atomic_thread_fence(seq_cst);
		return;
	}
	cause_maintenance_ipi(cpu);
}

/* smr_call's body for a slot, serialized with the detached worker's drain (which runs under __smrw_lock) */
static void
um_smr_call_slot(smr_t smr, smr_node_t node, vm_size_t size, smr_cb_t cb)
{
	struct smr_worker *smrw;
	smr_pcpu_t pcpu;
	bool was_empty;
	spl_t s;

	assert(!ml_at_interrupt_context());
	s = splsched();
	smrw = PERCPU_GET(smr_worker);
	__smrw_lock(smrw);
	pcpu = __smr_pcpu(smr);
	assert(pcpu->c_rd_seq == SMR_SEQ_INVALID);
	if (os_add_overflow(pcpu->qcur_size, size, &pcpu->qcur_size)) {
		pcpu->qcur_size = UINT32_MAX;
	}
	__smr_call_push(pcpu, node, cb);
	was_empty = smrw->whead == NULL;
	if (__smr_call_should_advance(pcpu)) {
		if (pcpu->qage_seq == SMR_SEQ_INVALID) {
			__smr_call_advance_qcur(smr, pcpu, false);
		}
		__smr_call_dispatch(smrw, pcpu);
	}
	os_atomic_inc(&um_smr_slot_calls, relaxed);
	if (was_empty && smrw->whead != NULL) {
		os_atomic_inc(&um_smr_slot_wakes, relaxed);
		(void)__smrw_wakeup_and_unlock(smrw);   /* detached: wakes it unbound, on a vCPU */
	} else {
		__smrw_unlock(smrw);
	}
	splx(s);
}

void
smr_call(smr_t smr, smr_node_t node, vm_size_t size, smr_cb_t cb)
{
	/* a vCPU thread may migrate here, but only between vCPUs; a half changes slot only across a block */
	if (__probable(!um_smr_on_slot())) {
		return um_smr_call_stock(smr, node, size, cb);
	}
	um_smr_call_slot(smr, node, size, cb);
}

/*
 * smr_barrier with kernel halves on. Stock enqueues a job on every CPU's worker and only then asserts the wait:
 * "because we disabled interrupts, our own CPU's callback can't possibly have run". On a slot that does not hold:
 * the slot's worker is detached and runs unbound on a vCPU (um_smr_call_slot), so it (with every other worker) can
 * run the last job and do the wakeup before the assert_wait: the wakeup is lost and the caller sleeps forever
 * (THREAD_UNINT). On a slot the wait is asserted before the first enqueue; the wakeup then either finds the waiter
 * or makes thread_block return at once. ctx stays valid: the caller still blocks until the last callback's wakeup.
 * On a vCPU (checked at splsched, after smr_synchronize, which may block and move the thread) the order is stock.
 */
static uint64_t um_smr_barrier_slot_n;

static void
um_smr_barrier_b(smr_t smr)
{
	struct smr_barrier_job *jobs, *job;
	struct smr_barrier_ctx  ctx = {
		.smrb_domain  = smr,
		.smrb_waiter  = current_thread(),
		.smrb_pending = zpercpu_count(),
		.smrb_count   = zpercpu_count(),
	};
	spl_t spl;
	bool slot;

	smr_synchronize(smr);
	jobs = kalloc_type(struct smr_barrier_job, ctx.smrb_count, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	job  = jobs;
	spl  = splsched();
	slot = um_smr_on_slot();
	if (slot) {
		os_atomic_inc(&um_smr_barrier_slot_n, relaxed);
		assert_wait(__smrb_event(&ctx), THREAD_UNINT);
	}
	um_smr_lazy_up_hook(PERCPU_GET(smr_worker));
	percpu_foreach(smrw, smr_worker) {
		job->smrj_context = &ctx;
		if (mpsc_queue_append(&smrw->barrier_queue, &job->smrj_link)) {
			__smrw_lock(smrw);
			__smrw_wakeup_and_unlock(smrw);
		}
		job++;
	}
	if (!slot) {
		assert_wait(__smrb_event(&ctx), THREAD_UNINT);
		assert(ctx.smrb_pending > 0);
	}
	splx(spl);
	thread_block(THREAD_CONTINUE_NULL);
	kfree_type(struct smr_barrier_job, ctx.smrb_count, jobs);
}

static void
um_smr_barrier_ext(smr_t smr)
{
	smr_barrier(smr);
}

void
smr_barrier(smr_t smr)
{
	if (__probable(!os_atomic_load(&um_kb_on, relaxed))) {
		return um_smr_barrier_stock(smr);
	}
	um_smr_barrier_b(smr);
}

uint64_t um_smr_barrier_slot_count(void);
uint64_t
um_smr_barrier_slot_count(void)
{
	return um_smr_barrier_slot_n;
}

/* slot release (interrupts masked, still on the slot): true if a sleepable section is still queued on this CPU */
bool
um_smr_slot_release_check(void)
{
	struct smr_worker *smrw = PERCPU_GET(smr_worker);
	bool dirty = !smrq_empty(&smrw->sect_queue);

	os_atomic_thread_fence(seq_cst);        /* section left, then look for a waiter: pairs with um_smr_maintenance_ipi */
	smr_ack_ipi();          /* the maintenance IPI __smr_wait_for_oncore sent here was dropped: wake a waiter now */
	return dirty;
}

#pragma mark targeted test (boot-arg um_kb_smrt)

#define UM_SMRT_N       16384u   /* > 32 pcpus (13 slots + 3 vCPUs, 2 domains) x smr_call cnt cap 128 = 4096 pending: no starvation */
#define UM_SMRT_READERS 8u
#define UM_SMRT_LIVE    0x4c495645u
#define UM_SMRT_DEAD    0xdeadbeefu

struct um_smrt_obj {
	struct smr_node   node;
	volatile uint32_t magic;
	uint32_t          dom;
	uint64_t          payload[6];
};

SMR_DEFINE(um_smrt_smr, "um kb test");
SMR_DEFINE_SLEEPABLE(um_smrt_smrs, "um kb test (sleepable)");
static smr_t const um_smrt_dom[2] = { &um_smrt_smr, &um_smrt_smrs };
static struct um_smrt_obj *um_smrt_pool;                /* kalloc'd when the test starts */
static struct um_smrt_obj **um_smrt_ring;               /* FIFO of free (poisoned) objects: longest time poisoned */
static uint32_t um_smrt_rh, um_smrt_rt;
decl_simple_lock_data(static, um_smrt_lock);
static struct um_smrt_obj *um_smrt_cur[2];
static thread_call_t um_smrt_tc[UM_SMRT_READERS];
static uint64_t um_smrt_end;            /* mach_absolute_time; 0 = not running */
static uint32_t um_smrt_secs, um_smrt_done;
static int um_smrt_ev;

enum { ST_READS, ST_HALF, ST_BAD, ST_SREADS, ST_SBLOCK, ST_SMOVED, ST_SWAPS, ST_CALLS, ST_CBS, ST_EMPTY, ST_RUNS, ST_N };
static uint64_t um_smrt_st[ST_N];
#define SMRT_INC(i) os_atomic_inc(&um_smrt_st[i], relaxed)

static struct um_smrt_obj *
um_smrt_get(void)
{
	struct um_smrt_obj *o = NULL;
	spl_t s = splsched();

	simple_lock(&um_smrt_lock, LCK_GRP_NULL);
	if (um_smrt_rh != um_smrt_rt) {
		o = um_smrt_ring[um_smrt_rh++ % UM_SMRT_N];
	}
	simple_unlock(&um_smrt_lock);
	splx(s);
	if (o == NULL) {
		SMRT_INC(ST_EMPTY);
	}
	return o;
}

static void
um_smrt_put(struct um_smrt_obj *o)
{
	spl_t s = splsched();

	o->magic = UM_SMRT_DEAD;        /* poison: a reader still inside a section that sees this is a missed reader */
	simple_lock(&um_smrt_lock, LCK_GRP_NULL);
	um_smrt_ring[um_smrt_rt++ % UM_SMRT_N] = o;
	simple_unlock(&um_smrt_lock);
	splx(s);
}

/* publish a fresh object in domain d; returns the old one (still visible to readers that entered before) */
static struct um_smrt_obj *
um_smrt_swap(uint32_t d)
{
	struct um_smrt_obj *n = um_smrt_get();

	if (n == NULL) {
		return NULL;
	}
	n->dom = d;
	n->magic = UM_SMRT_LIVE;
	return os_atomic_xchg(&um_smrt_cur[d], n, release);
}

static void
um_smrt_cb(smr_node_t node)
{
	SMRT_INC(ST_CBS);
	um_smrt_put(__container_of(node, struct um_smrt_obj, node));
}

static inline bool
um_smrt_check(struct um_smrt_obj *o, unsigned spins)
{
	bool ok = o->magic == UM_SMRT_LIVE;

	for (unsigned i = 0; i < spins && ok; i++) {
		ok = o->magic == UM_SMRT_LIVE;
		__builtin_ia32_pause();
	}
	return ok;
}

static void
um_smrt_reader(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t id = (uint32_t)(uintptr_t)p0;
	uint64_t now = mach_absolute_time(), stop, ival;

	SMRT_INC(ST_RUNS);
	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &ival);
	stop = now + ival;
	for (uint32_t it = 0; mach_absolute_time() < stop; it++) {
		struct um_smrt_obj *o;
		bool half = um_smr_on_slot();

		smr_enter(&um_smrt_smr);
		o = os_atomic_load(&um_smrt_cur[0], dependency);
		if (!um_smrt_check(o, 200)) {
			SMRT_INC(ST_BAD);
		}
		smr_leave(&um_smrt_smr);
		SMRT_INC(ST_READS);
		if (half) {
			SMRT_INC(ST_HALF);
		}

		if ((it & 7) == (id & 7)) {
			struct smr_tracker trk;
			int cpu0;

			smr_enter_sleepable(&um_smrt_smrs, &trk);
			cpu0 = cpu_number();
			o = os_atomic_load(&um_smrt_cur[1], dependency);
			bool ok = um_smrt_check(o, 50);
			/* block inside the section: on a half this parks the host thread and gives the slot back */
			assert_wait_timeout((event_t)&um_smrt_ev, THREAD_UNINT, 200, NSEC_PER_USEC);
			(void)thread_block(THREAD_CONTINUE_NULL);
			SMRT_INC(ST_SBLOCK);
			if (cpu_number() != cpu0) {
				SMRT_INC(ST_SMOVED);
			}
			if (!ok || !um_smrt_check(o, 50)) {
				SMRT_INC(ST_BAD);
			}
			smr_leave_sleepable(&um_smrt_smrs, &trk);
			SMRT_INC(ST_SREADS);
		}

		if ((it & 15) == 0) {
			uint32_t d = (it >> 4) & 1;
			struct um_smrt_obj *old = um_smrt_swap(d);
			if (old != NULL) {
				SMRT_INC(ST_CALLS);
				smr_call(um_smrt_dom[d], &old->node, sizeof(*old), um_smrt_cb);
			}
		}
	}
	if (mach_absolute_time() < um_smrt_end) {
		nanoseconds_to_absolutetime(NSEC_PER_MSEC, &ival);
		thread_call_enter_delayed(um_smrt_tc[id], mach_absolute_time() + ival);
	}
}

/* vCPU writer: swap, wait for the readers (smr_synchronize), poison and reuse */
static void
um_smrt_writer(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t ival;

	nanoseconds_to_absolutetime((uint64_t)um_smrt_secs * NSEC_PER_SEC, &ival);
	os_atomic_store(&um_smrt_end, mach_absolute_time() + ival, release);
	for (uint32_t i = 0; i < UM_SMRT_READERS; i++) {
		um_smrt_tc[i] = thread_call_allocate_with_priority(um_smrt_reader, (thread_call_param_t)(uintptr_t)i,
		    (i & 1) ? THREAD_CALL_PRIORITY_KERNEL : THREAD_CALL_PRIORITY_HIGH);
		thread_call_enter(um_smrt_tc[i]);
	}
	printf("xnu-um: um_kb_smrt: %u readers (thread_call), 1 writer, %u s\n", UM_SMRT_READERS, um_smrt_secs);
	while (mach_absolute_time() < um_smrt_end) {
		for (uint32_t d = 0; d < 2; d++) {
			struct um_smrt_obj *old = um_smrt_swap(d);
			if (old != NULL) {
				smr_synchronize(um_smrt_dom[d]);
				um_smrt_put(old);
				SMRT_INC(ST_SWAPS);
			}
		}
		assert_wait_timeout((event_t)&um_smrt_ev, THREAD_UNINT, 300, NSEC_PER_USEC);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	for (uint32_t i = 0; i < UM_SMRT_READERS; i++) {
		while (thread_call_isactive(um_smrt_tc[i])) {       /* readers stop re-arming after um_smrt_end */
			assert_wait_timeout((event_t)&um_smrt_ev, THREAD_UNINT, 10, NSEC_PER_MSEC);
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
	}
	smr_barrier(&um_smrt_smr);
	smr_barrier(&um_smrt_smrs);
	os_atomic_store(&um_smrt_done, 1, release);
	printf("xnu-um: um_kb_smrt done: reads %llu on_halves %llu sreads %llu sblock %llu smoved %llu bad %llu swaps %llu "
	    "calls %llu cbs %llu empty %llu runs %llu slot_calls %llu slot_wakes %llu\n",
	    um_smrt_st[ST_READS], um_smrt_st[ST_HALF], um_smrt_st[ST_SREADS], um_smrt_st[ST_SBLOCK], um_smrt_st[ST_SMOVED],
	    um_smrt_st[ST_BAD], um_smrt_st[ST_SWAPS], um_smrt_st[ST_CALLS], um_smrt_st[ST_CBS], um_smrt_st[ST_EMPTY],
	    um_smrt_st[ST_RUNS], um_smr_slot_calls, um_smr_slot_wakes);
}

void
um_smrt_start(uint32_t secs)
{
	thread_t th;

	if (secs == 0 || um_smrt_secs != 0) {
		return;
	}
	/* 1.25 MiB + 128 KiB, only while the test runs: above the Z_NOFAIL limit, so a failure skips the test */
	um_smrt_pool = kalloc_type(struct um_smrt_obj, UM_SMRT_N, Z_WAITOK | Z_ZERO);
	um_smrt_ring = kalloc_type(struct um_smrt_obj *, UM_SMRT_N, Z_WAITOK | Z_ZERO);
	if (um_smrt_pool == NULL || um_smrt_ring == NULL) {
		printf("xnu-um: um_kb_smrt: no memory for the test pool; test off\n");
		return;
	}
	um_smrt_secs = secs;
	simple_lock_init(&um_smrt_lock, 0);
	for (uint32_t i = 0; i < UM_SMRT_N; i++) {
		um_smrt_pool[i].magic = UM_SMRT_DEAD;
		um_smrt_ring[i] = &um_smrt_pool[i];
	}
	um_smrt_rh = 2;
	um_smrt_rt = UM_SMRT_N;
	um_smrt_ring[0]->magic = um_smrt_ring[1]->magic = UM_SMRT_LIVE;
	um_smrt_cur[0] = um_smrt_ring[0];
	um_smrt_cur[1] = um_smrt_ring[1];
	um_smrt_ring[0] = um_smrt_ring[1] = NULL;
	if (kernel_thread_start(um_smrt_writer, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "um_kb_smrt");
		thread_deallocate(th);
	}
}

int
um_smr_snapshot(char *buf, int len)
{
	int n = snprintf(buf, len, "smr_slot_calls %llu smr_slot_wakes %llu smr_late_jobs %llu ", um_smr_slot_calls,
	    um_smr_slot_wakes, um_smr_late_jobs);

	if (um_smrt_secs != 0 && n < len) {
		n += snprintf(buf + n, len - n, "smrt %s reads %llu on_halves %llu sreads %llu sblock %llu smoved %llu "
		    "bad %llu swaps %llu calls %llu cbs %llu empty %llu ", um_smrt_done ? "done" : "running",
		    um_smrt_st[ST_READS], um_smrt_st[ST_HALF], um_smrt_st[ST_SREADS], um_smrt_st[ST_SBLOCK],
		    um_smrt_st[ST_SMOVED], um_smrt_st[ST_BAD], um_smrt_st[ST_SWAPS], um_smrt_st[ST_CALLS], um_smrt_st[ST_CBS],
		    um_smrt_st[ST_EMPTY]);
	}
	return n;
}
