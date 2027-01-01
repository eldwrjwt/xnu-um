/*
 * xnu-um x86_64: shape B, claim-on-entry CPU slots (prototype, off by default;
 * host interface: include/um/hostops.h, struct um_slot_ops and the um_boot_ext slot fields).
 *
 * Off (no um_shape_b boot-arg, or a host without the um_boot_ext slot fields): um_nslots = um_ncpus, nothing registered,
 * every caller sees the stock values.
 *
 * On: slots [um_ncpus, um_nslots) are XNU CPUs that are registered (cpu_data, interrupt stack, per-CPU memory) but
 * never started, so the scheduler, IPIs and every "all running CPUs" wait leave them out (cpu_running == FALSE,
 * processor_init never ran, processor_array[slot] == NULL). A non-vCPU host thread enters XNU on one:
 *   host claims + binds the slot (cpu_self() = slot) -> um_slot_entry(slot, kind) -> %gs = cpu_datap(slot),
 *   current thread = the callout thread, onto the slot's interrupt stack with interrupt and preemption levels raised
 *   (interrupt context: must not block) -> callout -> back, %gs = 0 -> host releases the slot.
 * At level 1 the only caller is the host timer thread (UM_SLOT_KIND_TIMER, every 10 ms). Its probe callout exercises what
 * the kernel halves need first: cpu_number() / current_thread() / preemption level on a slot, a scalable counter (per-CPU
 * memory of the slot), and a spin lock shared with the vCPUs (the machdep.um.slot reader takes it too).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "um_pv.h"
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/thread.h>
#include <kern/counter.h>
#include <kern/simple_lock.h>
#include <kern/misc_protos.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/processor.h>
#include <kern/smr.h>
#include <kern/timer_call.h>
#include <i386/machine_routines.h>
#include <i386/cpu_data.h>
#include <i386/cpu_number.h>
#include <i386/mp.h>
#include <i386/cpuid.h>
#include "um_private.h"
#include <um/hostops_b.h>   /* additions to the slot interface for level 2 and the kernel halves */
#include "um_slot.h"
#include "um_kb.h"
#include <kern/thread_call.h>
#include <vm/vm_page_internal.h>
#include <kern/ast.h>
#include "um_x86.h"

uint32_t um_nslots;
uint32_t um_allow_cpus;
int      um_shape_b;

const struct um_slot_ops_b1 *um_slot_ops;   /* its prefix is struct um_slot_ops */
static thread_t um_slot_thread;           /* current_thread() of host-originated callouts */
static bool     um_slot_live;             /* entry registered */
/* entry stress test (boot-arg um_slot_stress=1, host XNU_UM_SLOT_STRESS=T): many host threads enter at once, so each
   slot gets its own callout thread (a thread is never current on two CPUs), and UM_SLOT_KIND_STRESS is accepted */
static uint32_t um_slot_stress;
static thread_t um_slot_threads[UM_MAX_CPUS];
static thread_t um_slot_parked[UM_MAX_CPUS];     /* never run: a slot's current_thread() once its thread has left it */
static uint64_t um_slot_kind[2];          /* entries by kind, under um_slot_lock */
static volatile uint64_t um_slot_pc[UM_MAX_CPUS];   /* per slot, updated without a lock: a second owner loses updates */

/* entry criteria for level 2 (um_shape_b >= UM_SHAPE_B1) */
static uint32_t um_slot_procinit;         /* criterion 1: slots that got processor_init + smr_cpu_init */
static uint64_t um_slot_relbad;           /* criterion 4: entry exits with a dirty slot (levels, signals, thread, SMR) */
static uint64_t um_slot_trescan;          /* criterion 3: cpu 0 asked to rescan its timer queue after a slot exit */
static uint64_t um_slot_tnote[UM_MAX_CPUS]; /* earliest deadline put on cpu 0's queue during this entry, 0 = none */
static uint32_t um_slot_tlk = 1;          /* boot-arg um_slot_tlk=0: stress entries skip the ticket-lock section (spin-then-yield only) */
static uint32_t um_slot_tkick = 1;        /* boot-arg um_slot_tkick=0: no rescan (shows the late timers) */
static SMR_DEFINE(um_slot_smr, "um slot");  /* criterion 1 under stress: an SMR domain entered on slots */
static uint64_t um_slot_smr_sync_ns;      /* last smr_synchronize over every slot, from um_slot_selftest */
/* criterion 3 under stress: one timer per slot armed from the slot (lands on cpu 0's queue), 1 ms ahead */
static timer_call_data_t um_slot_tc[UM_MAX_CPUS];
static uint64_t um_slot_tc_deadline[UM_MAX_CPUS];
static uint32_t um_slot_tc_armed[UM_MAX_CPUS];
static uint64_t um_slot_tc_arms, um_slot_tc_fires, um_slot_tc_late_sum_ns, um_slot_tc_late_max_ns;
static uint64_t um_slot_tc_late_over1ms;
/* level 2: spin-then-yield (um_lock_spin_timebase) */
static void   (*um_lock_yield_fn)(void);
static uint32_t um_lock_yield = 1;        /* boot-arg um_lock_yield=0: spin as stock (for an A/B comparison) */
static uint64_t um_spin_last[UM_MAX_CPUS], um_spin_start[UM_MAX_CPUS];
static uint64_t um_spin_gap_abs, um_spin_yield_abs;
static uint64_t um_lock_yields;
uint32_t um_lock_snoop_spins = 1000;     /* = i386 LOCK_SNOOP_SPINS; level >= 2 with yield: um_lock_snoop (100) */

/* census (machdep.um.slot) */
static uint64_t um_slot_claims[UM_MAX_CPUS];
static uint64_t um_slot_conflicts;        /* entry found its slot busy in the kernel's view */
static uint64_t um_slot_bad;              /* entry for a vCPU slot or one out of range */
static uint64_t um_slot_early;            /* entry before the callout thread existed */
static uint64_t um_slot_mismatch;         /* cpu_number() / current_thread() / levels wrong inside the callout */
static uint64_t um_slot_max_ns, um_slot_sum_ns;
static uint64_t um_slot_lw_max, um_slot_lw_sum, um_slot_lh_max;   /* level >= 2: um_slot_lock acquire wait / hold */
static uint64_t um_slot_lw_hist[28];     /* acquire waits by log2 ns */
static uint64_t um_slot_lw_n, um_slot_lw_over1ms, um_slot_ms_abs;   /* exact count at the 1 ms gate */
static uint64_t um_slot_hist[28];        /* level >= 2: callouts by log2 duration (bucket b: < 2^b ns) */
static uint32_t um_slot_busy[UM_MAX_CPUS];
static uint64_t um_slot_kb_claims, um_slot_kb_relbad;   /* kernel halves: slot claims; releases with a dirty slot */
static uint64_t um_slot_kb_smrbad;   /* kernel halves: releases with a sleepable SMR section still queued on the slot */
static uint32_t um_slot_last;             /* last slot used */
static size_t   um_slot_lq_freed;         /* oslog queue bytes returned from never-booted slots */
size_t um_lq_trim_cpu(int cpu);           /* ../um_w_log_queue.c */
static uint64_t um_slot_lock_seq;         /* bumped under um_slot_lock by callouts and by um_slot_selftest */
SCALABLE_COUNTER_DEFINE(um_slot_counter);
decl_simple_lock_data(static, um_slot_lock);
/* a ticket lock taken by every stress entry at level >= 2 (lck_is_pv from has_lock_pv at init) */
static hw_lck_ticket_t um_slot_tlock;
static uint64_t um_slot_tseq, um_slot_tw_n, um_slot_tw_sum, um_slot_tw_max, um_slot_tw_over1ms;

