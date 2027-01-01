/*
 * um_fmap_bsd.c - what um_dax.c asks about a page's signature before it checks the page ahead (um_fmap).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>

int um_fmap_cs_kind(struct vnode *vp, uint64_t off);

/* 0: no record covers the page; 1: its blocks are a page or less; 2: larger. Finds the record that cs_validate_page finds */
int
um_fmap_cs_kind(struct vnode *vp, uint64_t off)
{
	for (struct cs_blob *b = ubc_get_cs_blobs(vp); b != NULL; b = b->csb_next) {
		const off_t o = (off_t)off - b->csb_base_offset;
		if (o >= b->csb_start_offset && o < b->csb_end_offset &&
		    b->csb_mem_kaddr != NULL && b->csb_cd != NULL) {
			return b->csb_hash_pageshift > PAGE_SHIFT ? 2 : 1;
		}
	}
	return 0;
}
