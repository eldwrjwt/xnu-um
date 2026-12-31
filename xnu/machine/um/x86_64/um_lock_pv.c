/*
 * xnu-um shape B stage 1b (scratch nthreads, PROTOTYPE; DESIGN-B 5.1): paravirt ticket locks on claim slots.
 * Base: machine's staged P-PVL K1 (scratch/xnu-machine/work/um_lock_pv.c, 24 Dec), kept as is for the vCPU case
 * (boot-arg um_pvlock=1). Defines the two CONFIG_PV_TICKET hooks of kern/lock_ticket.c, so the build drops the stock
 * osfmk/i386/lock_ticket_pv.o (KVM hlt / sti / vmcall). A waiter that spun its budget (ticket_lock_spins pauses,
 * then hw_spin_should_keep_spinning) records (lock, ticket) per CPU, sets its waitmask bit, rechecks, and parks in
 * the host (cpu_idle with a deadline). The unlock that hands the ticket on wakes exactly that CPU (cpu_wake, P-PVL
 * H1: token semantics, so a wake sent between the recheck and the park ends the park at once).
 * Shape B (um_shape_b >= 2, boot-arg um_lock_pv, default 1): also on, if the host has cpu_wake (borrowed slots
 * [ncpus, K) park in their claimant's cpu_idle; the host build that serves them is srcb b1h). Off / level < 2 /
 * um_pvlock=0: has_lock_pv stays false, lck_is_pv is 0 in every lock, these functions are never called.
 * Counters (machdep.um.pvlock via um_lock_pv_snapshot): parks, already free at the recheck, kicks, parked ns total
 * and max, deadline expiries, and LATE = expiries that found the ticket already ours (a lost wake: must stay 0).
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <kern/lock_stat.h>
#include <kern/startup.h>
#include <machine/atomic.h>
#include <machine/machine_cpu.h>
#include <os/atomic_private.h>
#include <i386/mp.h>
#include <um/hostops.h>
#include "../um_private.h"
#include "../um_slot.h"

extern bool um_irq_set_enabled(bool enable);
extern bool has_lock_pv;
extern uint32_t ticket_lock_spins;

static TUNABLE(uint32_t, um_pvlock, "um_pvlock", 0);
static TUNABLE(uint32_t, um_pvlock_us, "um_pvlock_us", 200);
static TUNABLE(uint32_t, um_lock_pv, "um_lock_pv", 1);          /* shape B level >= 2 */
static TUNABLE(uint32_t, um_lock_pv_us, "um_lock_pv_us", 20000); /* shape B backstop: 20 ms */
static TUNABLE(uint32_t, um_lock_pv_spins, "um_lock_pv_spins", 100); /* shape B spin before a park (~5 us) */

static cpumask_t um_pv_waitmask;
static uint32_t  um_pv_dl_us;
static void    (*um_pv_wake)(uint32_t cpu);
/* [0] parks, [1] already free at the recheck, [2] kicks, [3] parked ns, [4] max parked ns, [5] deadline expiries,
   [6] late (expired with the ticket already ours), [7] nested waits (an interrupt handler run inside an unmasked
   park waited for another ticket lock), [8] unmask violations (must be 0: panics on DEVELOPMENT) */
uint64_t um_pv_st[9];
static uint8_t um_pv_depth[UM_MAX_CPUS];

