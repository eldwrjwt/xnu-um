/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMPthread: run the statically linked pthread kext's kmod start routine during boot, as the kernel would for a
 * builtin kmod. pthread_start() calls pthread_kext_register(&pthread_internal_functions, &pthread_kern), which XNU's
 * bsd_init() -> pthread_init() needs ("pthread kernel extension not loaded (function table is NULL)").
 *
 * STARTUP(EARLY_BOOT): kernel_bootstrap_thread() runs it before STARTUP_SUB_LOCKDOWN (pthread_functions is
 * SECURITY_READ_ONLY_LATE) and before bsd_init(). Same placement as UniXNU's bsd/kern/source_pthread_bootstrap.c.
 * UM-COMPONENT: bsd   (xnu/build/um-cc.py: compile with the flags of XNU's own bsd objects)
 */
#include <kern/startup.h>
#include <kern/debug.h>
#include <sys/systm.h>          /* printf */
#include <libkern/section_keywords.h>
#include <mach/kmod.h>

extern kern_return_t pthread_start(kmod_info_t *ki, void *d);

SECURITY_READ_ONLY_LATE(kern_return_t) umpthread_start_status = KERN_FAILURE;

static kmod_info_t umpthread_kmod_info = {
	.info_version = KMOD_INFO_VERSION,
	.name = "com.apple.kec.pthread",
	.version = "539.100.4",
};

static void
umpthread_bootstrap(void)
{
	umpthread_start_status = pthread_start(&umpthread_kmod_info, NULL);
	if (umpthread_start_status != KERN_SUCCESS) {
		panic("UMPthread: pthread_start failed: %d", umpthread_start_status);
	}
	printf("UMPthread: com.apple.kec.pthread 539.100.4 registered (static)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, umpthread_bootstrap);
