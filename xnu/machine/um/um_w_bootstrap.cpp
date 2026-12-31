/*
 * xnu-um wrapper TU over libsa/bootstrap.cpp (KLDBootstrap): its prelink-info section lookups go through
 * um_kext_prelink_section() (um_kext.cpp), which answers for host-loaded kexts (P-M7). P-K3: right before
 * readStartupExtensions() sends the personalities to the catalog (both readPrelinkedExtensions() passes and the
 * kernel component kexts are done, nothing has started), um_kext_protect_host_segments() gives each host-linked
 * kext's segments their own protections. Nothing else changes.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: libkern
 * UM-CFLAGS: -DLIBSA_KERNEL_PRIVATE -DLIBKERNCPP -DCRYPTO -DHIBERNATION -DIOTRACKING -DNETWORKING -DZLIB -I../../src/libsa
 */
#include <libkern/kernel_mach_header.h>

extern "C" kernel_section_t *um_kext_prelink_section(kernel_mach_header_t *mh, const char *segname,
    const char *sectname);
#define getsectbynamefromheader(mh, seg, sect) um_kext_prelink_section((mh), (seg), (sect))

/*
 * OSKext.h first, so its declaration of sendAllKextPersonalitiesToCatalog is not macro-expanded; with
 * IOKIT_ENABLE_SHARED_PTR as bootstrap.cpp defines it before its own includes
 */
#define IOKIT_ENABLE_SHARED_PTR
#include <libkern/c++/OSKext.h>
extern "C" void um_kext_protect_host_segments(void);
#define sendAllKextPersonalitiesToCatalog(arg) \
	sendAllKextPersonalitiesToCatalog((um_kext_protect_host_segments(), (arg)))

#include "../../src/libsa/bootstrap.cpp"