/*
 * The unmask around the park (rule, from lock_ticket.c and this file):
 * - The park enables interrupts only if they were enabled when the wait was entered (istate), i.e. only where the
 *   stock spin loop was already interruptible. Entered with interrupts disabled, nothing here unmasks; checked below
 *   (no nested wait and the soft mask still off after the park, else um_pv_st[8]++ and a panic).
 * - XNU's rule for every spin lock: a lock that interrupt context takes is taken with interrupts disabled everywhere.
 *   Natively an interrupt that takes the lock its CPU waits for (or holds) deadlocks a ticket lock the same way: the
 *   interrupted waiter's ticket is never redeemed. So with istate true, neither this lock nor any lock this CPU holds
 *   (all ordered before it) is taken by a handler that runs in the park.
 * - A handler may wait for a different ticket lock (L2): that nested wait would overwrite this CPU's (lock, ticket)
 *   and clear its waitmask bit, so the outer kick would be lost until the backstop. The nested wait saves and
 *   restores the outer record, keeps the bit, and wakes its own CPU so that the outer park returns and rechecks.
 *   A nested wait on the same lock is the deadlock above: panic.
 * - Where a handler can run at all: an IRQ that arrives while the CPU is in cpu_idle ends the park (pending) and is
 *   not delivered there (the host defers IRQ signals inside host text, and cpu_idle is a hostop); it is delivered at
 *   the final um_irq_set_enabled(istate), after the record is cleared. Only the short windows between the unmask and
 *   cpu_idle, and between cpu_idle and the re-mask, can run a handler inside the record: the nesting case above.
 */

/*
 * P-PVL K3: the park on the host's lock_park (its own word per vCPU). The older path below parks in cpu_idle, which
 * returns at once while an interrupt is pending; at splsched one usually is, so that waiter spun on and burned the
 * host CPU the next owner needed.
 *
 * No wake is lost. Waiter: (W1) store its (lock, ticket) record and its waitmask bit, full barrier, (W2) read cticket,
 * sleep if it is not its ticket. Unlocker: (U1) advance cticket (a locked add), full barrier, (U2) read the waitmask
 * and the records, wake the match. If W2 misses the add of U1, then W1 is before U2, so U2 finds the record. The
 * unlocker comes here only if the add returned PVWAITFLAG; lock_ticket.c sets the flag (atomic or on cticket) before
 * it calls us, so an unlock that did not return it was before the or, and W2 sees its ticket. The new owner clears the
 * flag only with a cmpxchg that also checks nobody else has a ticket. A wake between W2 and the sleep is a token in
 * the park word. One CPU at most has a record with this lock and ticket, so only the next owner is woken. The
 * deadline bounds the wait whatever happens.
 *
 * Interrupts stay masked from the record to its removal, so no handler runs here and no nested wait can touch the
 * record; lines that arrive are delivered when the caller's state is restored (within um_pvlock_us if it was enabled).
 * TLB flush requests are served by hw_spin_should_keep_spinning between parks, as in the stock loop.
 */
#ifndef UM_HOSTOPS_LOCK_PARK
#error "um_lock_pv.c: include/um/hostops.h has no lock_park (P-PVL H2)"
#endif
/* NULL unless ops->size covers lock_park (and the host filled it): then the older cpu_idle park below is used */
#define UM_LOCK_PARK_OP() um_hostop_sz(lock_park)
static TUNABLE(uint32_t, um_pvlock_park, "um_pvlock_park", 1);  /* 0 = park in cpu_idle even if the host has lock_park */
static uint32_t (*um_pv_park)(uint32_t cpu, uint64_t deadline);
/* Counters and timestamps for tests only: build with UM_PVLOCK_STATS=1. */
#ifndef UM_PVLOCK_STATS
#define UM_PVLOCK_STATS 0
#endif
#if UM_PVLOCK_STATS
/* [0] parks, [1] free at W2, [2] woken in time, [3] woken but running again only after the deadline, [4] deadline and
   not our turn, [5] deadline, our turn, no wake seen; [6] of [5], the unlocker's wake came later (must end up equal);
   [7] kicks that matched, [8] kicks that found no waiter */
uint64_t um_pk_st[9];
/* < 100 us, < 1 ms, < 4 ms, < 10 ms, < 50 ms, more: [0] first park -> the wake was sent (others held the lock or were
   to take it), [1] wake sent -> we run */
uint64_t um_pk_hist[2][6];
static struct um_pk { uint64_t t0, last, kick, late; hw_lck_ticket_t *lck; uint8_t mt; } um_pk[UM_MAX_CPUS];

