/*
 * xnu-um wrapper TU: unmodified bsd/kern/kdebug.c. Programs can be let into kdebug_trace for one class and
 * subclass of events while no trace session runs (um_framedone.c). libsystem_kernel asks two things before it
 * enters the kernel: the kdebug word of the commpage, and with its type filter bit a bitmap that it maps once per
 * process. That bitmap is the kernel's one shared filter, so a process that mapped it earlier sees each change of
 * it. While the watch is on, the word says "on, with type filter" and the filter passes UM_KD_CSC alone.
 * kdebug_enable stays 0: no tracepoint of the kernel does anything, and no buffers exist. A trace session wins:
 * the first state of its own ends the watch. Without a watch each wrapper is the stock function and one compare.
 * Replaces kdebug.o.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#define kdebug_commpage_state kdebug_commpage_state_stock
#define kdebug_reset          kdebug_reset_stock
#define kdebug_typefilter     kdebug_typefilter_stock
#define kdebug_trace64        kdebug_trace64_stock
#include "src/bsd/kern/kdebug.c"
#undef kdebug_commpage_state
#undef kdebug_reset
#undef kdebug_typefilter
#undef kdebug_trace64

#include "um_framedone.h"

uint32_t kdebug_commpage_state(void);
void kdebug_reset(void);
int kdebug_typefilter(struct proc *p, struct kdebug_typefilter_args *uap, int *retval);
int kdebug_trace64(struct proc *p, struct kdebug_trace64_args *uap, int32_t *retval);

static _Atomic uint32_t um_kd_watch;            /* written under ktrace_lock */
static _Atomic uint64_t um_kd_maps, um_kd_strays;

/* under ktrace_lock, or the storage lock of a session that starts with interrupts off: no log and no wakeup here */
uint32_t
kdebug_commpage_state(void)
{
	const uint32_t st = kdebug_commpage_state_stock();

	if (__probable(os_atomic_load(&um_kd_watch, relaxed) == 0)) {
		return st;
	}
	if (st == 0 && (kd_control_trace.kdc_flags & KDBG_TYPEFILTER_CHECK) == 0) {
		return KDEBUG_COMMPAGE_ENABLE_TRACE | KDEBUG_COMMPAGE_ENABLE_TYPEFILTER;
	}
	os_atomic_store(&um_kd_watch, 0, relaxed);      /* the filter is the session's now */
	return st;
}

static void
um_kd_filter_set(void)
{
	typefilter_reject_all(kdbg_typefilter);
	typefilter_allow_csc(kdbg_typefilter, UM_KD_CSC);
}

/* a tool may clear kdebug without ever starting a session */
void
kdebug_reset(void)
{
	kdebug_reset_stock();
	if (__improbable(os_atomic_load(&um_kd_watch, relaxed) != 0)) {
		um_kd_filter_set();
	}
}

int
kdebug_typefilter(struct proc *p, struct kdebug_typefilter_args *uap, int *retval)
{
	if (__improbable(os_atomic_load(&um_kd_watch, relaxed) != 0)) {
		os_atomic_inc(&um_kd_maps, relaxed);
	}
	return kdebug_typefilter_stock(p, uap, retval);
}

int
kdebug_trace64(struct proc *p, struct kdebug_trace64_args *uap, int32_t *retval)
{
	if (__improbable(os_atomic_load(&um_kd_watch, relaxed) != 0)) {
		if (KDBG_EXTRACT_CSC(uap->code) == UM_KD_CSC) {
			um_framedone_event(uap->code);
		} else {
			os_atomic_inc(&um_kd_strays, relaxed);  /* a caller that asks no filter, or could not map it */
		}
	}
	return kdebug_trace64_stock(p, uap, retval);
}

int
um_kdebug_watch(bool on)
{
	int error = 0;

	ktrace_lock();
	if (on) {
		if (kdebug_enable != 0 || (kd_control_trace.kdc_flags & KDBG_TYPEFILTER_CHECK) != 0) {
			error = EBUSY;
		} else {
			um_kd_filter_set();
			os_atomic_store(&um_kd_watch, 1, release);
			os_atomic_thread_fence(seq_cst);        /* the filter before the word */
			commpage_update_kdebug_state();
		}
	} else if (os_atomic_load(&um_kd_watch, relaxed) != 0) {
		os_atomic_store(&um_kd_watch, 0, relaxed);
		commpage_update_kdebug_state();
		os_atomic_thread_fence(seq_cst);
		typefilter_reject_all(kdbg_typefilter);
		typefilter_allow_class(kdbg_typefilter, DBG_TRACE);     /* as kdebug_init left it */
	}
	ktrace_unlock();
	return error;
}

bool
um_kdebug_watching(uint64_t *maps, uint64_t *strays)
{
	if (maps != NULL) {
		*maps = os_atomic_load(&um_kd_maps, relaxed);
		*strays = os_atomic_load(&um_kd_strays, relaxed);
	}
	return os_atomic_load(&um_kd_watch, relaxed) != 0;
}
