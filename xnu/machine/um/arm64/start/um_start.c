/*
 * xnu-um arm64e boot: _um_kernel_entry (replaces osfmk/arm64/start.s + arm_init()). SECONDARY target.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * What start.s and iBoot do on bare metal is done here instead:
 *   - attach the host-ops table through the kernel's re-signed copy (um_hostops_pac.c: XNU arm64e calls
 *     function pointers with type-discriminated PAC) and validate it (um_hostops.c);
 *   - build the device tree and boot_args a booter would pass (um_a64_dt.c);
 *   - switch to the boot CPU's interrupt stack (intstack_top) and run um_a64_arm_init().
 * um_a64_arm_init() is osfmk/arm/arm_init.c arm_init() in the same order, without the hardware set-up the host
 * owns: no image rebase (the host loader slid and signed the image), no static_if text patching, no Apple
 * implementation registers, no PAN, no SPTM/PPL. The current thread lives in the vCPU host thread's TLS slot
 * (um_a64_cswitch.c). The page size the kernel advertises is 16 KiB (PAGE_MAX_SHIFT) whatever the
 * host page size: macOS arm64 binaries are laid out for 16 KiB pages.
 * Boot gets up to the first kprintf through the stock pexpert path (kernel_startup_initialize_upto(KPRINTF),
 * serial = the host console, um_w_pe_serial.c), then um_fatal. Next: arm_vm_init's counterpart on um_bi's
 * physmap (an arm64 pmap), the console, machine_startup().
 */
#include "um_a64.h"
#include <mach/mach_types.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/startup.h>
#include <kern/timer_call.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/misc_protos.h>
#include <arm/rtclock.h>
#include <vm/vm_protos.h>
#include "um_private.h"
#include "um_trustcache.h"

__attribute__((noreturn, visibility("default")))
void um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi);

extern boot_args const_boot_args;      /* arm_init.c */
extern vm_offset_t intstack_top;       /* data.s: boot CPU interrupt stack */
extern vm_offset_t excepstack_top;     /* data.s: boot CPU exception stack */
extern void cpu_bootstrap(void);       /* arm64/cpu.c */
extern void cpu_init(void);            /* arm64/cpu.c */

bool um_a64_irq_ready;

#define UM_A64_DT_SIZE 16384
static uint8_t um_a64_dt[UM_A64_DT_SIZE] __attribute__((aligned(16)));
static uint8_t um_a64_tc_scratch[4096];
static boot_args um_a64_boot_args __attribute__((aligned(16)));

typedef void (*um_a64_kputc_t)(char);
extern um_a64_kputc_t PE_kputc;        /* pe_kprintf.c */

static void
um_a64_early_kputc(char c)
{
	if (c != '\r') {
		um_ops->console_write(&c, 1);
	}
}

__attribute__((noreturn, visibility("default")))
void
um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi)
{
	uint32_t dt_len;

	if (ops == NULL) {
		__builtin_trap();
	}
	um_hostops_attach(um_a64_hostops_resign(ops), bi);
	um_early_puts("xnu-um: XNU xnu-12377.121.6 arm64e DEVELOPMENT: um_kernel_entry (machine layer)\n");
#if XNU_UM_TESTS
	um_early_puts("xnu-um: TEST BUILD (XNU_UM_TESTS=1), not for promotion\n");
#endif /* XNU_UM_TESTS */
	um_early_putx("xnu-um: vCPUs ", um_ncpus);
	um_early_putx("xnu-um: RAM bytes ", um_bi.phys_size);
	um_early_putx("xnu-um: host page ", um_bi.host_page_size);
	um_early_putx("xnu-um: counter Hz ", um_a64_cntfrq());

	uint32_t tc_count = 0;
	uint32_t tc_len = um_trustcache_build(um_bi.boot_args, um_a64_tc_scratch,
	    (uint32_t)sizeof(um_a64_tc_scratch), &tc_count);
	uint64_t tc_pa = 0;

	if (tc_len != 0) {
		uint64_t hi = um_bi.phys_avail_end & ~(uint64_t)0x3fff;
		uint64_t lo = (um_bi.phys_free + 0x3fff) & ~(uint64_t)0x3fff;
		if (hi > lo + 16384 && hi <= um_bi.phys_base + um_bi.phys_size) {
			tc_pa = hi - 16384;
			um_bi.phys_avail_end = tc_pa;
			bcopy(um_a64_tc_scratch, (uint8_t *)um_bi.physmap + (tc_pa - um_bi.phys_base), tc_len);
			um_early_putx("xnu-um: trust cache: entries ", tc_count);
			um_early_putx("xnu-um: trust cache: pa ", tc_pa);
		} else {
			tc_len = 0;
		}
	}

	dt_len = um_a64_build_device_tree(um_a64_dt, sizeof(um_a64_dt), tc_pa, tc_len);
	um_a64_build_boot_args(&um_a64_boot_args, um_a64_dt, dt_len);
	um_early_putx("xnu-um: device tree bytes ", dt_len);

	um_a64_boot_on_stack((uintptr_t)&intstack_top);
}

