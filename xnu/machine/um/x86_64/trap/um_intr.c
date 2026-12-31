/*
 * xnu-um x86_64: soft interrupt mask and interrupt entry.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Replaces RFLAGS.IF (cli/sti/pushf) with um_cpu_shared.irq_enabled, the per-vCPU word the host
 * checks before calling irq_entry. Interrupt entry reproduces osfmk/x86_64/idt64.s hndl_allintrs:
 *   preemption_level++, interrupt_level++, cpu_int_state = frame, handler, restore, levels--.
 * Handlers: UM_IRQ_TIMER -> rtclock_intr() (what lapic_intr_func[LAPIC_TIMER_INTERRUPT] is on
 * bare metal), UM_IRQ_IPI -> cpu_signal_handler() (LAPIC_INTERPROCESSOR_INTERRUPT), device lines ->
 * um_irq_register() table. irq_entry runs on the host signal stack (or inside irq_poll) and never
 * context-switches; an urgent AST is taken at the next preemption point (um_preempt_point()).
 */
#include "um_pv.h"
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/ast.h>
#include <kern/cpu_data.h>
#include <i386/cpu_data.h>
#include <i386/seg.h>
#include <i386/machine_cpu.h>
#include <i386/rtclock_protos.h>
#include <mach/i386/thread_status.h>
#include <kern/processor.h>
#include <kern/bits.h>
#include <os/atomic_private.h>
#include "um_private.h"
#include "um_x86.h"

static inline struct um_cpu_shared *
um_sh(void)
{
	uint32_t cpu = um_x86_early_cpu_ready ? (uint32_t)cpu_number() : 0;
	return um_vcpus[cpu].sh;
}

bool
um_irq_enabled(void)
{
	struct um_cpu_shared *sh = um_sh();
	return sh != NULL && sh->irq_enabled != 0;
}

bool
um_irq_set_enabled(bool enable)
{
	struct um_cpu_shared *sh = um_sh();
	bool old;

	if (sh == NULL) {
		return false;
	}
	old = sh->irq_enabled != 0;
	if (enable) {
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
		sh->irq_enabled = 1;
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
		/* lines that arrived while masked: the host only set pending bits */
		if (sh->pending != 0) {
			um_ops->irq_poll(um_x86_early_cpu_ready ? (uint32_t)cpu_number() : 0);
		}
	} else {
		sh->irq_enabled = 0;
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
	}
	return old;
}

/*
 * k122u: mixed interrupt-state check for spin locks. On xnu-um the debugger "NMI" (mp_kdp_enter) is an ordinary
 * interrupt. If a spin lock is taken with interrupts enabled on one path and masked on another, a holder can take
 * the debugger interrupt and park in its handler with the lock held, while a vCPU spinning on it with interrupts
 * masked never acks: "mp_kdp_enter() timed-out ... expected 3 acks but received 2" plus a spin lock timeout (ap4,
 * um_uthr_lock; P-PERF17 um_pmap_lock). um_lk_mix_note() records which states each lock was taken in (a table hashed
 * by lock address: best effort, a collision only forgets) and prints the first locks it sees in both, with the call
 * sites. The um-owned spin locks call it at every acquisition; in test builds (XNU_UM_TESTS=1) boot-arg
 * um_lkmix=1 also checks every usimple_lock (locks_i386.c, patch um-lkmix.patch). Counter: machdep.um.lkmix_mixed.
 */
#include <kern/startup.h>
#include <kern/misc_protos.h>

#if XNU_UM_TESTS
TUNABLE(bool, um_lkmix_all, "um_lkmix", false);
#endif /* XNU_UM_TESTS */
#define UM_LKMIX_N 4096u
static struct {
	uint64_t w;                     /* lock address << 2 | states seen (1 enabled, 2 masked) */
	uintptr_t pc[2];                /* last acquisition site in each state */
} um_lkmix_tab[UM_LKMIX_N];
uint64_t um_lkmix_mixed;
static uint32_t um_lkmix_told;

void um_lk_mix_note(const void *l, uintptr_t pc);

