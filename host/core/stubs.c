/*
 * xnu-um host runtime: -ENOSYS (Darwin 78) placeholders for hostops owned by other modules
 * (host/user/skas: as_*, uthread_*; host/dev/hostfs: hfs_*). Those modules overwrite the slots in
 * their UM_HOST_MODULE install function.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime_int.h"

#define NOSYS (-(int64_t)UM_DARWIN_ENOSYS)

static int64_t UM_HCALL s_as_create(um_as_t *o) { (void)o; return NOSYS; }
static int64_t UM_HCALL s_as_destroy(um_as_t a) { (void)a; return NOSYS; }
static int64_t UM_HCALL s_as_map(um_as_t a, uint64_t va, uint64_t pa, uint64_t sz, uint32_t p) { (void)a; (void)va; (void)pa; (void)sz; (void)p; return NOSYS; }
static int64_t UM_HCALL s_as_unmap(um_as_t a, uint64_t va, uint64_t sz) { (void)a; (void)va; (void)sz; return NOSYS; }
static int64_t UM_HCALL s_as_protect(um_as_t a, uint64_t va, uint64_t sz, uint32_t p) { (void)a; (void)va; (void)sz; (void)p; return NOSYS; }
static int64_t UM_HCALL s_as_batch(um_as_t a, const struct um_as_op *o, uint32_t n) { (void)a; (void)o; (void)n;
	return NOSYS; }
static int64_t UM_HCALL s_ut_create(um_as_t a, um_uthread_t *o) { (void)a; (void)o; return NOSYS; }
static int64_t UM_HCALL s_ut_destroy(um_uthread_t t) { (void)t; return NOSYS; }
static int64_t UM_HCALL s_ut_run(um_uthread_t t, struct um_uregs *r, struct um_uevent *e) { (void)t; (void)r; (void)e; return NOSYS; }
static void UM_HCALL s_ut_kick(um_uthread_t t) { (void)t; }

static int64_t UM_HCALL s_hfs_root(uint32_t id, um_hfd_t *o) { (void)id; (void)o; return NOSYS; }
static int64_t UM_HCALL s_hfs_lookup(um_hfd_t d, const char *n, uint32_t f, um_hfd_t *o, struct um_hfs_attr *a) { (void)d; (void)n; (void)f; (void)o; (void)a; return NOSYS; }
static int64_t UM_HCALL s_hfs_getattr(um_hfd_t f, struct um_hfs_attr *a) { (void)f; (void)a; return NOSYS; }
static int64_t UM_HCALL s_hfs_setattr(um_hfd_t f, const struct um_hfs_attr *a, uint32_t m) { (void)f; (void)a; (void)m; return NOSYS; }
static int64_t UM_HCALL s_hfs_read(um_hfd_t f, uint64_t o, void *b, uint64_t l) { (void)f; (void)o; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_write(um_hfd_t f, uint64_t o, const void *b, uint64_t l) { (void)f; (void)o; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_create(um_hfd_t d, const char *n, uint32_t m, uint32_t t, const char *l, um_hfd_t *o, struct um_hfs_attr *a) { (void)d; (void)n; (void)m; (void)t; (void)l; (void)o; (void)a; return NOSYS; }
static int64_t UM_HCALL s_hfs_remove(um_hfd_t d, const char *n, uint32_t i) { (void)d; (void)n; (void)i; return NOSYS; }
static int64_t UM_HCALL s_hfs_rename(um_hfd_t a, const char *b, um_hfd_t c, const char *d, uint32_t f) { (void)a; (void)b; (void)c; (void)d; (void)f; return NOSYS; }
static int64_t UM_HCALL s_hfs_link(um_hfd_t f, um_hfd_t d, const char *t) { (void)f; (void)d; (void)t; return NOSYS; }
static int64_t UM_HCALL s_hfs_readlink(um_hfd_t f, char *b, uint64_t l) { (void)f; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_readdir(um_hfd_t d, uint64_t *c, void *b, uint64_t l) { (void)d; (void)c; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_getxattr(um_hfd_t f, const char *n, void *b, uint64_t l) { (void)f; (void)n; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_setxattr(um_hfd_t f, const char *n, const void *b, uint64_t l, uint32_t fl) { (void)f; (void)n; (void)b; (void)l; (void)fl; return NOSYS; }
static int64_t UM_HCALL s_hfs_listxattr(um_hfd_t f, char *b, uint64_t l) { (void)f; (void)b; (void)l; return NOSYS; }
static int64_t UM_HCALL s_hfs_removexattr(um_hfd_t f, const char *n) { (void)f; (void)n; return NOSYS; }
static int64_t UM_HCALL s_hfs_fsync(um_hfd_t f) { (void)f; return NOSYS; }
static int64_t UM_HCALL s_hfs_statfs(um_hfd_t f, struct um_hfs_statfs *s) { (void)f; (void)s; return NOSYS; }
static int64_t UM_HCALL s_hfs_close(um_hfd_t f) { (void)f; return NOSYS; }

void um_stubs_fill(struct um_hostops *o)
{
	o->as_create = s_as_create; o->as_destroy = s_as_destroy; o->as_map = s_as_map;
	o->as_unmap = s_as_unmap; o->as_protect = s_as_protect; o->as_batch = s_as_batch;
	o->uthread_create = s_ut_create; o->uthread_destroy = s_ut_destroy;
	o->uthread_run = s_ut_run; o->uthread_kick = s_ut_kick;
	o->hfs_root = s_hfs_root; o->hfs_lookup = s_hfs_lookup; o->hfs_getattr = s_hfs_getattr;
	o->hfs_setattr = s_hfs_setattr; o->hfs_read = s_hfs_read; o->hfs_write = s_hfs_write;
	o->hfs_create = s_hfs_create; o->hfs_remove = s_hfs_remove; o->hfs_rename = s_hfs_rename;
	o->hfs_link = s_hfs_link; o->hfs_readlink = s_hfs_readlink; o->hfs_readdir = s_hfs_readdir;
	o->hfs_getxattr = s_hfs_getxattr; o->hfs_setxattr = s_hfs_setxattr; o->hfs_listxattr = s_hfs_listxattr;
	o->hfs_removexattr = s_hfs_removexattr; o->hfs_fsync = s_hfs_fsync; o->hfs_statfs = s_hfs_statfs;
	o->hfs_close = s_hfs_close;
}