/* ---------- early boot-arg scan (before PE_parse_boot_argn works) ---------- */
static bool
um_slot_arg_u32(const char *s, const char *key, uint32_t *out)
{
	size_t kl = 0;

	if (s == NULL) {
		return false;
	}
	while (key[kl] != '\0') {
		kl++;
	}
	for (const char *p = s; *p != '\0';) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		const char *w = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
		size_t i = 0;
		while (i < kl && w + i < p && w[i] == key[i]) {
			i++;
		}
		if (i == kl && w + kl < p && w[kl] == '=') {
			uint32_t v = 0;
			for (const char *d = w + kl + 1; d < p && *d >= '0' && *d <= '9'; d++) {
				v = v * 10u + (uint32_t)(*d - '0');
			}
			*out = v;
			return true;
		}
	}
	return false;
}

void
um_slot_attach(const struct um_boot_info *bi)
{
	uint32_t lvl = 0;
	/* the slot fields of struct um_boot_ext (include/um/hostops.h): present when the host built them */
	bool host_on = UM_BEXT_HAS(slot_ops) && um_bext->nslots != 0;

	um_nslots = um_ncpus;
	um_allow_cpus = 0;
	/* boot_ext tunables first, then the boot-args, like PE_parse_boot_argn */
	if (!um_slot_arg_u32(um_boot_ext_args(), "um_shape_b", &lvl)) {
		(void)um_slot_arg_u32(bi->boot_args, "um_shape_b", &lvl);
	}
	if (lvl == 0) {
		if (host_on) {
			um_early_puts("xnu-um: shape B: host has XNU_UM_SHAPE_B=1 but no um_shape_b boot-arg: off\n");
		}
		return;
	}
	if (!host_on) {
		um_early_puts("xnu-um: shape B: um_shape_b set but the host has no XNU_UM_SHAPE_B=1: off\n");
		return;
	}
	if (um_bext->nslots <= um_ncpus || um_bext->nslots > UM_MAX_CPUS || um_bext->slot_ops == NULL ||
	    um_bext->slot_ops->size < sizeof(struct um_slot_ops)) {
		um_early_puts("xnu-um: shape B: bad host slot parameters: off\n");
		return;
	}
	um_shape_b = (int)lvl;
	/* the host built a struct um_slot_ops_b1 (hostops_b.h); its added fields are checked with UM_SLOT_OPS_HAS */
	um_slot_ops = (const struct um_slot_ops_b1 *)(const void *)um_bext->slot_ops;
	um_nslots = um_bext->nslots;
	um_allow_cpus = um_bext->allow_cpus;
	/*
	 * Never below the boot vCPUs: those always run, and host_info max_cpus sizes per-cpu arrays indexed by
	 * cpu_number() (vm_compressor scratch buffers). A cgroup cpu.max below um_ncpus throttles on the
	 * host side; it does not hide boot vCPUs.
	 */
	if (um_allow_cpus < um_ncpus) {
		um_allow_cpus = um_ncpus;
	}
	if (um_allow_cpus > um_nslots) {
		um_allow_cpus = um_nslots;
	}
	for (uint32_t i = um_ncpus; i < um_nslots; i++) {
		um_vcpus[i].sh = &bi->cpus[i];
		um_vcpus[i].index = i;
		um_vcpus[i].started = 0;
		um_vcpus[i].timer_deadline_abs = UINT64_MAX;
		um_vcpus[i].running_uthread = 0;
		bi->cpus[i].irq_enabled = 0;   /* a slot never takes interrupts */
	}
	um_early_putx("xnu-um: shape B: slots ", um_nslots);
	um_early_putx("xnu-um: shape B: user-visible cpus ", um_allow_cpus);
	if (um_shape_b >= UM_SHAPE_B1) {
		/* a 4-thread memory-pressure run with paired halves did not finish under contention (shared slot); the cause
		 * is not proven (a per-address-space lock spin in um_pmap.c is suspected) */
		um_early_puts("xnu-um: WARNING: shape B is experimental: a memory-pressure test did not finish in 900 s "
		    "in this kernel (cause not proven)\n");
	}
}

/* ---------- the entry ---------- */
/* fn(a, b) on the stack whose top is `top` (16-byte aligned below it), back on the caller's stack after */
void um_slot_on_stack(void (*fn)(uint32_t, uint32_t), uint32_t a, uint32_t b, uintptr_t top);
__asm__(
	".text\n"
	".p2align 4\n"
	"_um_slot_on_stack:\n"
	"	pushq %rbp\n"
	"	movq %rsp, %rbp\n"
	"	movq %rcx, %rsp\n"
	"	andq $-16, %rsp\n"
	"	movq %rdi, %rax\n"
	"	movl %esi, %edi\n"
	"	movl %edx, %esi\n"
	"	callq *%rax\n"
	"	movq %rbp, %rsp\n"
	"	popq %rbp\n"
	"	retq\n");

