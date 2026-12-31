/*
 * xnu-um TEMPORARY kernel entry (arm64, SECONDARY target; M1 / K3). The machine layer replaces it with the
 * real one in xnu/machine/um/arm64/ (link.sh drops this file as soon as another object defines _um_kernel_entry).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * K3 scope: the arm64e image links (every machine symbol XNU's arm64 objects need but nobody defines is a
 * generated UM-STUB) and this entry proves the hostops contract from arm64e code: save ops/bootinfo, check the
 * versions, print a banner and the boot-args through ops->console_write, then stop. Nothing XNU runs yet:
 * on arm64 current_thread()/cpu_data come from TPIDR_EL1 (EL1-only), so kernel_startup_bootstrap() needs the
 * K1 machine layer first.
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include "../um_stubs.h"

__attribute__((noreturn)) void um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi);
const struct um_hostops *um_a64_hostops_resign(const struct um_hostops *ops);   /* machine/um/arm64/um_hostops_pac.c */

__attribute__((noreturn, visibility("default"))) void
um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi)
{
	if (ops == NULL) {
		__builtin_trap();
	}
	/* calls go through the kernel's re-signed copy (type-discriminated arm64e function pointers) */
	um_host = um_a64_hostops_resign(ops);
	um_boot = bi;
	um_puts("xnu-um: XNU xnu-12377.121.6 (arm64e, DEVELOPMENT, VMAPPLE stand-in) um_kernel_entry [temporary stub entry]\n");
	if (ops->version != UM_HOSTOPS_VERSION || bi == NULL || bi->version != UM_HOSTOPS_VERSION) {
		um_stub_hit("um_kernel_entry: hostops/bootinfo version mismatch");
	}
	um_puts("xnu-um: boot-args: ");
	um_puts(bi->boot_args ? bi->boot_args : "");
	um_puts("\nxnu-um: phys_size ");
	um_put_hex(bi->phys_size);
	um_puts(", host page ");
	um_put_hex(bi->host_page_size);
	um_puts("\n");
	um_stub_hit("um_kernel_entry arm64 stub path ends (next: K1 machine layer: cpu_data/TPIDR, arm_vm_init, kernel_startup_bootstrap)");
}
