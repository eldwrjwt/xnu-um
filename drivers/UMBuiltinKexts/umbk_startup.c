/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * xnu-um builtin kexts: boot-time check that OSKext knows every builtin ID as a loaded builtin interface kext
 * (um_builtin_kexts.cpp). STARTUP(EARLY_BOOT) runs after PE_init_iokit() -> StartIOKit(), which recorded the
 * startup extensions (libsa/bootstrap.cpp readStartupExtensions).
 * UM-COMPONENT: osfmk
 */
#include <kern/startup.h>

extern void um_builtin_kexts_verify(void);

STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_builtin_kexts_verify);
