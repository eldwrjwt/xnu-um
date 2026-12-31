/*
 * xnu-um: with um_os27 (arm64 programs of macOS 27 on this x86_64 kernel) the machine names itself as Apple-silicon hardware.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * Boot-arg um_a64hw, default: as um_os27. 0: every answer stays as in stock XNU for x86_64.
 * 1, the same for every program:
 *   hw.optional.x86_64   the name does not exist (launchd: LimitLoadToHardware optional.x86_64)
 *   hw.optional.arm64    1
 *   hw.cputype           CPU_TYPE_ARM64
 *   hw.cpusubtype        CPU_SUBTYPE_ARM64E
 *   hw.machine           "arm64"
 *   hw.target            "VMA2MACOSAP"; hw.model, hw.product and the device tree: "VirtualMac2,1" unless um.model= names
 *                        another (um_identity.c). These are the names of a macOS VM on Apple silicon.
 *   machdep.cpu.brand_string  "Apple M1 (Virtual)"
 * Feature bits (hw.optional.arm.*, hw.cpufamily) are not touched: only the translator knows what it can do, and it answers them.
 * XNU's own choice of a program's slice (cpu_type()) and host_info are not touched either.
 */
#ifdef __x86_64__
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/um_os27.h>
#include <kern/startup.h>
#include <mach/machine.h>
#include <pexpert/pexpert.h>

#undef x86_64
extern struct sysctl_oid sysctl__hw_optional_x86_64;
extern struct sysctl_oid sysctl__hw_cputype, sysctl__hw_cpusubtype, sysctl__hw_machine, sysctl__hw_target, sysctl__machdep_cpu_brand_string;

static int
um_a64hw_int SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	return SYSCTL_OUT(req, &arg2, sizeof(arg2));
}

static int
um_a64hw_str SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	return SYSCTL_OUT(req, arg1, strlen(arg1) + 1);
}

static void
um_a64hw_init(void)
{
	uint32_t on = um_os27;
	static char machine[] = "arm64", target[] = "VMA2MACOSAP", brand[] = "Apple M1 (Virtual)";

	(void)PE_parse_boot_argn("um_a64hw", &on, sizeof(on));
	if (!on) {
		return;
	}
	sysctl__hw_cputype.oid_arg2 = CPU_TYPE_ARM64;
	sysctl__hw_cputype.oid_handler = um_a64hw_int;
	sysctl__hw_cpusubtype.oid_arg2 = CPU_SUBTYPE_ARM64E;
	sysctl__hw_cpusubtype.oid_handler = um_a64hw_int;
	sysctl__hw_machine.oid_arg1 = machine;
	sysctl__hw_machine.oid_handler = um_a64hw_str;
	sysctl__hw_target.oid_arg1 = target;
	sysctl__hw_target.oid_handler = um_a64hw_str;
	sysctl__machdep_cpu_brand_string.oid_arg1 = brand;
	sysctl__machdep_cpu_brand_string.oid_handler = um_a64hw_str;
	/* stock XNU for x86_64 has no hw.optional.arm64: the entry of x86_64 takes that name, so nothing is added or removed */
	sysctl__hw_optional_x86_64.oid_name = "arm64";
	sysctl__hw_optional_x86_64.oid_arg2 = 1;
	sysctl__hw_optional_x86_64.oid_handler = um_a64hw_int;
	printf("xnu-um: the machine names itself as Apple-silicon hardware (um_a64hw=1)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_a64hw_init);
#endif /* __x86_64__ */
