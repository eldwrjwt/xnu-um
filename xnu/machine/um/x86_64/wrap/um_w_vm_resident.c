/*
 * xnu-um x86_64 wrapper TU (heap file, um_heapf.h): unmodified osfmk/vm/vm_resident.c, plus: a freed page gets its own page
 * number back (um_hf_give) before it is recycled. Every pmap_recycle_page call there is about the page "mem".
 * And with the heap file possible (um_heapf or um_cfile), the first page of vm_pages[] is never released at start, so nobody can get it: its number
 * must not change, as others count from it. It stays busy and on no queue, counted as wired (one page).
 * Off: one compare. Replaces vm_resident.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: warning flags and the unsafe types of vm_resident.o */
#pragma clang diagnostic ignored "-Wsign-conversion"
#ifndef VM_UNSAFE_TYPES
#define VM_UNSAFE_TYPES 1
#endif
#include <mach/clock_types.h>
#include <mach/vm_prot.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <vm/vm_page_internal.h>
#include "um_kb.h"
#include "um_heapf.h"
#define pmap_recycle_page(pn)          (um_hf_give(mem), (pmap_recycle_page)(VM_PAGE_GET_PHYS_PAGE(mem)))
#define UM_KB_PROBE_vm_page_t          ~, 1,           /* its prototype and definition: um_kb.h, UM_KB_PICK */
#define um_hf_release_1                vm_page_release_startup
#define um_hf_release_0(m)             do { if ((um_hf_want == 0 && um_cfile == 0) || (m) != vm_page_get(0)) { (vm_page_release_startup)(m); } } while (0)
#define vm_page_release_startup(a)     UM_KB_PICK(um_hf_release_, UM_KB_PROBE_ ## a)(a)
#include <vm/vm_resident.c>