static void
um_slot_callout(uint32_t slot, uint32_t kind)
{
	cpu_data_t *cdp = current_cpu_datap();
	uint64_t t0 = mach_absolute_time();
	thread_t want = um_slot_stress ? um_slot_threads[slot] : um_slot_thread;

	/* interrupt context, like um_intr.c's dispatch: no preemption, no blocking */
	cdp->cpu_preemption_level++;
	cdp->cpu_interrupt_level++;
	if ((uint32_t)cpu_number() != slot || current_thread() != want ||
	    get_preemption_level() != 1 || get_interrupt_level() != 1 || cdp->cpu_running) {
		os_atomic_inc(&um_slot_mismatch, relaxed);
	}
	counter_inc_preemption_disabled(&um_slot_counter);
	uint64_t v = um_slot_pc[slot];
	for (int i = 0; i < (kind == UM_SLOT_KIND_STRESS ? 256 : 1); i++) {
		__builtin_ia32_pause();
	}
	um_slot_pc[slot] = v + 1;
	if (um_shape_b >= UM_SHAPE_B1 && kind == UM_SLOT_KIND_TIMER &&
	    os_atomic_cmpxchg(&um_slot_tc_armed[slot], 0, 1, relaxed)) {
		/* criterion 3 without load: every timer probe arms its slot's timer 1 ms ahead (one in flight) */
		uint64_t ahead;
		nanoseconds_to_absolutetime(1000000, &ahead);
		um_slot_tc_deadline[slot] = mach_absolute_time() + ahead;
		os_atomic_inc(&um_slot_tc_arms, relaxed);
		(void)timer_call_enter(&um_slot_tc[slot], um_slot_tc_deadline[slot], TIMER_CALL_SYS_CRITICAL);
	}
	if (um_shape_b >= UM_SHAPE_B1 && kind == UM_SLOT_KIND_STRESS) {
		/* SMR sections are thread context in XNU (smr_enter asserts !ml_at_interrupt_context()): drop the
		   callout's interrupt level around it, as a kernel half on this slot would run */
		cdp->cpu_interrupt_level--;
		smr_enter(&um_slot_smr);
		__builtin_ia32_pause();
		smr_leave(&um_slot_smr);
		cdp->cpu_interrupt_level++;
		if (um_slot_tlk) {
			uint64_t ta = mach_absolute_time();
			hw_lck_ticket_lock(&um_slot_tlock, LCK_GRP_NULL);
			uint64_t tw = mach_absolute_time() - ta;
			um_slot_tseq++;
			um_slot_tw_n++;
			um_slot_tw_sum += tw;
			if (tw > um_slot_tw_max) {
				um_slot_tw_max = tw;
			}
			if (tw > um_slot_ms_abs) {
				um_slot_tw_over1ms++;
			}
			hw_lck_ticket_unlock(&um_slot_tlock);
		}
		if ((v & 63) == 0 && os_atomic_cmpxchg(&um_slot_tc_armed[slot], 0, 1, relaxed)) {
			uint64_t ahead;
			nanoseconds_to_absolutetime(1000000, &ahead);
			um_slot_tc_deadline[slot] = mach_absolute_time() + ahead;
			os_atomic_inc(&um_slot_tc_arms, relaxed);
			(void)timer_call_enter(&um_slot_tc[slot], um_slot_tc_deadline[slot], TIMER_CALL_SYS_CRITICAL);
		}
	}
	uint64_t tl0 = um_shape_b >= UM_SHAPE_B1 ? mach_absolute_time() : 0;
	simple_lock(&um_slot_lock, LCK_GRP_NULL);
	uint64_t tl1 = tl0 ? mach_absolute_time() : 0;
	um_slot_lock_seq++;
	um_slot_claims[slot]++;
	um_slot_kind[kind == UM_SLOT_KIND_STRESS]++;
	um_slot_last = slot;
	if (tl0) {
		uint64_t w = tl1 - tl0;
		um_slot_lw_n++;
		um_slot_lw_sum += w;
		if (w > um_slot_ms_abs) {
			um_slot_lw_over1ms++;
		}
		if (w > um_slot_lw_max) {
			um_slot_lw_max = w;
		}
		um_slot_lw_hist[w ? (64u - (uint32_t)__builtin_clzll(w) < 27 ? 64u - (uint32_t)__builtin_clzll(w) : 27) : 0]++;
	}
	simple_unlock(&um_slot_lock);
	if (tl0) {
		uint64_t h = mach_absolute_time() - tl1;
		if (h > um_slot_lh_max) {
			um_slot_lh_max = h;            /* hold time, includes a Linux preemption of the holder */
		}
	}
	uint64_t dt = mach_absolute_time() - t0;
	os_atomic_add(&um_slot_sum_ns, dt, relaxed);
	if (dt > um_slot_max_ns) {
		um_slot_max_ns = dt;           /* one writer at a time per slot; approximate max is fine */
	}
	if (um_shape_b >= UM_SHAPE_B1) {
		uint32_t b = dt ? 64u - (uint32_t)__builtin_clzll(dt) : 0;
		os_atomic_inc(&um_slot_hist[b < 27 ? b : 27], relaxed);
	}
	cdp->cpu_interrupt_level--;
	cdp->cpu_preemption_level--;
}

/* 3: a timer armed on a slot went to cpu 0's queue (timer_queue_assign: not cpu_running) without reprogramming
   cpu 0. If it is earlier than cpu 0's programmed deadline, cpu 0 rescans its queue. Our enqueue happened before
   this read on this thread; a later recompute on cpu 0 includes it. */
static void
um_slot_tnote_rescan(cpu_data_t *cdp)
{
	uint32_t slot = (uint32_t)cdp->cpu_number;
	uint64_t d = um_slot_tnote[slot];
	if (d != 0) {
		um_slot_tnote[slot] = 0;
		if (um_slot_tkick && d < cpu_datap(0)->rtclock_timer.deadline) {
			os_atomic_inc(&um_slot_trescan, relaxed);
			mp_cpus_call(cpu_to_cpumask(0), NOSYNC, timer_queue_expire_rescan, NULL);
		}
	}
}

/* entry criteria 3 and 4, on the slot after the entry's kernel code returned (the release path) */
static void
um_slot_exit_check(cpu_data_t *cdp, thread_t th)
{
	/* 4: what a release must leave behind; a dirty slot would leak into the next borrower */
	if (cdp->cpu_preemption_level != 0 || cdp->cpu_interrupt_level != 0 || cdp->cpu_signals != 0 ||
	    cdp->cpu_active_thread != th || smr_entered(&um_slot_smr)) {
		os_atomic_inc(&um_slot_relbad, relaxed);
	}
	um_slot_tnote_rescan(cdp);
}

extern uint64_t um_smr_barrier_slot_count(void);   /* um_w_smr.c */

/*
 * A stackshot or the debugger halts the running CPUs (mp_kdp_enter: an IPI to each, cpu_running only) and then clears
 * not_in_kdp for the whole kernel: lookups skip their locks, others assert. A half's slot is not cpu_running and got no
 * IPI, so its thread went on inside the kernel and met that state (vm_map_region_recurse_64: assert(not_in_kdp)).
 * So: um_slot_dbg_stop (um_w_debug.c, before mp_kdp_enter: the vCPUs still run) raises um_slot_dbg_want and waits until
 * no slot is in kernel code; a half that comes back to a slot waits here (busy = 2) until um_slot_dbg_go. User code goes
 * on running. A half may spin on something the caller holds (interrupts are off there, mp_rendezvous_lock is taken), so
 * the wait is bounded; then a stackshot is refused (KERN_OPERATION_TIMED_OUT, XNU's own error path) and never runs beside
 * a half. A panic goes on. A half that blocks on a mutex gives its slot up first, so it does not count; a half held back
 * here may own a mutex, which nobody in the debugger takes. The busy word is set by a locked cmpxchg before want is read,
 * and want is raised before busy is read, so one side always sees the other.
 */
#define UM_SLOT_DBG_US 200000u
static uint32_t um_slot_dbg_want;
static uint32_t um_slot_dbg_slot;     /* the slot the last refusal waited for */
static uint64_t um_slot_dbg_n, um_slot_dbg_late, um_slot_dbg_held;   /* stops, timed out, halves held back */
static uint64_t um_slot_dbg_max;      /* longest wait (abs) */

bool um_slot_dbg_stop(bool is_stackshot);
void um_slot_dbg_go(void);

static void
um_slot_dbg_wait(uint32_t slot)
{
	os_atomic_inc(&um_slot_dbg_held, relaxed);
	do {
		os_atomic_store(&um_slot_busy[slot], 2, seq_cst);
		while (os_atomic_load(&um_slot_dbg_want, seq_cst) != 0) {
			if (UM_SLOT_OPS_HAS(um_slot_ops, host_yield)) {
				um_slot_ops->host_yield();
			} else {
				__builtin_ia32_pause();
			}
		}
		os_atomic_store(&um_slot_busy[slot], 1, seq_cst);
	} while (os_atomic_load(&um_slot_dbg_want, seq_cst) != 0);
}

