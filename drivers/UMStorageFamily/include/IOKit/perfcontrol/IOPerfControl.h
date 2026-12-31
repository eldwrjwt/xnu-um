/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMStorageFamily: IOBlockStoragePerfControlExports.h includes <IOKit/perfcontrol/IOPerfControl.h>. The internal SDK
 * IOStorageFamily is built against ships it; xnu-12377's installhdrs does not (iokit/IOKit/perfcontrol/Makefile:
 * NOT_KF_MI_HEADERS). Use XNU's own header (APSL) from the xnu-um source tree.
 */
#include "../../../../../xnu/src/iokit/IOKit/perfcontrol/IOPerfControl.h"
