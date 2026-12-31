/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/vm/bsd_vm.c; replaces bsd_vm.o. proc_pidinfo's region query gets the pages of host-owned
 * memory added, as the page queries in um_w_vm_map.c: after stock's answer, with no lock held.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: bsd_vm.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#define VM_UNSAFE_TYPES 1  /* per-object flag of the stock build */
#define fill_procregioninfo um_real_fill_procregioninfo
#include "src/osfmk/vm/bsd_vm.c"
#undef fill_procregioninfo
#include "um_hosted.h"

int fill_procregioninfo(task_t task, uint64_t arg, struct proc_regioninfo_internal *pinfo, uintptr_t *vnodeaddr, uint32_t *vid);
int
fill_procregioninfo(task_t task, uint64_t arg, struct proc_regioninfo_internal *pinfo, uintptr_t *vnodeaddr, uint32_t *vid)
{
	const int r = um_real_fill_procregioninfo(task, arg, pinfo, vnodeaddr, vid);
	const vm_map_t map = __improbable(um_hosted_on) && r == 1 && !(pinfo->pri_flags & PROC_REGION_SUBMAP) ? get_task_map_reference(task) : VM_MAP_NULL;

	if (map != VM_MAP_NULL) {
		const uint64_t held = atop_64(um_hosted_held(map, pinfo->pri_address, pinfo->pri_address + pinfo->pri_size, NULL));
		const uint64_t max = atop_64(pinfo->pri_size);
		if (held != 0) {
			uint32_t *const n = pinfo->pri_share_mode == SM_PRIVATE ? &pinfo->pri_private_pages_resident : &pinfo->pri_shared_pages_resident;
			pinfo->pri_pages_resident = (uint32_t)MIN(pinfo->pri_pages_resident + held, max);
			pinfo->pri_pages_dirtied = (uint32_t)MIN(pinfo->pri_pages_dirtied + held, max);
			*n = (uint32_t)MIN(*n + held, max);
		}
		vm_map_deallocate(map);
	}
	return r;
}
