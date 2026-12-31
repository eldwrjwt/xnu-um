/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMDisplay: boot hook for the statically linked UMFramebuffer (pattern of drivers/UMStorageFamily/umsf_startup.c).
 * The class registers through its static OSMetaClass constructor; this STARTUP(EARLY_BOOT) hook (after
 * PE_init_iokit()) hands its IOKitPersonality to gIOCatalogue so it matches on IOResources.
 * Linking it needs IOGraphicsFamily (IOFramebuffer) in the same image or kernel collection: see
 * host/backends/gpu/STATUS.md. Not in link.sh's default UM_DRIVERS.
 * UM-COMPONENT: osfmk
 */
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <stdbool.h>

extern bool umdisplay_register_personalities(void);

static void
umdisplay_bootstrap(void)
{
	if (!umdisplay_register_personalities()) {
		printf("UMDisplay: registering the IOKit personality failed\n");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_THIRD, umdisplay_bootstrap);