void
um_lk_mix_note(const void *l, uintptr_t pc)
{
	struct um_cpu_shared *sh = um_sh();
	uint64_t bit, key, o, n;
	uint32_t i;

	if (sh == NULL || startup_phase < STARTUP_SUB_LOCKDOWN) {
		return;         /* early boot: one vCPU, interrupts masked throughout */
	}
	bit = sh->irq_enabled ? 1u : 2u;
	key = (uint64_t)(uintptr_t)l << 2;
	i = (uint32_t)((((uint64_t)(uintptr_t)l >> 3) * 0x9E3779B97F4A7C15ull) >> 52) & (UM_LKMIX_N - 1);
	o = __atomic_load_n(&um_lkmix_tab[i].w, __ATOMIC_RELAXED);
	if (__probable(o == (key | bit) || o == (key | 3u))) {
		return;
	}
	do {
		n = ((o & ~3ull) == key) ? (o | bit) : (key | bit);
	} while (!__atomic_compare_exchange_n(&um_lkmix_tab[i].w, &o, n, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	um_lkmix_tab[i].pc[bit - 1] = pc;
	if ((o & ~3ull) != key) {
		um_lkmix_tab[i].pc[2 - bit] = 0;
		return;
	}
	if ((n & 3u) == 3u) {
		__atomic_fetch_add(&um_lkmix_mixed, 1, __ATOMIC_RELAXED);
		if (__atomic_fetch_add(&um_lkmix_told, 1, __ATOMIC_RELAXED) < 32) {
			char buf[224];
			int len = snprintf(buf, sizeof(buf), "xnu-um lkmix: spin lock %p taken with interrupts enabled "
			    "(at 0x%lx) and masked (at 0x%lx); vCPU %u now %s\n", l, (unsigned long)um_lkmix_tab[i].pc[0],
			    (unsigned long)um_lkmix_tab[i].pc[1], (unsigned)cpu_number(), bit == 1 ? "enabled" : "masked");
			if (len > 0) {
				/* straight to the host console: printf with interrupts masked panics (serial_console.c:174) */
				um_ops->console_write(buf, (uint64_t)((size_t)len < sizeof(buf) ? (size_t)len : sizeof(buf) - 1));
			}
		}
	}
}

/* ---- pal_native.h replacements (via um_pv.h) ---- */

void
um_pal_sti(void)
{
	(void)um_irq_set_enabled(true);
}

void
um_pal_cli(void)
{
	(void)um_irq_set_enabled(false);
}

/*
 * "sti; hlt": enable and wait for the next interrupt (machine_idle).
 *
 * P-PERF26 (perf: a vCPU idle for 1.7-11.5 s with ~35 threads runnable). Real `sti; hlt` ends on any interrupt taken
 * after the sti, including one taken in the sti shadow. Here the enable delivers pending lines synchronously
 * (irq_poll), and a line can also arrive by signal between the enable and cpu_idle; either way the line is consumed
 * (no pending bit), so the host's cpu_idle used to sleep until the next line or the deadline. If that interrupt made
 * this processor runnable (a timer wakeup: processor_setrun on the current CPU moves IDLE -> DISPATCHING with no IPI;
 * or a remote thread_setrun whose IPI was taken on the enable), the work waits, and later thread_setrun calls see
 * DISPATCHING, choose this CPU, set pending_AST_URGENT and send no IPI either.
 * Fix (boot-arg um_hltwake, default 1; needs the host's cpu_wake, P-PVL H1): um_in_hlt[cpu] is set before the enable;
 * an irq_entry that finds it set clears it and sends cpu_wake(cpu) (a token: the next cpu_idle returns at once), so
 * delivery on the enable and delivery before cpu_idle both end the halt. If the processor is already not idle (or
 * has an urgent AST) after the enable, cpu_idle is skipped. A token left by a line taken between cpu_idle's return and
 * the flag clear costs one extra pass of processor_idle's loop, nothing more.
 * Counters (both settings, machdep.um.hltidle), see um_hlt_st below.
 */
uint64_t um_debug_idle_hook(void);
extern uint64_t um_irq_count[UM_MAX_CPUS];

TUNABLE(uint32_t, um_hltwake, "um_hltwake", 1);
static volatile uint8_t um_in_hlt[UM_MAX_CPUS];
static void (*um_hlt_wake)(uint32_t cpu);
static int um_hlt_mode = -1;            /* -1 not resolved yet, 0 off, 1 on */
/*
 * [0] idle entries (pal_hlt), [1] of them an interrupt was taken on the enable, [2] one was taken after the enable and
 * before cpu_idle, [3] processor not IDLE or urgent AST pending after the enable ("runnable at halt"),
 * [4] [3] entries whose halt lasted >= 1 ms, [5] >= 100 ms, [6] >= 1 s, [7] their halt ns total, [8] their max,
 * [9] cpu_wake sent from irq_entry (fix), [10] halts skipped (fix), [11] all halt ns, [12] halts < 20 us that came
 * back with nothing to do (state IDLE, no line: spurious returns)
 */
uint64_t um_hlt_st[13];

static inline void
um_hlt_add(uint32_t i, uint64_t v)
{
	__atomic_fetch_add(&um_hlt_st[i], v, __ATOMIC_RELAXED);
}

/* irq_entry: an interrupt taken inside um_pal_hlt's window ends the halt */
static inline void
um_hlt_note_irq(uint32_t cpu)
{
	if (__improbable(um_in_hlt[cpu] != 0)) {
		um_in_hlt[cpu] = 0;
		um_hlt_add(9, 1);
		um_hlt_wake(cpu);
	}
}

static inline bool
um_hlt_runnable(uint32_t cpu)
{
	processor_t p = current_processor();

	if (p == PROCESSOR_NULL) {
		return false;
	}
	return os_atomic_load(&p->state, relaxed) != PROCESSOR_IDLE ||
	       bit_test(os_atomic_load(&p->processor_set->pending_AST_URGENT_cpu_mask, relaxed), cpu);
}

void
um_pal_hlt(void)
{
	uint32_t cpu = (uint32_t)cpu_number();
	uint64_t deadline = um_debug_idle_hook();
	uint64_t c0, c1, c2, t0, d;
	bool runnable, skip = false;

	if (__improbable(__atomic_load_n(&um_hlt_mode, __ATOMIC_ACQUIRE) < 0)) {
		um_hlt_wake = um_hltwake ? um_hostop_sz(cpu_wake) : NULL;
		__atomic_store_n(&um_hlt_mode, um_hlt_wake != NULL ? 1 : 0, __ATOMIC_RELEASE);
	}
	um_hlt_add(0, 1);
	c0 = __atomic_load_n(&um_irq_count[cpu], __ATOMIC_RELAXED);
	if (um_hlt_mode > 0) {
		um_in_hlt[cpu] = 1;
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
	}
	(void)um_irq_set_enabled(true);
	c1 = __atomic_load_n(&um_irq_count[cpu], __ATOMIC_RELAXED);
	runnable = um_hlt_runnable(cpu);
	if (um_hlt_mode > 0 && runnable) {
		/*
		 * Skip whether or not irq_entry already cleared um_in_hlt and sent its token: a handler that parked in a
		 * ticket-lock wait (um_lock_pv.c) may have used that token up, so it can no longer be relied on to end
		 * this halt. A token still left costs the next cpu_idle one extra pass, as above.
		 */
		skip = true;
	}
	c2 = __atomic_load_n(&um_irq_count[cpu], __ATOMIC_RELAXED);
	t0 = um_ops->now_ns();
	if (!skip) {
		um_ops->cpu_idle(cpu, deadline);
	}
	if (um_hlt_mode > 0) {
		um_in_hlt[cpu] = 0;
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
	}
	d = um_ops->now_ns() - t0;
	um_hlt_add(11, d);
	if (c1 != c0) {
		um_hlt_add(1, 1);
	}
	if (c2 != c1) {
		um_hlt_add(2, 1);
	}
	if (skip) {
		um_hlt_add(10, 1);
	}
	if (runnable) {
		um_hlt_add(3, 1);
		um_hlt_add(7, d);
		__atomic_fetch_max(&um_hlt_st[8], d, __ATOMIC_RELAXED);
		if (d >= 1000000ull) {
			um_hlt_add(4, 1);
		}
		if (d >= 100000000ull) {
			um_hlt_add(5, 1);
		}
		if (d >= 1000000000ull) {
			um_hlt_add(6, 1);
		}
	} else if (d < 20000 && um_vcpus[cpu].sh->pending == 0 && !um_hlt_runnable(cpu)) {
		um_hlt_add(12, 1);
	}
	/* cpu_idle returns once a line is pending; deliver it now */
	if (um_vcpus[cpu].sh->pending != 0) {
		um_ops->irq_poll(cpu);
	}
}

int um_hlt_mode_get(void);
int
um_hlt_mode_get(void)
{
	return um_hlt_mode;
}

void
um_pal_stop_cpu(boolean_t cli)
{
	uint32_t cpu = (uint32_t)cpu_number();

	if (cli) {
		(void)um_irq_set_enabled(false);
	}
	for (;;) {
		um_ops->cpu_idle(cpu, UINT64_MAX);
		if (!cli && um_vcpus[cpu].sh->pending != 0) {
			um_ops->irq_poll(cpu);
		}
	}
}

void
um_pal_pmc_swi(void)
{
	/* no PMU interrupts in xnu-um */
}

/*
 * lapic_timer_swi() (pmCPU.c machine_idle, via the um_w_pmCPU.c hook): `int $LAPIC_TIMER_VECTOR`
 * as a synchronous soft interrupt. The handler runs with interrupts masked, as through the IDT;
 * re-enabling then polls host lines that arrived meanwhile and takes a pending urgent AST.
 */
void um_lapic_timer_swi(void);

void
um_lapic_timer_swi(void)
{
	boolean_t istate = ml_set_interrupts_enabled(FALSE);

	(void)um_irq_entry((uint32_t)cpu_number(), 1ull << UM_IRQ_TIMER);
	(void)ml_set_interrupts_enabled(istate);
}

/* ---- device lines ---- */

static struct {
	um_irq_handler_t handler;
	void            *refcon;
} um_irq_table[64];

int
um_irq_register(uint32_t line, um_irq_handler_t handler, void *refcon)
{
	if (line < UM_IRQ_DEVICE || line >= 64 || handler == NULL) {
		return -1;
	}
	um_irq_table[line].refcon = refcon;
	__c11_atomic_thread_fence(__ATOMIC_RELEASE);
	um_irq_table[line].handler = handler;
	return 0;
}

void
um_irq_unregister(uint32_t line)
{
	if (line < 64) {
		um_irq_table[line].handler = NULL;
	}
}

/* ---- interrupt entry ---- */

/* vectors recorded in the synthetic frame (isf.trapno), as lapic.h would number them */
#define UM_VEC_TIMER    0xdd    /* LAPIC_DEFAULT_INTERRUPT_BASE(0xd0) + LAPIC_TIMER_INTERRUPT(0xd) */
#define UM_VEC_IPI      0xde    /* + LAPIC_INTERPROCESSOR_INTERRUPT(0xe) */
#define UM_VEC_DEVICE   0x40    /* device line n -> 0x40 + n */

uint64_t um_irq_count[UM_MAX_CPUS];

static void
um_irq_dispatch_line(uint32_t line, x86_saved_state_t *frame)
{
	frame->ss_64.isf.trapno = (line == UM_IRQ_TIMER) ? UM_VEC_TIMER :
	    (line == UM_IRQ_IPI) ? UM_VEC_IPI : (uint16_t)(UM_VEC_DEVICE + line);

	switch (line) {
	case UM_IRQ_TIMER:
		(void)rtclock_intr(frame);
		break;
	case UM_IRQ_IPI:
		(void)cpu_signal_handler(frame);
		break;
	default:
		if (um_irq_table[line].handler != NULL) {
			um_irq_table[line].handler(um_irq_table[line].refcon, line);
		}
		break;
	}
}

/*
 * Host -> kernel interrupt delivery. Called with the soft mask set (the host clears irq_enabled
 * and sets in_irq before calling) on the vCPU's own thread.
 */
int
um_irq_entry(uint32_t cpu, uint64_t lines)
{
	cpu_data_t *cdp = current_cpu_datap();
	x86_saved_state_t frame;
	void *old_state;
	uint32_t saved_enabled = um_vcpus[cpu].sh->irq_enabled;

	um_vcpus[cpu].sh->irq_enabled = 0;
	um_irq_count[cpu]++;
	um_hlt_note_irq(cpu);   /* P-PERF26: an interrupt in um_pal_hlt's window ends the halt */

	/*
	 * Kernel-mode interrupt frame: interrupt()/rtclock_intr() only look at cs (user vs kernel),
	 * rip (PC sampling, kperf) and rflags. The interrupted kernel PC is not known here (the host
	 * signal frame owns it), so rip = this function; a user-mode tick is accounted by the
	 * return-to-user loop (uthread_run returns UM_UEV_INTERRUPT and the tick is taken there with
	 * a user frame).
	 */
	__builtin_memset(&frame, 0, sizeof(frame));
	frame.flavor = x86_SAVED_STATE64;
	frame.ss_64.isf.cs = KERNEL64_CS;
	frame.ss_64.isf.ss = KERNEL64_SS;
	frame.ss_64.isf.rip = (uint64_t)(uintptr_t)&um_irq_entry;
	frame.ss_64.isf.rflags = EFL_IF;
	frame.ss_64.isf.rsp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
	frame.ss_64.isf.cpu = (uint16_t)cpu;

	cdp->cpu_preemption_level++;
	cdp->cpu_interrupt_level++;
	old_state = cdp->cpu_int_state;
	cdp->cpu_int_state = &frame;

	while (lines != 0) {
		uint32_t line = (uint32_t)__builtin_ctzll(lines);
		lines &= lines - 1;
		um_irq_dispatch_line(line, &frame);
	}

	cdp->cpu_int_state = old_state;
	cdp->cpu_interrupt_level--;
	cdp->cpu_preemption_level--;

	um_vcpus[cpu].sh->irq_enabled = saved_enabled;

	/*
	 * idt64.s return-to-kernel path: preempt if AST_URGENT is pending, preemption is enabled, and
	 * the interrupted code had interrupts on. The host only honours the request when it interrupted
	 * kernel code from a signal (P-M2); for irq_poll the caller's um_preempt_point() covers it.
	 */
	if (saved_enabled && cdp->cpu_preemption_level == 0 && cdp->cpu_interrupt_level == 0 &&
	    (cdp->cpu_pending_ast & AST_URGENT)) {
		return 1;
	}
	return 0;
}

/*
 * Signal-driven kernel preemption (hostops v2 set_preempt_trampoline). The host pushed the
 * interrupted rip on the interrupted kernel stack (-mkernel code has no red zone) and resumed us
 * here with every other register as it was. Save the caller-saved GPRs and flags, align the stack,
 * run the preemption, restore, return to the interrupted instruction. Callee-saved registers are
 * preserved by the C ABI. The kernel is built -msoft-float, so no vector state is live in kernel code.
 */
void um_preempt_from_irq(void);
__asm__ (
	".text\n"
	".globl _um_preempt_trampoline\n"
	".p2align 4\n"
	"_um_preempt_trampoline:\n"
	"	pushfq\n"
	"	pushq %rax\n"
	"	pushq %rcx\n"
	"	pushq %rdx\n"
	"	pushq %rsi\n"
	"	pushq %rdi\n"
	"	pushq %r8\n"
	"	pushq %r9\n"
	"	pushq %r10\n"
	"	pushq %r11\n"
	"	pushq %rbp\n"
	"	movq %rsp, %rbp\n"
	"	andq $-16, %rsp\n"
	"	cld\n"
	"	call _um_preempt_from_irq\n"
	"	movq %rbp, %rsp\n"
	"	popq %rbp\n"
	"	popq %r11\n"
	"	popq %r10\n"
	"	popq %r9\n"
	"	popq %r8\n"
	"	popq %rdi\n"
	"	popq %rsi\n"
	"	popq %rdx\n"
	"	popq %rcx\n"
	"	popq %rax\n"
	"	popfq\n"
	"	ret\n");

uint64_t um_preempt_irq_count[UM_MAX_CPUS];

void
um_preempt_from_irq(void)
{
	um_preempt_irq_count[cpu_number()]++;
	um_preempt_point();
}

/*
 * Preemption point: what idt64.s does after an interrupt that returns to kernel mode with
 * AST_URGENT pending and preemption enabled (and what kernel_preempt_check's `int $T_PREEMPT` does).
 * Must be called on the thread's kernel stack with interrupts enabled.
 */
void
um_preempt_point(void)
{
	if (get_preemption_level() == 0 && get_interrupt_level() == 0 &&
	    (*ast_pending() & AST_URGENT) && um_irq_enabled()) {
		(void)um_irq_set_enabled(false);
		ast_taken_kernel();
		(void)um_irq_set_enabled(true);
	}
}
