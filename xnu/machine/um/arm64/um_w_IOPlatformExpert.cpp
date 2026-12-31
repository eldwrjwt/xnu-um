/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 iokit/Kernel/IOPlatformExpert.cpp with the paravirtual
 * prelude um_pv_a64.h. Replaces IOPlatformExpert.cpo. PEInitiatePanic() (every panic on arm64) flushes TLB entries
 * so that hard hangs reach the SoC diagnostics; the host owns translation under xnu-um and `tlbi` is UNDEFINED at
 * EL0, so that one flush is a no-op here (arm64/tlb.h is included first so that only this file's call is replaced).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit
 */
#include "um_pv_a64.h"
#include <mach/vm_types.h>
#include <kern/assert.h>
#include <arm64/tlb.h>
#define flush_mmu_tlb_entries_async(...) ((void)0)
#include "../../../src/iokit/Kernel/IOPlatformExpert.cpp"