static inline void
um_pk_h(uint32_t h, uint64_t ns)
{
	const uint32_t b = ns < 100000 ? 0 : ns < 1000000 ? 1 : ns < 4000000 ? 2 : ns < 10000000 ? 3 : ns < 50000000 ? 4 : 5;
	os_atomic_inc(&um_pk_hist[h][b], relaxed);
}

static inline uint64_t
um_pk_key(hw_lck_ticket_t *lck, uint8_t mt)
{
	return ((uint64_t)(uintptr_t)lck << 8) | mt;
}
#endif

static void
um_pk_wait(hw_lck_ticket_t *lck, uint8_t mt)
{
	const bool istate = um_irq_set_enabled(false);
	const uint32_t cpu = (uint32_t)cpu_number();
	lck_tktlock_pv_info_t ltpi = PERCPU_GET(lck_tktlock_pv_info);
	const cpumask_t me = cpu_to_cpumask(cpu);
#if UM_PVLOCK_STATS
	struct um_pk *k = &um_pk[cpu];
#endif
	bool ours;

	os_atomic_store(&ltpi->ltpi_lck, NULL, release);
	os_atomic_store(&ltpi->ltpi_wt, mt, release);
	os_atomic_store(&ltpi->ltpi_lck, lck, release);
	os_atomic_or(&um_pv_waitmask, me, seq_cst);
	os_atomic_thread_fence(seq_cst);
	ours = (os_atomic_load(&lck->cticket, seq_cst) & ~HW_LCK_TICKET_LOCK_PVWAITFLAG) == mt;
	if (!ours) {
		const uint64_t t0 = um_ops->now_ns(), dl = t0 + (uint64_t)um_pv_dl_us * 1000;
#if UM_PVLOCK_STATS
		if (k->lck != lck || k->mt != mt || t0 - k->last > 20000000) {
			k->lck = lck;
			k->mt = mt;
			k->t0 = t0;
			os_atomic_store(&k->kick, 0, relaxed);
		}
#endif
		const bool woken = um_pv_park(cpu, dl) != 0;
		(void)woken;             /* the caller rechecks the ticket either way */
#if UM_PVLOCK_STATS
		const uint64_t now = um_ops->now_ns();
		k->last = now;
		ours = (os_atomic_load(&lck->cticket, seq_cst) & ~HW_LCK_TICKET_LOCK_PVWAITFLAG) == mt;
		os_atomic_inc(&um_pk_st[0], relaxed);
		os_atomic_add(&um_pv_st[3], now - t0, relaxed);
		os_atomic_max(&um_pv_st[4], now - t0, relaxed);
		if (woken) {
			os_atomic_inc(&um_pk_st[now < dl ? 2 : 3], relaxed);
		} else {
			os_atomic_inc(&um_pk_st[ours ? 5 : 4], relaxed);
			if (ours) {
				os_atomic_store(&k->late, um_pk_key(lck, mt), seq_cst);   /* before the record goes: a wake must match one */
			}
		}
		if (ours) {
			const uint64_t kt = os_atomic_load(&k->kick, relaxed);
			um_pk_h(0, (kt != 0 ? kt : now) - k->t0);
			if (kt != 0) {
				um_pk_h(1, now - kt);
			}
			k->lck = NULL;
		}
#endif
	}
#if UM_PVLOCK_STATS
	else {
		os_atomic_inc(&um_pk_st[1], relaxed);
	}
#endif
	os_atomic_andnot(&um_pv_waitmask, me, seq_cst);
	os_atomic_store(&ltpi->ltpi_lck, NULL, release);
	(void)um_irq_set_enabled(istate);
}

#if UM_PVLOCK_STATS
/* counters only: did the wake for a waiter that gave up at the deadline with its turn come arrive after all? */
static void
um_pk_late(hw_lck_ticket_t *lck, uint8_t ticket)
{
	for (uint32_t c = 0; c < um_ncpus; c++) {
		uint64_t key = um_pk_key(lck, ticket);
		if (os_atomic_load(&um_pk[c].late, relaxed) == key && os_atomic_cmpxchg(&um_pk[c].late, key, 0, seq_cst)) {
			os_atomic_inc(&um_pk_st[6], relaxed);
		}
	}
}
#endif

