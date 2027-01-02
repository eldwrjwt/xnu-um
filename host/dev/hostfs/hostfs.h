/*
 * xnu-um hostfs: host-directory filesystem backend (Linux host side).
 *
 * Implements the hfs_* members of struct um_hostops (include/um/hostops.h) over one or more
 * "export" directories on the host. See docs/hostfs.md for the on-disk scheme.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef HOSTFS_H
#define HOSTFS_H

#include <stdint.h>
#include "um/hostops.h"

#define HOSTFS_MAX_EXPORTS 16u

/*
 * Extensions to the hostops contract used by the kernel side.
 * Until they are merged into hostops.h, both sides use these local definitions.
 */
#ifndef UM_HFS_SET_RDEV
#define UM_HFS_SET_RDEV 256u   /* hfs_setattr: set attr->rdev (device-node placeholders) */
#endif

struct hostfs_export_opts {
	uint32_t case_insensitive;   /* 1: APFS-style case-insensitive, case-preserving lookups */
	uint32_t read_only;          /* 1: every mutating op returns -EROFS */
	uint32_t allow_xdev;         /* 1: allow crossing host mount points below the export root */
	uint32_t default_uid;        /* owner reported for objects without user.xnu-um.meta (default 0) */
	uint32_t default_gid;        /* group reported for objects without user.xnu-um.meta (default 0) */
	uint32_t xattr_inline_max;   /* Darwin xattr values larger than this go to the sidecar store
	                                (0 = default 1024; host xattr space on ext4 is ~one block per inode) */
	uint32_t sealed;             /* 1: read-only except below objects carrying the host xattr
	                                user.xnu-um.rw (inherited at lookup); see docs/hostfs.md */
};

/* Register export 'id' rooted at host directory 'path'. Returns 0 or -(Darwin errno). */
int64_t hostfs_export_add(uint32_t id, const char *path, const struct hostfs_export_opts *opts);
/* Drop an export (all handles of it must be closed). */
int64_t hostfs_export_remove(uint32_t id);
/* Fill the hfs_* members of a hostops table. */
void hostfs_fill_ops(struct um_hostops *ops);
int64_t hostfs_dup_rdfd(um_hfd_t f);   /* DAX glue (hostfs_module.c) */
/* Number of open handles (tests / leak checks). */
uint64_t hostfs_open_handles(void);
/* fd reserve: fds held by handles now, and handle fds refused with ENFILE at the cap (limit - max(4096, limit/8)). */
int64_t hostfs_handle_fds(void);
uint64_t hostfs_fd_refusals(void);
/* Leak census: handle table capacity (slots, never shrinks), fold tables in use and the heap bytes they hold.
 * Read-only; any pointer may be NULL. */
void hostfs_mem_stats(uint64_t *tab_cap, uint64_t *fold_tables, uint64_t *fold_bytes);
/* Running fold cache counters, O(1): tables, bytes they hold, the byte cap (XNU_UM_HOSTFS_FOLD_MAX_KB, default
 * 8 MiB, 0 = none) and tables dropped by it. Any pointer may be NULL. */
void hostfs_fold_stats(uint64_t *tables, uint64_t *bytes, uint64_t *max_bytes, uint64_t *evictions);
/* Fold cache activity since start, O(1): finds = exact-name misses that consulted the cache, found = those that
 * resolved a case variant (finds - found = real misses), builds = tables read from the host (first, after any
 * eviction, or stale; failed builds included), stale = tables dropped because the directory's stamp moved,
 * way_evictions = tables dropped because their set of 8 was full. Any pointer may be NULL. */
void hostfs_fold_counts(uint64_t *finds, uint64_t *found, uint64_t *builds, uint64_t *stale, uint64_t *way_evictions);
/* 1 if lookups use openat2(RESOLVE_BENEATH...), 0 if the openat() fallback is active. */
int hostfs_uses_openat2(void);

/* The ops themselves (exact hostops signatures). */
int64_t UM_HCALL hostfs_root(uint32_t export_id, um_hfd_t *out);
int64_t UM_HCALL hostfs_lookup(um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr);
int64_t UM_HCALL hostfs_getattr(um_hfd_t f, struct um_hfs_attr *attr);
int64_t UM_HCALL hostfs_setattr(um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask);
int64_t UM_HCALL hostfs_read(um_hfd_t f, uint64_t off, void *buf, uint64_t len);
int64_t UM_HCALL hostfs_write(um_hfd_t f, uint64_t off, const void *buf, uint64_t len);
int64_t UM_HCALL hostfs_create(um_hfd_t dir, const char *name, uint32_t mode, uint32_t type, const char *link_target,
    um_hfd_t *out, struct um_hfs_attr *attr);
int64_t UM_HCALL hostfs_remove(um_hfd_t dir, const char *name, uint32_t is_dir);
int64_t UM_HCALL hostfs_rename(um_hfd_t fromdir, const char *from, um_hfd_t todir, const char *to, uint32_t flags);
int64_t UM_HCALL hostfs_link(um_hfd_t f, um_hfd_t todir, const char *to);
int64_t UM_HCALL hostfs_readlink(um_hfd_t f, char *buf, uint64_t len);
int64_t UM_HCALL hostfs_readdir(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len);
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
/* readdir with attributes */
int64_t UM_HCALL hostfs_readdirplus(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len);
#ifdef UM_HOSTOPS_HFS_ATTR2   /* setattr and write that return the attributes */
int64_t UM_HCALL hostfs_setattr2(um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask, struct um_hfs_attr *out);
int64_t UM_HCALL hostfs_write2(um_hfd_t f, uint64_t off, const void *buf, uint64_t len, struct um_hfs_attr *out);
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX   /* readdirplus with FinderInfo and resource fork */
int64_t UM_HCALL hostfs_readdirplusx(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len);
#endif
#endif
int64_t UM_HCALL hostfs_getxattr(um_hfd_t f, const char *name, void *buf, uint64_t len);
int64_t UM_HCALL hostfs_setxattr(um_hfd_t f, const char *name, const void *buf, uint64_t len, uint32_t flags);
int64_t UM_HCALL hostfs_listxattr(um_hfd_t f, char *buf, uint64_t len);
int64_t UM_HCALL hostfs_removexattr(um_hfd_t f, const char *name);
int64_t UM_HCALL hostfs_fsync(um_hfd_t f);
#ifdef UM_HOSTOPS_HFS_FSYNC2
int64_t UM_HCALL hostfs_fsync2(um_hfd_t f, uint32_t how);   /* UM_HFS_FSYNC_DATA / FULL / BARRIER */
#endif
int64_t UM_HCALL hostfs_statfs(um_hfd_t f, struct um_hfs_statfs *st);
int64_t UM_HCALL hostfs_close(um_hfd_t f);

#endif /* HOSTFS_H */
