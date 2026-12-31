/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B0 PROTOTYPE; DESIGN-B.md §4): unmodified osfmk/i386/locks_i386.c
 * whose adaptive mutex spin (lck_mtx_lock_spinwait_x86: deadline low_MutexSpin x real_ncpus, owner search and bias
 * modulo real_ncpus) uses the started vCPU count when um_shape_b is on. With B0's 64 registered slots real_ncpus is
 * 64, which would stretch the spin deadline 64/CPUS times although at most CPUS - 1 owners can be running. Off
 * (um_shape_b == 0): real_ncpus itself, as today. Replaces locks_i386.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: locks_i386.o_CWARNFLAGS_ADD += -Wno-cast-align -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wsign-conversion"
#include "um_pv.h"
#define LOCK_PRIVATE 1          /* as locks_i386.c does before its own includes */
#include <i386/mp.h>            /* declares real_ncpus before the macro below exists */
#include <i386/cpu_data.h>
#include "../um_slot.h"
extern uint32_t um_ncpus;
/* self-referential macro: the inner real_ncpus is the variable */
#define real_ncpus (um_shape_b != 0 ? (unsigned int)um_ncpus : real_ncpus)
#include "../../../src/osfmk/i386/locks_i386.c"
#undef real_ncpus
