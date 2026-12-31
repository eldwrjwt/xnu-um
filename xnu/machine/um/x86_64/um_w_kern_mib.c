/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B1 PROTOTYPE; DESIGN-B.md §11 B1 entry criterion 2): unmodified
 * bsd/kern/kern_mib.c whose hw.cacheconfig (CPUs sharing each cache level; x86: ml_cpu_cache_sharing) is capped at the
 * host allowance at level >= 2, like hw.ncpu: the kernel's topology has K slot threads in one package, userland sees
 * the allowance. Off and level 1: the stock values. Replaces kern_mib.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
/* bsd/conf/Makefile.template: kern_mib.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include <machine/machine_routines.h>   /* declares ml_cpu_cache_sharing before the macro below exists */
#include "../um_slot.h"
/* self-referential macro: the inner name is the function */
#define ml_cpu_cache_sharing(level, type, inc) um_slot_cap_user(ml_cpu_cache_sharing(level, type, inc))
#include "../../../src/bsd/kern/kern_mib.c"
#undef ml_cpu_cache_sharing
