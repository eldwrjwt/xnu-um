/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMStorageFamily: boot hook for the statically linked com.apple.iokit.IOStorageFamily.
 *
 * IOStorageFamily has no kmod start routine; its classes (IOMedia, IOBlockStorageDriver, the partition schemes,
 * IOMediaBSDClient) register through their static OSMetaClass constructors, which OSlibkernInit() runs for the whole
 * kernel image inside PE_init_iokit().  What a kext load would add on top is the IOKitPersonalities, so this
 * STARTUP(EARLY_BOOT) hook (after PE_init_iokit(), before bsd_init()) hands them to gIOCatalogue.
 * UM-COMPONENT: osfmk
 */
#include <kern/startup.h>
#include <kern/misc_protos.h>

extern void umsf_register_personalities(void);

static void
umsf_bootstrap(void)
{
	umsf_register_personalities();
	printf("UMStorageFamily: com.apple.iokit.IOStorageFamily 2.1 (IOStorageFamily-337.100.1) registered (static), "
	    "6 personalities\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_THIRD, umsf_bootstrap);
