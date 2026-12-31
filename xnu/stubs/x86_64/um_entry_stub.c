/*
 * xnu-um TEMPORARY kernel entry (x86_64). The xnu-machine agent replaces it with the real one in
 * xnu/machine/um/x86_64/ (link.sh drops this file as soon as another object defines _um_kernel_entry).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * What it does, mirroring the start of osfmk/i386/i386_init.c vstart()/i386_init() and
 * tests/unit/mocks/fake_kinit.c (Apple's user-mode XNU bring-up), without any privileged instruction:
 *   1. save ops/bootinfo, print a banner via ops->console_write
 *   2. build an x86 boot_args (Revision 2/Version 2) from um_boot_info: command line, memory size
 *   3. PE_state.bootArgs = &boot_args (what PE_init_platform(FALSE) would do, minus the EFI device tree)
 *   4. %gs base = cpu_data_master (wrgsbase; Linux enables CR4.FSGSBASE), cpu_data_alloc(TRUE)
 *   5. kernel_startup_bootstrap()  (tunables + locks; MI code)
 *   6. stop with "UM-STUB: um_kernel_entry stub path ends" (next would be i386_init's tsc_init/rtclock, cpu_init, i386_vm_init)
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include <pexpert/i386/boot.h>
#include <i386/cpu_data.h>
#include "../um_stubs.h"

extern void kernel_startup_bootstrap(void);
extern cpu_data_t *cpu_data_alloc(boolean_t is_boot_cpu);
extern cpu_data_t *cpu_data_master;   /* osfmk/i386/mp_desc.c */
__attribute__((noreturn)) void um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi);

static boot_args um_boot_args;

static void
um_copy_cmdline(char *dst, const char *src, unsigned n)
{
	unsigned i = 0;
	if (src) {
		for (; i + 1 < n && src[i]; i++) {
			dst[i] = src[i];
		}
	}
	dst[i] = 0;
}

__attribute__((noreturn, visibility("default"))) void
um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi)
{
	um_host = ops;
	um_boot = bi;
	um_puts("xnu-um: XNU xnu-12377.121.6 (x86_64, DEVELOPMENT) um_kernel_entry [temporary stub entry]\n");
	if (ops == NULL || ops->version != UM_HOSTOPS_VERSION || bi == NULL || bi->version != UM_HOSTOPS_VERSION) {
		um_stub_hit("um_kernel_entry: hostops/bootinfo version mismatch");
	}
	um_puts("xnu-um: boot-args: ");
	um_puts(bi->boot_args ? bi->boot_args : "");
	um_puts("\nxnu-um: phys_size ");
	um_put_hex(bi->phys_size);
	um_puts("\n");

	um_boot_args.Revision = kBootArgsRevision2_0;
	um_boot_args.Version = kBootArgsVersion2;
	um_boot_args.efiMode = kBootArgsEfiMode64;
	um_copy_cmdline(um_boot_args.CommandLine, bi->boot_args, BOOT_LINE_LENGTH);
	um_boot_args.PhysicalMemorySize = bi->phys_size;
	/* kernelBootArgs is static in i386_init.c (set by vstart); PE_state carries it for MI code. */
	PE_state.bootArgs = &um_boot_args;
	PE_state.initialized = TRUE;

	/* per-cpu data: %gs-relative accesses (current_thread(), cpu_number()) go to cpu_data_master */
	uint64_t gs = (uint64_t)cpu_data_master;
	__asm__ volatile ("wrgsbase %0" :: "r"(gs) : "memory");
	(void)cpu_data_alloc(TRUE);
	um_puts("xnu-um: %gs = cpu_data_master, calling kernel_startup_bootstrap()\n");

	kernel_startup_bootstrap();
	um_puts("xnu-um: kernel_startup_bootstrap() returned\n");
	um_stub_hit("um_kernel_entry stub path ends (next: tsc_init, rtclock_early_init, cpu_init, i386_vm_init)");
}
