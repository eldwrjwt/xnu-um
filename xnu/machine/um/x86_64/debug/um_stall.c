/*
 * xnu-um x86_64: who waits for whom when the system stalls.
 * Boot-arg um_stall=<ms> (0/absent = off): a kernel thread looks at all threads four times per <ms> and prints each
 * wait that has lasted <ms>, and again when it has lasted two, four and ten times as long:
 *   xnu-um stall: <pid> <name> tid <n> waits <ms> ms for <kind> [<lock group>] of tid <owner>
 * Only waits for something that another thread has to give back or finish count: kernel locks, pages and map entries in
 * use, memory, unfair locks and mutexes of programs, the reply to a message, and threads that are ready and do not run.
 * A thread that waits for work is not listed. Below it: the kernel call chain, then the same for the owners. An owner
 * that runs is asked for its call chain by an interrupt; the time until it answers shows a long host call.
 * For a reply that a process owes, its threads are listed too: those that ran since the wait began, and those that wait
 * for something another thread has. For one that is in its program "went on at" is where it last left the kernel.
 * "runs" says only that XNU gave the thread a CPU or a slot. So with each list, but at most once in <ms>, and when a
 * native thread has waited <ms> for a slot, all threads that are in the kernel then are listed as "slot": how long
 * already, and what Linux says about each in the next 10 ms: its state, how long it ran and how long it was ready without a CPU,
 * the change of a memory map it is in and since when; then its call chain, which it gives itself. One that does not
 * answer waits in Linux or gets no CPU; its chain is then the one of its file call or lock wait, if it is in one.
 * Addresses "host+" are in the host program. An address in a program is also given without the slide of the shared
 * cache.
 * Not seen: a native thread that Linux gives no CPU in its program.
 * The lines hold kernel addresses.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define LOCK_PRIVATE 1                  /* for locks_internal.h, which comes first: as in lock_mtx.c */
#include <kern/locks_internal.h>
#include <mach/mach_types.h>
#include <um/hostops_b.h>
#include <kern/backtrace.h>
#include <kern/block_hint.h>
#include <kern/clock.h>
#include <kern/kcdata.h>
#include <kern/kern_types.h>
#include <kern/lock_group.h>
#include <kern/locks.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/turnstile.h>
#include <kern/waitq.h>
#include <kern/debug.h>
#include <ipc/ipc_port.h>
#include <ipc/ipc_space.h>
#include <i386/machine_routines.h>
#include <i386/mp.h>
#include <i386/thread.h>
#include <pexpert/pexpert.h>
#include "um_kb.h"
#include "um_slot.h"

extern queue_head_t threads;
extern unsigned int real_ncpus;
extern const char *um_tasks_holder(uint64_t *since, const void **th);        /* um_hosted.c */
extern char *proc_name_address(void *p);
extern int task_pid(task_t task);

#define UM_STALL_PC    14
#define UM_STALL_WAITS 16
#define UM_STALL_OWNERS 8
#define UM_STALL_ASK_MS 20
#define UM_STALL_SLOTS 64
#define UM_STALL_DEBTORS 2
#define UM_STALL_THREADS 24
#define UM_STALL_LOOK_MS 10

struct um_stall_rec {
	uint64_t tid, owner, event;
	uint64_t ms;
	const void *from;               /* the owner's thread: only ever compared, it may be gone */
	const char *kind;               /* NULL: it runs */
	int pid, dpid;                  /* dpid: the process that owes the reply, -1: not known */
	int cpu;                        /* it runs there, -1: it does not run */
	bool prog;                      /* a native thread in its program */
	uint64_t upc;                   /* prog: where it last went on there */
	uint64_t stack;                 /* um_stall_slot: its kernel stack */
	uint32_t slide;                 /* of the shared cache in its program */
	int npc;
	uint64_t pc[UM_STALL_PC];
	char name[20], group[40];       /* of the program; of the lock */
};

static uint32_t um_stall_ms;
static struct um_stall_rec um_stall_wait[UM_STALL_WAITS], um_stall_own[UM_STALL_OWNERS]; /* only um_stall_thread */
static struct um_stall_rec um_stall_slot[UM_STALL_SLOTS];      /* the slots' threads, cpu = the slot */
static struct um_slot_where um_stall_where[UM_STALL_SLOTS];    /* and what the host says about them */