/* interrupts masked, one caller at a time (DebuggerLock). false = refused, nothing is stopped */
bool
um_slot_dbg_stop(bool is_stackshot)
{
	if (um_shape_b < UM_SHAPE_B1 || um_slot_ops == NULL) {
		return true;
	}
	const uint32_t me = (uint32_t)cpu_number();
	uint64_t t0 = mach_absolute_time(), lim, dt;
	bool late = false;

	nanoseconds_to_absolutetime(UM_SLOT_DBG_US * 1000ull, &lim);
	os_atomic_inc(&um_slot_dbg_want, seq_cst);
	if (me >= um_ncpus) {
		os_atomic_store(&um_slot_busy[me], 2, seq_cst);     /* a second caller must not wait for this one */
	}
	for (uint32_t i = um_ncpus; i < um_nslots && !late; i++) {
		while (os_atomic_load(&um_slot_busy[i], seq_cst) == 1) {
			__builtin_ia32_pause();
			if (mach_absolute_time() - t0 > lim) {
				late = true;
				um_slot_dbg_slot = i;
				break;
			}
		}
	}
	dt = mach_absolute_time() - t0;
	um_slot_dbg_n++;
	um_slot_dbg_late += late;
	if (dt > um_slot_dbg_max) {
		um_slot_dbg_max = dt;
	}
	if (late) {
		kprintf("xnu-um: %s: a kernel half on slot %u did not leave the kernel in %u us (%llu times so far): %s\n",
		    is_stackshot ? "stackshot" : "debugger", um_slot_dbg_slot, UM_SLOT_DBG_US, um_slot_dbg_late,
		    is_stackshot ? "refused" : "going on");
		if (is_stackshot) {
			um_slot_dbg_go();
			return false;
		}
	}
	return true;
}

void
um_slot_dbg_go(void)
{
	if (um_shape_b < UM_SHAPE_B1 || um_slot_ops == NULL) {
		return;
	}
	const uint32_t me = (uint32_t)cpu_number();

	os_atomic_dec(&um_slot_dbg_want, seq_cst);
	if (me >= um_ncpus) {
		um_slot_dbg_wait(me);           /* another caller may still be at it */
	}
}

/* kernel halves (um_kb.h): a kernel thread's host thread claims a slot for as long as the thread runs */
uint32_t
um_slot_kb_claim(void)
{
	uint32_t slot = um_slot_ops->slot_claim(UM_SLOT_LOCKED);   /* waits; aborts on misuse; never a vCPU slot */

	if (!os_atomic_cmpxchg(&um_slot_busy[slot], 0, 1, acquire)) {
		os_atomic_inc(&um_slot_conflicts, relaxed);
	}
	if (__improbable(os_atomic_load(&um_slot_dbg_want, seq_cst) != 0)) {
		um_slot_dbg_wait(slot);
	}
	os_atomic_inc(&um_slot_kb_claims, relaxed);
	um_x86_set_gsbase((uint64_t)(uintptr_t)cpu_datap((int)slot));
	return slot;
}

/*
 * A slot's VM local page queue (vm_fault: up to vm_page_local_q_hard_limit active pages per CPU, moved to the global
 * active queue only by that CPU's own later faults) is not visible to pageout. A vCPU faults often; a slot may not
 * be claimed again for long, so the pages a release leaves there are moved by a thread call 1 s later (trylock, as a
 * fault past the soft limit does). At most one call is pending; idle costs nothing.
 */
static thread_call_t um_slot_lq_tc;
static uint32_t um_slot_lq_armed;
static uint64_t um_slot_lq_drains, um_slot_lq_pages;

static void
um_slot_lq_drain(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	os_atomic_store(&um_slot_lq_armed, 0, relaxed);
	for (uint32_t s = um_ncpus; s < um_nslots && s < zpercpu_count(); s++) {
		uint32_t c = zpercpu_get_cpu(vm_page_local_q, s)->vpl_count;
		if (c != 0) {
			os_atomic_add(&um_slot_lq_pages, c, relaxed);
			os_atomic_inc(&um_slot_lq_drains, relaxed);
			vm_page_reactivate_local(s, FALSE, FALSE);
		}
	}
}

/* um_kb_enable: before the first slot claim */
void um_slot_lq_init(void);
void
um_slot_lq_init(void)
{
	if (vm_page_local_q != NULL) {
		um_slot_lq_tc = thread_call_allocate_with_options(um_slot_lq_drain, NULL, THREAD_CALL_PRIORITY_KERNEL,
		    THREAD_CALL_OPTIONS_ONCE);
	}
}

static inline void
um_slot_lq_note(uint32_t slot)
{
	if (um_slot_lq_tc != NULL && slot < zpercpu_count() && zpercpu_get_cpu(vm_page_local_q, slot)->vpl_count != 0 &&
	    os_atomic_load(&um_slot_lq_armed, relaxed) == 0 && os_atomic_xchg(&um_slot_lq_armed, 1, relaxed) == 0) {
		thread_call_enter_delayed_with_leeway(um_slot_lq_tc, NULL,
		    mach_absolute_time() + NSEC_PER_SEC, 100 * NSEC_PER_MSEC, THREAD_CALL_DELAY_LEEWAY);
	}
}

/* the slot's thread is about to be handed to someone who may run or free it (terminate queue, run queue). What the
   slot still does in the kernel (the wakeup, the release) must have a live current_thread(), as after a stock context
   switch: thread_unblock's current_proc() on a freed thread is a zone_require_ro panic */
void um_slot_kb_park(uint32_t slot);
void
um_slot_kb_park(uint32_t slot)
{
	if (um_slot_parked[slot] != THREAD_NULL) {
		cpu_datap((int)slot)->cpu_active_thread = um_slot_parked[slot];
	}
}

/* machdep.um.slot "parked N bad M": how many placeholders are not what they must be: a kernel task thread that waits for
   ever, on no queue, bound to nothing, without locks, stack or CPU time (racy read: all fields are constant when M is 0) */
extern void *get_bsdtask_info(task_t t);
uint32_t um_slot_parked_bad(uint32_t *n);
uint32_t
um_slot_parked_bad(uint32_t *n)
{
	uint32_t bad = 0;

	*n = 0;
	for (uint32_t i = um_ncpus; i < um_nslots; i++) {
		thread_t th = um_slot_parked[i];
		if (th == THREAD_NULL) {
			continue;
		}
		++*n;
		thread_ro_t ro = get_thread_ro(th);
		uint32_t w = (ro->tro_task != kernel_task) << 0 | (ro->tro_proc != get_bsdtask_info(kernel_task)) << 1 |
		    (th->state != (TH_WAIT | TH_UNINT)) << 2 | (th->__runq.runq != PROCESSOR_NULL) << 3 |
		    (th->bound_processor != PROCESSOR_NULL) << 4 | (th->rwlock_count != 0) << 5 |
		    (th->kernel_stack != 0) << 6 | (recount_thread_time_mach(th) != 0) << 7 |
		    (th->started != 0) << 8 | (th->map != kernel_map) << 9 | (th->wait_timer_armed != 0) << 10;
		if (w != 0) {
			if (bad++ == 0) {
				printf("xnu-um: slot %u: placeholder thread not as expected: 0x%x\n", i, w);
			}
		}
	}
	return bad;
}

