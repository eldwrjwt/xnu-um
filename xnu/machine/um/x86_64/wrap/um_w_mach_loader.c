/*
 * xnu-um x86_64 wrapper TU: unmodified bsd/kern/mach_loader.c. Every file this loader reads (vn_rdwr: the load commands of the program and of dyld, the
 * dyld header, the signature) leaves Linux's hands for good before the read (um_fs.h), so before a load command is parsed or a signature is added.
 * With um_fs off the wrapper is the stock function and one compare. Replaces mach_loader.o.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>
#include "um_fs.h"

static inline int
um_fs_loader_rdwr(enum uio_rw rw, struct vnode *vp, caddr_t base, int len, off_t offset, enum uio_seg segflg, int ioflg, kauth_cred_t cred,
    int *aresid, proc_t p)
{
	if (__improbable(um_fs_on)) {
		um_fs_never(vp, UM_FW_LOADER);
	}
	return vn_rdwr(rw, vp, base, len, offset, segflg, ioflg, cred, aresid, p);
}
#define vn_rdwr um_fs_loader_rdwr
#include "src/bsd/kern/mach_loader.c"
#undef vn_rdwr