/* the threads of processes that owe a reply, and how many of their threads are not listed; only um_stall_thread */
static struct um_stall_rec um_stall_debt[UM_STALL_DEBTORS][UM_STALL_THREADS];
static uint32_t um_stall_debt_n[UM_STALL_DEBTORS], um_stall_debt_more[UM_STALL_DEBTORS];
static int um_stall_debt_pid[UM_STALL_DEBTORS];

/* the answer of a running owner; written by the interrupt, one question at a time */
static struct {
	const void *th;                 /* compared only */
	uint64_t tid;
	uint64_t when;
	unsigned int n;
	uintptr_t pc[UM_STALL_PC];
} um_stall_ans;
static uint32_t um_stall_asked, um_stall_answered;

static bool
um_stall_kva(uint64_t va)
{
	return va >= VM_MIN_KERNEL_AND_KEXT_ADDRESS && va < VM_MAX_KERNEL_ADDRESS;
}

static uint64_t
um_stall_to_ms(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

/* runnable, and has not run since. A native thread that runs its program has no XNU CPU, but does not wait for one */
static bool
um_stall_wants_cpu(thread_t th)
{
	return !um_kb_in_program(th) && th->computation_epoch <= th->last_made_runnable_time;
}

static bool
um_stall_on_cpu(thread_t th)
{
	processor_t p = th->last_processor;

	return p != PROCESSOR_NULL && p->active_thread == th;
}

static void
um_stall_group(struct um_stall_rec *r, uint32_t id)
{
	lck_grp_t *g = lck_grp_resolve(id);

	if (g != LCK_GRP_NULL) {
		strlcpy(r->group, g->lck_grp_name, sizeof(r->group));
	}
}

static const void *
um_stall_inheritor(thread_t th)
{
	struct turnstile *ts;

	if (waitq_type(th->waitq) != WQT_TURNSTILE) {
		return NULL;
	}
	ts = waitq_to_turnstile(th->waitq.wq_q);
	return (ts->ts_inheritor_flags & TURNSTILE_INHERITOR_THREAD) ? ts->ts_inheritor : NULL;
}

/*
 * A receiver on a special reply port waits for the answer to a request it sent. The port it is linked to says who got
 * the request. Both locks are only tried: the order of the locks is the other way round.
 */
static bool
um_stall_reply(thread_t th, struct um_stall_rec *r)
{
	ipc_port_t port, to;

	if (waitq_type(th->waitq) != WQT_PORT) {
		return false;
	}
	port = ip_from_waitq(th->waitq.wq_q);
	if (!ip_is_special_reply_port(port)) {
		return false;
	}
	if (!ip_mq_lock_try(port)) {
		return true;
	}
	to = port->ip_sync_link_state == PORT_SYNC_LINK_PORT ? port->ip_sync_inheritor_port : IP_NULL;
	if (to != IP_NULL && ip_mq_lock_try(to)) {
		if (ip_active(to) && ip_in_a_space(to) && to->ip_receiver->is_task != TASK_NULL) {
			r->dpid = task_pid(to->ip_receiver->is_task);
		}
		ip_mq_unlock(to);
	}
	ip_mq_unlock(port);
	return true;
}

/*
 * What does th wait for, and who has it? false: for nothing that a thread owes it. th is locked and waits, so the lock
 * it waits for cannot go away.
 */
static bool
um_stall_what(thread_t th, struct um_stall_rec *r)
{
	lck_mtx_t *m;
	lck_rw_new_t *rw;

	r->event = th->wait_event;
	switch (th->block_hint) {
	case kThreadWaitKernelMutex:
		m = __container_of((uint32_t *)th->wait_event, lck_mtx_t, lck_mtx_owner); /* LCK_EVENT_TO_MUTEX */
		r->kind = "a kernel mutex";
		um_stall_group(r, m->lck_mtx_grp);
		r->from = ctid_get_thread_unsafe(m->lck_mtx_owner);
		return true;
	case kThreadWaitKernelRWLockRead:
	case kThreadWaitKernelRWLockWrite:
	case kThreadWaitKernelRWLockUpgrade:
		/* two kinds of lock with type and owner at the same place; only the new one has its group */
		rw = (lck_rw_new_t *)(waitq_untyped_event(th->wait_event) & ~7ull);
		r->kind = th->block_hint == kThreadWaitKernelRWLockRead ? "a kernel rw lock (read)" :
		    "a kernel rw lock (write)";
		if (rw->lck_rw_type == LCK_TYPE_RW) {
			um_stall_group(r, rw->lck_rw_grp);
		}
		r->from = ctid_get_thread_unsafe(rw->lck_rw_owner);
		if (r->from == th) {            /* it has the lock for itself as soon as the readers are gone */
			r->kind = "the readers of a kernel rw lock";
			r->from = NULL;
		}
		return true;
	case kThreadWaitSleepWithInheritor:
		r->kind = "a kernel gate";
		r->from = um_stall_inheritor(th);
		return r->from != NULL;
	case kThreadWaitUserLock:
		r->kind = "an unfair lock of the program";
		r->from = um_stall_inheritor(th);
		return r->from != NULL;
	case kThreadWaitPThreadMutex:
		r->kind = "a mutex of the program";
		r->from = um_stall_inheritor(th);
		return true;
	case kThreadWaitWorkloopSyncWait:
		r->kind = "a dispatch queue";
		r->from = um_stall_inheritor(th);
		return true;
	case kThreadWaitPortReceive:
		r->kind = "a reply";
		return um_stall_reply(th, r);
	case kThreadWaitPortSend:
		r->kind = "a full message queue";
		r->from = um_stall_inheritor(th);
		return true;
	case kThreadWaitPageBusy:
		r->kind = "a busy page";
		return true;
	case kThreadWaitPagingActivity:
	case kThreadWaitPagingInProgress:
	case kThreadWaitPLReqInProgress:
		r->kind = "paging of a memory object";
		return true;
	case kThreadWaitMappingInProgress:
		r->kind = "the mapping of a file";
		return true;
	case kThreadWaitMemoryBlocked:
	case kThreadWaitPageInThrottle:
		r->kind = "free memory";
		return true;
	case kThreadWaitVMEntryExclEvent:
	case kThreadWaitVMEntrySharedEvent:
	case kThreadWaitVMEntryKUnwireEvent:
		r->kind = "a map entry in use";
		return true;
	default:
		r->kind = "something in the kernel";
		return (th->state & TH_UNINT) != 0 && th->continuation == THREAD_CONTINUE_NULL &&
		       get_threadtask(th) != kernel_task;
	}
}

static void
um_stall_who(thread_t th, struct um_stall_rec *r)
{
	task_t task = get_threadtask(th);
	void *p = get_bsdtask_info(task);

	bzero(r, sizeof(*r));
	r->tid = th->thread_id;
	r->pid = task_pid(task);
	r->dpid = -1;
	r->cpu = -1;
	strlcpy(r->name, p != NULL ? proc_name_address(p) : "?", sizeof(r->name));
}

static void
um_stall_walk(thread_t th, struct um_stall_rec *r, uint64_t fp)
{
	const uint64_t top = th->kernel_stack + kernel_stack_size;

	while (r->npc < UM_STALL_PC && (fp & 7) == 0 && fp > th->kernel_stack && fp <= top - 16) {
		const uint64_t *f = (const uint64_t *)fp;

		r->pc[r->npc++] = f[1];
		if (f[0] <= fp) {
			break;
		}
		fp = f[0];
	}
}

/* the chain of a thread that waits, th locked */
static void
um_stall_chain(thread_t th, struct um_stall_rec *r)
{
	struct um_kb_look l;

	if (th->kernel_stack == 0) {
		return;
	}
	if (um_kb_look(th, mach_absolute_time(), &l)) {
		um_stall_walk(th, r, (uint64_t)l.frame); /* never off its stack: nothing saved */
	} else {
		r->pc[r->npc++] = STACK_IKS(th->kernel_stack)->k_rip;
		um_stall_walk(th, r, STACK_IKS(th->kernel_stack)->k_rbp);
	}
}

/*
 * Native threads that wait for a slot: how many, and the one that waits longest in *w. If that is um_stall_ms or more,
 * or with all, the threads that have the slots and the vCPUs go to um_stall_slot, *n of them.
 */
static uint32_t
um_stall_slots(uint64_t now, struct um_stall_rec *w, uint32_t *n, bool all)
{
	uint32_t waiting = 0;
	struct um_kb_look l;
	thread_t th;

	*n = 0;
	w->ms = 0;
	queue_iterate(&threads, th, thread_t, threads) {
		if (um_kb_look(th, now, &l) && l.wants) {
			waiting++;
			if (um_stall_to_ms(now - l.since) >= w->ms) {
				um_stall_who(th, w);
				w->ms = um_stall_to_ms(now - l.since);
			}
		}
	}
	if (!all && (w->ms < um_stall_ms || waiting == 0)) {
		return waiting;
	}
	queue_iterate(&threads, th, thread_t, threads) {
		struct um_stall_rec *r = &um_stall_slot[*n];
		spl_t s;

		if (!um_kb_look(th, now, &l)) {
			/* a thread on a vCPU */
			if ((th->state & (TH_RUN | TH_IDLE)) != TH_RUN || th == current_thread() ||
			    !um_stall_on_cpu(th)) {
				continue;
			}
			um_stall_who(th, r);
			r->cpu = th->last_processor->cpu_id;
			r->ms = um_stall_to_ms(now - MIN(now, th->last_made_runnable_time));
			r->stack = th->kernel_stack;
			if (++*n == UM_STALL_SLOTS) {
				break;
			}
			continue;
		}
		if (l.wants || l.slot == UM_KB_NO_SLOT) {
			continue;
		}
		um_stall_who(th, r);
		r->stack = th->kernel_stack;
		r->cpu = (int)l.slot;
		r->ms = um_stall_to_ms(now - l.since);
		s = splsched();
		thread_lock(th);
		/* again, locked: a native one keeps its stack until the unlock, one now on a vCPU may not */
		if (um_kb_look(th, now, &l) && th->kernel_stack != 0) {
			um_stall_walk(th, r, (uint64_t)l.frame);
		}
		thread_unlock(th);
		splx(s);
		if (++*n == UM_STALL_SLOTS) {
			break;
		}
	}
	return waiting;
}

/* has a wait of ms milliseconds passed um_stall_ms, or a multiple, since the last look tick milliseconds ago? */
static bool
um_stall_due(uint64_t ms, uint64_t tick)
{
	static const uint32_t times[] = { 1, 2, 4, 10 };

	for (uint32_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
		const uint64_t at = (uint64_t)times[i] * um_stall_ms;

		if (ms >= at && ms - at < tick) {
			return true;
		}
	}
	return false;
}

static uint32_t
um_stall_collect(uint64_t now, uint64_t tick, uint32_t *more)
{
	uint32_t n = 0;
	thread_t th;

	*more = 0;
	queue_iterate(&threads, th, thread_t, threads) {
		const bool run = (th->state & TH_RUN) != 0;
		const uint64_t since = run ? th->last_made_runnable_time : th->last_run_time;
		struct um_stall_rec r;
		bool hit = false;
		spl_t s;

		if (since == 0 || since >= now || th == current_thread() || (th->state & (TH_IDLE | TH_TERMINATE)) != 0 ||
		    !um_stall_due(um_stall_to_ms(now - since), tick)) {
			continue;
		}
		um_stall_who(th, &r);
		s = splsched();
		thread_lock(th);
		if (run && (th->state & TH_RUN) != 0 && th->last_made_runnable_time == since && !um_stall_on_cpu(th) &&
		    um_stall_wants_cpu(th)) {
			r.kind = "a CPU";
			hit = true;
		} else if (!run && (th->state & (TH_RUN | TH_WAIT)) == TH_WAIT && th->last_run_time == since) {
			hit = um_stall_what(th, &r);
			if (hit) {
				um_stall_chain(th, &r);
			}
		}
		thread_unlock(th);
		splx(s);
		if (!hit) {
			continue;
		}
		if (n == UM_STALL_WAITS) {
			(*more)++;
			continue;
		}
		r.ms = um_stall_to_ms(now - since);
		um_stall_wait[n++] = r;
	}
	return n;
}

static uint32_t
um_stall_owners(uint64_t now, uint32_t waits)
{
	uint32_t n = 0;
	thread_t th;

	queue_iterate(&threads, th, thread_t, threads) {
		struct um_stall_rec *r = &um_stall_own[n];
		bool wanted = false;
		spl_t s;

		for (uint32_t i = 0; i < waits && !wanted; i++) {
			wanted = um_stall_wait[i].from == th;
		}
		if (!wanted) {
			continue;
		}
		um_stall_who(th, r);
		s = splsched();
		thread_lock(th);
		if ((th->state & TH_RUN) != 0) {
			r->prog = um_kb_in_program(th);
			r->cpu = um_stall_on_cpu(th) && !r->prog ? th->last_processor->cpu_id : -1;
			r->kind = um_stall_wants_cpu(th) ? "a CPU" : NULL;
			r->ms = um_stall_to_ms(now - MIN(now, th->last_made_runnable_time));
		} else {
			if (!um_stall_what(th, r)) {
				r->kind = "something else";
			}
			r->ms = um_stall_to_ms(now - MIN(now, th->last_run_time));
			um_stall_chain(th, r);
		}
		thread_unlock(th);
		splx(s);
		if (++n == UM_STALL_OWNERS) {
			break;
		}
	}
	return n;
}

/* the threads of process pid, which has owed a reply since begin */
static void
um_stall_debtor(uint64_t now, uint64_t begin, int pid, uint32_t k)
{
	thread_t th;

	um_stall_debt_pid[k] = pid;
	um_stall_debt_n[k] = um_stall_debt_more[k] = 0;
	queue_iterate(&threads, th, thread_t, threads) {
		struct um_stall_rec *r = &um_stall_debt[k][um_stall_debt_n[k]];
		bool show = true;
		spl_t s;

		if (task_pid(get_threadtask(th)) != pid) {
			continue;
		}
		if (um_stall_debt_n[k] == UM_STALL_THREADS) {
			um_stall_debt_more[k]++;
			continue;
		}
		um_stall_who(th, r);
		s = splsched();
		thread_lock(th);
		if ((th->state & TH_RUN) != 0) {
			r->prog = um_kb_in_program(th);
			r->cpu = um_stall_on_cpu(th) && !r->prog ? th->last_processor->cpu_id : -1;
			r->kind = um_stall_wants_cpu(th) ? "a CPU" : NULL;
			r->ms = um_stall_to_ms(now - MIN(now, th->last_made_runnable_time));
			if (r->prog && th->machine.iss != NULL) {
				r->upc = th->machine.iss->ss_64.isf.rip;
				r->slide = get_threadtask(th)->task_shared_region_slide;
			}
		} else {
			if (!um_stall_what(th, r)) {
				r->kind = "something else";
				show = th->last_run_time >= begin;
			}
			r->ms = um_stall_to_ms(now - MIN(now, th->last_run_time));
			um_stall_chain(th, r);
		}
		thread_unlock(th);
		splx(s);
		if (show) {
			um_stall_debt_n[k]++;
		} else {
			um_stall_debt_more[k]++;
		}
	}
}

/* the processes that owe a reply to one of the n waits listed, at most UM_STALL_DEBTORS: how many */
static uint32_t
um_stall_debtors(uint64_t now, uint32_t n)
{
	uint32_t m = 0;

	for (uint32_t i = 0; i < n && m < UM_STALL_DEBTORS; i++) {
		const struct um_stall_rec *r = &um_stall_wait[i];
		uint64_t age;
		uint32_t k;

		for (k = 0; k < m && um_stall_debt_pid[k] != r->dpid; k++) {
		}
		if (r->dpid < 0 || k < m) {
			continue;
		}
		nanoseconds_to_absolutetime(r->ms * NSEC_PER_MSEC, &age);
		um_stall_debtor(now, now - MIN(now, age), r->dpid, m++);
	}
	return m;
}

/* the numbers of the owners: a thread on the list is there as long as the list is locked */
static void
um_stall_number(struct um_stall_rec *r, uint32_t n)
{
	thread_t th;

	queue_iterate(&threads, th, thread_t, threads) {
		for (uint32_t i = 0; i < n; i++) {
			if (r[i].from == th) {
				r[i].owner = th->thread_id;
			}
		}
	}
}

static void
um_stall_answer(void *arg)
{
	struct backtrace_control ctl = BTCTL_INIT;

	ctl.btc_flags = BTF_KERN_INTERRUPTED;
	um_stall_ans.th = current_thread();
	um_stall_ans.tid = current_thread()->thread_id;
	um_stall_ans.n = ml_at_interrupt_context() ? backtrace(um_stall_ans.pc, UM_STALL_PC, &ctl, NULL) : 0;
	um_stall_ans.when = mach_absolute_time();
	os_atomic_store(&um_stall_answered, (uint32_t)(uintptr_t)arg, release);
}

static void
um_stall_print_chain(const uint64_t *pc, int n)
{
	char b[UM_STALL_PC * 20 + 1];
	size_t o = 0;

	b[0] = 0;
	for (int i = 0; i < n; i++) {
		if (um_stall_kva(pc[i])) {
			o += (size_t)snprintf(b + o, sizeof(b) - o, " 0x%llx", (unsigned long long)pc[i]);
		}
	}
	if (o != 0) {
		printf("xnu-um stall:   bt%s\n", b);
	}
}

/* ask the thread that runs on r->cpu for its call chain. While a question has no answer, no other is asked */
static void
um_stall_ask(const struct um_stall_rec *r)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t pc[UM_STALL_PC];
	uint32_t q = um_stall_asked;

	if (os_atomic_load(&um_stall_answered, acquire) != q) {
		printf("xnu-um stall:   not asked: an earlier question is still open\n");
		return;
	}
	um_stall_asked = ++q;
	if (mp_cpus_call(cpu_to_cpumask(r->cpu), NOSYNC, um_stall_answer, (void *)(uintptr_t)q) == 0) {
		um_stall_asked = q - 1;
		return;
	}
	for (int i = 0; i < UM_STALL_ASK_MS && os_atomic_load(&um_stall_answered, acquire) != q; i++) {
		assert_wait_timeout((event_t)&um_stall_asked, THREAD_UNINT, 1, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	if (os_atomic_load(&um_stall_answered, acquire) != q) {
		printf("xnu-um stall:   CPU %d gives no answer for %d ms: in a host call, or with interrupts off\n",
		    r->cpu, UM_STALL_ASK_MS);
		return;
	}
	if (um_stall_ans.tid != r->tid) {
		printf("xnu-um stall:   CPU %d runs tid %llu by now\n", r->cpu, (unsigned long long)um_stall_ans.tid);
		return;
	}
	for (unsigned int i = 0; i < um_stall_ans.n; i++) {
		pc[i] = um_stall_ans.pc[i];
	}
	printf("xnu-um stall:   CPU %d answers after %llu ms%s\n", r->cpu,
	    (unsigned long long)um_stall_to_ms(um_stall_ans.when - t0), um_stall_ans.n == 0 ? ", it runs its program" : "");
	um_stall_print_chain(pc, (int)um_stall_ans.n);
}

/*
 * Who has tasks_threads_lock, which no fork, exec, exit or new thread gets past. One of our walks over all tasks says so itself; any other owner is
 * only compared with what each CPU runs (it may be gone), and the one that runs it gives its chain.
 */
static void
um_stall_tasks_owner(uint64_t now)
{
	const void *mine;
	uint64_t since;
	const char *const who = um_tasks_holder(&since, &mine);
	const uint32_t c = os_atomic_load(&tasks_threads_lock.lck_mtx_owner, relaxed);
	const void *const owner = c != 0 ? ctid_get_thread_unsafe(c) : NULL;

	if (owner == NULL) {
		printf("xnu-um stall:   its owner is not known (it was given back just now)\n");
		return;
	}
	if (who != NULL && owner == mine) {
		printf("xnu-um stall:   held by %s for %llu ms\n", who, (unsigned long long)um_stall_to_ms(now - MIN(now, since)));
		return;
	}
	for (unsigned int cpu = 0; cpu < real_ncpus; cpu++) {
		const uint64_t t0 = mach_absolute_time();
		uint32_t q = um_stall_asked;

		if (os_atomic_load(&um_stall_answered, acquire) != q) {
			printf("xnu-um stall:   its owner is not ours; not asked: an earlier question is still open\n");
			return;
		}
		um_stall_asked = ++q;
		if (mp_cpus_call(cpu_to_cpumask(cpu), NOSYNC, um_stall_answer, (void *)(uintptr_t)q) == 0) {
			um_stall_asked = q - 1;
			continue;
		}
		for (int i = 0; i < UM_STALL_ASK_MS && os_atomic_load(&um_stall_answered, acquire) != q; i++) {
			assert_wait_timeout((event_t)&um_stall_asked, THREAD_UNINT, 1, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
		if (os_atomic_load(&um_stall_answered, acquire) != q) {
			printf("xnu-um stall:   its owner is not ours; CPU %u gives no answer for %d ms, the others are not asked\n", cpu,
			    UM_STALL_ASK_MS);
			return;
		}
		if (um_stall_ans.th == owner) {
			uint64_t pc[UM_STALL_PC];
			for (unsigned int i = 0; i < um_stall_ans.n; i++) {
				pc[i] = um_stall_ans.pc[i];
			}
			printf("xnu-um stall:   held by tid %llu, not ours, which runs on vCPU %u (answer after %llu ms)\n",
			    (unsigned long long)um_stall_ans.tid, cpu, (unsigned long long)um_stall_to_ms(um_stall_ans.when - t0));
			um_stall_print_chain(pc, (int)um_stall_ans.n);
			return;
		}
	}
	printf("xnu-um stall:   held by a thread that is not ours and runs on no vCPU: it waits (a lock, a CPU slot, the host)\n");
	printf("xnu-um stall:   or runs as a native thread\n");
}

static void
um_stall_print(const struct um_stall_rec *r, const char *verb)
{
	char owner[48] = "", reply[32] = "", what[112];

	if (r->owner != 0) {
		snprintf(owner, sizeof(owner), " of tid %llu", (unsigned long long)r->owner);
	}
	if (r->dpid >= 0) {
		snprintf(reply, sizeof(reply), " from process %d", r->dpid);
	}
	if (r->cpu >= 0) {
		snprintf(what, sizeof(what), "runs for %llu ms", (unsigned long long)r->ms);
	} else if (r->kind == NULL) {
		snprintf(what, sizeof(what), "runs for %llu ms, now %s", (unsigned long long)r->ms,
		    r->prog ? "in its program" : "on no CPU, perhaps waiting for a slot");
	} else {
		snprintf(what, sizeof(what), "waits %llu ms for %s%s%s%s", (unsigned long long)r->ms, r->kind,
		    r->group[0] != 0 ? " [" : "", r->group, r->group[0] != 0 ? "]" : "");
	}
	printf("xnu-um stall: %d %s tid %llu %s%s%s%s event 0x%llx\n", r->pid, r->name,
	    (unsigned long long)r->tid, verb, what, owner, reply, (unsigned long long)r->event);
	if (r->upc != 0) {
		printf("xnu-um stall:   went on at 0x%llx, 0x%llx without the slide\n", (unsigned long long)r->upc,
		    (unsigned long long)(r->upc - (r->slide == UINT32_MAX ? 0 : r->slide)));
	}
	um_stall_print_chain(r->pc, r->npc);
}

/* what the host says about the n threads in um_stall_slot goes to um_stall_where; false: this host cannot tell */
static bool
um_stall_ask_host(uint32_t n)
{
	if (um_slot_ops == NULL || !UM_SLOT_OPS_HAS(um_slot_ops, slot_where)) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		struct um_slot_where *w = &um_stall_where[i];

		w->slot = (uint32_t)um_stall_slot[i].cpu;
		w->lo = um_stall_slot[i].stack;
		w->hi = w->lo == 0 ? 0 : w->lo + kernel_stack_size;
	}
	if (um_slot_ops->slot_where(um_stall_where, n, 1) != 0) {
		return false;
	}
	if (n == 0) {
		return true;
	}
	assert_wait_timeout((event_t)&um_stall_where, THREAD_UNINT, UM_STALL_LOOK_MS, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
	return um_slot_ops->slot_where(um_stall_where, n, 0) == 0;
}

static void
um_stall_print_where(const struct um_slot_where *w)
{
	char call[64] = "", b[UM_WHERE_PC * 22 + 1];
	size_t o = 0;

	if (w->who == 0) {
		printf("xnu-um stall:   Linux: not known, or the slot has another thread by now\n");
		return;
	}
	if (w->call[0] != 0) {
		snprintf(call, sizeof(call), ", in \"%s\" for %llu us", w->call,
		    (unsigned long long)(w->call_ns / NSEC_PER_USEC));
	}
	printf("xnu-um stall:   Linux %u/%u: state %c CPU %d, in %llu us ran %llu, "
	    "ready without a CPU %llu, page faults %llu%s; %s %llu us\n",
	    (uint32_t)(w->who >> 32), (uint32_t)w->who, w->state, w->cpu,
	    (unsigned long long)(w->look_ns / NSEC_PER_USEC),
	    (unsigned long long)(w->run_ns / NSEC_PER_USEC), (unsigned long long)(w->ready_ns / NSEC_PER_USEC),
	    (unsigned long long)w->faults, call, w->n != 0 ? "answered after" : "no answer for",
	    (unsigned long long)(w->ask_ns / NSEC_PER_USEC));
	b[0] = 0;
	for (uint32_t i = 0; i < w->n && i < UM_WHERE_PC; i++) {
		if (um_stall_kva(w->pc[i])) {
			o += (size_t)snprintf(b + o, sizeof(b) - o, " 0x%llx", (unsigned long long)w->pc[i]);
		} else if (w->pc[i] - w->host < (1ull << 28)) {
			o += (size_t)snprintf(b + o, sizeof(b) - o, " host+0x%llx",
			    (unsigned long long)(w->pc[i] - w->host));
		}
	}
	if (o != 0) {
		printf("xnu-um stall:   now%s\n", b);
	}
}

static void
um_stall_print_slots(const struct um_stall_rec *w, uint32_t waiting, uint32_t n, bool host)
{
	printf("xnu-um stall: ---- %u native threads wait for a slot, longest %d %s tid %llu for %llu ms; "
	    "%u threads in the kernel\n", waiting, w->pid, w->name, (unsigned long long)w->tid,
	    (unsigned long long)w->ms, n);
	for (uint32_t i = 0; i < n; i++) {
		const struct um_stall_rec *r = &um_stall_slot[i];

		printf("xnu-um stall: slot %d: %d %s tid %llu for %llu ms\n", r->cpu, r->pid, r->name,
		    (unsigned long long)r->tid, (unsigned long long)r->ms);
		um_stall_print_chain(r->pc, r->npc);
		if (host) {
			um_stall_print_where(&um_stall_where[i]);
		}
	}
}

__attribute__((noreturn))
static void
um_stall_thread(__unused void *param, __unused wait_result_t wr)
{
	const uint32_t sleep = MAX(um_stall_ms / 4, 10);
	uint64_t last = mach_absolute_time(), slept = last;     /* the last look; the last time it went to sleep */
	uint64_t slots_at = 0;                                  /* the last list of the slots */

	(void)um_stall_ask_host(0);     /* the host's marks are on from here */

	for (;;) {
		uint32_t n, own = 0, more, waiting, slots, debtors = 0;
		struct um_stall_rec w;
		uint64_t now, tick;
		bool list;

		assert_wait_timeout((event_t)&um_stall_ms, THREAD_UNINT, sleep, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
		now = mach_absolute_time();
		tick = um_stall_to_ms(now - slept);
		slept = now;
		if (tick >= sleep + um_stall_ms) {
			printf("xnu-um stall: this thread itself woke %llu ms late\n", (unsigned long long)(tick - sleep));
		}
		tick = um_stall_to_ms(now - last);
		if (!lck_mtx_try_lock(&tasks_threads_lock)) {   /* this lock may be what everybody waits for */
			if (um_stall_due(tick, sleep)) {
				printf("xnu-um stall: the lock of the thread list is taken for %llu ms\n",
				    (unsigned long long)tick);
				um_stall_tasks_owner(now);
			}
			continue;
		}
		last = now;
		n = um_stall_collect(now, tick, &more);
		if (n != 0) {
			own = um_stall_owners(now, n);
			debtors = um_stall_debtors(now, n);
			for (uint32_t k = 0; k < debtors; k++) {
				um_stall_number(um_stall_debt[k], um_stall_debt_n[k]);
			}
			um_stall_number(um_stall_wait, n);
			um_stall_number(um_stall_own, own);
		}
		list = slots_at == 0 || um_stall_to_ms(now - slots_at) >= um_stall_ms;
		waiting = um_stall_slots(now, &w, &slots, n != 0 && list);
		lck_mtx_unlock(&tasks_threads_lock);
		if (slots != 0 && list) {
			const bool host = um_stall_ask_host(slots);

			slots_at = now;
			um_stall_print_slots(&w, waiting, slots, host);
		}
		if (n == 0) {
			continue;
		}
		printf("xnu-um stall: ---- %u waits over %u ms, up %llu ms\n", n + more, um_stall_ms,
		    (unsigned long long)um_stall_to_ms(now));
		for (uint32_t i = 0; i < n; i++) {
			um_stall_print(&um_stall_wait[i], "");
		}
		for (uint32_t k = 0; k < debtors; k++) {
			for (uint32_t i = 0; i < um_stall_debt_n[k]; i++) {
				um_stall_print(&um_stall_debt[k][i], "owes the reply, ");
			}
			printf("xnu-um stall: %d has %u threads more\n", um_stall_debt_pid[k], um_stall_debt_more[k]);
		}
		for (uint32_t i = 0; i < own; i++) {
			um_stall_print(&um_stall_own[i], "owner, ");
			if (um_stall_own[i].cpu >= 0) {
				um_stall_ask(&um_stall_own[i]);
			}
		}
	}
}

static void
um_stall_init(void)
{
	thread_t th;

	if (!PE_parse_boot_argn("um_stall", &um_stall_ms, sizeof(um_stall_ms)) || um_stall_ms == 0) {
		return;
	}
	if (kernel_thread_start_priority(um_stall_thread, NULL, MAXPRI_KERNEL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "um_stall");
		thread_deallocate(th);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_stall_init);
