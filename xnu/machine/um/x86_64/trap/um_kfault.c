/*
 * xnu-um x86_64: kernel-mode page faults (kernel side).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * On a Mac a kernel access to a kernel_map page that the pmap does not (yet) map with the needed
 * rights is a #PF that kernel_trap() resolves with vm_fault(kernel_map, ...): first touch of
 * pageable kernel memory (bsd_pageable_map: exec arguments, IOMallocPageable), pages brought back
 * from the compressor, and the lazy write-enable that vm_map_protect() relies on. Here the host sees
 * that access as a SIGSEGV in kernel text. um_kfault_entry() is the kernel half of that path: the
 * same decision as osfmk/i386/trap.c kernel_trap() T_PAGE_FAULT for a kernel-mode fault.
 *
 * Registered by um_start.c through set_kfault_entry (hostops v4), or, with the PCI slot (boot-arg um_pcislot=1),
 * set_kfault_entry_regs: same decision, plus the faulting registers for the slot's register windows.
 * A host that leaves both NULL makes every kernel-mode fault fatal (pageable kernel memory, vm_map_protect's
 * lazy write-enable).
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/kern_types.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <vm/vm_fault.h>
#include <vm/vm_map.h>
#include <i386/cpu_data.h>
#include "um_private.h"
#include "um_pcislot.h"

bool um_kfault_registered;
uint64_t um_kfault_count[UM_MAX_CPUS];

/*
 * cpu: the faulting vCPU. addr: si_addr. access: UM_PROT_READ/WRITE/EXEC that faulted. pc: rip of the
 * faulting instruction. Runs on the faulting thread's kernel stack, in normal context, with irq_enabled
 * as it was at the fault (it may block and context-switch, like irq_entry). Returns 0 = resolved, retry
 * the instruction; 1 = not resolvable (the host reports a fatal kernel fault).
 */
int um_kfault_entry(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc);
bool um_pmap_klazy_refault(uint64_t va, uint32_t access);      /* um_pmap.c (lazy kernel chunks) */
uint64_t um_pmap_kslot_peek(uint64_t va);                       /* um_pmap.c (diagnostics) */
void um_pmap_khist_dump(uint64_t va);                           /* um_pmap.c (diagnostics, um_khist=1) */
static uint64_t um_kfault_lazy_last[UM_MAX_CPUS];

/* an unresolved fault is fatal (the host's crash dump follows); say what the kernel pmap and vm_fault saw */
static int
um_kfault_fail(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc, const char *why, int kr)
{
	printf("xnu-um kfault: unresolved cpu %u addr 0x%llx access %u pc 0x%llx: %s (kr %d) kernel slot 0x%llx "
	    "lazy_last 0x%llx irq %d\n", cpu, addr, access, pc, why, kr, um_pmap_kslot_peek(addr),
	    cpu < UM_MAX_CPUS ? um_kfault_lazy_last[cpu] : 0, (int)um_irq_enabled());
	um_pmap_khist_dump(addr);
	return 1;
}

/* user VAs are never touched directly by kernel code (um_copyio) */
static inline bool
um_kfault_kaddr_ok(uint64_t addr)
{
	return addr >= VM_MIN_KERNEL_AND_KEXT_ADDRESS && addr < VM_MAX_KERNEL_ADDRESS;
}

int
um_kfault_entry(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc)
{
	vm_prot_t prot = VM_PROT_READ;
	thread_t thread = current_thread();
	kern_return_t kr;
	bool was_recover;

	(void)pc;
	if (cpu < UM_MAX_CPUS) {
		um_kfault_count[cpu]++;
	}
	if (!um_kfault_kaddr_ok(addr)) {
		return um_kfault_fail(cpu, addr, access, pc, "not a kernel address", 0);
	}
	/* lazy kernel chunks: a present lazy page whose host PTE went away; never twice in a row for one va (no retry loop) */
	if (cpu < UM_MAX_CPUS && um_kfault_lazy_last[cpu] != (addr & ~(uint64_t)PAGE_MASK)) {
		if (um_pmap_klazy_refault(addr, access)) {
			um_kfault_lazy_last[cpu] = addr & ~(uint64_t)PAGE_MASK;
			return 0;
		}
	}
	if (cpu < UM_MAX_CPUS) {
		um_kfault_lazy_last[cpu] = 0;
	}
	if (access & UM_PROT_WRITE) {
		prot |= VM_PROT_WRITE;
	}
	if (access & UM_PROT_EXEC) {
		prot |= VM_PROT_EXECUTE;
	}
	/* kernel_trap(): no vm_fault() from interrupts-off code once the system is multi-threaded */
	if (!um_irq_enabled() && startup_phase >= STARTUP_SUB_EARLY_BOOT) {
		return um_kfault_fail(cpu, addr, access, pc, "interrupts off", 0);
	}
	if (get_interrupt_level() != 0) {
		return um_kfault_fail(cpu, addr, access, pc, "interrupt level", 0);
	}
	was_recover = thread->recover;
	kr = vm_fault(kernel_map, (vm_map_offset_t)addr, prot, FALSE, VM_KERN_MEMORY_NONE,
	    THREAD_UNINT, NULL, 0);
	thread->recover = was_recover;
	if (kr != KERN_SUCCESS) {
		return um_kfault_fail(cpu, addr, access, pc, "vm_fault", kr);
	}
	return 0;
}

/*
 * the same entry with the faulting context's registers. regs points into the host's saved state and stays valid
 * until this returns (also across a block). Return 0 = resume with *regs. Every path here leaves regs untouched, so 0
 * retries the faulting instruction exactly as um_kfault_entry does; a hook that completes an access itself (a device
 * register window) is the only code allowed to write regs, and only on a complete hit.
 */
int um_kfault_entry_regs(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs);
int
um_kfault_entry_regs(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs)
{
	/*
	 * a device register window (um_pcislot.c). Before klazy and before the interrupts-off and interrupt-level
	 * refusals: a register read under a spin lock is no error. A pa in no window goes on as before, regs untouched; a
	 * refusal inside a window is fatal and leaves regs untouched (never vm_fault: the access would loop). One flag
	 * while no slot is published, so an empty slot changes no fault path.
	 */
	if (__improbable(um_pcislot_on) && um_kfault_kaddr_ok(addr)) {
		const int r = um_pcislot_kfault(cpu, addr, access, regs);
		if (r == 0) {
			return 0;
		}
		if (r > 0) {
			return um_kfault_fail(cpu, addr, access, regs->rip, "device register access refused", 0);
		}
	}
	return um_kfault_entry(cpu, addr, access, regs->rip);
}
