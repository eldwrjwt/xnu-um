/*
 * xnu-um x86_64: who waits for whom when the system stalls.
 * Boot-arg um_stall=<ms> (0/absent = off): a kernel thread looks at all threads four times per <ms> and prints each
 * wait that has lasted <ms>, and again when it has lasted ten times as long:
 *   xnu-um stall: <pid> <name> tid <n> waits <ms> ms for <kind> [<lock group>] of tid <owner>
 * Only waits for something that another thread has to give back or finish count: kernel locks, pages and map entries in
 * use, memory, unfair locks and mutexes of programs, the reply to a message, and threads that are ready and do not run.
 * A thread that waits for work is not listed. Below it: the kernel call chain, then the same for the owners. An owner
 * that runs is asked for its call chain by an interrupt; the time until it answers shows a long host call.
 * Not seen: a native thread that waits for a slot to enter the kernel, or that Linux gives no CPU in its program.
 * The lines hold kernel addresses.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define LOCK_PRIVATE 1                  /* for locks_internal.h, which comes first: as in lock_mtx.c */
#include <kern/locks_internal.h>
#include <mach/mach_types.h>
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

extern queue_head_t threads;
extern char *proc_name_address(void *p);
extern int task_pid(task_t task);

#define UM_STALL_PC    14
#define UM_STALL_WAITS 16
#define UM_STALL_OWNERS 8
#define UM_STALL_ASK_MS 20

struct um_stall_rec {
	uint64_t tid, owner, event;
	uint64_t ms;
	const void *from;               /* the owner's thread: only ever compared, it may be gone */
	const char *kind;               /* NULL: it runs */
	int pid, dpid;                  /* dpid: the process that owes the reply, -1: not known */
	int cpu;                        /* it runs there, -1: it does not run */
	bool prog;                      /* a native thread in its program */
	int npc;
	uint64_t pc[UM_STALL_PC];
	char name[20], group[40];       /* of the program; of the lock */
};

static uint32_t um_stall_ms;
static struct um_stall_rec um_stall_wait[UM_STALL_WAITS], um_stall_own[UM_STALL_OWNERS]; /* only um_stall_thread */

/* the answer of a running owner; written by the interrupt, one question at a time */
static struct {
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
um_stall_chain(thread_t th, struct um_stall_rec *r)
{
	uint64_t fp, top = th->kernel_stack + kernel_stack_size;

	if (th->kernel_stack == 0) {
		return;
	}
	r->pc[r->npc++] = STACK_IKS(th->kernel_stack)->k_rip;
	fp = STACK_IKS(th->kernel_stack)->k_rbp;
	while (r->npc < UM_STALL_PC && (fp & 7) == 0 && fp > th->kernel_stack && fp <= top - 16) {
		const uint64_t *f = (const uint64_t *)fp;

		r->pc[r->npc++] = f[1];
		if (f[0] <= fp) {
			break;
		}
		fp = f[0];
	}
}

/* has a wait of ms milliseconds passed um_stall_ms, or ten times that, since the last look tick milliseconds ago? */
static bool
um_stall_due(uint64_t ms, uint64_t tick)
{
	return (ms >= um_stall_ms && ms - um_stall_ms < tick) ||
	       (ms >= 10ull * um_stall_ms && ms - 10ull * um_stall_ms < tick);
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
	um_stall_print_chain(r->pc, r->npc);
}

__attribute__((noreturn))
static void
um_stall_thread(__unused void *param, __unused wait_result_t wr)
{
	const uint32_t sleep = MAX(um_stall_ms / 4, 10);
	uint64_t last = mach_absolute_time(), slept = last;     /* the last look; the last time it went to sleep */

	for (;;) {
		uint32_t n, own = 0, more;
		uint64_t now, tick;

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
			}
			continue;
		}
		last = now;
		n = um_stall_collect(now, tick, &more);
		if (n != 0) {
			own = um_stall_owners(now, n);
			um_stall_number(um_stall_wait, n);
			um_stall_number(um_stall_own, own);
		}
		lck_mtx_unlock(&tasks_threads_lock);
		if (n == 0) {
			continue;
		}
		printf("xnu-um stall: ---- %u waits over %u ms, up %llu ms\n", n + more, um_stall_ms,
		    (unsigned long long)um_stall_to_ms(now));
		for (uint32_t i = 0; i < n; i++) {
			um_stall_print(&um_stall_wait[i], "");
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