/* osfmk/arm/arm_init.c arm_init(), boot CPU, on the interrupt stack (see the file comment for what is left out) */
__attribute__((noreturn))
void
um_a64_arm_init(void)
{
	boot_args *args;
	thread_t thread;
	int boot_cpu_id;

	const_boot_args = um_a64_boot_args;
	BootArgs = args = &const_boot_args;
	/* early panics print (debug.c: PE_kputc == NULL means silent); PE_init_kprintf replaces it at KPRINTF */
	PE_kputc = um_a64_early_kputc;

	cpu_data_init(&BootCpuData);
	PE_init_platform(FALSE, args);
	um_early_puts("xnu-um: PE_init_platform done\n");
	{
		uint32_t pcs = 0;               /* the PCI slot is x86_64 only (x86_64/devices/um_pcislot.c) */

		if (PE_parse_boot_argn("um_pcislot", &pcs, sizeof(pcs)) && pcs != 0) {
			um_early_puts("xnu-um: um_pcislot refused: no PCI slot on arm64\n");
		}
	}

	PAGE_SHIFT_CONST = PAGE_MAX_SHIFT;
	page_shift_user32 = PAGE_MAX_SHIFT;

	ml_parse_cpu_topology();
	boot_cpu_id = ml_get_boot_cpu_number();
	if (boot_cpu_id != 0) {
		um_fatal("xnu-um: arm64: the boot CPU is not vCPU 0");
	}
	BootCpuData.cpu_number = (unsigned short)boot_cpu_id;
	BootCpuData.intstack_top = (vm_offset_t)&intstack_top;
	BootCpuData.istackptr = &intstack_top;
	BootCpuData.excepstack_top = (vm_offset_t)&excepstack_top;
	BootCpuData.excepstackptr = &excepstack_top;
	CpuDataEntries[boot_cpu_id].cpu_data_vaddr = &BootCpuData;
	CpuDataEntries[boot_cpu_id].cpu_data_paddr = (void *)((uintptr_t)args->physBase +
	    ((uintptr_t)&BootCpuData - (uintptr_t)args->virtBase));

	thread = thread_bootstrap();
	thread->machine.CpuDatap = &BootCpuData;
	thread->machine.pcpu_data_base_and_cpu_number = ml_make_pcpu_base_and_cpu_number(0, BootCpuData.cpu_number);
	machine_set_current_thread(thread);
	if (current_thread() != thread) {
		um_fatal("xnu-um: arm64: current_thread() does not read back the TLS slot");
	}
	um_early_puts("xnu-um: current thread set (TLS slot)\n");
	/* as stock: preemption "enabled" so the bootstrap thread can take mutexes; nothing else runs yet */
	thread->machine.preemption_count = 0;
	cpu_bootstrap();
	um_early_puts("xnu-um: cpu_bootstrap done\n");

	rtclock_early_init();
	um_early_puts("xnu-um: rtclock_early_init done\n");
	kernel_startup_bootstrap();
	um_early_puts("xnu-um: kernel_startup_bootstrap done (tunables, timeouts, locks)\n");

	timer_call_init();
	cpu_init();
	processor_bootstrap();
	um_early_puts("xnu-um: timer_call_init, cpu_init, processor_bootstrap done\n");

	/* stock order: arm_vm_init() comes here; kprintf needs no VM, so the KPRINTF step comes first */
	kernel_startup_initialize_upto(STARTUP_SUB_KPRINTF);
	kprintf("kprintf initialized\n");
	kprintf("xnu-um: arm64: first kprintf from XNU (%s)\n", "pexpert serial -> host console");

	um_fatal("xnu-um: arm64 machine layer ends here (next: arm_vm_init counterpart, console, machine_startup)");
}
