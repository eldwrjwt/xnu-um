/*
 * xnu-um x86_64: shared slid pages across VMs, strict variant: the dyld cache uuid of a slid mapping's backing file.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * um_slide_cache_uuid(vp, mo, uuid, why): read dyld_cache_header.uuid (16 bytes at file offset 0x58) of the cache
 * file behind a shared-region pager's backing chain (the subcache that holds the mapping). The run key
 * (um_slide_key.h) uses it as the file's identity. The bottom object's pager is either a vnode pager (vp: the caller
 * holds an iocount on it from shared_region_map_and_slide, hence the non-blocking get) or, for a UMHostFS file
 * mapped through DAX, a DAX pager (mo, referenced by the caller; its vnode is taken with getwithvid).
 * Called at shared-region pager creation, no mutex held. A plain kernel-context read: nothing here touches code
 * signing, and page validation is unchanged.
 * Returns 0, else sets *why (UM_SLIDE_NOKEY_*: no vnode, get failed, read failed / short, zero uuid) and returns the
 * errno; the first failure of each kind is printed with the errno, vnode type and file system.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <stdint.h>
#include <mach/memory_object_types.h>
#include "um_slide_key.h"

extern int um_dax_pager_vnode_get(memory_object_t mo, struct vnode **vpp);

static uint32_t um_slide_uuid_told;

static void
um_slide_uuid_tell(uint32_t why, int err, vnode_t v, bool dax)
{
	const char *fs = "-";
	mount_t mp;

	if ((__atomic_fetch_or(&um_slide_uuid_told, 1u << why, __ATOMIC_RELAXED) & (1u << why)) != 0) {
		return;
	}
	if (v != NULLVP && (mp = vnode_mount(v)) != NULL) {
		fs = vfs_statfs(mp)->f_fstypename;
	}
	printf("xnu-um slide share: no key (%s): errno %d, %s pager, vnode %s type %d fs %s\n",
	    why == UM_SLIDE_NOKEY_VNODE ? "no vnode" : why == UM_SLIDE_NOKEY_GET ? "vnode get failed" :
	    why == UM_SLIDE_NOKEY_READ ? "header read failed or short" : "all-zero uuid",
	    err, dax ? "DAX" : "vnode", v != NULLVP ? "yes" : "none", v != NULLVP ? (int)vnode_vtype(v) : -1, fs);
}

int um_slide_cache_uuid(void *vp, void *mo, uint8_t uuid[16], uint32_t *why);
int
um_slide_cache_uuid(void *vp, void *mo, uint8_t uuid[16], uint32_t *why)
{
	vnode_t v = (vnode_t)vp;
	vfs_context_t ctx = vfs_context_kernel();
	int resid = 0, err;
	bool dax = false;

	if (v != NULLVP) {
		err = vnode_getwithref_noblock(v);
	} else if (mo != NULL) {
		dax = true;
		err = um_dax_pager_vnode_get((memory_object_t)mo, &v);
		if (err == ENOENT) {
			*why = UM_SLIDE_NOKEY_VNODE;
			um_slide_uuid_tell(*why, err, NULLVP, dax);
			return err;
		}
	} else {
		*why = UM_SLIDE_NOKEY_VNODE;
		um_slide_uuid_tell(*why, EINVAL, NULLVP, dax);
		return EINVAL;
	}
	if (err != 0) {
		*why = UM_SLIDE_NOKEY_GET;
		um_slide_uuid_tell(*why, err, dax ? NULLVP : v, dax);
		return err;
	}
	err = vn_rdwr(UIO_READ, v, (caddr_t)uuid, 16, (off_t)UM_SLIDE_UUID_OFF, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	if (err == 0 && resid != 0) {
		err = EIO;
	}
	if (err != 0) {
		*why = UM_SLIDE_NOKEY_READ;
	} else if (!um_slide_uuid_valid(uuid)) {
		err = ENOENT;
		*why = UM_SLIDE_NOKEY_ZERO;
	}
	if (err != 0) {
		um_slide_uuid_tell(*why, err, v, dax);
	}
	vnode_put(v);
	return err;
}
