/*
 * xnu-um hostfs: internal pure-logic helpers (no syscalls), unit-tested in tests/hostfs/test_pure.c.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef HOSTFS_INTERNAL_H
#define HOSTFS_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

/* host xattr names */
#define HOSTFS_XA_META     "user.xnu-um.meta"   /* Darwin metadata record, see hostfs_meta_encode() */
#define HOSTFS_XA_DARWIN   "user.xnu-um.x."     /* + Darwin xattr name: value stored inline */
#define HOSTFS_XA_SIDECAR  "user.xnu-um.r."     /* + Darwin xattr name: value is a sidecar id (hex) */
#define HOSTFS_XA_OWNER    "user.xnu-um.of"     /* on a sidecar: the file it was written for (link_name) */
#define HOSTFS_STORE_DIR   ".xnu-um"            /* hidden per-export store at the export root */

/* Linux errno -> Darwin errno (both positive). */
int hostfs_errno_l2d(int linux_errno);

/* Darwin metadata persisted in user.xnu-um.meta */
#define HM_MODE  0x01u
#define HM_UID   0x02u
#define HM_GID   0x04u
#define HM_FLAGS 0x08u
#define HM_RDEV  0x10u
#define HM_BTIME 0x20u
struct hostfs_meta {
	uint32_t have;        /* HM_* bits: which fields are valid */
	uint32_t mode;        /* full Darwin mode: S_IFMT | 07777 */
	uint32_t uid, gid;
	uint32_t flags;       /* Darwin st_flags */
	uint32_t rdev;        /* Darwin dev_t (major << 24 | minor) */
	int64_t  btime_ns;
};
/* Text record "v1 mode=0104755 uid=0 gid=0 flags=0x0 rdev=0x0 btime=1700000000000000000".
   Returns length written (no NUL counted) or -1 if the buffer is too small. */
int hostfs_meta_encode(const struct hostfs_meta *m, char *buf, size_t len);
/* Returns 0 or -1 (malformed / unknown version). Unknown keys are ignored (forward compatible). */
int hostfs_meta_decode(const char *buf, size_t len, struct hostfs_meta *m);

/* Darwin flags that the host side refuses to store (we cannot honour them). */
#define HOSTFS_FLAGS_UNSUPPORTED (0x00000020u /*UF_COMPRESSED*/ | 0x40000000u /*SF_DATALESS*/)

/* host file type (Linux S_IFMT) + metadata -> Darwin mode (Darwin S_IFMT | perms). */
uint32_t hostfs_compose_mode(uint32_t host_mode, const struct hostfs_meta *m);
/* Darwin S_IFMT -> DT_* */
uint8_t hostfs_mode_to_dtype(uint32_t mode);
/* Darwin vtype (VREG..VFIFO) -> S_IFMT, 0 if invalid */
uint32_t hostfs_vtype_to_ifmt(uint32_t vtype);
/* Host permission bits to use for a Darwin mode: owner can always read/write (and search dirs);
   setuid/setgid/sticky never reach the host inode. */
uint32_t hostfs_host_perms(uint32_t darwin_mode, int is_dir);

/*
 * Case folding for case-insensitive exports: simple Unicode case folding for Latin (incl.
 * Latin-1, Extended-A, Extended Additional), Greek, Cyrillic, Armenian and fullwidth ASCII.
 * Invalid UTF-8 bytes are passed through unchanged (ASCII-folded). No normalization (APFS is also
 * normalization-insensitive; documented limitation). Returns output length, or (size_t)-1 if 'out'
 * is too small. Output is NOT NUL terminated.
 */
size_t hostfs_fold(const char *in, size_t inlen, char *out, size_t outcap);
#define HOSTFS_FOLD_MAX(n) ((n) * 3u + 4u)   /* worst-case growth of folding */

/* Validate one path component from the guest: non-empty, no '/', no NUL, <= 255 bytes. */
int hostfs_name_ok(const char *name);

#endif /* HOSTFS_INTERNAL_H */
