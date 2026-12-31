/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMPthread: libpthread's kext defines a few global names that XNU itself also defines (the kext normally lives in its
 * own Mach-O, so they never meet). Statically linked into the xnu-um image they would collide, and link.sh's
 * auto-exclusion would drop the XNU object that defines them. Rename the kext's copies (same approach as UniXNU's
 * scripts/build-libpthread-kernel.py, prefix pthread519_ there). Checked by drivers/UMPthread/check-namespace.sh.
 */
#ifndef _UMPTHREAD_NAMESPACE_H_
#define _UMPTHREAD_NAMESPACE_H_
#define pthread_kern    umpthread_pthread_kern          /* XNU: bsd/pthread/pthread_shims.c (&pthread_callbacks) */
#define current_uthread umpthread_current_uthread       /* XNU: bsd/kern/kern_fork.c et al. */
#endif
