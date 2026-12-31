/*
 * umhostfs_a64sys.h: P-HX1, the interface between UMHostFS and the kernel for the a64sys helper volume
 * (saved translations, docs/AOT.md). The only place of these four prototypes and the two answers
 * below (a64run may include it outside the kernel: only the two constants then): UMHostFS (umhostfs.h
 * includes this file) and the kernel's callers and writer mark include it, so a signature change is a compile error
 * on both sides. Location: xnu/src/bsd/sys, which the kernel's bsd files and the drivers both search.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _SYS_UMHOSTFS_A64SYS_H_
#define _SYS_UMHOSTFS_A64SYS_H_

#ifdef KERNEL
#include <stdbool.h>
#include <sys/cdefs.h>
#include <sys/kernel_types.h>   /* vnode_t, vfs_context_t */
#endif

/*
 * What a program sees of the helper volume, both answered by UMHostFS alone for an open descriptor (a64run asks
 * them on its read-only descriptor before it maps a saved translation; AGENTS.md, 30 Dec):
 * - fstatfs: f_fstypename "umhostfs" and f_fssubtype UMHFS_FSSUBTYPE_A64SYS: the file lies on a helper=1 mount.
 *   Every other UMHostFS mount reports 0, and a helper mount never reports another type name. Set from the
 *   host's export flag (hfs_export_flags) only; no mount option or call changes it.
 * - fstat: UMHFS_SF_SEALED in st_flags: a regular file on a helper=1 mount that is sealed (write-once). Absent
 *   while its writer still writes it, on every other file and volume, and in getattrlistbulk entries. One of
 *   the SF_SYNTHETIC bits: the VFS clears them from every chflags/setattrlist request (vnode_authattr), so no
 *   program sets it, and copies do not carry it; UMHostFS also clears it from what any host reports.
 * Anything else (another type name or subtype, the bit missing) means: not a sealed helper file.
 */
#define UMHFS_FSSUBTYPE_A64SYS 0x4858u        /* 'HX'; fits the 16-bit f_reserved1 of the old statfs too */
#define UMHFS_SF_SEALED        0x80000000u    /* in SF_SYNTHETIC (0xc0000000); SF_DATALESS is the other bit */

#ifdef KERNEL
__BEGIN_DECLS

/*
 * The kernel's writer mark: true if ctx's process is the a64sys writer. Defined by the kernel (a normal, strong
 * definition with exactly this signature). UMHostFS has a weak default that answers false (nobody is the writer), for
 * kernels without the mark; the link shows which one it took (klinkm-hx1-in.sh, HX_WRITER). Never declare it weak.
 */
bool um_a64sys_writer(vfs_context_t ctx);

/*
 * Defined by UMHostFS. 1 if vp is a UMHostFS vnode of a helper=1 mount, else 0 (other file systems, NULL, dead or
 * reclaimed vnodes). Needs only the caller's iocount, takes no lock, never sleeps.
 */
int umhfs_vnode_helper(vnode_t vp);

/*
 * Defined by UMHostFS. 1 only for a regular file on a helper=1 mount that is sealed (write-once: its creating
 * descriptor has closed, or it was loaded any other way), else 0, also while the writer still writes it (between
 * its create and the creating descriptor's last close). Same rules as umhfs_vnode_helper; sealed is final.
 */
int umhfs_vnode_sealed(vnode_t vp);

/*
 * Defined by UMHostFS, called once by bsd_init after the root is mounted: mounts the helper=1 export at
 * /private/var/db/xnu-um/a64sys if that folder exists. 0: mounted; ENOENT: no helper export or no folder; ENOTSUP:
 * the host's table has no hfs_export_flags; EINVAL: more than one helper export; else kernel_mount's error.
 */
int umhostfs_a64sys_mount(void);

__END_DECLS
#endif /* KERNEL */

#endif /* _SYS_UMHOSTFS_A64SYS_H_ */
