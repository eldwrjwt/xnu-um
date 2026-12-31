#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate x86_64/um_machine_routines.c from xnu-12377.121.6 osfmk/i386/machine_routines.c.
Only the three functions that use inline pushf/sti/cli/int $T_PREEMPT are replaced (soft interrupt
mask, x86_64/um_intr.c); everything else is Apple's code verbatim (APSL header kept). The rest of
the file's privileged inlines come from um_pv.h (paravirtual proc_reg.h), included first.
Fails if the original text is not found exactly (source drift). Usage: <xnu src root> <out>"""
import sys
src, out = sys.argv[1], sys.argv[2]
s = open(src + '/osfmk/i386/machine_routines.c').read()

def sub(old, new):
    global s
    if s.count(old) != 1:
        sys.exit('gen-machine-routines: pattern not found exactly once:\n' + old[:200])
    s = s.replace(old, new)

sub('''boolean_t
ml_get_interrupts_enabled(void)
{
	unsigned long flags;

	__asm__ volatile ("pushf; pop	%0":  "=r" (flags));
	return (flags & EFL_IF) != 0;
}''', '''boolean_t
ml_get_interrupts_enabled(void)
{
	/* xnu-um: RFLAGS.IF is always 1 at CPL3; the soft mask is the interrupt state */
	return um_irq_enabled() ? TRUE : FALSE;
}''')

sub('''	unsigned long flags;
	boolean_t istate;

	__asm__ volatile ("pushf; pop	%0"  :  "=r" (flags));

	assert(get_interrupt_level() ? (enable == FALSE) : TRUE);

	istate = ((flags & EFL_IF) != 0);

	if (enable) {
		__asm__ volatile ("sti;nop");

		if ((get_preemption_level() == 0) && (*ast_pending() & AST_URGENT)) {
			__asm__ volatile ("int %0" :: "N" (T_PREEMPT));
		}
	} else {
		if (istate) {
			__asm__ volatile ("cli");
		}
	}

	return istate;''', '''	boolean_t istate;

	assert(get_interrupt_level() ? (enable == FALSE) : TRUE);

	/* xnu-um: soft mask (um_intr.c); unmasking drains pending lines via ops->irq_poll */
	istate = um_irq_set_enabled(enable ? true : false) ? TRUE : FALSE;

	if (enable) {
		/* was: int $T_PREEMPT -> kernel_trap -> ast_taken_kernel */
		if ((get_preemption_level() == 0) && (*ast_pending() & AST_URGENT)) {
			um_preempt_point();
		}
	}

	return istate;''')

sub('''	boolean_t       intr;
	unsigned long flags;

	assert(get_preemption_level() == 0);

	if (__improbable(*ast_pending() & AST_URGENT)) {
		/*
		 * can handle interrupts and preemptions
		 * at this point
		 */
		__asm__ volatile ("pushf; pop	%0"  :  "=r" (flags));

		intr = ((flags & EFL_IF) != 0);

		/*
		 * now cause the PRE-EMPTION trap
		 */
		if (intr == TRUE) {
			__asm__ volatile ("int %0" :: "N" (T_PREEMPT));
		}
	}''', '''	assert(get_preemption_level() == 0);

	if (__improbable(*ast_pending() & AST_URGENT)) {
		/* xnu-um: was pushf + int $T_PREEMPT; um_preempt_point checks the soft mask */
		um_preempt_point();
	}''')

sub('''#if defined(__x86_64__)
	return (vm_offset_t)(((unsigned long) paddr) | VM_MIN_KERNEL_ADDRESS);
#else''', '''#if defined(__x86_64__)
	/* xnu-um: no identity-mapped low kernel; RAM is at the physmap, boot data in a BSS window */
	return um_x86_ml_static_ptovirt(paddr);
#else''')

sub('''		ppn = pmap_find_phys(kernel_pmap, vaddr_cur);
		assert(ppn != (ppnum_t)NULL);''', '''		ppn = pmap_find_phys(kernel_pmap, vaddr_cur);
		if (ppn == 0 || !pmap_valid_page(ppn)) {
			/*
			 * xnu-um: keep (and leave mapped) what the VM cannot take back: host mappings not backed
			 * by kernel RAM (boot data window), and kernel image pages, which the host loaded below
			 * pmap_memory_regions and which have no pv heads in um_pmap.c.
			 */
			vaddr_cur += map_size;
			continue;
		}''')

sub('''			if (IS_MANAGED_PAGE(ppn)) {
				vm_page_create_canonical(ppn);''', '''			if (um_pmap_page_managed(ppn)) {   /* xnu-um: no pmap_phys_attributes */
				vm_page_create_canonical(ppn);''')

sub('''void
ml_panic_trap_to_debugger(__unused const char *panic_format_str,
    __unused va_list *panic_args,
    __unused unsigned int reason,
    __unused void *ctx,
    __unused uint64_t panic_options_mask,
    __unused unsigned long panic_caller,
    __unused const char *panic_initiator)
{
	return;
}''', '''void
ml_panic_trap_to_debugger(const char *panic_format_str,
    va_list *panic_args,
    __unused unsigned int reason,
    __unused void *ctx,
    __unused uint64_t panic_options_mask,
    unsigned long panic_caller,
    __unused const char *panic_initiator)
{
	/*
	 * xnu-um: end the host process with the panic message; the host prints the vCPU frames and the
	 * debug_buf tail. Boot-arg um_panic_debugger=1 continues into XNU's own panic/debugger path.
	 */
	static char um_panic_msg[640];
	uint32_t keep = 0;
	va_list ap;
	int n;

	if (PE_parse_boot_argn("um_panic_debugger", &keep, sizeof(keep)) && keep != 0) {
		return;
	}
	n = snprintf(um_panic_msg, sizeof(um_panic_msg), "panic(cpu %d caller 0x%lx): ",
	    cpu_number(), panic_caller);
	if (n < 0 || n >= (int)sizeof(um_panic_msg)) {
		n = 0;
	}
	va_copy(ap, *panic_args);
	vsnprintf(um_panic_msg + n, sizeof(um_panic_msg) - (size_t)n, panic_format_str, ap);
	va_end(ap);
	um_fatal(um_panic_msg);
}''')


sub('''unsigned int
ml_wait_max_cpus(void)
{
	lck_mtx_lock(&max_cpus_lock);
	while (max_cpus_initialized != MAX_CPUS_SET) {
		max_cpus_initialized = MAX_CPUS_WAIT;
		lck_mtx_sleep(&max_cpus_lock, LCK_SLEEP_DEFAULT, &max_cpus_initialized, THREAD_UNINT);
	}
	lck_mtx_unlock(&max_cpus_lock);
	return machine_info.max_cpus;
}''', '''/*
 * xnu-um: also wait until the platform expert has started every CPU (um_ml_cpus_registered()).
 * UMPlatformExpert::start runs on an IOKit matching thread; without this kernel_bootstrap_thread can
 * reach machine_lockdown() (late-const sealed) while cpu_topology_sort()/processor_init() still
 * write SECURITY_READ_ONLY_LATE data (processor_count) for the secondary CPUs.
 */
static bool um_cpus_registered;

void um_ml_cpus_registered(void);

void
um_ml_cpus_registered(void)
{
	um_slot_cpus_registered();   /* shape B B0: no-op when off */
	lck_mtx_lock(&max_cpus_lock);
	um_cpus_registered = true;
	thread_wakeup((event_t) &max_cpus_initialized);
	lck_mtx_unlock(&max_cpus_lock);
}

unsigned int
ml_wait_max_cpus(void)
{
	lck_mtx_lock(&max_cpus_lock);
	while (max_cpus_initialized != MAX_CPUS_SET || !um_cpus_registered) {
		if (max_cpus_initialized != MAX_CPUS_SET) {
			max_cpus_initialized = MAX_CPUS_WAIT;
		}
		lck_mtx_sleep(&max_cpus_lock, LCK_SLEEP_DEFAULT, &max_cpus_initialized, THREAD_UNINT);
	}
	lck_mtx_unlock(&max_cpus_lock);
	return machine_info.max_cpus;
}''')

# k122u: the mixed interrupt-state check (um_intr.c um_lk_mix_note) on the timer evaluation lock
sub('''static SIMPLE_LOCK_DECLARE(ml_timer_evaluation_slock, 0);
''', '''static SIMPLE_LOCK_DECLARE(ml_timer_evaluation_slock, 0);
extern void um_lk_mix_note(const void *l, uintptr_t pc);   /* um_intr.c (k122u): mixed interrupt-state check */
''')
sub('''	simple_lock(&ml_timer_evaluation_slock, LCK_GRP_NULL);
''', '''	um_lk_mix_note(&ml_timer_evaluation_slock, (uintptr_t)__builtin_return_address(0));
	simple_lock(&ml_timer_evaluation_slock, LCK_GRP_NULL);
''')

# shape B (scratch nthreads, P-SB0 / DESIGN-B 4.1, B1 entry criterion 1): slot counts, slot registration
sub('''#include <i386/cpu_data.h>
''', '''#include <i386/cpu_data.h>
#include "../um_slot.h"
''')
sub('''	 * of this, the cluster_type parameter is ignored.
	 */
	if (logical && available) {''', '''	 * of this, the cluster_type parameter is ignored.
	 */
	if (um_allow_cpus != 0) {
		return um_allow_cpus;   /* shape B B0 (um_slot.c): hw.perflevel0.* report the allowance */
	}
	if (logical && available) {''')
sub('''		cpu_topology_sort( num_registered );
		done_topo_sort = TRUE;''', '''		cpu_topology_sort( num_registered );
		um_slot_topology_init();   /* shape B B1: processor_init + smr_cpu_init for never-started slots */
		done_topo_sort = TRUE;''')

lic_end = s.index('@APPLE_OSREFERENCE_LICENSE_HEADER_END@')
lic_end = s.index('*/', lic_end) + 2
s = (s[:lic_end] + '''
/*
 * GENERATED by xnu/machine/um/tools/gen-machine-routines.py from xnu-12377.121.6
 * osfmk/i386/machine_routines.c (xnu-um: ml_get_interrupts_enabled, ml_set_interrupts_enabled and
 * kernel_preempt_check use the soft interrupt mask). Do not edit; re-run the generator.
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
#include <stdbool.h>
extern bool um_irq_enabled(void);
extern bool um_irq_set_enabled(bool enable);
extern void um_preempt_point(void);
extern vm_offset_t um_x86_ml_static_ptovirt(vm_offset_t paddr);
__attribute__((noreturn)) void um_fatal(const char *msg);
bool um_pmap_page_managed(ppnum_t pn);              /* um_pmap.c */
extern int vsnprintf(char *, size_t, const char *, va_list) __printflike(3, 0);
''' + s[lic_end:])
open(out, 'w').write(s)
