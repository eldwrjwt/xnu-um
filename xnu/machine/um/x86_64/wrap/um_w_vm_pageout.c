/*
 * xnu-um x86_64 wrapper TU (host-owned private memory, um_hosted.c): unmodified osfmk/vm/vm_pageout.c, plus: vm_map_create_upl (and
 * vm_map_get_upl, which calls it) takes host-owned memory back first, because a UPL hands out page numbers that must stay valid.
 * Off (um_hosted=0): one compare. And the compressor's region in the heap file (um_cfile, um_heapf.c um_cf_start).
 * Replaces vm_pageout.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: warning flags and the unsafe types of vm_pageout.o */
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wsign-conversion"
#ifndef VM_UNSAFE_TYPES
#define VM_UNSAFE_TYPES 1
#endif
#define vm_map_create_upl um_real_vm_map_create_upl
/* the compressor's region goes into the heap file right after vm_compressor_init (um_heapf.c um_cf_start): the call
   has no argument, its declaration has "void" */
#include "um_kb.h"
#include "um_heapf.h"
#define UM_KB_PROBE_void               ~, 1,
#define um_cf_init_1                   vm_compressor_init
#define um_cf_init_0(a)                (vm_compressor_init(), um_cf_start())
#define vm_compressor_init(a)          UM_KB_PICK(um_cf_init_, UM_KB_PROBE_ ## a)(a)
#include "src/osfmk/vm/vm_pageout.c"
#undef vm_compressor_init
#undef vm_map_create_upl
#include "um_hosted.h"

kern_return_t vm_map_create_upl(vm_map_t map, vm_map_address_t offset, upl_size_t *upl_size, upl_t *upl, upl_page_info_array_t page_list,
    unsigned int *count, upl_control_flags_t *flags, vm_tag_t tag);
kern_return_t
vm_map_create_upl(vm_map_t map, vm_map_address_t offset, upl_size_t *upl_size, upl_t *upl, upl_page_info_array_t page_list,
    unsigned int *count, upl_control_flags_t *flags, vm_tag_t tag)
{
	const uint64_t end = round_page_64(offset + *upl_size);       /* stock may change *upl_size */
	const int b = um_hosted_begin(map, trunc_page_64(offset), end, UM_HO_UPL,
	    UM_HN((*flags & UPL_COPYOUT_FROM) ? 0 : VM_PROT_WRITE, 0) | UM_HN_FIRST);

	if (b < 0) {
		return KERN_MEMORY_FAILURE;
	}
	const kern_return_t kr = um_real_vm_map_create_upl(map, offset, upl_size, upl, page_list, count, flags, tag);
	um_hosted_end_kr(b, UM_HO_UPL, kr, map, trunc_page_64(offset), end);
	return kr;
}