/* the half's thread has left the slot (parked, terminated or moved to a vCPU); interrupts masked */
void
um_slot_kb_release(uint32_t slot)
{
	cpu_data_t *cdp = cpu_datap((int)slot);

	if (cdp->cpu_preemption_level != 0 || cdp->cpu_interrupt_level != 0 || cdp->cpu_signals != 0 ||
	    um_irq_enabled() || smr_entered(&um_slot_smr)) {
		os_atomic_inc(&um_slot_kb_relbad, relaxed);
	}
	if (um_smr_slot_release_check()) {   /* also acks a section waiter: the IPI to this slot was dropped */
		os_atomic_inc(&um_slot_kb_smrbad, relaxed);
	}
	um_slot_lq_note(slot);
	um_slot_tnote_rescan(cdp);
	cdp->cpu_active_thread = THREAD_NULL;
	cdp->cpu_pending_ast = AST_NONE;     /* per-thread ASTs went with the thread; ast_context() at the next claim */
	um_x86_set_gsbase(0);
	os_atomic_store(&um_slot_busy[slot], 0, release);
	um_slot_ops->slot_release(slot);
}

/*
 * um_kb_keep: keep instead of release. What a release closes is closed here too (checks, SMR release check and ack, local page
 * queue note, timer rescan, %gs, busy). cpu_data's active thread and pending ASTs stay: a reclaim that succeeds proves that
 * nobody had the slot since, and whoever takes it writes its own over them.
 */
void
um_slot_kb_keep(uint32_t slot, bool checks)
{
	cpu_data_t *cdp = cpu_datap((int)slot);

	if (checks) {
		if (cdp->cpu_preemption_level != 0 || cdp->cpu_interrupt_level != 0 || cdp->cpu_signals != 0 ||
		    um_irq_enabled() || smr_entered(&um_slot_smr)) {
			os_atomic_inc(&um_slot_kb_relbad, relaxed);
		}
		if (um_smr_slot_release_check()) {
			os_atomic_inc(&um_slot_kb_smrbad, relaxed);
		}
	} else {
		/* the IPI of a section waiter to this slot was dropped. No fence of its own: um_kb_user_run has just stored in_user
		   seq_cst and no SMR section follows until the reclaim. Do not weaken that store */
		smr_ack_ipi();
	}
	um_slot_lq_note(slot);
	um_slot_tnote_rescan(cdp);
	um_x86_set_gsbase(0);
	os_atomic_store(&um_slot_busy[slot], 0, release);
	um_slot_ops->slot_keep(slot);
}

bool
um_slot_kb_reclaim(uint32_t slot, bool count)
{
	if (!um_slot_ops->slot_reclaim(slot)) {
		return false;
	}
	if (!os_atomic_cmpxchg(&um_slot_busy[slot], 0, 1, acquire)) {
		os_atomic_inc(&um_slot_conflicts, relaxed);
	}
	if (__improbable(os_atomic_load(&um_slot_dbg_want, seq_cst) != 0)) {
		um_slot_dbg_wait(slot);
	}
	if (count) {                    /* a light bind counts in its pair: one shared line less */
		os_atomic_inc(&um_slot_kb_claims, relaxed);
	}
	um_x86_set_gsbase((uint64_t)(uintptr_t)cpu_datap((int)slot));
	return true;
}

/* um_w_smr.c debug check: slot cpu is claimed and the calling thread is its active thread (vCPUs: always) */
bool
um_slot_owned(uint32_t cpu)
{
	if (cpu < um_ncpus) {
		return true;
	}
	return cpu < UM_MAX_CPUS && os_atomic_load(&um_slot_busy[cpu], relaxed) != 0 &&
	       cpu_datap((int)cpu)->cpu_active_thread == current_thread();
}

void
um_slot_kb_tnote(void)
{
	cpu_data_t *cdp = current_cpu_datap();

	if (!cdp->cpu_running) {
		um_slot_tnote_rescan(cdp);
	}
}

static void
um_slot_tc_fire(timer_call_param_t p0, __unused timer_call_param_t p1)
{
	uint32_t slot = (uint32_t)(uintptr_t)p0;
	uint64_t now = mach_absolute_time(), late = 0;

	if (now > um_slot_tc_deadline[slot]) {
		absolutetime_to_nanoseconds(now - um_slot_tc_deadline[slot], &late);
	}
	os_atomic_inc(&um_slot_tc_fires, relaxed);
	os_atomic_add(&um_slot_tc_late_sum_ns, late, relaxed);
	if (late > um_slot_tc_late_max_ns) {
		um_slot_tc_late_max_ns = late;
	}
	if (late > 1000000) {
		os_atomic_inc(&um_slot_tc_late_over1ms, relaxed);
	}
	os_atomic_store(&um_slot_tc_armed[slot], 0, relaxed);
}

/* entry criterion 1: cpu_topology_sort() runs processor_init / smr_cpu_init only for i < machine_info.max_cpus
   (the started vCPUs); the never-started slots get the same here, in the boot pset (one package, one LLC). Then a
   slot's processor_t, recount and SMR worker are real: smr_call / smr_barrier / recount on a slot work. */
extern void cpu_desc_init(cpu_data_t *cdp);   /* i386/mp_desc.c */
extern void um_pmap_slot_cpu_init(cpu_data_t *cdp);   /* um_pmap.c */

