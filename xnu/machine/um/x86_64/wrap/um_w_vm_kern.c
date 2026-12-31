/*
 * xnu-um x86_64 wrapper TU (heap file, um_heapf.h): unmodified osfmk/vm/vm_kern.c, plus: a page that leaves its object gets
 * its own page number back (um_hf_give), and a zone page in the heap file is not exchanged for an identity page (P-M10).
 * Off (um_hf_size == 0): one compare each. Replaces vm_kern.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wsign-conversion"
/* osfmk/conf/Makefile.template builds vm_kern.o with it */
#ifndef VM_UNSAFE_TYPES
#define VM_UNSAFE_TYPES 1
#endif
#include <mach/kern_return.h>
#include <mach/vm_param.h>
#include <kern/assert.h>
#include <kern/thread.h>
#include <vm/vm_kern_internal.h>
#include <vm/vm_page_internal.h>
#include "um_kb.h"
#include "um_heapf.h"
#define vm_page_remove(m)              (vm_page_remove(m), um_hf_give(m))
#define UM_KB_PROBE_vm_offset_t        ~, 1,
#define um_hf_kchunk_1                 vm_um_kchunk_page
#define um_hf_kchunk_0(a, b)           (um_hf_va(a) ? VM_PAGE_NULL : (vm_um_kchunk_page)(a, b))
#define vm_um_kchunk_page(a, b)        UM_KB_PICK(um_hf_kchunk_, UM_KB_PROBE_ ## a)(a, b)
#define UM_KB_PROBE_vm_object_t        ~, 1,
#define um_hf_pop_1                    kernel_memory_populate_object_and_unlock
/* a page list made here may have been zeroed in its frames */
#define um_hf_pop_0(o, a, off, sz, l, ...) \
	((void)(um_hf_va(a) && (um_hf_take(l, a, sz, true), 1)), \
	(kernel_memory_populate_object_and_unlock)(o, a, off, sz, l, __VA_ARGS__))
#define kernel_memory_populate_object_and_unlock(a, ...) UM_KB_PICK(um_hf_pop_, UM_KB_PROBE_ ## a)(a, __VA_ARGS__)
#include <vm/vm_kern.c>
