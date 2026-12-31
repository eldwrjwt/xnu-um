/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/vm/vm_dyld_pager.c with one rename for P-S4 DAX (um_dax.c).
 * map_with_linking_np checks that the mapping's shadow chain ends at the file's VM object (from the vnode's
 * UBC control). A private mapping of a UMHostFS file ends at the file's DAX object instead, so the lookup
 * returns that object; for every other control (the dyld pager's own, non-UMHostFS files) it is unchanged.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: vm_dyld_pager.o_CWARNFLAGS_ADD += -Wno-shorten-64-to-32 */
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
/* osfmk/conf/Makefile.template adds -DVM_UNSAFE_TYPES to every osfmk/vm object; um-cc.py uses the generic osfmk flags */
#define VM_UNSAFE_TYPES 1
#define memory_object_control_to_vm_object um_dax_link_control_to_object
#include <vm/vm_dyld_pager.c>