void
um_slot_topology_init(void)
{
	if (um_shape_b < UM_SHAPE_B1) {
		return;
	}
	processor_set_t pset = processor_pset(master_processor);
	for (uint32_t i = (uint32_t)machine_info.max_cpus; i < um_nslots; i++) {
		cpu_data_t *cdp = cpu_datap((int)i);
		if (cdp == NULL || cdp->cpu_processor == PROCESSOR_NULL) {
			continue;
		}
		processor_init(cdp->cpu_processor, (int)i, pset);
		smr_cpu_init(processor_array[i]);
		/* the descriptor tables intel_startCPU builds for a CPU it starts (per-CPU GDT / LDT / TSS copies): kernel
		   code on a slot reads them (machine_thread_create: gdt_desc_p(USER_DS)); a never-started slot had none */
		cpu_desc_init(cdp);
		um_pmap_slot_cpu_init(cdp);     /* and pmap_cpu_init's fields (kernel cr3, task map) */
		/* and cpu_init's cpu_type / cpu_subtype: exec on a slot (user halves) grades binaries by them
		   (grade_binary -> cpu_subtype() = current_cpu_datap()->cpu_subtype; 0 = EBADARCH) */
		cdp->cpu_type = cpuid_cputype();
		cdp->cpu_subtype = cpuid_cpusubtype();
		cdp->cpu_threadtype = cpu_datap(0)->cpu_threadtype;
		um_slot_procinit++;
	}
	if (um_shape_b >= UM_SHAPE_B1) {
		/* the started-CPU path writes these (cpu_data_alloc, cpu_desc_init, pmap_cpu_init, cpu_init): a zero or a
		   different value on a slot fails silently (EBADARCH on exec was one) */
		cpu_data_t *c0 = cpu_datap(0);
		uint32_t bad = 0, n = 0;
		for (uint32_t i = (uint32_t)machine_info.max_cpus; i < um_nslots; i++) {
			cpu_data_t *cdp = cpu_datap((int)i);
			if (cdp == NULL || cdp->cpu_processor == PROCESSOR_NULL) {
				continue;
			}
			n++;
#define UM_SLOT_CK(cond, what) do { if (!(cond)) { bad++; printf("xnu-um: shape B slot check: slot %u: %s\n", i, what); } } while (0)
			UM_SLOT_CK(cdp->cpu_type == c0->cpu_type, "cpu_type");
			UM_SLOT_CK(cdp->cpu_subtype == c0->cpu_subtype, "cpu_subtype");
			UM_SLOT_CK(cdp->cpu_threadtype == c0->cpu_threadtype, "cpu_threadtype");
			UM_SLOT_CK(cdp->cpu_this == cdp && cdp->cpu_number == (int)i, "cpu_this / cpu_number");
			UM_SLOT_CK(cdp->cpu_int_stack_top != 0 && cdp->cpu_desc_tablep != NULL, "interrupt stack / descriptor table");
			UM_SLOT_CK(cdp->cpu_kernel_cr3 == c0->cpu_kernel_cr3 && cdp->cpu_task_map == c0->cpu_task_map, "pmap fields");
			UM_SLOT_CK(processor_array[i] == cdp->cpu_processor, "processor_array");
#undef UM_SLOT_CK
		}
		printf("xnu-um: shape B slot check: %u slots, %u mismatches against cpu 0\n", n, bad);
	}
}

void
um_slot_timer_note(uint64_t deadline)
{
	uint32_t slot = (uint32_t)cpu_number();

	if (slot < UM_MAX_CPUS && (um_slot_tnote[slot] == 0 || deadline < um_slot_tnote[slot])) {
		um_slot_tnote[slot] = deadline;
	}
}

#if XNU_UM_TESTS
/* who waits: the return addresses above each yield, counted (machdep.um.yieldpc). Racy inserts may split a row, no
   more */
#define UM_YPC_N 1024u
#define UM_YPC_D 6u
static struct { uint64_t key, n; uint32_t pc[UM_YPC_D]; } um_ypc[UM_YPC_N];
static uint64_t um_ypc_lost;

static void __attribute__((noinline))
um_ypc_note(void)
{
	const uint64_t *fp = __builtin_frame_address(0), base = um_bi.kernel_va;
	const uint64_t lo = (uint64_t)(uintptr_t)fp;
	uint32_t pc[UM_YPC_D] = { 0 };
	uint64_t k = 14695981039346656037ull;

	for (uint32_t i = 0; i < UM_YPC_D; i++) {
		pc[i] = (uint32_t)(fp[1] - base);
		k = (k ^ pc[i]) * 1099511628211ull;
		const uint64_t nx = fp[0];
		if (nx <= (uint64_t)(uintptr_t)fp || nx - lo > 8192 || (nx & 7) != 0) {
			break;
		}
		fp = (const uint64_t *)(uintptr_t)nx;
	}
	k |= 1;
	for (uint32_t i = 0; i < 32; i++) {
		const uint32_t s = (uint32_t)((k >> 32) + i) & (UM_YPC_N - 1);
		uint64_t have = os_atomic_load(&um_ypc[s].key, relaxed);
		if (have == 0 && os_atomic_cmpxchg(&um_ypc[s].key, 0, k, relaxed)) {
			for (uint32_t j = 0; j < UM_YPC_D; j++) {
				um_ypc[s].pc[j] = pc[j];
			}
			have = k;
		}
		if (have == k || os_atomic_load(&um_ypc[s].key, relaxed) == k) {
			os_atomic_inc(&um_ypc[s].n, relaxed);
			return;
		}
	}
	os_atomic_inc(&um_ypc_lost, relaxed);
}

/* "lost N" then "count:offset,offset,..." per row above one part in 500; the counts start again */
int um_ypc_read(char *buf, int len);
int
um_ypc_read(char *buf, int len)
{
	uint64_t sum = 0;
	int n = snprintf(buf, (size_t)len, "lost %llu", os_atomic_xchg(&um_ypc_lost, 0, relaxed));

	for (uint32_t s = 0; s < UM_YPC_N; s++) {
		sum += um_ypc[s].n;
	}
	for (uint32_t s = 0; s < UM_YPC_N; s++) {
		const uint64_t c = os_atomic_xchg(&um_ypc[s].n, 0, relaxed);
		if (c > sum / 500 && n < len - 100) {
			n += snprintf(buf + n, (size_t)(len - n), " %llu:%x,%x,%x,%x,%x,%x", c,
			    um_ypc[s].pc[0], um_ypc[s].pc[1], um_ypc[s].pc[2],
			    um_ypc[s].pc[3], um_ypc[s].pc[4], um_ypc[s].pc[5]);
		}
	}
	return n + snprintf(buf + n, (size_t)(len - n), " all %llu", sum);
}
#endif /* XNU_UM_TESTS */

/* hw_spin_should_keep_spinning reads the timebase once per spin iteration (well under 1 us apart). A gap above
   2 us starts a new spin; 5 us into one, yield the host CPU, then count again. Every XNU spin loop goes through it:
   hw_lock / lck_spin / simple_lock, lck_ticket, bit locks, hw_wait_while_equals. */
uint64_t
um_lock_spin_timebase(void)
{
	uint64_t now = ml_get_timebase();

	if (__improbable(um_lock_yield_fn != NULL)) {
		uint32_t c = (uint32_t)cpu_number();
		if (c < UM_MAX_CPUS) {
			if (now - um_spin_last[c] > um_spin_gap_abs) {
				um_spin_start[c] = now;
			} else if (now - um_spin_start[c] > um_spin_yield_abs) {
				um_spin_start[c] = now;
				os_atomic_inc(&um_lock_yields, relaxed);
#if XNU_UM_TESTS
				um_ypc_note();
#endif
				um_lock_yield_fn();
			}
			um_spin_last[c] = now;
		}
	}
	return now;
}

uint64_t
um_slot_cap_user(uint64_t x)
{
	return (um_shape_b >= UM_SHAPE_B1 && um_allow_cpus != 0 && x > um_allow_cpus) ? um_allow_cpus : x;
}

uint32_t
um_slot_wait_user_cpus(void)
{
	unsigned int n = ml_wait_max_cpus();

	return um_shape_b >= UM_SHAPE_B1 ? um_slot_user_cpus(n) : n;   /* level 1: unchanged */
}

uint32_t
um_slot_host_processor_count(void)
{
	return um_shape_b >= UM_SHAPE_B1 ? um_ncpus : processor_count;
}

