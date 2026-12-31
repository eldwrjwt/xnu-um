/*
 * xnu-um wrapper TU: unmodified osfmk/kern/debug.c whose DebuggerHaltOtherCores also stops the native threads that run
 * kernel code on slots (x86_64/cpu/um_slot.c um_slot_dbg_stop), and returns an error for a stackshot when it cannot:
 * handle_debugger_trap then leaves before not_in_kdp is cleared and the caller gets the error.
 * Off (um_shape_b=0): stock plus one compare per call. Replaces debug.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <i386/mp.h>

extern bool um_slot_dbg_stop(bool is_stackshot);
extern void um_slot_dbg_go(void);
extern int  um_shape_b;                 /* 0: no slots, stock */

#define mp_kdp_enter(proceed, ss) do { \
	if (__improbable(um_shape_b != 0) && !um_slot_dbg_stop(ss)) { \
		return KERN_OPERATION_TIMED_OUT; \
	} \
	(mp_kdp_enter)(proceed, ss); \
} while (0)
#define mp_kdp_exit() do { \
	(mp_kdp_exit)(); \
	if (__improbable(um_shape_b != 0)) { \
		um_slot_dbg_go(); \
	} \
} while (0)
#include <kern/debug.c>
