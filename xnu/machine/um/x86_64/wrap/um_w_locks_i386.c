/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/i386/locks_i386.c, whose adaptive mutex spin (lck_mtx_lock_spinwait_x86)
 * waits for an owner that is on a CPU for at most low_MutexSpin x real_ncpus. With um_shape_b on, real_ncpus is the
 * number of registered slots. A thread in the kernel can be on any of them, so the search for the owner has to go over
 * all: an owner that it does not find counts as not running, and the waiter sleeps at once. The longest spin goes by
 * the number of CPUs the guest is shown, as on a machine with that many. Off (um_shape_b == 0): as in stock.
 * Replaces locks_i386.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: locks_i386.o_CWARNFLAGS_ADD += -Wno-cast-align -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wsign-conversion"
#include "um_pv.h"
#define LOCK_PRIVATE 1          /* as locks_i386.c does before its own includes */
#include <i386/cpu_data.h>
#include <i386/locks.h>         /* declares high_MutexSpin before the macro below exists */
#include "um_slot.h"
/* self-referential macro: the inner high_MutexSpin is the variable, negative unless someone set it by sysctl */
#define high_MutexSpin (um_shape_b != 0 && high_MutexSpin < 0 ? (int64_t)low_MutexSpin * um_allow_cpus : high_MutexSpin)
#include "src/osfmk/i386/locks_i386.c"
#undef high_MutexSpin