static void
um_slot_entry(uint32_t slot, uint32_t kind)
{
	if (slot < um_ncpus || slot >= um_nslots ||
	    (kind != UM_SLOT_KIND_TIMER && !(kind == UM_SLOT_KIND_STRESS && um_slot_stress))) {
		os_atomic_inc(&um_slot_bad, relaxed);
		return;
	}
	if (!os_atomic_cmpxchg(&um_slot_busy[slot], 0, 1, acquire)) {
		os_atomic_inc(&um_slot_conflicts, relaxed);
		return;
	}
	cpu_data_t *cdp = cpu_datap((int)slot);
	thread_t th = um_slot_stress ? um_slot_threads[slot] : um_slot_thread;
	if (cdp == NULL || th == THREAD_NULL) {
		os_atomic_inc(&um_slot_early, relaxed);
		os_atomic_store(&um_slot_busy[slot], 0, release);
		return;
	}
	um_x86_set_gsbase((uint64_t)(uintptr_t)cdp);
	cdp->cpu_active_thread = th;
	um_slot_on_stack(um_slot_callout, slot, kind, cdp->cpu_int_stack_top);
	if (um_shape_b >= UM_SHAPE_B1) {
		um_slot_exit_check(cdp, th);
	}
	cdp->cpu_active_thread = THREAD_NULL;
	um_x86_set_gsbase(0);
	os_atomic_store(&um_slot_busy[slot], 0, release);
}

static void
um_slot_thread_never(__unused void *arg, __unused wait_result_t wr)
{
	panic("xnu-um: the slot callout thread was dispatched");
}

void
um_slot_cpus_registered(void)
{
	thread_t th;
	uint32_t ip = 0;

	if (PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) && ip != 0 && um_ip_refusal() != NULL) {
		printf("xnu-um: inproc off: %s\n", um_ip_refusal());
	}
	if (um_shape_b == 0 || um_slot_live) {
		return;
	}
	simple_lock_init(&um_slot_lock, 0);
	/* the boot gave every per-CPU oslog queue 9 x 32 KiB; a slot keeps the minimum 2 (grows on demand) */
	for (uint32_t i = um_ncpus; i < um_nslots; i++) {
		um_slot_lq_freed += um_lq_trim_cpu((int)i);
	}
	/* never started (not runnable): it only gives host-originated callouts a current_thread() */
	if (kernel_thread_create(um_slot_thread_never, NULL, MAXPRI_KERNEL, &th) != KERN_SUCCESS) {
		printf("xnu-um: shape B: no callout thread; slot entries stay off\n");
		return;
	}
	thread_set_thread_name(th, "um_slot_callout");
	um_slot_thread = th;          /* the reference is kept for the kernel's lifetime */
	if (!PE_parse_boot_argn("um_slot_stress", &um_slot_stress, sizeof(um_slot_stress))) {
		um_slot_stress = 0;
	}
	if (um_slot_stress) {
		for (uint32_t i = um_ncpus; i < um_nslots; i++) {
			if (kernel_thread_create(um_slot_thread_never, NULL, MAXPRI_KERNEL, &um_slot_threads[i]) != KERN_SUCCESS) {
				printf("xnu-um: shape B: no stress callout thread for slot %u; stress entries stay off\n", i);
				um_slot_stress = 0;
				break;
			}
			thread_set_thread_name(um_slot_threads[i], "um_slot_stress");
		}
	}
	if (um_shape_b >= UM_SHAPE_B1) {
		nanoseconds_to_absolutetime(1000000, &um_slot_ms_abs);
		hw_lck_ticket_init(&um_slot_tlock, LCK_GRP_NULL);
		(void)PE_parse_boot_argn("um_slot_tlk", &um_slot_tlk, sizeof(um_slot_tlk));
		if (!PE_parse_boot_argn("um_slot_tkick", &um_slot_tkick, sizeof(um_slot_tkick))) {
			um_slot_tkick = 1;
		}
		for (uint32_t i = um_ncpus; i < um_nslots; i++) {
			timer_call_setup(&um_slot_tc[i], um_slot_tc_fire, (timer_call_param_t)(uintptr_t)i);
		}
		if (!PE_parse_boot_argn("um_lock_yield", &um_lock_yield, sizeof(um_lock_yield))) {
			um_lock_yield = 1;
		}
		if (um_lock_yield && UM_SLOT_OPS_HAS(um_slot_ops, host_yield)) {
			uint32_t snoop = 100;
			(void)PE_parse_boot_argn("um_lock_snoop", &snoop, sizeof(snoop));
			if (snoop >= 8 && snoop <= 1000) {
				um_lock_snoop_spins = snoop;
			}
			/* a gap longer than any progress-check interval (1000 pauses ~ 50 us) starts a new spin */
			nanoseconds_to_absolutetime(200000, &um_spin_gap_abs);
			nanoseconds_to_absolutetime(5000, &um_spin_yield_abs);
			um_lock_yield_fn = um_slot_ops->host_yield;
		}
		/* criterion 2: every vCPU is started (cpu_topology_start_cpu refuses i >= max_cpus, so this comes
		   after); the ml_wait_max_cpus() waiters are released after this by um_ml_cpus_registered */
		machine_info.max_cpus = (integer_t)um_nslots;
	}
	um_slot_live = true;
	um_slot_ops->set_slot_entry(um_slot_entry);
	printf("xnu-um: shape B level %d: %u slots (%u vCPUs started), user-visible cpus %u, oslog trim %lu KiB, "
	    "timer slot entry on%s\n", um_shape_b, um_nslots, um_ncpus, um_allow_cpus, (unsigned long)(um_slot_lq_freed >> 10),
	    um_slot_stress ? ", stress entries on (per-slot callout threads)" : "");
	if (um_shape_b >= UM_SHAPE_B1) {
		printf("xnu-um: shape B entry criteria: %u slot processors initialized, max_cpus %d, timer rescan %s, "
		    "spin-then-yield %s\n", um_slot_procinit, machine_info.max_cpus, um_slot_tkick ? "on" : "off",
		    um_lock_yield_fn ? "on" : "off");
		um_tc_lat_on = true;    /* callout latency histogram (um_w_thread_call.c): the um_kb on / off comparison */
		/* kernel halves: boot-arg um_kb=MASK (default 0 = off); needs the host's kernel-half ops */
		uint32_t kb = 0;
		(void)PE_parse_boot_argn("um_kb", &kb, sizeof(kb));
		char kbu[4];        /* user halves: um_kb_user=NAME alone also turns the halves on (um_kb_enable reads it) */
		if (kb != 0 || PE_parse_boot_arg_str("um_kb_user", kbu, sizeof(kbu))) {
			if (UM_SLOT_OPS_HAS(um_slot_ops, kb_thread_create) && UM_SLOT_OPS_HAS(um_slot_ops, kb_futex_wait) &&
			    UM_SLOT_OPS_HAS(um_slot_ops, kb_futex_wake)) {
				for (uint32_t i = um_ncpus; i < um_nslots; i++) {
					if (kernel_thread_create(um_slot_thread_never, NULL, MAXPRI_KERNEL, &um_slot_parked[i]) != KERN_SUCCESS) {
						panic("xnu-um: no placeholder thread for slot %u", i);
					}
					thread_set_thread_name(um_slot_parked[i], "um_slot_parked");
					um_slot_parked[i]->reserved_stack = 0;  /* it never runs: give the stack back */
					stack_free(um_slot_parked[i]);
				}
				um_kb_enable(kb, um_slot_ops);
				uint32_t smrt = 0;      /* boot-arg um_kb_smrt=SECONDS: the SMR test on halves (um_w_smr.c) */
				(void)PE_parse_boot_argn("um_kb_smrt", &smrt, sizeof(smrt));
				if (smrt != 0 && um_kb_on) {
					um_smrt_start(smrt);
				}
			} else {
				printf("xnu-um: shape B: um_kb=0x%x but the host has no kernel-half ops; kernel halves off\n", kb);
			}
		}
	}
}

