/*
 * xnu-um x86_64: hang diagnostics.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Boot-arg um_hangdump=<seconds>: the first time a vCPU goes idle (um_pal_hlt) at least that many
 * seconds after boot, print every thread on the global `threads` queue (tid, state, priority,
 * wait event, continuation, saved kernel rip and an rbp-chain backtrace) straight to the host
 * console. Read-only and lock-free on purpose (it runs in the idle thread of a possibly wedged
 * kernel); values may be torn if another vCPU is running.
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/queue.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <kern/sched.h>
#include <i386/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "um_private.h"

extern queue_head_t threads;
extern int snprintf(char *, size_t, const char *, ...) __printflike(3, 4);

static uint64_t um_hangdump_ns;         /* 0: disabled; UINT64_MAX: done */
static bool     um_hangdump_parsed;

static void
um_dbg_out(const char *fmt, ...) __printflike(1, 2);

static void
um_dbg_out(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	extern int vsnprintf(char *, size_t, const char *, va_list) __printflike(3, 0);

	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if ((size_t)n >= sizeof(buf)) {
		n = sizeof(buf) - 1;
	}
	um_ops->console_write(buf, (uint64_t)n);
}

static bool
um_dbg_kva_ok(uint64_t va)
{
	return va >= VM_MIN_KERNEL_AND_KEXT_ADDRESS && va < VM_MAX_KERNEL_ADDRESS && (va & 7) == 0;
}

void
um_debug_dump_threads(void)
{
	thread_t th;
	int count = 0;

	um_dbg_out("xnu-um: ---- thread dump (cpu %d, now %llu ns) ----\n", cpu_number(),
	    (unsigned long long)um_ops->now_ns());
	queue_iterate(&threads, th, thread_t, threads) {
		struct x86_kernel_state *iks = NULL;
		uint64_t rip = 0, rbp = 0;

		if (++count > 512) {
			um_dbg_out("  ... (truncated)\n");
			break;
		}
		if (th->kernel_stack != 0) {
			iks = STACK_IKS(th->kernel_stack);
			rip = iks->k_rip;
			rbp = iks->k_rbp;
		}
		um_dbg_out("  thread %p tid %llu state 0x%x pri %d wev 0x%llx cont %p kstk 0x%lx rip 0x%llx%s\n",
		    th, (unsigned long long)th->thread_id, th->state, th->sched_pri,
		    (unsigned long long)th->wait_event, th->continuation,
		    (unsigned long)th->kernel_stack, (unsigned long long)rip,
		    th == current_thread() ? " (current)" : "");
		if (th->kernel_stack != 0 && th != current_thread()) {
			for (int i = 0; i < 16 && um_dbg_kva_ok(rbp) &&
			    rbp > th->kernel_stack && rbp < th->kernel_stack + kernel_stack_size; i++) {
				uint64_t *fp = (uint64_t *)rbp;
				um_dbg_out("      bt 0x%llx\n", (unsigned long long)fp[1]);
				if (fp[0] <= rbp) {
					break;
				}
				rbp = fp[0];
			}
		}
	}
	um_dbg_out("xnu-um: ---- end thread dump (%d threads) ----\n", count);
}

/* called from um_pal_hlt on every idle entry; returns the cpu_idle deadline to use */
uint64_t
um_debug_idle_hook(void)
{
	if (!um_hangdump_parsed) {
		uint32_t secs = 0;
		um_hangdump_parsed = true;
		if (PE_parse_boot_argn("um_hangdump", &secs, sizeof(secs)) && secs != 0) {
			um_hangdump_ns = um_ops->now_ns() + (uint64_t)secs * 1000000000ull;
			um_dbg_out("xnu-um: hang dump armed (%u s)\n", secs);
		}
	}
	if (um_hangdump_ns == 0 || um_hangdump_ns == UINT64_MAX) {
		return UINT64_MAX;
	}
	if (um_ops->now_ns() >= um_hangdump_ns) {
		um_hangdump_ns = UINT64_MAX;
		um_debug_dump_threads();
		return UINT64_MAX;
	}
	return um_hangdump_ns;
}

/*
 * machdep.um.taskdump (um_sysctl.c; written to debug a hang of `sample`): one task's suspend state and every thread's
 * state, suspend / stop counts, wait event, block hint, wait result, continuation and an rbp-chain backtrace of the
 * blocked kernel stack. Task locked while the threads are walked; values of a running thread may be stale.
 * Then what pri comes from: base priority, sched_mode and saved_mode (1 realtime, 2 fixed, 3 timeshare), sched_flags
 * (TH_SFLAG_*: 0x2 fail-safe, 0x40 depress, 0x80 poll depress), depress timers in flight, QoS, sched_usage and
 * pri_shift (timeshare: pri = base - (usage >> shift); shift 127: no decay), ticks since the last update_priority.
 */
