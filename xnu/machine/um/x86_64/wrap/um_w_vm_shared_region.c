/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/vm/vm_shared_region.c with the x86_64 PFZ text
 * commpage slide pinned to 0 (coordinator decision P-R1): the text commpage is always at
 * _COMM_PAGE64_TEXT_START = 0x7fffffe01000, which keeps [0x7fffffe02000, 0x7ffffffff000) free for
 * the SKAS stub (docs/architecture.md). vm_commpage_text_init() computes (random() % _PFZ64_SLIDE_RANGE) pages;
 * with the range set to 1 that is always 0. The 32-bit text page keeps its slide (no 32-bit tasks).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template adds -DVM_UNSAFE_TYPES to vm_shared_region.o; um-cc.py uses the generic osfmk flags */
#define VM_UNSAFE_TYPES 1
#include <i386/cpu_capabilities.h>
#undef _PFZ64_SLIDE_RANGE
#define _PFZ64_SLIDE_RANGE 1
/* P-S4 DAX: the shared cache file's VM object becomes its DAX object (um_dax.c) for the cache mappings and the slide
   pager's backing object; the headers' declaration is renamed too, um_dax.c defines it with the same type */
#define memory_object_control_to_vm_object um_dax_sr_control_to_object
#include <vm/vm_shared_region.c>