__attribute__((noinline))
void
hw_lck_ticket_unlock_kick_pv(hw_lck_ticket_t *lck, uint8_t ticket)
{
	os_atomic_thread_fence(seq_cst);        /* between U1 and U2 */
	const cpumask_t wmask = os_atomic_load(&um_pv_waitmask, acquire);

#if UM_PVLOCK_STATS
	if (um_pv_park != NULL) {
		um_pk_late(lck, ticket);
	}
#endif
	if (wmask == 0) {
#if UM_PVLOCK_STATS
		os_atomic_inc(&um_pk_st[8], relaxed);
#endif
		return;
	}
	percpu_foreach_base(base) {
		const processor_t ps = PERCPU_GET_WITH_BASE(base, processor);
		const uint32_t c = ps->cpu_id;

		if ((wmask & cpu_to_cpumask(c)) == 0) {
			continue;
		}
		const lck_tktlock_pv_info_t ltpi = PERCPU_GET_WITH_BASE(base, lck_tktlock_pv_info);
		if (os_atomic_load(&ltpi->ltpi_lck, acquire) != lck || os_atomic_load(&ltpi->ltpi_wt, acquire) != ticket) {
			continue;
		}
		if (um_pv_park != NULL) {
#if UM_PVLOCK_STATS
			os_atomic_store(&um_pk[c].kick, um_ops->now_ns(), relaxed);
#endif
			(void)um_pv_park(c, 0);
#if UM_PVLOCK_STATS
			os_atomic_inc(&um_pk_st[7], relaxed);
#endif
			return;
		}
		if (um_pv_wake != NULL) {
			um_pv_wake(c);
		} else {
			um_ops->cpu_kick(c, UM_IRQ_IPI);    /* vCPU-only mode on a host without cpu_wake */
		}
		os_atomic_inc(&um_pv_st[2], relaxed);
		return;
	}
#if UM_PVLOCK_STATS
	os_atomic_inc(&um_pk_st[8], relaxed);
#endif
}