int um_debug_task_report(task_t task, char *buf, size_t len);
int
um_debug_task_report(task_t task, char *buf, size_t len)
{
	size_t o = 0;
	thread_t th;
	int n = 0;

#define UM_TR(...) do { if (o < len) { o += (size_t)snprintf(buf + o, len - o, __VA_ARGS__); } } while (0)
	task_lock(task);
	UM_TR("task %p active %d halting %d suspend_count %d user_stop_count %d legacy_stop_count %d pidsuspended %d "
	    "threads %d\n", task, task->active, task->halting, task->suspend_count, task->user_stop_count,
	    task->legacy_stop_count, task->pidsuspended, task->thread_count);
#if CONFIG_TASK_SUSPEND_STATS
	UM_TR("suspends %llu last_start %llu last_end %llu now %llu\n",
	    (unsigned long long)task->t_suspend_stats.tss_count, (unsigned long long)task->t_suspend_stats.tss_last_start,
	    (unsigned long long)task->t_suspend_stats.tss_last_end, (unsigned long long)mach_absolute_time());
	for (int i = 0; i < TASK_SUSPEND_SOURCES_MAX; i++) {
		const struct task_suspend_source_s *s = &task->t_suspend_sources[i];
		if (s->tss_time != 0) {
			UM_TR("suspender %d: time %llu pid %d tid %llu %.64s\n", i, (unsigned long long)s->tss_time,
			    s->tss_pid, (unsigned long long)s->tss_tid, s->tss_procname);
		}
	}
#endif /* CONFIG_TASK_SUSPEND_STATS */
	queue_iterate(&task->threads, th, thread_t, task_threads) {
		if (++n > 256) {
			UM_TR("... (truncated)\n");
			break;
		}
		UM_TR("thread tid %llu state 0x%x%s%s%s%s susp %d ustop %d pri %d wev 0x%llx hint %d wres %d cont %p user rax 0x%llx rdi 0x%llx rsi 0x%llx"
		    " base %d mode %d saved %d sfl 0x%x dep %d qos %u usage %u shift %u age %u\n",
		    (unsigned long long)th->thread_id, th->state, (th->state & TH_SUSP) ? " SUSP" : "",
		    (th->state & TH_WAIT) ? " WAIT" : "", (th->state & TH_RUN) ? " RUN" : "",
		    (th->state & TH_UNINT) ? " UNINT" : "", th->suspend_count, th->user_stop_count, th->sched_pri,
		    (unsigned long long)th->wait_event, th->block_hint, th->wait_result, th->continuation,
		    (unsigned long long)(th->machine.iss != NULL ? USER_REGS64(th)->rax : 0),
		    (unsigned long long)(th->machine.iss != NULL ? USER_REGS64(th)->rdi : 0),
		    (unsigned long long)(th->machine.iss != NULL ? USER_REGS64(th)->rsi : 0),
		    th->base_pri, (int)th->sched_mode, (int)th->saved_mode, (unsigned)th->sched_flags, th->depress_timer_active,
		    (unsigned)th->effective_policy.thep_qos, th->sched_usage, th->pri_shift,
		    os_atomic_load(&sched_tick, relaxed) - th->sched_stamp);
		uint64_t pc[13];
		int npc = 0;
		spl_t spl = splsched();

		thread_lock(th);                /* a thread that wakes may give its kernel stack back */
		if (th->kernel_stack != 0 && th != current_thread() && (th->state & TH_RUN) == 0) {
			uint64_t rbp = STACK_IKS(th->kernel_stack)->k_rbp;

			pc[npc++] = STACK_IKS(th->kernel_stack)->k_rip;
			while (npc < 13 && um_dbg_kva_ok(rbp) && rbp > th->kernel_stack &&
			    rbp + 16 <= th->kernel_stack + kernel_stack_size) {
				uint64_t *fp = (uint64_t *)rbp;

				pc[npc++] = fp[1];
				if (fp[0] <= rbp) {
					break;
				}
				rbp = fp[0];
			}
		}
		thread_unlock(th);
		splx(spl);
		for (int i = 0; i < npc; i++) {
			UM_TR("%s 0x%llx", i == 0 ? "  bt" : "", (unsigned long long)pc[i]);
		}
		if (npc != 0) {
			UM_TR("\n");
		}
	}
	task_unlock(task);
#undef UM_TR
	return (int)(o < len ? o : len - 1);
}