/*
 * The lock and SMR part of the slot test, only on a root write to machdep.um.slot_test (not on every read). smr_synchronize waits
 * on every CPU with an SMR worker (the slots included). machdep.um.slot shows the result: lockseq, smr_sync_us.
 */
void
um_slot_selftest(void)
{
	if (um_shape_b == 0) {
		return;
	}
	simple_lock(&um_slot_lock, LCK_GRP_NULL);   /* shared with the callouts: the vCPU side of the lock test */
	um_slot_lock_seq++;
	simple_unlock(&um_slot_lock);
	if (um_shape_b >= UM_SHAPE_B1) {
		uint64_t t0 = mach_absolute_time(), ns;
		smr_synchronize(&um_slot_smr);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		um_slot_smr_sync_ns = ns;
	}
}

int
um_slot_snapshot(char *buf, int len)
{
	uint64_t cl = 0, used = 0, seq, pcs = 0, k0, k1;
	int n;

	if (um_shape_b == 0) {
		return snprintf(buf, len, "off ncpus %u", um_ncpus);
	}
	simple_lock(&um_slot_lock, LCK_GRP_NULL);   /* shared with the callouts: the vCPU side of the lock test */
	seq = um_slot_lock_seq;
	for (uint32_t i = 0; i < UM_MAX_CPUS; i++) {
		cl += um_slot_claims[i];
		used += um_slot_claims[i] != 0;
		pcs += um_slot_pc[i];
	}
	k0 = um_slot_kind[0];
	k1 = um_slot_kind[1];
	simple_unlock(&um_slot_lock);
	n = snprintf(buf, len, "level %d slots %u ncpus %u allow %u live %d claims %llu slots_used %llu last %u "
	    "conflicts %llu bad %llu early %llu mismatch %llu counter %llu lockseq %llu avg_ns %llu max_ns %llu real_ncpus %u "
	    "lq_trim_kib %lu stress %u timer_entries %llu stress_entries %llu pc_sum %llu",
	    um_shape_b, um_nslots, um_ncpus, um_allow_cpus, (int)um_slot_live, cl, used, um_slot_last,
	    um_slot_conflicts, um_slot_bad, um_slot_early, um_slot_mismatch, counter_load(&um_slot_counter), seq,
	    cl ? um_slot_sum_ns / cl : 0, um_slot_max_ns, (unsigned)real_ncpus,
	    (unsigned long)(um_slot_lq_freed >> 10), um_slot_stress, k0, k1, pcs);
	if (um_shape_b >= UM_SHAPE_B1 && n > 0 && n < len) {
		n += snprintf(buf + n, len - n, " dbg_stops %llu late %llu held %llu max_us %llu", um_slot_dbg_n,
		    um_slot_dbg_late, um_slot_dbg_held, um_slot_dbg_max / 1000);
	}
	if (um_shape_b >= UM_SHAPE_B1 && n > 0 && n < len) {
		n += snprintf(buf + n, len - n, " procinit %u max_cpus %d host_pcount %u relbad %llu trescan %llu tkick %u "
		    "tarm %llu tfire %llu tlate_avg_us %llu tlate_max_us %llu tlate_over1ms %llu smr_sync_us %llu lock_yields %llu",
		    um_slot_procinit, machine_info.max_cpus, um_slot_host_processor_count(), um_slot_relbad, um_slot_trescan,
		    um_slot_tkick, um_slot_tc_arms, um_slot_tc_fires,
		    um_slot_tc_fires ? um_slot_tc_late_sum_ns / um_slot_tc_fires / 1000 : 0, um_slot_tc_late_max_ns / 1000,
		    um_slot_tc_late_over1ms, um_slot_smr_sync_ns / 1000, um_lock_yields);
		if (n > 0 && n < len) {
			n += snprintf(buf + n, len - n, " snoop %u lw_n %llu lw_avg_ns %llu lw_max_ns %llu lw_over1ms %llu lh_max_ns %llu lwhist",
			    um_lock_snoop_spins, um_slot_lw_n, um_slot_lw_n ? um_slot_lw_sum / um_slot_lw_n : 0, um_slot_lw_max,
			    um_slot_lw_over1ms, um_slot_lh_max);
		}
		for (uint32_t b = 0; b < 28 && n > 0 && n < len; b++) {
			if (um_slot_lw_hist[b] != 0) {
				n += snprintf(buf + n, len - n, " w%u:%llu", b, um_slot_lw_hist[b]);
			}
		}
		if (n > 0 && n < len) {
			n += snprintf(buf + n, len - n, " tw_n %llu tw_avg_ns %llu tw_max_ns %llu tw_over1ms %llu tseq %llu ",
			    um_slot_tw_n, um_slot_tw_n ? um_slot_tw_sum / um_slot_tw_n : 0, um_slot_tw_max, um_slot_tw_over1ms,
			    um_slot_tseq);
		}
		if (n > 0 && n < len) {
			n += um_lock_pv_snapshot(buf + n, (int)(len - n));
		}
		if (n > 0 && n < len) {
			uint64_t lq_now = 0;
			for (uint32_t s = um_ncpus; um_slot_lq_tc != NULL && s < um_nslots && s < zpercpu_count(); s++) {
				lq_now += zpercpu_get_cpu(vm_page_local_q, s)->vpl_count;
			}
			n += snprintf(buf + n, len - n, " kb_claims %llu kb_relbad %llu kb_smrbad %llu lq_drains %llu lq_pages %llu "
			    "lq_now %llu smr_bslot %llu ", um_slot_kb_claims, um_slot_kb_relbad, um_slot_kb_smrbad,
			    um_slot_lq_drains, um_slot_lq_pages, lq_now, um_smr_barrier_slot_count());
		}
		if (n > 0 && n < len) {
			n += um_kb_snapshot(buf + n, (int)(len - n));
		}
		if (n > 0 && n < len) {
			n += um_smr_snapshot(buf + n, (int)(len - n));
		}
		if (n > 0 && n < len) {
			n += um_tc_snapshot(buf + n, (int)(len - n));
		}
		if (n > 0 && n < len) {
			n += snprintf(buf + n, len - n, " hist");
		}
		for (uint32_t b = 0; b < 28 && n > 0 && n < len; b++) {
			if (um_slot_hist[b] != 0) {
				n += snprintf(buf + n, len - n, " h%u:%llu", b, um_slot_hist[b]);
			}
		}
	}
	for (uint32_t i = 0; i < UM_MAX_CPUS && n > 0 && n < len; i++) {
		if (um_slot_claims[i] != 0) {
			n += snprintf(buf + n, len - n, " s%u %llu", i, um_slot_claims[i]);
		}
	}
	return n;
}