__attribute__((noinline))
void
hw_lck_ticket_lock_wait_pv(hw_lck_ticket_t *lck, uint8_t mt)
{
	if (um_pv_park != NULL) {
		um_pk_wait(lck, mt);
		return;
	}
	const bool istate = um_irq_set_enabled(false);
	const uint32_t cpu = (uint32_t)cpu_number();
	lck_tktlock_pv_info_t ltpi = PERCPU_GET(lck_tktlock_pv_info);
	const cpumask_t me = cpu_to_cpumask(cpu);
	const uint8_t depth = cpu < UM_MAX_CPUS ? ++um_pv_depth[cpu] : 1;
	hw_lck_ticket_t *const olck = depth > 1 ? os_atomic_load(&ltpi->ltpi_lck, relaxed) : NULL;
	const uint8_t owt = depth > 1 ? os_atomic_load(&ltpi->ltpi_wt, relaxed) : 0;

	if (depth > 1) {
		os_atomic_inc(&um_pv_st[7], relaxed);
		if (olck == lck) {
			panic("um_lock_pv: nested wait on ticket lock %p, which this cpu already waits for", lck);
		}
	}
	os_atomic_store(&ltpi->ltpi_lck, NULL, release);
	os_atomic_store(&ltpi->ltpi_wt, mt, release);
	os_atomic_store(&ltpi->ltpi_lck, lck, release);
	os_atomic_or(&um_pv_waitmask, me, seq_cst);

	const uint8_t cticket = os_atomic_load(&lck->cticket, seq_cst) & ~HW_LCK_TICKET_LOCK_PVWAITFLAG;
	const bool parked = cticket != mt;
	if (parked) {
		uint64_t t0 = um_ops->now_ns(), dl = t0 + (uint64_t)um_pv_dl_us * 1000, d;
		if (istate) {
			(void)um_irq_set_enabled(true);         /* "sti; hlt": interrupts may wake and run */
		}
		um_ops->cpu_idle(cpu, dl);
		d = um_ops->now_ns() - t0;
		if (istate) {
			(void)um_irq_set_enabled(false);
		} else if (ml_get_interrupts_enabled()) {
			os_atomic_inc(&um_pv_st[8], relaxed);
#if DEVELOPMENT || DEBUG
			panic("um_lock_pv: park entered with interrupts disabled ran unmasked (lock %p)", lck);
#endif
		}
		os_atomic_inc(&um_pv_st[0], relaxed);
		os_atomic_add(&um_pv_st[3], d, relaxed);
		os_atomic_max(&um_pv_st[4], d, relaxed);
		if (t0 + d >= dl) {
			os_atomic_inc(&um_pv_st[5], relaxed);
			if ((os_atomic_load(&lck->cticket, seq_cst) & ~HW_LCK_TICKET_LOCK_PVWAITFLAG) == mt) {
				os_atomic_inc(&um_pv_st[6], relaxed);   /* our turn came and no wake ended the park */
			}
		}
	} else {
		os_atomic_inc(&um_pv_st[1], relaxed);
	}
	if (depth > 1) {
		/* back to the outer wait: its record and waitmask bit as they were, and a token so its park rechecks */
		os_atomic_store(&ltpi->ltpi_lck, NULL, release);
		os_atomic_store(&ltpi->ltpi_wt, owt, release);
		os_atomic_store(&ltpi->ltpi_lck, olck, release);
		if (um_pv_wake != NULL) {
			um_pv_wake(cpu);
		}
	} else {
		os_atomic_andnot(&um_pv_waitmask, me, seq_cst);
		os_atomic_store(&ltpi->ltpi_lck, NULL, release);
		if (parked && ml_at_interrupt_context() && um_pv_wake != NULL) {
			/*
			 * (b5, 26 Dec) The interrupted code may be about to call cpu_idle itself: um_pal_hlt (irq_entry sent
			 * its token before the handlers ran) or the P-AS2b nap. Our cpu_idle consumed any token of this cpu,
			 * so give one back. At worst the next cpu_idle returns once for nothing; every caller rechecks.
			 */
			um_pv_wake(cpu);
		}
	}
	if (cpu < UM_MAX_CPUS) {
		um_pv_depth[cpu]--;
	}
	(void)um_irq_set_enabled(istate);
}

int
um_lock_pv_snapshot(char *buf, int len)
{
	return snprintf(buf, (size_t)len, "pv %d spins %u dl_us %u parks %llu free %llu kicks %llu park_avg_us %llu "
	           "park_max_us %llu expired %llu late %llu nested %llu unmask_bad %llu", has_lock_pv ? 1 : 0, ticket_lock_spins,
	           um_pv_dl_us, um_pv_st[0], um_pv_st[1], um_pv_st[2], um_pv_st[0] ? um_pv_st[3] / um_pv_st[0] / 1000 : 0,
	           um_pv_st[4] / 1000, um_pv_st[5], um_pv_st[6], um_pv_st[7], um_pv_st[8]);
}

/* after lck_init_pv (STARTUP_RANK_FIRST), before the scheduler creates its psets; um_shape_b is set by
   um_slot_attach long before STARTUP(LOCKS) */
__startup_func
static void
um_lock_pv_init(void)
{
	void (*wake)(uint32_t) = um_hostop_sz(cpu_wake);

	if (um_shape_b >= UM_SHAPE_B1 && um_lock_pv != 0 && wake != NULL) {
		um_pv_wake = wake;
		um_pv_dl_us = um_lock_pv_us;
		if (um_lock_pv_spins >= 8) {
			ticket_lock_spins = um_lock_pv_spins;
		}
		has_lock_pv = true;
	} else if (um_pvlock != 0) {
		um_pv_wake = wake;
		um_pv_dl_us = um_pvlock_us;
		um_pv_park = um_pvlock_park ? UM_LOCK_PARK_OP() : NULL;
		has_lock_pv = true;
	}
}
STARTUP(LOCKS, STARTUP_RANK_SECOND, um_lock_pv_init);
