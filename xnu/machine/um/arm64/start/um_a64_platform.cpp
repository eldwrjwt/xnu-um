/*
 * xnu-um arm64: the CPU registration hook of UMPlatformExpert (machine/um/um_platform.cpp, registerCPUs()).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit
 *
 * K1 (planned): one IOCPU per /cpus/cpuN node, ml_processor_register(ml_processor_info_t *) for each, then start.
 * Until then, reaching IOKit platform matching on arm64 stops here, loudly.
 */
#include <IOKit/IOService.h>
#include <kern/debug.h>

void um_md_register_cpus(IOService *pe);

void
um_md_register_cpus(__unused IOService *pe)
{
	panic("xnu-um: arm64 UMPlatformExpert CPU registration is not implemented yet (K1)");
}
