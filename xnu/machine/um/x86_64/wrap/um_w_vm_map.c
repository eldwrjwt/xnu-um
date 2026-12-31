/*
 * xnu-um x86_64 wrapper TU: unmodified xnu-12377.121.6 osfmk/vm/vm_map.c compiled with the paravirtual prelude um_pv.h
 * (CR/MSR access -> virtual register file, cpuid -> virtual view, cli/sti/hlt -> soft mask). Replaces vm_map.o.
 * Four functions are renamed and wrapped below: in-process mode keeps the range of the kernel and the host program in
 * every user map taken. With the mode off each wrapper is the stock function and one compare.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define VM_UNSAFE_TYPES 1  /* per-object flag of the stock build */
#include "um_pv.h"
/* P-S4 DAX: um_dax.c defines vm_map_enter_mem_object_control (hostfs read-only/private mappings use the DAX pager)
   and calls the stock one under this name */
#define vm_map_enter_mem_object_control um_real_vm_map_enter_mem_object_control
#define vm_map_fork      um_real_vm_map_fork
#define vm_map_exec      um_real_vm_map_exec
#define vm_map_terminate um_real_vm_map_terminate
#define vm_map_inherit   um_real_vm_map_inherit
/* free advice: stock has checked that the pages may go (vm_map_msync, vm_map_reusable_pages; entry and object locked) */
#include <vm/vm_map_internal.h>
#include <vm/vm_object_internal.h>     /* declares it, so before the macro */
#include "um_shm.h"
#define vm_object_deactivate_pages(o, off, sz, kill, reusable, nowrite, pm, pva) do { \
	if ((kill) && __improbable((o)->um_native) && um_shm_on) { \
		um_shm_free(o, off, sz); \
	} \
	vm_object_deactivate_pages(o, off, sz, kill, reusable, nowrite, pm, pva); \
} while (0)
#include "src/osfmk/vm/vm_map.c"
#undef vm_object_deactivate_pages
#undef vm_map_fork
#undef vm_map_exec
#undef vm_map_terminate
#undef vm_map_inherit
#include <um/hostops.h>
#include <um/hostops_b.h>
#include "um_private.h"

/*
 * In-process mode: every guest process has this kernel and the host program mapped at [UM_KWIN_BASE, UM_IP_END), so that
 * range is taken in every 64-bit user map: a permanent entry without access, from exec on (no user code runs before), and
 * copied by fork. As stock's reserved regions (ml_get_vm_reserved_regions), but not in map->size: RLIMIT_AS, RLIMIT_DATA
 * and the size that ps shows are those of the program. map->reserved_regions says that a map has it (x86_64 has no
 * reserved regions of its own).
 */

/* interlock held: every hole in the range becomes such an entry. Insert counts it in map->size, so the whole range is
   taken out of the size again */
static void
um_ip_fill(vm_map_t map)
{
	vm_map_offset_t a = UM_KWIN_BASE;

	while (a < UM_IP_END) {
		const vm_map_size_t n = vm_map_store_lookup_hole(map, a, UM_IP_END);
		if (n == 0) {
			const vm_map_entry_t o = vm_map_store_lookup_entry(map, a, false);
			if (o == VM_MAP_ENTRY_NULL || o->max_protection != VM_PROT_NONE) {
				panic("um_ip_fill: a new map has other memory in the kernel's range");
			}
			o->vme_permanent = true;        /* a crash copy may share the entry instead of copying it, without this bit */
			a = o->vme_end;
			continue;
		}
		vm_map_entry_t e = vm_map_entry_create_locked(map, a, a + n);

		e->use_pmap = true;
		e->vme_permanent = true;
		e->protection = VM_PROT_NONE;
		e->max_protection = VM_PROT_NONE;
		VME_ALIAS_SET(e, VM_MEMORY_GUARD);
		vm_map_store_insert(map, e);
		vm_entry_unlock_exclusive(map, e);
		a += n;
	}
	map->size -= UM_IP_END - UM_KWIN_BASE;
}

static kern_return_t
um_ip_reserve(vm_map_t map)
{
	kern_return_t kr = KERN_NO_SPACE;       /* a binary with a segment there */

	vm_map_ilk_lock(map);
	if (vm_map_store_lookup_hole(map, UM_KWIN_BASE, UM_IP_END) == UM_IP_END - UM_KWIN_BASE) {
		um_ip_fill(map);
		map->reserved_regions = TRUE;   /* fork copies this too */
		kr = KERN_SUCCESS;
	}
	vm_map_ilk_unlock(map);
	return kr;
}

/*
 * The new map of a fork, which nobody else sees yet. Stock copies the entry, but not when a shared mach_vm_remap out of
 * the range has given it an object: then it goes the slow way, which skips memory that can never be read.
 */
static void
um_ip_forked(vm_map_t map)
{
	if (map == VM_MAP_NULL) {
		return;
	}
	vm_map_ilk_lock(map);
	if (map->reserved_regions) {
		um_ip_fill(map);
	}
	vm_map_ilk_unlock(map);
}

/* before the entries of an ending map go, the range is counted again, once */
static void
um_ip_ending(vm_map_t map)
{
	vm_map_ilk_lock(map);
	if (map->reserved_regions) {
		map->size += UM_IP_END - UM_KWIN_BASE;
		map->reserved_regions = FALSE;
	}
	vm_map_ilk_unlock(map);
}

vm_map_t vm_map_fork(ledger_t ledger, vm_map_t old_map, int options);
vm_map_t
vm_map_fork(ledger_t ledger, vm_map_t old_map, int options)
{
	vm_map_t m = um_real_vm_map_fork(ledger, old_map, options);

	if (__improbable(um_ip_on != 0)) {
		um_ip_forked(m);
	}
	return m;
}

kern_return_t vm_map_exec(vm_map_t new_map, task_t task, boolean_t is64bit, void *fsroot, cpu_type_t cpu,
    cpu_subtype_t cpu_subtype, boolean_t reslide, boolean_t is_driverkit, uint32_t rsr_version);
kern_return_t
vm_map_exec(vm_map_t new_map, task_t task, boolean_t is64bit, void *fsroot, cpu_type_t cpu, cpu_subtype_t cpu_subtype,
    boolean_t reslide, boolean_t is_driverkit, uint32_t rsr_version)
{
	kern_return_t kr = um_real_vm_map_exec(new_map, task, is64bit, fsroot, cpu, cpu_subtype, reslide, is_driverkit,
	    rsr_version);

	if (__improbable(um_ip_on != 0) && kr == KERN_SUCCESS && is64bit) {
		kr = um_ip_reserve(new_map);
	}
	return kr;
}

kern_return_t vm_map_terminate(vm_map_t map);
kern_return_t
vm_map_terminate(vm_map_t map)
{
	if (__improbable(um_ip_on != 0)) {
		um_ip_ending(map);
	}
	return um_real_vm_map_terminate(map);
}

kern_return_t vm_map_inherit(vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_inherit_ut inheritance);
kern_return_t
vm_map_inherit(vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_inherit_ut inheritance)
{
	if (__improbable(um_ip_on != 0) && map != VM_MAP_NULL && map->reserved_regions &&
	    VM_SANITIZE_UNSAFE_UNWRAP(start) < UM_IP_END && VM_SANITIZE_UNSAFE_UNWRAP(end) > UM_KWIN_BASE) {
		return KERN_PROTECTION_FAILURE;         /* without the range a child of fork could have memory there */
	}
	return um_real_vm_map_inherit(map, start, end, inheritance);
}
