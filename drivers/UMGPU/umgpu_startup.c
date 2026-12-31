/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMGPU: boot hook for the statically linked UMGPUAccelerator + UMGPUUserClient (pattern of drivers/UMStorageFamily/umsf_startup.c).
 * The class registers through its static OSMetaClass constructor; this STARTUP(EARLY_BOOT) hook (after
 * PE_init_iokit()) hands its IOKitPersonality to gIOCatalogue so it matches on IOResources.
 * Linking it needs IOGraphicsFamily (IOAccelerator) in the same image or kernel collection: see
 * host/backends/gpu/STATUS.md. Not in link.sh's default UM_DRIVERS.
 * UM-COMPONENT: osfmk
 */
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <stdbool.h>

extern bool umgpu_register_personalities(void);

static void
umgpu_bootstrap(void)
{
	if (!umgpu_register_personalities()) {
		printf("UMGPU: registering the IOKit personality failed\n");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_THIRD, umgpu_bootstrap);
