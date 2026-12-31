/* SPDX-License-Identifier: BSD-2-Clause-Patent (this wrapper); src/kern/kern_support.c is Apple's, under the APSL. */
/*
 * UMPthread: com.apple.kec.pthread (libpthread kern/) linked statically into the xnu-um image.
 * UM-COMPONENT: kext  (xnu/build/um-cc.py: built like the real kext, against the exported Kernel.framework headers)
 * UM-CFLAGS: -Isrc/private -Isrc/include -Isrc -std=gnu11 -DXNU_KERNEL_PRIVATE -DMACH_KERNEL_PRIVATE -DABSOLUTETIME_SCALAR_TYPE -DNEEDS_SCHED_CALL_T -D__PTHREAD_EXPOSE_INTERNALS__ -DMACH_ASSERT -DDEBUG
 */
#include "umpthread_namespace.h"
#include "src/kern/kern_support.c"
