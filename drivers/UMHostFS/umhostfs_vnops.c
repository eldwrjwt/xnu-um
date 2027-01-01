/*
 * UMHostFS: vnode operations.
 *
 * Data path ("one file cache, the host's", docs/hostfs.md): read(2) and write(2) on regular files go straight to
 * the host (hfs_read/hfs_write through a kernel bounce buffer, umhfs_dio_read/umhfs_dio_write) and leave no
 * pages in the guest's UBC; the host page cache is the only cache. mmap, exec and the dyld shared cache still
 * page through UBC (cluster_pagein/cluster_pageout; VNOP_BLOCKMAP maps a file offset to a "block number" that
 * IS the byte offset, and VNOP_STRATEGY moves the data with hfs_read/hfs_write directly into the buffer's
 * kernel mapping: in xnu-um kernel VAs are host VAs, so the host copies straight into the UPL pages).
 * Coherence with those pages: read() and write() go to the host directly only for a range that has no
 * UBC page; a range that has one uses cluster_read/cluster_write, as stock HFS/APFS do, so a store through a
 * mapping and a write() always meet in the same page (see "Coherence with UBC pages" below). Read-ahead is off
 * (speculative_reads_disabled, set at boot): fault clustering would only fill guest RAM with a second copy of
 * host-cached data.
 * Boot-args: hostfs_dio=0 restores the cached cluster_read/cluster_write path, hostfs_ra=1 the read-ahead,
 * hostfs_strat_phys=1 makes VNOP_STRATEGY always use its physmap path (a test of the fallback).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd   (xnu/build/um-cc.py: compile with the flags of XNU's own bsd objects)
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/mman.h>
#include <sys/ubc.h>
#include <sys/buf.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/xattr.h>
#include <sys/attr.h>
#include <sys/fsctl.h>
#include <sys/kauth.h>
#include <sys/unistd.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <miscfs/specfs/specdev.h>
#include <miscfs/fifofs/fifo.h>

#include "umhostfs.h"

#define UMHFS_RDBUF      (16 * 1024)          /* host readdir chunk; must stay <= KHEAP_MAX_SIZE (16 KiB on x86_64) because of Z_NOFAIL */
#define UMHFS_XATTR_MAX  (64 * 1024 * 1024)   /* largest xattr value we stage in kernel memory */
#define UMHFS_XLIST_MAX  (64 * 1024)          /* largest listxattr result a host can return (Linux XATTR_LIST_MAX) */

int umhfs_trace;
static int umhfs_pgin_wait = 1;  /* boot-arg hostfs_pgin_wait, 0 for diagnosis only: see umhfs_vnop_pagein */
int umhfs_dio = 1;               /* boot-arg hostfs_dio: read/write bypass UBC (0: cluster_read/cluster_write) */
static int umhfs_wthru = 1;      /* boot-arg hostfs_wthru, 0 for diagnosis only: see umhfs_push_range */
static int umhfs_strat_phys;     /* boot-arg hostfs_strat_phys: VNOP_STRATEGY always copies through the physmap */
int umhfs_ra;                    /* boot-arg hostfs_ra: keep guest read-ahead / fault clustering */
int umhfs_attr_ms = 1000;        /* boot-arg hostfs_attr_ms: attribute cache TTL (0: off) */
int umhfs_xattr_cache = 1;       /* boot-arg hostfs_xattr_cache: per-node xattr name list */
int umhfs_fsync_all;             /* boot-arg hostfs_fsync_all: host fsync even for clean nodes */
int umhfs_bulk = 1;              /* boot-arg hostfs_bulk: native getattrlistbulk (needs hfs_readdirplus) */
int umhfs_rdc_kb = 1024;         /* boot-arg hostfs_rdc_kb: listing cache per mount (KiB; 0: off) */
int umhfs_bulk_log;              /* boot-arg hostfs_bulk_log: log each new attribute mask getattrlistbulk sends to the
                                    VFS emulation (first 32), with the caller */
static uint64_t umhfs_attr_ttl;  /* umhfs_attr_ms in mach_absolute_time units */

#define UMHFS_DIO_CHUNK  (128 * 1024)         /* largest bounce buffer per read/write call */

/*
 * dio bounce buffers. A buffer above UMHFS_DIO_ZONE_MAX would be a kalloc_large (a kernel_map entry, a
 * populate and a pmap enter per page, then a remove at kfree). On xnu-um each page cycle is also host work, and
 * under memory pressure it is a foreign enter plus a relazy. So buffers above that size are always a full
 * UMHFS_DIO_CHUNK, taken from a small lock-free cache. A miss (more than UMHFS_DIO_CACHE calls in flight) allocates,
 * and the release puts the buffer back if a slot is free; otherwise it frees it. Buffers at or below
 * UMHFS_DIO_ZONE_MAX come from a kalloc zone, which is cheap. The cache holds at most
 * UMHFS_DIO_CACHE * 128 KiB, wired.
 */
#define UMHFS_DIO_ZONE_MAX (16 * 1024)        /* KHEAP_MAX_SIZE on x86_64 (arm64: 32 KiB); <= it is a zone allocation */
#define UMHFS_DIO_CACHE  4
static char *umhfs_dio_cache[UMHFS_DIO_CACHE];

static char *
umhfs_dio_buf_get(size_t *bszp)
{
	if (*bszp <= UMHFS_DIO_ZONE_MAX) {
		return kalloc_data(*bszp, Z_WAITOK);
	}
	*bszp = UMHFS_DIO_CHUNK;
	for (unsigned i = 0; i < UMHFS_DIO_CACHE; i++) {
		char *b = __atomic_exchange_n(&umhfs_dio_cache[i], NULL, __ATOMIC_ACQUIRE);
		if (b != NULL) {
			return b;
		}
	}
	return kalloc_data(UMHFS_DIO_CHUNK, Z_WAITOK);
}

static void
umhfs_dio_buf_put(char *b, size_t bsz)
{
	if (bsz == UMHFS_DIO_CHUNK) {
		for (unsigned i = 0; i < UMHFS_DIO_CACHE; i++) {
			char *expect = NULL;
			if (__atomic_compare_exchange_n(&umhfs_dio_cache[i], &expect, b, 0, __ATOMIC_RELEASE,
			    __ATOMIC_RELAXED)) {
				return;
			}
		}
	}
	kfree_data(b, bsz);
}

/* umhostfs_fini: give the cached buffers back (no dio call can be running once the file system is removed) */
void
umhfs_dio_cache_drain(void)
{
	for (unsigned i = 0; i < UMHFS_DIO_CACHE; i++) {
		char *b = __atomic_exchange_n(&umhfs_dio_cache[i], NULL, __ATOMIC_ACQUIRE);
		if (b != NULL) {
			kfree_data(b, UMHFS_DIO_CHUNK);
		}
	}
}

const struct umhfs_fs_hooks *umhfs_fs;     /* file mappings that belong to Linux (umhostfs.h); NULL: none */
const struct umhfs_dax_hooks *umhfs_dax;   /* DAX pager hooks (umhostfs.h); NULL: no DAX */

static void
umhfs_dax_zap(vnode_t vp, off_t start, off_t end)
{
	if (umhfs_dax != NULL && umhfs_dax->zap != NULL && vnode_isreg(vp)) {
		umhfs_dax->zap(vp, start, end);
	}
}

/* ------------------------------------------------------------------ node caches */

void
umhfs_cache_init(void)
{
	if (umhfs_attr_ms < 0) {
		umhfs_attr_ms = 0;
	}
	nanoseconds_to_absolutetime((uint64_t)umhfs_attr_ms * NSEC_PER_MSEC, &umhfs_attr_ttl);
	(void)PE_parse_boot_argn("hostfs_strat_phys", &umhfs_strat_phys, sizeof(umhfs_strat_phys));
	(void)PE_parse_boot_argn("hostfs_wthru", &umhfs_wthru, sizeof(umhfs_wthru));
	(void)PE_parse_boot_argn("hostfs_pgin_wait", &umhfs_pgin_wait, sizeof(umhfs_pgin_wait));
	printf("hostfs: direct read/write only for ranges without UBC pages, strategy physmap path %s "
	    "(hostfs_strat_phys=%d)\n", umhfs_strat_phys ? "always" : "on mapping failure", umhfs_strat_phys);
}

uint64_t
umhfs_cache_gen(struct umhfs_mount *um)
{
	return __atomic_load_n(&um->um_tree->t_mutgen, __ATOMIC_SEQ_CST);
}

/*
 * Name-cache enter (positive, or negative with vp == NULLVP) for a host lookup or create whose host call began at
 * gen = umhfs_cache_gen(). Every host name mutation (create, remove, rmdir, rename, link) bumps t_mutgen
 * (umhfs_inval of the directory) before it takes the name-cache lock to purge, and this enter compares
 * t_mutgen with gen while holding the name-cache lock (cache_enter_if_gen): either it sees the bump and skips, or
 * it lands before the purge, which then removes it. No window shows a stale entry (enter-then-check would).
 * Unguarded, a lookup that got its host reply before a concurrent unlink re-enters the old name after the unlink's
 * cache_purge, and the next symlink / O_EXCL create of that name gets EEXIST from namei without reaching the host; a
 * negative enter racing a create gives a false ENOENT. A skipped enter also clears
 * MAKEENTRY, so lookup_consider_update_cache (vfs_lookup.c) does not enter the name either: its v_nc_generation
 * guard misses purges of a vnode without v_parent, and cache_purge_negatives bumps no generation.
 * Called without um_lock and n_lock: their users would wait behind the global name-cache lock.
 * Mutators purge vnodes through umhfs_nc_purge (below).
 * The generation is tree-wide: a mutation anywhere in the export during the host call skips the enter (one later
 * miss). debug.umhfs_nc counts host lookups (misses), enters and skips by kind.
 */
static uint64_t umhfs_nc_st[7];     /* misses (host lookups), entered, skipped positive / negative / create,
                                       stale-entry purges: no / some guest mutation during the host call */

void
umhfs_cache_enter_gen(struct umhfs_mount *um, vnode_t dvp, vnode_t vp, struct componentname *cnp, uint64_t gen,
    int kind)
{
	if (cache_enter_if_gen(dvp, vp, cnp, &um->um_tree->t_mutgen, gen)) {
		__c11_atomic_fetch_add((_Atomic uint64_t *)&umhfs_nc_st[1], 1, __ATOMIC_RELAXED);
	} else {
		cnp->cn_flags &= ~MAKEENTRY;
		__c11_atomic_fetch_add((_Atomic uint64_t *)&umhfs_nc_st[1 + kind], 1, __ATOMIC_RELAXED);
	}
}

/*
 * A mutator's purge of vp, after its t_mutgen bump. cache_purge returns without the name-cache lock for a vnode
 * with no names, children, cred or parent; the empty lock / unlock pair orders this purge after any guarded enter
 * that is inserting vp's first name (that enter then is visible to cache_purge's check), or before it (that enter
 * then sees the bump and skips).
 */
static void
umhfs_nc_purge(vnode_t vp)
{
	name_cache_lock();
	name_cache_unlock();
	cache_purge(vp);
}

static int
umhfs_sysctl_nc SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[288];
	int n = snprintf(buf, sizeof(buf), "misses %llu entered %llu skip_pos %llu skip_neg %llu skip_create %llu "
	    "purge_stale %llu purge_race %llu", umhfs_nc_st[0], umhfs_nc_st[1], umhfs_nc_st[2], umhfs_nc_st[3],
	    umhfs_nc_st[4], umhfs_nc_st[5], umhfs_nc_st[6]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, umhfs_nc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, umhfs_sysctl_nc, "A",
    "UMHostFS name cache: host lookups, guarded enters, skipped enters by kind, stale-entry purges");

/*
 * A host remove / rmdir / rename / link of a name namei resolved through a positive name-cache entry said the name
 * is gone (ENOENT) or names an object of the other type (ENOTDIR / EISDIR): that entry is stale. Purge vp's names so
 * the next lookup asks the host. Unpurged, the name stayed unusable for good: every unlink / rmdir / rename of it
 * failed the same way before reaching the purge on the success path, and O_EXCL creates and symlinks of it got
 * EEXIST from namei. gen0 is umhfs_cache_gen() from before the host call. Counted as purge_race when a guest
 * mutation went through the mount during the call (two unlinks of one name: the loser's ENOENT is correct), else as
 * purge_stale: a host-side change, or a hole in the enter guard. Call before the mutator's own umhfs_inval. Like
 * every mutator it bumps t_mutgen before it purges, so a racing guarded enter of the stale name skips.
 */
static inline int
umhfs_err_stale(int error)
{
	return error == ENOENT || error == ENOTDIR || error == EISDIR;
}

static void
umhfs_purge_stale(struct umhfs_mount *um, vnode_t vp, uint64_t gen0)
{
	const int raced = umhfs_mut_next(um->um_tree) != gen0 + 1;

	umhfs_nc_purge(vp);
	__c11_atomic_fetch_add((_Atomic uint64_t *)&umhfs_nc_st[raced ? 6 : 5], 1, __ATOMIC_RELAXED);
}

#if XNU_UM_TESTS
/* fsrace proof: um_hfs_ncdelay=US sleeps between a host lookup's reply and its name-cache enter, for names starting
   with "fsr" */
static TUNABLE(uint32_t, umhfs_ncdelay_us, "um_hfs_ncdelay", 0);
static void
umhfs_nc_testdelay(const char *name)
{
	if (umhfs_ncdelay_us != 0 && name[0] == 'f' && name[1] == 's' && name[2] == 'r') {
		struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)umhfs_ncdelay_us * 1000 };
		(void)msleep(&umhfs_ncdelay_us, NULL, PINOD, "umhfsncd", &ts);
	}
}
#endif

/*
 * keep a from a host reply; it counts as current only if no host mutation went through the mount since gen
 * (umhfs_cache_gen() from before the host call). A reply from before a mutation of this node through this VM
 * (n_lastmut > gen; the mutation's host call ran before its umhfs_inval_node) is not kept at all: n_attr keeps what
 * that mutation set (umhfs_setattr_note, umhfs_sugid_clear), so a stale reply cannot bring back an old mode, e.g.
 * hide setuid from the write path's clear. n_lock is held. A change through another node may bump the generation right
 * after the look here; if it is a change of this node too, its umhfs_inval of this node comes later and takes n_lock.
 */
void
umhfs_attr_store_locked(struct umhfs_node *np, const struct um_hfs_attr *a, uint64_t gen)
{
	if (np->n_lastmut > gen) {
		np->n_cflags &= ~UMHFS_C_ATTR;
		return;
	}
	np->n_attr = *a;
	if (umhfs_attr_ms > 0 && gen == umhfs_cache_gen(np->n_um)) {
		np->n_cflags |= UMHFS_C_ATTR;
		np->n_attr_at = mach_absolute_time();
	} else {
		np->n_cflags &= ~UMHFS_C_ATTR;
	}
}

static void
umhfs_attr_store(struct umhfs_node *np, const struct um_hfs_attr *a, uint64_t gen)
{
	lck_mtx_lock(&np->n_lock);
	umhfs_attr_store_locked(np, a, gen);
	lck_mtx_unlock(&np->n_lock);
}

static int
umhfs_attr_cached(struct umhfs_node *np, struct um_hfs_attr *a)
{
	int hit = 0;
	lck_mtx_lock(&np->n_lock);
	/* stores through a mapping that belongs to Linux change the times on the host without a word to us */
	if ((np->n_cflags & UMHFS_C_ATTR) && mach_absolute_time() - np->n_attr_at < umhfs_attr_ttl &&
	    !(__c11_atomic_load(&np->n_fsfl, __ATOMIC_RELAXED) & UMHFS_FS_ON)) {
		*a = np->n_attr;
		hit = 1;
	}
	lck_mtx_unlock(&np->n_lock);
	return hit;
}

/*
 * The host object behind np changed (or may have: also called after failed mutations), through this VM. Drops the
 * attribute cache (and with xattrs, the xattr name list), marks the node dirty for fsync, and bumps the mount's
 * generation so that fills racing with the change are not kept.
 */
static void
umhfs_inval_node(struct umhfs_node *np, int xattrs)
{
	char *xn = NULL;
	uint32_t xl = 0;
	if (np == NULL) {
		return;
	}
	lck_mtx_lock(&np->n_lock);
	__atomic_store_n(&np->n_lastmut, umhfs_mut_next(np->n_um->um_tree), __ATOMIC_RELEASE);
	np->n_cflags = (np->n_cflags & ~UMHFS_C_ATTR) | UMHFS_C_DIRTY | UMHFS_C_UNSTABLE;
	if (xattrs) {
		np->n_cflags &= ~UMHFS_C_XATTR;
		xn = np->n_xnames;
		xl = np->n_xnlen;
		np->n_xnames = NULL;
		np->n_xnlen = 0;
	}
	lck_mtx_unlock(&np->n_lock);
	if (xn != NULL) {
		kfree_data(xn, xl);
	}
}

static void
umhfs_inval(vnode_t vp)
{
	if (vp != NULLVP) {
		umhfs_inval_node(VTOUMN(vp), 0);
	}
}

void
umhfs_node_cache_free(struct umhfs_node *np)
{
	if (np->n_xnames != NULL) {
		kfree_data(np->n_xnames, np->n_xnlen);
		np->n_xnames = NULL;
		np->n_xnlen = 0;
	}
	np->n_cflags = 0;
}

/* after a host mutation through the node: the first one may have copied the file up (umhostfs.h); every one
   invalidates the caches and makes the node dirty */
static void
umhfs_dax_settle(vnode_t vp)
{
	struct umhfs_node *np = VTOUMN(vp);

	/*
	 * Not from VNOP_STRATEGY: the zap waits for faults on the views, and such a fault may wait for bytes inside the EOF
	 * that a later part of the same push brings to the host (um_dax_follow). So a page write only sets n_mutated, and
	 * the zap runs when the pushing thread has nothing left to send: at the end of the pageout, or for a write(2) after
	 * its push and before its next copy from user memory. Two threads may both zap: the second finds the new extent.
	 */
	if (__atomic_load_n(&np->n_mutated, __ATOMIC_SEQ_CST) && !__atomic_load_n(&np->n_zapped, __ATOMIC_SEQ_CST)) {
		umhfs_dax_zap(vp, 0, INT64_MAX);
		if (umhfs_fs != NULL && vnode_isreg(vp)) {
			umhfs_fs->moved(vp);    /* may come twice, as the zap */
		}
		__atomic_store_n(&np->n_zapped, 1, __ATOMIC_SEQ_CST);
	}
}

static void
umhfs_mutated(vnode_t vp)
{
	struct umhfs_node *np = VTOUMN(vp);
	umhfs_inval_node(np, 0);
	if (np != NULL) {
		np->n_mutated = 1;
		umhfs_dax_settle(vp);
	}
}

#ifdef UM_HOSTOPS_HFS_ATTR2
/*
 * umhfs_mutated() after a host mutation that also returned the object's new attributes a (hfs_setattr2 /
 * hfs_write2; gen = umhfs_cache_gen() taken before the host call). a becomes the cached attributes when the one
 * generation bump is ours, i.e. no other mutation went through the mount since gen; a later one bumps again and drops
 * it. a->ino == 0 (the host could not read them): plain umhfs_mutated().
 */
static void
umhfs_mutated_attr(vnode_t vp, const struct um_hfs_attr *a, uint64_t gen)
{
	struct umhfs_node *np = VTOUMN(vp);
	umhfs_mutated(vp);
	if (np == NULL || a->ino == 0) {
		return;
	}
	lck_mtx_lock(&np->n_lock);
	umhfs_attr_store_locked(np, a, gen + 1);
	lck_mtx_unlock(&np->n_lock);
}
#endif
int(**umhfs_vnodeop_p)(void *);
int(**umhfs_specop_p)(void *);
int(**umhfs_fifoop_p)(void *);

/* ------------------------------------------------------------------ helpers */

static struct umhfs_mount *
vtoum(vnode_t vp)
{
	return VFSTOUM(vnode_mount(vp));
}

static int
cn_name(struct componentname *cnp, char *buf)
{
	if (cnp->cn_namelen <= 0 || cnp->cn_namelen > NAME_MAX) {
		return cnp->cn_namelen > NAME_MAX ? ENAMETOOLONG : EINVAL;
	}
	bcopy(cnp->cn_nameptr, buf, (size_t)cnp->cn_namelen);
	buf[cnp->cn_namelen] = 0;
	return 0;
}

static void
ns_to_ts(int64_t ns, struct timespec *ts)
{
	ts->tv_sec = (time_t)(ns / 1000000000LL);
	ts->tv_nsec = (long)(ns % 1000000000LL);
	if (ts->tv_nsec < 0) {
		ts->tv_nsec += 1000000000L;
		ts->tv_sec--;
	}
}

static int64_t
ts_to_ns(const struct timespec *ts)
{
	return (int64_t)ts->tv_sec * 1000000000LL + ts->tv_nsec;
}

/* hostfs_trace=1: one console line per data-path / attribute call that may reach the host as a mutation */
static void
umhfs_tr(vnode_t vp, const char *what, uint64_t a1, uint64_t a2, uint64_t a3)
{
	char pn[32];
	const char *nm;
	if (!umhfs_trace) {
		return;
	}
	proc_selfname(pn, sizeof(pn));
	nm = vnode_getname(vp);
	printf("hostfs-trace: %s %s a=0x%llx b=0x%llx c=0x%llx proc=%s\n", what, nm ? nm : "?",
	    (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, pn);
	if (nm) {
		vnode_putname(nm);
	}
}

/* fetch the attributes from the host (never from the cache) into *a and cache them (n_attr may keep newer values:
   umhfs_attr_store_locked) */
static int
umhfs_refresh(struct umhfs_node *np, struct um_hfs_attr *a)
{
	uint64_t gen = umhfs_cache_gen(np->n_um);
	int error = umhfs_err(um_ops->hfs_getattr(np->n_hfd, a));
	if (!error) {
		umhfs_attr_store(np, a, gen);
	}
	return error;
}

/* the node's n_attr after a successful host setattr: the fields that were set (the cache itself stays invalid) */
static void
umhfs_setattr_note(struct umhfs_node *np, const struct um_hfs_attr *a, uint32_t mask)
{
	lck_mtx_lock(&np->n_lock);
	if (mask & UM_HFS_SET_MODE) {
		np->n_attr.mode = (np->n_attr.mode & ~(uint32_t)ALLPERMS) | (a->mode & ALLPERMS);
	}
	if (mask & UM_HFS_SET_UID) {
		np->n_attr.uid = a->uid;
	}
	if (mask & UM_HFS_SET_GID) {
		np->n_attr.gid = a->gid;
	}
	if (mask & UM_HFS_SET_FLAGS) {
		np->n_attr.flags = a->flags;
	}
	if (mask & UM_HFS_SET_ATIME) {
		np->n_attr.atime_ns = a->atime_ns;
	}
	if (mask & UM_HFS_SET_MTIME) {
		np->n_attr.mtime_ns = a->mtime_ns;
	}
	if (mask & UM_HFS_SET_BTIME) {
		np->n_attr.btime_ns = a->btime_ns;
	}
	lck_mtx_unlock(&np->n_lock);
}

/*
 * Set ownership / flags / rdev / times of a freshly created object from the VFS-prepared vap. cur is what hfs_create
 * returned: an owner, group or flags value the new object already has is not sent again (the common
 * create needs no host setattr, and then no host getattr either). *setp says whether a host setattr was made;
 * 2: it was hfs_setattr2 and out holds the attributes right after it (no host getattr needed).
 */
static int
umhfs_apply_new_attrs(um_hfd_t h, struct vnode_attr *vap, uint32_t vtype, const struct um_hfs_attr *cur, int *setp,
    struct um_hfs_attr *out)
{
	struct um_hfs_attr a;
	uint32_t mask = 0;

	bzero(&a, sizeof(a));
	*setp = 0;
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		a.uid = vap->va_uid;
		mask |= cur->uid != vap->va_uid ? UM_HFS_SET_UID : 0;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		a.gid = vap->va_gid;
		mask |= cur->gid != vap->va_gid ? UM_HFS_SET_GID : 0;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags) && cur->flags == vap->va_flags) {
		VATTR_SET_SUPPORTED(vap, va_flags);
	} else if (VATTR_IS_ACTIVE(vap, va_flags)) {
		a.flags = vap->va_flags;
		mask |= UM_HFS_SET_FLAGS;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if ((vtype == VCHR || vtype == VBLK) && VATTR_IS_ACTIVE(vap, va_rdev)) {
		a.rdev = (uint32_t)vap->va_rdev;
		mask |= UM_HFS_SET_RDEV;
		VATTR_SET_SUPPORTED(vap, va_rdev);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		a.btime_ns = ts_to_ns(&vap->va_create_time);
		mask |= UM_HFS_SET_BTIME;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		a.atime_ns = ts_to_ns(&vap->va_access_time);
		mask |= UM_HFS_SET_ATIME;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		a.mtime_ns = ts_to_ns(&vap->va_modify_time);
		mask |= UM_HFS_SET_MTIME;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	VATTR_SET_SUPPORTED(vap, va_mode);
	VATTR_SET_SUPPORTED(vap, va_type);
	if (!mask) {
		return 0;
	}
	*setp = 1;
#ifdef UM_HOSTOPS_HFS_ATTR2
	{
		/* hfs_setattr2 also returns what hfs_getattr would give right after the change (*setp = 2: out is
		   valid), so the caller needs no host getattr. ino 0 = the host could not read them: getattr as before */
		int64_t (*sa2)(um_hfd_t, const struct um_hfs_attr *, uint32_t, struct um_hfs_attr *) =
		    UMHFS_HOSTOP_SZ(hfs_setattr2);
		if (sa2) {
			int error = umhfs_err(sa2(h, &a, mask, out));
			if (error == 0 && out->ino != 0) {
				*setp = 2;
			}
			return error;
		}
	}
#endif
	(void)out;
	return umhfs_err(um_ops->hfs_setattr(h, &a, mask));
}

/* ------------------------------------------------------------------ namespace */

static int
umhfs_vnop_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct umhfs_mount *um = vtoum(dvp);
	struct um_hfs_attr a;
	char name[NAME_MAX + 1];
	int flags = cnp->cn_flags, op = cnp->cn_nameiop, islast = (flags & ISLASTCN) != 0;
	um_hfd_t h;
	uint64_t gen;
	int64_t r;
	int error;

	*ap->a_vpp = NULLVP;
	if (!vnode_isdir(dvp)) {
		return ENOTDIR;
	}
	if (islast && vnode_vfsisrdonly(dvp) && (op == DELETE || op == RENAME)) {
		return EROFS;
	}
	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		error = vnode_get(dvp);
		if (!error) {
			*ap->a_vpp = dvp;
		}
		return error;
	}
	error = cache_lookup(dvp, ap->a_vpp, cnp);
	if (error == -1) {
		if (!(islast && (op == DELETE || op == RENAME) && vnode_mount(*ap->a_vpp) != vnode_mount(dvp))) {
			return 0;           /* positive hit, *vpp has an iocount */
		}
		/* a regular file shared with a sibling mount (struct umhfs_tree): unlink and rename need a vnode of this
		   mount, which the host lookup below gives them */
		vnode_put(*ap->a_vpp);
		*ap->a_vpp = NULLVP;
	}
	if (error == ENOENT) {
		return ENOENT;          /* negative hit */
	}
	if (flags & ISDOTDOT) {
		strlcpy(name, "..", sizeof(name));
	} else if ((error = cn_name(cnp, name)) != 0) {
		return error;
	}
	gen = umhfs_cache_gen(um);
	__c11_atomic_fetch_add((_Atomic uint64_t *)&umhfs_nc_st[0], 1, __ATOMIC_RELAXED);
	r = um_ops->hfs_lookup((flags & ISDOTDOT) ? VTOUMN(dvp)->n_hfd : UMHFS_DIRH(um, dvp, name), name, 0, &h, &a);
#if XNU_UM_TESTS
	umhfs_nc_testdelay(name);
#endif
	if (r == -ENOENT) {
		if (islast && (op == CREATE || op == RENAME)) {
			return EJUSTRETURN;
		}
		if (flags & MAKEENTRY) {
			umhfs_cache_enter_gen(um, dvp, NULLVP, cnp, gen, UMHFS_NC_NEG);
		}
		return ENOENT;
	}
	if (r < 0) {
		return (int)-r;
	}
	if (flags & ISDOTDOT) {
		return umhfs_node_get(um, h, &a, gen, NULLVP, NULL, a.ino == um->um_root_ino, ap->a_vpp);
	}
	return umhfs_node_get(um, h, &a, gen, dvp, cnp, 0, ap->a_vpp);
}

/*
 * A new object whose attributes could not be set is removed again. A lookup may have found it in between: its name
 * goes from the name cache as in umhfs_vnop_remove. umhfs_inval(dvp) comes first, so an enter that is still on its
 * way is skipped. No locks held.
 */
static void
umhfs_create_undo(struct umhfs_mount *um, vnode_t dvp, const char *name, uint32_t vtype, uint64_t ino)
{
	int64_t r = um_ops->hfs_remove(UMHFS_DIRH(um, dvp, name), name, vtype == VDIR);
	struct um_hfs_attr a;
	vnode_t vp;

	umhfs_inval(dvp);
	vp = umhfs_node_find(um, ino);
	if (vp == NULLVP) {
		return;
	}
	umhfs_inval(vp);
	umhfs_nc_purge(vp);
	if (r == 0 && (vtype == VDIR || (umhfs_refresh(VTOUMN(vp), &a) == 0 && a.nlink == 0))) {
		__atomic_store_n(&VTOUMN(vp)->n_deleted, 1, __ATOMIC_RELEASE);
	}
	vnode_put(vp);
}

static int
umhfs_create_common(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap,
    uint32_t vtype, const char *target)
{
	struct umhfs_mount *um = vtoum(dvp);
	struct um_hfs_attr a, na;
	char name[NAME_MAX + 1];
	uint32_t mode = VATTR_IS_ACTIVE(vap, va_mode) ? (vap->va_mode & ALLPERMS) : (vtype == VDIR ? 0755 : 0644);
	um_hfd_t h;
	uint64_t gen, ino;
	int error, set = 0;

	*vpp = NULLVP;
	if ((error = cn_name(cnp, name)) != 0) {
		return error;
	}
	if (vnode_vfsisrdonly(dvp)) {
		return EROFS;
	}
	error = umhfs_err(um_ops->hfs_create(UMHFS_DIRH(um, dvp, name), name, mode, vtype, target, &h, &a));
	umhfs_inval(dvp);               /* new entry: the directory's mtime/size/nlink changed */
	if (error) {
		return error;
	}
	cache_purge_negatives(dvp);
	ino = a.ino;
	gen = umhfs_cache_gen(um);
	error = umhfs_apply_new_attrs(h, vap, vtype, &a, &set, &na);
	if (error == 0 && set == 2) {
		a = na;                 /* read by hfs_setattr2 after gen was taken: as fresh as a getattr now */
	} else if (error == 0 && set) {
		gen = umhfs_cache_gen(um);
		error = umhfs_err(um_ops->hfs_getattr(h, &a));
	}
	if (error) {
		umhfs_create_undo(um, dvp, name, vtype, ino);
		(void)um_ops->hfs_close(h);
		return error;
	}
	error = umhfs_node_get(um, h, &a, gen, dvp, cnp, UMHFS_NG_CREATE, vpp);
	if (error == 0) {
		struct umhfs_node *np = VTOUMN(*vpp);

		lck_mtx_lock(&np->n_lock);
		np->n_cflags |= UMHFS_C_DIRTY | UMHFS_C_UNSTABLE;   /* fsync of a new file reaches the host */
		lck_mtx_unlock(&np->n_lock);
	}
	return error;
}

static int
umhfs_vnop_create(struct vnop_create_args *ap)
{
	return umhfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VREG, NULL);
}

static int
umhfs_vnop_mknod(struct vnop_mknod_args *ap)
{
	uint32_t vt = (uint32_t)ap->a_vap->va_type;
	if (vt != VCHR && vt != VBLK && vt != VFIFO && vt != VSOCK && vt != VREG) {
		return EINVAL;
	}
	return umhfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, vt, NULL);
}

static int
umhfs_vnop_mkdir(struct vnop_mkdir_args *ap)
{
	return umhfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VDIR, NULL);
}

static int
umhfs_vnop_symlink(struct vnop_symlink_args *ap)
{
	return umhfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VLNK, ap->a_target);
}

static int
umhfs_vnop_remove(struct vnop_remove_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);
	char name[NAME_MAX + 1];
	int error;

	if ((error = cn_name(ap->a_cnp, name)) != 0) {
		return error;
	}
	if ((ap->a_flags & VNODE_REMOVE_NODELETEBUSY) && vnode_isinuse(vp, 0)) {
		return EBUSY;           /* Carbon delete semantics */
	}
	uint64_t gen = umhfs_cache_gen(np->n_um);
	error = umhfs_err(um_ops->hfs_remove(UMHFS_DIRH(np->n_um, ap->a_dvp, name), name, 0));
	if (umhfs_err_stale(error)) {
		umhfs_purge_stale(np->n_um, vp, gen);
	}
	umhfs_inval(ap->a_dvp);
	umhfs_inval(vp);                /* nlink and ctime */
	if (error) {
		return error;
	}
	umhfs_nc_purge(vp);
	struct um_hfs_attr ra;
	if (umhfs_refresh(np, &ra) == 0 && ra.nlink == 0) {
		__atomic_store_n(&np->n_deleted, 1, __ATOMIC_RELEASE);
	}
	return 0;
}

static int
umhfs_vnop_rmdir(struct vnop_rmdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);
	char name[NAME_MAX + 1];
	int error;

	if ((error = cn_name(ap->a_cnp, name)) != 0) {
		return error;
	}
	if (vnode_isvroot(vp)) {
		return EBUSY;
	}
	uint64_t gen = umhfs_cache_gen(np->n_um);
	error = umhfs_err(um_ops->hfs_remove(UMHFS_DIRH(np->n_um, ap->a_dvp, name), name, 1));
	if (umhfs_err_stale(error)) {
		umhfs_purge_stale(np->n_um, vp, gen);
	}
	umhfs_inval(ap->a_dvp);
	umhfs_inval(vp);
	if (error) {
		return error;
	}
	umhfs_nc_purge(vp);
	__atomic_store_n(&np->n_deleted, 1, __ATOMIC_RELEASE);
	return 0;
}

static int
umhfs_rename_common(vnode_t fdvp, vnode_t fvp, struct componentname *fcnp, vnode_t tdvp, vnode_t tvp,
    struct componentname *tcnp, uint32_t flags)
{
	char from[NAME_MAX + 1], to[NAME_MAX + 1];
	int error;

	if ((error = cn_name(fcnp, from)) != 0 || (error = cn_name(tcnp, to)) != 0) {
		return error;
	}
	if (vnode_mount(fdvp) != vnode_mount(tdvp)) {
		return EXDEV;
	}
	uint64_t gen = umhfs_cache_gen(vtoum(fdvp));
	error = umhfs_err(um_ops->hfs_rename(UMHFS_DIRH(vtoum(fdvp), fdvp, from), from, UMHFS_DIRH(vtoum(tdvp), tdvp, to), to,
	    flags));
	if (umhfs_err_stale(error)) {
		umhfs_purge_stale(vtoum(fdvp), fvp, gen);   /* the from-name (or a type mismatch at the to-name) */
		if (tvp) {
			umhfs_nc_purge(tvp);
		}
	}
	umhfs_inval(fdvp);
	umhfs_inval(tdvp);
	umhfs_inval(fvp);               /* ctime (and a moved directory's "..") */
	umhfs_inval(tvp);
	if (error) {
		return error;
	}
	umhfs_nc_purge(fvp);
	cache_purge_negatives(tdvp);
	if (fdvp != tdvp) {
		cache_purge_negatives(fdvp);
	}
	if (tvp) {
		struct umhfs_node *tnp = VTOUMN(tvp);
		umhfs_nc_purge(tvp);
		struct um_hfs_attr ra;
		if (!(flags & VFS_RENAME_SWAP) && (umhfs_refresh(tnp, &ra) == 0 && ra.nlink == 0)) {
			__atomic_store_n(&tnp->n_deleted, 1, __ATOMIC_RELEASE);
		}
	}
	return 0;
}

static int
umhfs_vnop_rename(struct vnop_rename_args *ap)
{
	return umhfs_rename_common(ap->a_fdvp, ap->a_fvp, ap->a_fcnp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp, 0);
}

static int
umhfs_vnop_renamex(struct vnop_renamex_args *ap)
{
	uint32_t f = (uint32_t)ap->a_flags;
	if (f & ~(uint32_t)(VFS_RENAME_SWAP | VFS_RENAME_EXCL)) {
		return ENOTSUP;
	}
	/* VFS_RENAME_SWAP / VFS_RENAME_EXCL have the same values as renamex_np RENAME_SWAP / RENAME_EXCL */
	return umhfs_rename_common(ap->a_fdvp, ap->a_fvp, ap->a_fcnp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp, f);
}

static int
umhfs_vnop_link(struct vnop_link_args *ap)
{
	vnode_t vp = ap->a_vp, tdvp = ap->a_tdvp;
	char name[NAME_MAX + 1];
	int error;

	if ((error = cn_name(ap->a_cnp, name)) != 0) {
		return error;
	}
	if (vnode_mount(vp) != vnode_mount(tdvp)) {
		return EXDEV;
	}
	if (vnode_isdir(vp)) {
		return EPERM;
	}
	uint64_t gen = umhfs_cache_gen(vtoum(vp));
	error = umhfs_err(um_ops->hfs_link(VTOUMN(vp)->n_hfd, UMHFS_DIRH(vtoum(tdvp), tdvp, name), name));
	if (error == ENOENT) {
		umhfs_purge_stale(vtoum(vp), vp, gen);       /* the source has no name on the host any more */
	}
	umhfs_inval(tdvp);
	umhfs_inval(vp);
	if (error) {
		return error;
	}
	cache_purge_negatives(tdvp);
	{
		struct um_hfs_attr ra;
		(void)umhfs_refresh(VTOUMN(vp), &ra);
	}
	return 0;
}

static int
umhfs_vnop_readlink(struct vnop_readlink_args *ap)
{
	char *buf;
	int64_t r;
	int error;

	if (!vnode_islnk(ap->a_vp)) {
		return EINVAL;
	}
	buf = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	r = um_ops->hfs_readlink(VTOUMN(ap->a_vp)->n_hfd, buf, MAXPATHLEN);
	if (r < 0) {
		error = (int)-r;
	} else {
		error = uiomove(buf, (int)MIN((uint64_t)r, (uint64_t)uio_resid(ap->a_uio)), ap->a_uio);
	}
	kfree_data(buf, MAXPATHLEN);
	return error;
}

/* d_ino of a host dirent as the guest sees it: file IDs mapped; ".." of the root is 1 */
static uint64_t
umhfs_dirent_fileid(vnode_t dvp, const struct um_hfs_dirent *he)
{
	if (vnode_isvroot(dvp) && he->namelen == 2 && he->name[0] == '.' && he->name[1] == '.') {
		return UMHFS_ROOT_PARENTID;
	}
	return umhfs_fileid_out(vtoum(dvp), he->ino);
}

static int
umhfs_vnop_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	int extended = (ap->a_flags & VNODE_READDIR_EXTENDED) != 0;
	uint64_t cookie = (uint64_t)uio_offset(uio);
	char *buf;
	int error = 0, eof = 0, n = 0;

	if (!vnode_isdir(vp)) {
		return ENOTDIR;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	buf = kalloc_data(UMHFS_RDBUF, Z_WAITOK | Z_NOFAIL);
	while (uio_resid(uio) > 0 && !error) {
		uint64_t c = cookie;
		int64_t r = um_ops->hfs_readdir(VTOUMN(vp)->n_hfd, &c, buf, UMHFS_RDBUF);
		int full = 0;
		if (r < 0) {
			error = (int)-r;
			break;
		}
		if (r == 0) {
			eof = 1;
			break;
		}
		for (int64_t off = 0; off < r;) {
			/* buf is kalloc'd (>= 8-aligned) and records are 8-aligned per the hostops contract */
			struct um_hfs_dirent *he = (struct um_hfs_dirent *)(void *)(buf + off);
			if (he->reclen < sizeof(*he) || (he->reclen & 7) || off + he->reclen > r ||
			    offsetof(struct um_hfs_dirent, name) + he->namelen > he->reclen) {
				error = EIO;    /* malformed host reply */
				break;
			}
			off += he->reclen;
			if (extended) {
				struct direntry de;
				size_t rl = (offsetof(struct direntry, d_name) + he->namelen + 1 + 7) & ~(size_t)7;
				if ((user_ssize_t)rl > uio_resid(uio)) {
					full = 1;
					break;
				}
				de.d_ino = umhfs_dirent_fileid(vp, he);
				de.d_seekoff = he->next_cookie;
				de.d_reclen = (uint16_t)rl;
				de.d_namlen = he->namelen;
				de.d_type = he->type;
				bcopy(he->name, de.d_name, he->namelen);
				bzero(de.d_name + he->namelen, rl - offsetof(struct direntry, d_name) - he->namelen);
				error = uiomove((caddr_t)&de, (int)rl, uio);
			} else {
				struct dirent de;
				size_t rl = (offsetof(struct dirent, d_name) + he->namelen + 1 + 3) & ~(size_t)3;
				if ((user_ssize_t)rl > uio_resid(uio)) {
					full = 1;
					break;
				}
				de.d_ino = (ino_t)umhfs_dirent_fileid(vp, he);
				de.d_reclen = (uint16_t)rl;
				de.d_type = he->type;
				de.d_namlen = he->namelen;
				bcopy(he->name, de.d_name, he->namelen);
				bzero(de.d_name + he->namelen, rl - offsetof(struct dirent, d_name) - he->namelen);
				error = uiomove((caddr_t)&de, (int)rl, uio);
			}
			if (error) {
				break;
			}
			cookie = he->next_cookie;
			n++;
		}
		if (full) {
			break;
		}
		if (!error) {
			cookie = c;     /* whole chunk consumed (c also covers entries the host hid) */
		}
	}
	kfree_data(buf, UMHFS_RDBUF);
	if (n == 0 && !eof && !error) {
		error = EINVAL;                 /* caller's buffer cannot hold one entry */
	}
	uio_setoffset(uio, (off_t)cookie);
	if (ap->a_eofflag) {
		*ap->a_eofflag = eof;
	}
	if (ap->a_numdirent) {
		*ap->a_numdirent = n;
	}
	return error;
}

/* ------------------------------------------------------------------ attributes */

/* the vnode_attr view of host attributes a (getattr, and readdirplus entries for getattrlistbulk); um maps file IDs */
static void
umhfs_fill_vattr(struct vnode_attr *vap, const struct um_hfs_attr *a, enum vtype vt, uint64_t size, uint32_t fsid,
    int isroot, const struct umhfs_mount *um)
{
	struct timespec ts;

	VATTR_RETURN(vap, va_type, vt);
	VATTR_RETURN(vap, va_mode, (mode_t)a->mode);
	VATTR_RETURN(vap, va_nlink, a->nlink);
	VATTR_RETURN(vap, va_uid, a->uid);
	VATTR_RETURN(vap, va_gid, a->gid);
	VATTR_RETURN(vap, va_fsid, fsid);
	VATTR_RETURN(vap, va_fileid, umhfs_fileid_out(um, a->ino));
	VATTR_RETURN(vap, va_linkid, umhfs_fileid_out(um, a->ino));
	VATTR_RETURN(vap, va_data_size, size);
	VATTR_RETURN(vap, va_total_size, size);
	VATTR_RETURN(vap, va_data_alloc, a->blocks * 512);
	VATTR_RETURN(vap, va_total_alloc, a->blocks * 512);
	VATTR_RETURN(vap, va_iosize, UMHOSTFS_IOSIZE);
	VATTR_RETURN(vap, va_flags, a->flags);
	VATTR_RETURN(vap, va_gen, a->gen);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_rdev, (dev_t)a->rdev);
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		ns_to_ts(a->btime_ns, &ts);
		VATTR_RETURN(vap, va_create_time, ts);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		ns_to_ts(a->atime_ns, &ts);
		VATTR_RETURN(vap, va_access_time, ts);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		ns_to_ts(a->mtime_ns, &ts);
		VATTR_RETURN(vap, va_modify_time, ts);
	}
	if (VATTR_IS_ACTIVE(vap, va_change_time)) {
		ns_to_ts(a->ctime_ns, &ts);
		VATTR_RETURN(vap, va_change_time, ts);
	}
	if (isroot) {
		VATTR_RETURN(vap, va_parentid, UMHFS_ROOT_PARENTID);   /* the root is 2, its parent 1 */
	}
	/*
	 * No content protection on hostfs: class 0, like a Mac volume without it. Without this, getattrlist() with
	 * ATTR_CMN_DATA_PROTECT_FLAGS (and no ATTR_CMN_RETURNED_ATTRS) fails with EINVAL: launchd's dirs_cleaner boot
	 * task asks for it on /tmp, /var/run and /var/boot and then cleaned nothing, so /var/run's *.didRunThisBoot
	 * markers survived every boot (logind then never started loginwindow).
	 */
	VATTR_RETURN(vap, va_dataprotect_class, 0);
}

static int
umhfs_vnop_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct umhfs_node *np = VTOUMN(vp);
	struct um_hfs_attr a;
	int error;

	if (!umhfs_attr_cached(np, &a)) {
		uint64_t gen = umhfs_cache_gen(np->n_um);
		error = umhfs_err(um_ops->hfs_getattr(np->n_hfd, &a));
		if (error) {
			return error;
		}
		umhfs_attr_store(np, &a, gen);
	}
	if (np->n_atime_ns > a.atime_ns) {
		a.atime_ns = np->n_atime_ns;     /* atime kept in memory (umhfs_vnop_setattr) */
	}
	umhfs_fill_vattr(vap, &a, vnode_vtype(vp), vnode_isreg(vp) ? (uint64_t)np->n_size : a.size,
	    (uint32_t)vfs_statfs(vnode_mount(vp))->f_fsid.val[0], vnode_isvroot(vp), np->n_um);
	return 0;
}

#ifdef UM_HOSTOPS_HFS_READDIRPLUS
/*
 * getattrlistbulk(2) natively, from hfs_readdirplus: one host call per 16 KiB of entries, and no vnode per
 * entry. The VFS's emulation (readdirattr) does a namei + getattr per entry instead: a host lookup (open + close of a
 * handle) and a host getattr each, plus a vnode that is soon reclaimed again. Entries that already have a vnode are
 * packed with it (so a covered directory reports its mount status) and with its node's size and in-memory atime.
 * Requests for attributes outside the lists below go to the emulation (ENOTSUP), as do older hosts.
 * also what Finder, init_featureflags, nsurlsessiond and amsaccountsd ask for. GEN_COUNT, DOCUMENT_ID,
 * ADDEDTIME and the CMNEXT attributes other than the two paths are ones hostfs does not support (or the VFS fills from
 * the mount), the same through both paths. FinderInfo and the resource fork come from hfs_readdirplusx, which also
 * makes TOTALSIZE / ALLOCSIZE include the resource fork as the emulation does (without it they are emulated, as the
 * native path cannot count the fork). USERACCESS (Dock) stays emulated: it is vnode_authorize's answer, which a file
 * system should not re-derive.
 */
#define UMHFS_BULK_CMN (ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | \
	ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | \
	ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | \
	ATTR_CMN_FILEID | ATTR_CMN_PARENTID | ATTR_CMN_ERROR | ATTR_CMN_DATA_PROTECT_FLAGS | UMHFS_BULK_CMN_NS)
#define UMHFS_BULK_CMN_NS (ATTR_CMN_GEN_COUNT | ATTR_CMN_DOCUMENT_ID | ATTR_CMN_ADDEDTIME)  /* unsupported on hostfs */
#define UMHFS_BULK_FILE (ATTR_FILE_LINKCOUNT | ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DATALENGTH | \
	ATTR_FILE_DATAALLOCSIZE | ATTR_FILE_DEVTYPE)
#define UMHFS_BULK_FILE_T (ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE)  /* + resource fork: hfs_readdirplusx only */
#define UMHFS_BULK_DIR (ATTR_DIR_LINKCOUNT | ATTR_DIR_MOUNTSTATUS | ATTR_DIR_ALLOCSIZE | ATTR_DIR_IOBLOCKSIZE | \
	ATTR_DIR_DATALENGTH)
#define UMHFS_BULK_CMNEXT (ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_LINKID | ATTR_CMNEXT_REALDEVID | ATTR_CMNEXT_REALFSID | \
	ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_EXT_FLAGS | ATTR_CMNEXT_RECURSIVE_GENCOUNT | ATTR_CMNEXT_ATTRIBUTION_TAG | \
	ATTR_CMNEXT_CLONE_REFCNT)       /* with FSOPT_ATTR_CMN_EXTENDED (else forkattr means fork attributes) */
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
#define UMHFS_BULK_CMN_X  ATTR_CMN_FNDRINFO                                  /* needs hfs_readdirplusx */
#define UMHFS_BULK_FILE_X (ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE)
#else
#define UMHFS_BULK_CMN_X  0u
#define UMHFS_BULK_FILE_X 0u
#endif
#define UMHFS_BULK_KBUF 4096     /* one packed entry: the fixed attributes above + a name (<= NAME_MAX * 3 + 1) */

/* one hfs_readdirplus / hfs_readdirplusx record, whichever the call used */
struct umhfs_rdp {
	const struct um_hfs_attr *attr;
	uint64_t next_cookie, rsrc_length;
	const uint8_t *finderinfo;
	uint32_t xflags, reclen, namelen;
	int32_t attr_err;
	const char *name;
};

static int
umhfs_rdp_parse(const char *rbuf, int64_t off, int64_t r, int x, struct umhfs_rdp *e)
{
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	if (x) {
		const struct um_hfs_direntplusx *pe = (const struct um_hfs_direntplusx *)(const void *)(rbuf + off);
		if (off + (int64_t)offsetof(struct um_hfs_direntplusx, name) > r || pe->reclen < sizeof(*pe) ||
		    (pe->reclen & 7) || off + pe->reclen > r ||
		    offsetof(struct um_hfs_direntplusx, name) + pe->namelen + 1 > pe->reclen) {
			return EIO;
		}
		e->attr = &pe->attr;
		e->next_cookie = pe->next_cookie;
		e->rsrc_length = pe->rsrc_length;
		e->finderinfo = pe->finderinfo;
		e->xflags = pe->xflags;
		e->reclen = pe->reclen;
		e->namelen = pe->namelen;
		e->attr_err = pe->attr_err;
		e->name = pe->name;
		return 0;
	}
#else
	(void)x;
#endif
	{
		const struct um_hfs_direntplus *pe = (const struct um_hfs_direntplus *)(const void *)(rbuf + off);
		if (off + (int64_t)offsetof(struct um_hfs_direntplus, name) > r || pe->reclen < sizeof(*pe) ||
		    (pe->reclen & 7) || off + pe->reclen > r ||
		    offsetof(struct um_hfs_direntplus, name) + pe->namelen + 1 > pe->reclen) {
			return EIO;
		}
		e->attr = &pe->attr;
		e->next_cookie = pe->next_cookie;
		e->rsrc_length = 0;
		e->finderinfo = NULL;
		e->xflags = 0;
		e->reclen = pe->reclen;
		e->namelen = pe->namelen;
		e->attr_err = pe->attr_err;
		e->name = pe->name;
		return 0;
	}
}

/*
 * listing cache: the hfs_readdirplus(x) chunks a native getattrlistbulk read, per directory node, so that a
 * repeated listing (Finder redrawing a window, a second `ls`, an app scanning a bundle again) needs no host call.
 * A chunk read from cookie c serves a later call that starts at c again, while all of these hold:
 *   - no host mutation through the directory itself since the chunk's host call started (n_lastmut <= gen):
 *     creates, removes, renames and links in it all invalidate the directory node;
 *   - no node that was mutated after that has been reclaimed (t_lostgen <= gen);
 *   - every entry that has a vnode now was not mutated after that either (checked while packing: else the rest of
 *     the chunk comes from the host);
 *   - it is younger than the attribute cache's TTL (hostfs_attr_ms), for hosts that edit a run root by hand.
 * Mutations through this VM are the only other source of change (the attribute cache relies on the same thing).
 * Chunks are kept for at most hostfs_rdc_kb KiB per mount, least recently used directory evicted first, and freed
 * with the directory's vnode.
 */
#define UMHFS_RDC_CHUNKS 32
struct umhfs_rdc {
	uint32_t nch;
	uint32_t bytes;
	struct umhfs_rdc_chunk {
		uint64_t cin, cout;      /* the cookie the host call started at, and where it ended */
		uint64_t gen, at;        /* t_mutgen before the host call, mach_absolute_time() of the fill */
		uint32_t len, xr;        /* bytes, and 1 if the records are struct um_hfs_direntplusx */
		char *buf;
	} ch[UMHFS_RDC_CHUNKS];
};

void
umhfs_rdc_free(struct umhfs_rdc *rc)
{
	if (rc == NULL) {
		return;
	}
	for (uint32_t i = 0; i < rc->nch; i++) {
		kfree_data(rc->ch[i].buf, rc->ch[i].len);
	}
	kfree_type(struct umhfs_rdc, rc);
}

/* under um_lock: take np's listing cache off the mount; the caller frees it */
static struct umhfs_rdc *
umhfs_rdc_detach_locked(struct umhfs_node *np)
{
	struct umhfs_rdc *rc = np->n_rdc;
	if (rc != NULL) {
		TAILQ_REMOVE(&np->n_um->um_rdcq, np, n_rdcq);
		np->n_um->um_rdc_bytes -= rc->bytes;
		np->n_rdc = NULL;
	}
	return rc;
}

struct umhfs_rdc *
umhfs_rdc_lost(struct umhfs_node *np)
{
	if (umhfs_lastmut(np) > np->n_um->um_tree->t_lostgen) {
		np->n_um->um_tree->t_lostgen = umhfs_lastmut(np);
	}
	return umhfs_rdc_detach_locked(np);
}

static void
umhfs_rdc_drop(struct umhfs_node *dnp)
{
	struct umhfs_rdc *rc;
	lck_mtx_lock(dnp->n_um->um_lock);
	rc = umhfs_rdc_detach_locked(dnp);
	lck_mtx_unlock(dnp->n_um->um_lock);
	umhfs_rdc_free(rc);
}

/* a valid chunk of dnp starting at cookie (record format xr acceptable to the caller: need_x requires xr): copied
   into buf; returns its length (*cout, *gen, *xr set) or 0 */
static int64_t
umhfs_rdc_get(struct umhfs_node *dnp, uint64_t cookie, int need_x, char *buf, uint64_t *cout, uint64_t *gen, int *xr)
{
	struct umhfs_mount *um = dnp->n_um;
	struct umhfs_rdc *rc;
	int64_t len = 0;

	if (umhfs_rdc_kb <= 0 || umhfs_attr_ms <= 0) {
		return 0;
	}
	lck_mtx_lock(um->um_lock);
	rc = dnp->n_rdc;
	for (uint32_t i = 0; rc != NULL && i < rc->nch; i++) {
		struct umhfs_rdc_chunk *c = &rc->ch[i];
		if (c->cin != cookie || (need_x && !c->xr)) {
			continue;
		}
		if (umhfs_lastmut(dnp) > c->gen || um->um_tree->t_lostgen > c->gen ||
		    mach_absolute_time() - c->at >= umhfs_attr_ttl) {
			break;          /* stale: the host call refills it */
		}
		bcopy(c->buf, buf, c->len);
		len = c->len;
		*cout = c->cout;
		*gen = c->gen;
		*xr = (int)c->xr;
		TAILQ_REMOVE(&um->um_rdcq, dnp, n_rdcq);
		TAILQ_INSERT_TAIL(&um->um_rdcq, dnp, n_rdcq);
		break;
	}
	lck_mtx_unlock(um->um_lock);
	return len;
}

/* keep the chunk [cin, cout) of dnp that a host call started at gen returned */
static void
umhfs_rdc_put(struct umhfs_node *dnp, uint64_t cin, uint64_t cout, const char *buf, int64_t len, int xr, uint64_t gen)
{
	struct umhfs_mount *um = dnp->n_um;
	uint32_t cap = (uint32_t)umhfs_rdc_kb * 1024u;
	struct umhfs_rdc *rc, *fresh = NULL, *evict = NULL;
	struct umhfs_rdc_chunk *c = NULL;
	char *copy, *old = NULL;
	uint32_t oldlen = 0;

	if (umhfs_rdc_kb <= 0 || umhfs_attr_ms <= 0 || len <= 0 || (uint64_t)len > cap / 4) {
		return;
	}
	copy = kalloc_data((vm_size_t)len, Z_WAITOK);
	if (copy == NULL) {
		return;
	}
	bcopy(buf, copy, (size_t)len);
	if (dnp->n_rdc == NULL) {
		fresh = kalloc_type(struct umhfs_rdc, Z_WAITOK | Z_ZERO);
	}
	lck_mtx_lock(um->um_lock);
	if (umhfs_lastmut(dnp) > gen) {
		lck_mtx_unlock(um->um_lock);    /* the directory changed during the host call */
		kfree_data(copy, (vm_size_t)len);
		umhfs_rdc_free(fresh);
		return;
	}
	rc = dnp->n_rdc;
	if (rc == NULL) {
		if (fresh == NULL) {
			lck_mtx_unlock(um->um_lock);
			kfree_data(copy, (vm_size_t)len);
			return;
		}
		rc = dnp->n_rdc = fresh;
		fresh = NULL;
	} else {
		TAILQ_REMOVE(&um->um_rdcq, dnp, n_rdcq);
	}
	TAILQ_INSERT_TAIL(&um->um_rdcq, dnp, n_rdcq);
	for (uint32_t i = 0; i < rc->nch; i++) {
		if (rc->ch[i].cin == cin) {
			c = &rc->ch[i];         /* refill */
			break;
		}
	}
	if (c == NULL && rc->nch < UMHFS_RDC_CHUNKS) {
		c = &rc->ch[rc->nch++];
	} else if (c == NULL) {
		c = &rc->ch[cin % UMHFS_RDC_CHUNKS];   /* full: replace one */
	}
	if (c->buf != NULL) {
		old = c->buf;
		oldlen = c->len;
		rc->bytes -= oldlen;
		um->um_rdc_bytes -= oldlen;
	}
	c->cin = cin;
	c->cout = cout;
	c->gen = gen;
	c->at = mach_absolute_time();
	c->len = (uint32_t)len;
	c->xr = (uint32_t)xr;
	c->buf = copy;
	rc->bytes += (uint32_t)len;
	um->um_rdc_bytes += (uint32_t)len;
	/* over the mount's budget: drop least recently used directories (one per put is enough to converge) */
	if (um->um_rdc_bytes > cap) {
		struct umhfs_node *lru = TAILQ_FIRST(&um->um_rdcq);
		if (lru != NULL && lru != dnp) {
			evict = umhfs_rdc_detach_locked(lru);
		}
	}
	lck_mtx_unlock(um->um_lock);
	if (old != NULL) {
		kfree_data(old, oldlen);
	}
	umhfs_rdc_free(evict);
	umhfs_rdc_free(fresh);
}

static int
umhfs_vnop_getattrlistbulk(struct vnop_getattrlistbulk_args *ap)
{
	vnode_t dvp = ap->a_vp;
	struct attrlist *alp = ap->a_alist;
	struct vnode_attr *va = ap->a_vap;
	uio_t uio = ap->a_uio;
	struct umhfs_node *dnp = VTOUMN(dvp);
	struct umhfs_mount *um = dnp->n_um;
	mount_t mp = vnode_mount(dvp);
	uint32_t fsid = (uint32_t)vfs_statfs(mp)->f_fsid.val[0];
	uint64_t cookie = (uint64_t)uio_offset(uio), gen;
	uint64_t orig_active = va->va_active;
	int64_t (*rdp)(um_hfd_t, uint64_t *, void *, uint64_t) = um_ops->hfs_readdirplus;
	char *rbuf = NULL, *kbuf = NULL;
	uio_t kuio;
	int error = 0, eof = 0, count = 0, stop = 0, x = 0;
	int ext = (ap->a_options & FSOPT_ATTR_CMN_EXTENDED) != 0;

	*ap->a_eofflag = 0;
	*ap->a_actualcount = 0;
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	if ((alp->commonattr & UMHFS_BULK_CMN_X) || (alp->fileattr & (UMHFS_BULK_FILE_X | UMHFS_BULK_FILE_T))) {
		int64_t (*rdx)(um_hfd_t, uint64_t *, void *, uint64_t) = UMHFS_HOSTOP_SZ(hfs_readdirplusx);
		if (rdx != NULL) {
			rdp = rdx;
			x = 1;
		}
	}
#endif
	if (!umhfs_bulk || rdp == NULL || alp->volattr || (alp->forkattr && !ext) ||
	    (alp->forkattr & ~UMHFS_BULK_CMNEXT) ||
	    (alp->commonattr & ~(UMHFS_BULK_CMN | (x ? UMHFS_BULK_CMN_X : 0))) ||
	    (alp->fileattr & ~(UMHFS_BULK_FILE | (x ? UMHFS_BULK_FILE_X | UMHFS_BULK_FILE_T : 0))) ||
	    (alp->dirattr & ~UMHFS_BULK_DIR) ||
	    va->va_name == NULL) {
		if (umhfs_bulk_log) {
			static struct { uint32_t c, f, d, k, v; uint64_t o; } seen[32];
			static int nseen;
			int i;
			for (i = 0; i < nseen; i++) {
				if (seen[i].c == alp->commonattr && seen[i].f == alp->fileattr && seen[i].d == alp->dirattr &&
				    seen[i].k == alp->forkattr && seen[i].v == alp->volattr && seen[i].o == ap->a_options) {
					break;
				}
			}
			if (i == nseen && nseen < 32) {
				char pn[32];
				seen[nseen].c = alp->commonattr; seen[nseen].f = alp->fileattr; seen[nseen].d = alp->dirattr;
				seen[nseen].k = alp->forkattr; seen[nseen].v = alp->volattr; seen[nseen].o = ap->a_options;
				nseen++;
				proc_selfname(pn, sizeof(pn));
				printf("hostfs-bulk: emulated cmn=0x%x (extra 0x%x) file=0x%x (extra 0x%x) dir=0x%x (extra 0x%x) "
				    "fork=0x%x vol=0x%x opts=0x%llx name=%d x=%d proc=%s\n", alp->commonattr,
				    alp->commonattr & ~(UMHFS_BULK_CMN | (x ? UMHFS_BULK_CMN_X : 0)), alp->fileattr,
				    alp->fileattr & ~(UMHFS_BULK_FILE | (x ? UMHFS_BULK_FILE_X | UMHFS_BULK_FILE_T : 0)), alp->dirattr,
				    alp->dirattr & ~UMHFS_BULK_DIR, alp->forkattr, alp->volattr,
				    (unsigned long long)ap->a_options, va->va_name != NULL, x, pn);
			}
		}
		return ENOTSUP;
	}
	if (!vnode_isdir(dvp)) {
		return ENOTDIR;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	kuio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
	if (kuio == NULL) {
		return ENOMEM;
	}
	rbuf = kalloc_data(UMHFS_RDBUF, Z_WAITOK | Z_NOFAIL);
	kbuf = kalloc_data(UMHFS_BULK_KBUF, Z_WAITOK | Z_NOFAIL);
	while (!stop && !error && uio_resid(uio) > 0) {
		uint64_t c = cookie;
		int64_t r;
		int xr = x, cached, refetch = 0;
		r = umhfs_rdc_get(dnp, cookie, x, rbuf, &c, &gen, &xr);
		cached = r > 0;
		if (!cached) {
			gen = umhfs_cache_gen(um);
			xr = x;
			r = rdp(dnp->n_hfd, &c, rbuf, UMHFS_RDBUF);
			if (r < 0) {
				error = (int)-r;
				break;
			}
			if (r == 0) {
				eof = 1;
				break;
			}
			umhfs_rdc_put(dnp, cookie, c, rbuf, r, xr, gen);
		}
		for (int64_t off = 0; off < r;) {
			struct umhfs_rdp pe;
			struct um_hfs_attr a;
			user_ssize_t resid = uio_resid(uio);
			vnode_t vp;
			enum vtype vt;
			uint32_t entlen, padded;
			uint64_t size;
			if (umhfs_rdp_parse(rbuf, off, r, xr, &pe) != 0) {
				error = EIO;    /* malformed host reply */
				break;
			}
			off += pe.reclen;
			if (pe.attr_err != 0 || (pe.namelen == 1 && pe.name[0] == '.') ||
			    (pe.namelen == 2 && pe.name[0] == '.' && pe.name[1] == '.')) {
				cookie = pe.next_cookie;    /* never listed by getattrlistbulk; vanished entries are skipped, as
				                               the emulation skips names whose lookup fails */
				continue;
			}
			a = *pe.attr;
			size = a.size;
			vp = umhfs_node_find(um, a.ino);
			if (vp != NULLVP) {
				struct umhfs_node *np = VTOUMN(vp);
				lck_mtx_lock(&np->n_lock);
				if (cached && np->n_lastmut > gen) {
					refetch = 1;    /* changed through this vnode since the chunk was read */
				} else if (!cached) {
					umhfs_attr_store_locked(np, &a, gen);
				}
				lck_mtx_unlock(&np->n_lock);
				if (refetch) {
					vnode_put(vp);
					break;
				}
				if (np->n_atime_ns > a.atime_ns) {
					a.atime_ns = np->n_atime_ns;
				}
				if (vnode_isreg(vp)) {
					size = (uint64_t)np->n_size;
				}
			}
			vt = vp != NULLVP ? vnode_vtype(vp) : umhfs_mode_vtype(a.mode);
			va->va_active = orig_active;
			VATTR_CLEAR_SUPPORTED_ALL(va);
			umhfs_fill_vattr(va, &a, vt, size, fsid, 0, um);
			VATTR_RETURN(va, va_objtype, vt);
			VATTR_RETURN(va, va_parentid, umhfs_fileid_out(um, dnp->n_ino));
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
			if (x) {
				/* as the emulation: FinderInfo from the xattr (absent: not returned / zeros); for non-directories
				   (the file attributes) the resource fork length from the xattr's size (0 if none), its allocation
				   rounded up to f_bsize, and both in the totals */
				if (pe.xflags & UM_HFS_X_FINDERINFO) {
					bcopy(pe.finderinfo, va->va_finderinfo, sizeof(va->va_finderinfo));
					VATTR_SET_SUPPORTED(va, va_finderinfo);
				} else {
					/* FSOPT_PACK_INVAL_ATTRS packs unsupported fields as they are: zeros, as the emulation */
					bzero(va->va_finderinfo, sizeof(va->va_finderinfo));
				}
				if (vt != VDIR) {
					uint64_t bsize = vfs_statfs(mp)->f_bsize ? (uint64_t)vfs_statfs(mp)->f_bsize : 512;
					uint64_t ralloc = (pe.rsrc_length + bsize - 1) / bsize * bsize;
					VATTR_RETURN(va, va_rsrc_length, pe.rsrc_length);
					VATTR_RETURN(va, va_rsrc_alloc, ralloc);
					VATTR_RETURN(va, va_total_size, size + pe.rsrc_length);
					VATTR_RETURN(va, va_total_alloc, a.blocks * 512 + ralloc);
				}
			}
#endif
			strlcpy(va->va_name, pe.name, MAXPATHLEN);
			VATTR_SET_SUPPORTED(va, va_name);
			uio_reset(kuio, 0, UIO_SYSSPACE, UIO_READ);
			uio_addiov(kuio, CAST_USER_ADDR_T(kbuf), (user_size_t)MIN((user_ssize_t)UMHFS_BULK_KBUF, resid));
			error = vfs_attr_pack_ext(mp, vp, kuio, alp, ap->a_options, va, NULL, ap->a_context);
			if (vp != NULLVP) {
				vnode_put(vp);
			}
			if (error) {
				break;
			}
			entlen = *(uint32_t *)(void *)kbuf;     /* FSOPT_REPORT_FULLSIZE: the size the entry needs */
			if (entlen == 0 || (user_ssize_t)entlen > resid || entlen > UMHFS_BULK_KBUF) {
				stop = 1;               /* the caller's buffer is full: this entry comes first next time */
				break;
			}
			/* like readdirattr: pad to 8 bytes when the pad fits, and count it in the entry length */
			padded = (entlen + 7) & ~7u;
			if ((user_ssize_t)padded <= resid && padded <= UMHFS_BULK_KBUF) {
				bzero(kbuf + entlen, padded - entlen);
				*(uint32_t *)(void *)kbuf = padded;
				entlen = padded;
			}
			error = uiomove(kbuf, (int)entlen, uio);
			if (error) {
				break;
			}
			count++;
			cookie = pe.next_cookie;
		}
		if (refetch) {
			umhfs_rdc_drop(dnp);    /* this entry and the rest of the listing from the host */
			continue;
		}
		if (!stop && !error) {
			cookie = c;     /* whole chunk consumed (c also covers entries the host hid) */
		}
	}
	va->va_active = orig_active;
	VATTR_CLEAR_SUPPORTED_ALL(va);
	kfree_data(kbuf, UMHFS_BULK_KBUF);
	kfree_data(rbuf, UMHFS_RDBUF);
	uio_free(kuio);
	uio_setoffset(uio, (off_t)cookie);
	*ap->a_eofflag = eof;
	*ap->a_actualcount = count;
	return error;
}
#endif /* UM_HOSTOPS_HFS_READDIRPLUS */
static void umhfs_wait_writes(vnode_t vp);   /* "Coherence with UBC pages" */

/*
 * n_rwlock exclusive, for a new size. Before the file gets shorter Linux gives changed pages of private mappings back to XNU. That can wait for
 * memory and for another program, so it happens without the lock; then the lock again and another look, for a mapping made meanwhile. Each
 * take-back can wait long for free pages when guest memory is short, so a truncate may take much longer than the 100 rounds of 20 ms. EIO,
 * with the file as it was, after 100 rounds that still found such pages: memory that stays short, or programs that keep making new private
 * mappings of the file.
 */
#define UMHFS_SHRINK_TRIES 100
static int
umhfs_lock_size(vnode_t vp, struct umhfs_node *np, off_t size)
{
	for (int i = 0;; i++) {
		lck_rw_lock_exclusive(np->n_rwlock);
		if (umhfs_fs == NULL || size >= np->n_size || umhfs_fs->shrink(vp, 1) == 0) {
			return 0;
		}
		lck_rw_unlock_exclusive(np->n_rwlock);
		if (i == UMHFS_SHRINK_TRIES) {
			return EIO;
		}
		(void)umhfs_fs->shrink(vp, 0);
	}
}

static int
umhfs_vnop_setattr(struct vnop_setattr_args *ap)
{
#ifdef UM_HOSTOPS_HFS_ATTR2
	int64_t (*sa2)(um_hfd_t, const struct um_hfs_attr *, uint32_t, struct um_hfs_attr *) = UMHFS_HOSTOP_SZ(hfs_setattr2);
	struct um_hfs_attr na;
	uint64_t sgen = 0;
#endif
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct umhfs_node *np = VTOUMN(vp);
	struct um_hfs_attr a;
	uint32_t mask = 0;
	off_t osize;
	int error = 0;

	if (vnode_vfsisrdonly(vp)) {
		return EROFS;
	}
	umhfs_tr(vp, "setattr", vap->va_active, vap->va_vaflags, 0);
	/*
	 * An access-time-only update is what the VFS issues on its own for mmap(2), shared-region mappings and
	 * map_with_linking (bsd/kern/kern_mman.c, bsd/vm/vm_unix.c), i.e. for read-only use of a file. Like
	 * APFS's default (non-MNT_STRICTATIME) policy, it must not turn a read into a metadata write: keep it in
	 * the node (getattr reports it while the vnode lives) and do not send it to the host. utimes(2) always
	 * sets va_modify_time as well (setutimes()), so explicit time changes still reach the host; a mount with
	 * MNT_STRICTATIME pushes every atime update.
	 */
	if (vap->va_active == VNODE_ATTR_BIT(va_access_time) && !(vfs_flags(vnode_mount(vp)) & MNT_STRICTATIME)) {
		np->n_atime_ns = MAX(np->n_atime_ns, ts_to_ns(&vap->va_access_time));
		VATTR_SET_SUPPORTED(vap, va_access_time);
		return 0;
	}
	bzero(&a, sizeof(a));
	if (VATTR_IS_ACTIVE(vap, va_data_size)) {
		if (vnode_isdir(vp)) {
			return EISDIR;
		}
		if (!vnode_isreg(vp)) {
			return EPERM;
		}
		if ((error = umhfs_lock_size(vp, np, (off_t)vap->va_data_size)) != 0) {
			return error;
		}
		a.size = vap->va_data_size;
		osize = np->n_size;
		if ((off_t)a.size < osize) {
			/*
			 * Shrink as stock HFS: first the guest's view (n_size, which VNOP_STRATEGY clamps host writes to,
			 * and UBC, which drops the pages past the new EOF and waits for busy or cleaning ones), then every page
			 * write already started has finished (one that read the old n_size could otherwise land past the new
			 * EOF after the host truncate and grow the file back with old bytes), then the host.
			 */
			np->n_size = (off_t)a.size;
			(void)ubc_setsize(vp, np->n_size);
			umhfs_wait_writes(vp);
			umhfs_dax_zap(vp, round_page_64((off_t)a.size), INT64_MAX);   /* host pages past the new EOF go away */
		}
#ifdef UM_HOSTOPS_HFS_ATTR2
		if (sa2 != NULL) {
			sgen = umhfs_cache_gen(np->n_um);
			error = umhfs_err(sa2(np->n_hfd, &a, UM_HFS_SET_SIZE, &na));
		} else
#endif
		error = umhfs_err(um_ops->hfs_setattr(np->n_hfd, &a, UM_HFS_SET_SIZE));
		umhfs_inval(vp);
		if (!error || np->n_size != osize) {
			/* grown: now; host truncate failed after a shrink: back to the old size (the dropped pages are gone,
			   as on stock HFS when its truncate fails after ubc_setsize) */
			np->n_size = error ? osize : (off_t)vap->va_data_size;
			(void)ubc_setsize(vp, np->n_size);
		}
		lck_rw_unlock_exclusive(np->n_rwlock);
		if (error) {
			return error;
		}
#ifdef UM_HOSTOPS_HFS_ATTR2
		if (sa2 != NULL) {
			umhfs_mutated_attr(vp, &na, sgen + 1);    /* + 1: the umhfs_inval() above */
		} else
#endif
		umhfs_mutated(vp);
		if (umhfs_fs != NULL) {
			umhfs_fs->after(vp);
		}
		VATTR_SET_SUPPORTED(vap, va_data_size);
		bzero(&a, sizeof(a));
	}
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		a.mode = vap->va_mode & ALLPERMS;
		mask |= UM_HFS_SET_MODE;
		VATTR_SET_SUPPORTED(vap, va_mode);
	}
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		a.uid = vap->va_uid;
		mask |= UM_HFS_SET_UID;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		a.gid = vap->va_gid;
		mask |= UM_HFS_SET_GID;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		a.flags = vap->va_flags;
		mask |= UM_HFS_SET_FLAGS;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		a.btime_ns = ts_to_ns(&vap->va_create_time);
		mask |= UM_HFS_SET_BTIME;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		a.atime_ns = ts_to_ns(&vap->va_access_time);
		mask |= UM_HFS_SET_ATIME;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		a.mtime_ns = ts_to_ns(&vap->va_modify_time);
		mask |= UM_HFS_SET_MTIME;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_dataprotect_class)) {
		/* no content protection (getattr reports class 0): accepted and ignored, as on an unprotected volume.
		 * dirs_cleaner copies the class onto its fresh directory */
		VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
	}
	if (mask) {
		/* chmod/chown serialize with write(2), which holds n_rwlock exclusive from its setuid/setgid clear to the
		   end of its data (umhfs_vnop_write): neither overwrites a newer mode, and no chmod lands in between */
		int ownl = (mask & (UM_HFS_SET_MODE | UM_HFS_SET_UID | UM_HFS_SET_GID)) != 0;
		if (ownl) {
			lck_rw_lock_exclusive(np->n_rwlock);
		}
#ifdef UM_HOSTOPS_HFS_ATTR2
		if (sa2 != NULL) {
			sgen = umhfs_cache_gen(np->n_um);
			error = umhfs_err(sa2(np->n_hfd, &a, mask, &na));
		} else
#endif
		error = umhfs_err(um_ops->hfs_setattr(np->n_hfd, &a, mask));
		umhfs_inval(vp);
		if (!error && (mask & UM_HFS_SET_ATIME)) {
			np->n_atime_ns = 0;          /* an explicit atime replaces the in-memory one */
		}
		if (!error) {
			umhfs_setattr_note(np, &a, mask);
#ifdef UM_HOSTOPS_HFS_ATTR2
			if (sa2 != NULL) {
				umhfs_mutated_attr(vp, &na, sgen + 1);   /* + 1: the umhfs_inval() above */
			} else
#endif
			umhfs_mutated(vp);
		}
		if (ownl) {
			lck_rw_unlock_exclusive(np->n_rwlock);   /* after n_attr has the new mode (the write path reads it) */
		}
	}
	/* no host getattr here. umhfs_inval() dropped the cached attributes, so the next getattr asks the
	 * host (ctime, and the host's view of what was set); n_attr keeps what was set for the write path's setuid
	 * check in the meantime. */
	return error;
}

/* ------------------------------------------------------------------ data */

static int
umhfs_vnop_open(struct vnop_open_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);
	char none = 0;

	/* um_fs_priv: a write of no bytes, so the host opens the file for writing (a copy-up); an error waits for the first real write */
	if (umhfs_fs != NULL && umhfs_fs->copy_at_open && (ap->a_mode & FWRITE) && vnode_isreg(vp) && !vnode_vfsisrdonly(vp) &&
	    !__atomic_load_n(&np->n_zapped, __ATOMIC_SEQ_CST) && um_ops->hfs_write(np->n_hfd, 0, &none, 0) == 0) {
		__atomic_store_n(&np->n_mutated, 1, __ATOMIC_SEQ_CST);
		umhfs_dax_settle(vp);
		umhfs_fs->after(vp);
	}
	return 0;
}

static int
umhfs_vnop_close(struct vnop_close_args *ap)
{
	vnode_t vp = ap->a_vp;
	if (vnode_isreg(vp) && (ap->a_fflag & FWRITE) && !vnode_vfsisrdonly(vp)) {
		umhfs_tr(vp, "close-push", (uint64_t)ap->a_fflag, 0, 0);
		(void)cluster_push(vp, IO_CLOSE);
		umhfs_dax_settle(vp);   /* after a failed push of a write(2) this can be the file's first host write */
	}
	return 0;
}

/*
 * Coherence with UBC pages. A file can have UBC pages (a MAP_SHARED writable mapping, exec, a cluster-path
 * write) next to the host copy that direct read/write use. Pushing them around each direct call has holes: a
 * failed push falls through to the host read, msync can report success while skipping a page another thread is
 * cleaning, and a store through a mapping into a page while write() runs is pushed after the host write, over
 * it. Instead:
 *  - read(): a range with any UBC page (resident, busy, being paged in or written back) is read with cluster_read,
 *    from the pages, like stock HFS/APFS; a range without one is read from the host. Nothing is pushed, so no
 *    push result can be lost or wrong.
 *  - write(): each chunk is copied from the caller first, then [trunc_page(off), round_page(off + n)) is
 *    published as n_dio_beg/end (n_lock) and checked for UBC pages. None: the host write runs while every
 *    VNOP_STRATEGY read of that range waits (umhfs_dio_wait), so no page can be filled from the host until the
 *    write is complete. Some: this chunk and the rest of the call go through cluster_write into the pages, always
 *    from a kernel buffer (umhfs_ubc_write_rest).
 *  - Why that is enough: a UBC page enters the object (absent + busy) before its VNOP_STRATEGY read starts, and
 *    vm_object_range_op(UPL_ROP_ABSENT) counts busy pages as present. A fill that checked the guard before it was
 *    published inserted its page earlier, so the range check (made after publishing) sees it; one that checks
 *    later waits. No page in the range means no mapping can store into it either. Faults cannot happen inside
 *    the guarded window (only range_op, the write wait and the host call run there; the copy from user space is
 *    before it), so a thread never waits on its own guard. Writes hold n_rwlock exclusive (one guard per node at
 *    a time); reads, pageins and pageouts do not take n_rwlock.
 *  - Page writes in flight: a page under write-back stays in the object (busy or cleaning) from its UPL until the
 *    commit, which follows the synchronous host write in VNOP_STRATEGY, so "no page in the range" also means "no
 *    write-back of the range running"; and after a write's guarded range check none can start (no page can
 *    appear). On top, the direct path waits for v_numoutput to reach 0 (umhfs_wait_writes), which covers every
 *    write of the vnode from its I/O start (cluster_io's vnode_startwrite) to buf_biodone; its waits are counted.
 *  - "push returned" is not "on the host": fsync / F_FULLFSYNC / F_BARRIERFSYNC add a second pass and the
 *    v_numoutput wait (umhfs_msync_settle). Truncate (shrink) sets n_size and UBC first, waits for writes in
 *    flight, then truncates the host, so no write that clamped to the old size can land past the new EOF.
 */
static uint64_t umhfs_coh_st[11];  /* dio/cluster reads, dio/cluster writes, switches, strategy waits, phys, maperr, write waits, wait ns, pgin_resized */
#define UMHFS_COH_ST(i) ((void)__atomic_fetch_add(&umhfs_coh_st[(i)], 1, __ATOMIC_RELAXED))

/* page pushes for host views: [0] calls with pages [1] bytes page writes sent to the host meanwhile (whole mount) [2] failed [3] ns; write(2): [4] [5] [6] the same */
static uint64_t umhfs_push_st[7], umhfs_pgout_bytes;

static int
umhfs_sysctl_coh SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[640];
	int n = snprintf(buf, sizeof(buf), "dio_reads %llu cluster_reads %llu dio_writes %llu cluster_writes %llu "
	    "switches %llu strategy_waits %llu strategy_phys %llu map_errors %llu write_waits %llu write_wait_us %llu pgin_resized %llu "
	    "view_push %llu bytes %llu failed %llu us %llu wthru %llu bytes %llu failed %llu",
	    umhfs_coh_st[0], umhfs_coh_st[1], umhfs_coh_st[2], umhfs_coh_st[3], umhfs_coh_st[4], umhfs_coh_st[5],
	    umhfs_coh_st[6], umhfs_coh_st[7], umhfs_coh_st[8], umhfs_coh_st[9] / 1000, umhfs_coh_st[10],
	    umhfs_push_st[0], umhfs_push_st[1], umhfs_push_st[2], umhfs_push_st[3] / 1000, umhfs_push_st[4], umhfs_push_st[5], umhfs_push_st[6]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, umhfs_coh_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    umhfs_sysctl_coh, "A", "UMHostFS coherence with UBC pages: read/write calls by path, write path switches, strategy guard waits, "
    "strategy physmap copies, kernel mapping failures, direct calls that waited for page writes and the total wait");

/* 1 if [off, off + len) of vp has no UBC page at all (vm_object_range_op counts busy pages as present) */
static int
umhfs_range_absent(vnode_t vp, off_t off, off_t len)
{
	off_t end = round_page_64(off + len);

	off = trunc_page_64(off);
	while (off < end) {
		off_t seg = MIN(end - off, (off_t)1 << 30);
		int range = 0;
		kern_return_t kr = ubc_range_op(vp, off, off + seg, UPL_ROP_ABSENT, &range);
		if (kr == KERN_INVALID_ARGUMENT) {
			return 1;       /* no UBC object: no pages */
		}
		if (kr != KERN_SUCCESS || (off_t)range < seg) {
			return 0;
		}
		off += seg;
	}
	return 1;
}

/*
 * Before a direct host read or write: every page write of vp already started (v_numoutput, counted from
 * cluster_io's vnode_startwrite to buf_biodone) has finished. A UBC page stays in the object (busy or cleaning)
 * until its write is done, VNOP_STRATEGY writes the host synchronously, and the vm can skip a page another thread
 * is cleaning while still reporting success (msync, upl_request), so "range absent" or "push returned" alone are
 * not taken as "nothing in flight". Writes in flight need no lock this caller holds (pageout takes no n_rwlock).
 */
static void
umhfs_wait_writes(vnode_t vp)
{
	uint64_t t0 = mach_absolute_time(), t1, ns;

	(void)vnode_waitforwrites(vp, 0, 0, 0, "umhfsio");   /* slpflag 0: not interruptible, no timeout */
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	if (__improbable(ns >= 2000)) {   /* the no-write case is one load and compare; 2 us or more means it slept */
		UMHFS_COH_ST(8);
		(void)__atomic_fetch_add(&umhfs_coh_st[9], ns, __ATOMIC_RELAXED);
	}
}

/*
 * After a successful synchronous push of the whole file: make "returned" mean "on the host". A page that another
 * thread started cleaning between memory_object_lock_page's check and the UPL request was skipped; a second pass
 * finds it busy or cleaning and sleeps until its write is committed (or pushes it if it is dirty again). Then
 * umhfs_wait_writes for writes past their UPL. Only files with resident pages do any work.
 */
static int
umhfs_msync_settle(vnode_t vp)
{
	int error = 0;

	if (ubc_pages_resident(vp)) {
		error = ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
	if (!error) {
		umhfs_wait_writes(vp);
	}
	return error;
}

/*
 * Host views (um_dax.c: read-only and private mappings show the host page cache) and dirty UBC pages. A page stored into
 * through a MAP_SHARED mapping, or by a write(2) that met a resident page, is new only in UBC until something pushes it.
 * So: (1) before a view is handed out, all dirty pages of the file are pushed (umhfs_dax_push; if that fails the
 * mapping uses UBC, which has the new bytes); (2) a write(2) that went through UBC pushes its range before it returns,
 * so views that exist already show it, as they do after a direct write.
 * A push writes page contents only: VNOP_STRATEGY clamps to n_size, so the host file never gets longer than the file is.
 * "Dirty" includes the modified bits of the pmap (memory_object_lock_page). Two passes, then the write wait, as in
 * umhfs_msync_settle. Takes no n_rwlock; the caller holds no VM or DAX lock (n_rwlock is allowed: pageout never takes it).
 */
static int
umhfs_push_range(vnode_t vp, off_t beg, off_t end, uint64_t *st)
{
	uint64_t t0, b0, ns;
	int error;

	if (beg >= end || !ubc_pages_resident(vp)) {
		return 0;
	}
	t0 = mach_absolute_time();
	b0 = __atomic_load_n(&umhfs_pgout_bytes, __ATOMIC_RELAXED);
	error = ubc_msync(vp, beg, end, NULL, UBC_PUSHDIRTY | UBC_SYNC);
	if (!error) {
		error = ubc_msync(vp, beg, end, NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
	umhfs_wait_writes(vp);
	(void)__atomic_fetch_add(&st[0], 1, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&st[1], __atomic_load_n(&umhfs_pgout_bytes, __ATOMIC_RELAXED) - b0, __ATOMIC_RELAXED);
	if (error) {
		(void)__atomic_fetch_add(&st[2], 1, __ATOMIC_RELAXED);
	}
	if (st == &umhfs_push_st[0]) {
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		(void)__atomic_fetch_add(&st[3], ns, __ATOMIC_RELAXED);
	}
	return error;
}

/* um_dax.c, before it hands out a host view of vp: 0, or an errno (then no view) */
int
umhfs_dax_push(vnode_t vp)
{
	return umhfs_push_range(vp, 0, MAX((off_t)ubc_getsize(vp), VTOUMN(vp)->n_size), &umhfs_push_st[0]);
}

uint32_t
umhfs_dax_wmaps(vnode_t vp)
{
	return __atomic_load_n(&VTOUMN(vp)->n_wmaps, __ATOMIC_SEQ_CST);
}

/*
 * The end of a write(2) that went through UBC from file offset off (EOF was then oldeof) up to end. n_rwlock held
 * exclusive. An error is the write's error, as with O_SYNC: the bytes are in UBC, but not every reader would see them.
 */
static int
umhfs_write_thru(vnode_t vp, off_t off, off_t end, off_t oldeof, off_t eof)
{
	if (!umhfs_wthru) {
		return 0;
	}
	if (eof != (off_t)ubc_getsize(vp)) {
		(void)ubc_setsize(vp, eof);     /* grow-only, as in umhfs_ubc_kwrite */
	}
	return umhfs_push_range(vp, MIN(off, oldeof), end, &umhfs_push_st[4]);
}

/* VNOP_STRATEGY read of [off, off + len): wait while a direct host write covers part of it */
static void
umhfs_dio_wait(struct umhfs_node *np, off_t off, off_t len)
{
	lck_mtx_t *mtx = &np->n_lock;
	int waited = 0;

	lck_mtx_lock(mtx);
	while (np->n_dio_end > np->n_dio_beg && off < np->n_dio_end && off + len > np->n_dio_beg) {
		np->n_dio_wait = 1;
		waited = 1;
		(void)msleep(&np->n_dio_wait, mtx, PINOD, "umhfsdio", NULL);
	}
	lck_mtx_unlock(mtx);
	if (waited) {
		UMHFS_COH_ST(5);
	}
}

/* publish (beg < end) or end (beg == end == 0) a direct host write of the page range [beg, end) */
static void
umhfs_dio_guard(struct umhfs_node *np, off_t beg, off_t end)
{
	lck_mtx_t *mtx = &np->n_lock;
	int wake;

	lck_mtx_lock(mtx);
	np->n_dio_beg = beg;
	np->n_dio_end = end;
	wake = beg == end && np->n_dio_wait;
	if (wake) {
		np->n_dio_wait = 0;
	}
	lck_mtx_unlock(mtx);
	if (wake) {
		wakeup(&np->n_dio_wait);
	}
}

/* cluster_write of uio with the node's EOF in *sizep (np->n_size). Strategy clamps host writes to n_size, so the
   new EOF is published first, and taken back to what was written on error. */
static int
umhfs_cluster_write(vnode_t vp, uio_t uio, off_t *sizep, int ioflag)
{
	off_t origsize = *sizep, newsize = MAX(origsize, uio_offset(uio) + (off_t)uio_resid(uio));
	int error;

	*sizep = newsize;
	error = cluster_write(vp, uio, origsize, newsize, (off_t)0, (off_t)0,
	    ioflag & ~(IO_HEADZEROFILL | IO_TAILZEROFILL));
	if (error || uio_offset(uio) < newsize) {
		*sizep = MAX(origsize, uio_offset(uio));
	}
	return error;
}

/* cluster_write of the kernel buffer [buf, buf + n) at off (EOF in *sizep, UBC size brought up to it first) */
static int
umhfs_ubc_kwrite(vnode_t vp, char *buf, off_t off, size_t n, off_t *sizep, int ioflag)
{
	uio_t kuio;
	int error;

	if (*sizep != (off_t)ubc_getsize(vp)) {
		(void)ubc_setsize(vp, *sizep);  /* earlier chunks of this call extended the host file; grow-only: cannot fail */
	}
	kuio = uio_create(1, off, UIO_SYSSPACE, UIO_WRITE);
	if (kuio == NULL) {
		return ENOMEM;
	}
	error = uio_addiov(kuio, CAST_USER_ADDR_T(buf), (user_size_t)n);
	if (!error) {
		error = umhfs_cluster_write(vp, kuio, sizep, ioflag);
	}
	if (!error && uio_resid(kuio) > 0) {
		error = EIO;
	}
	uio_free(kuio);
	return error;
}

/*
 * read(2) without UBC: host -> bounce buffer -> uio. Caller holds n_rwlock shared. The caller has seen
 * no UBC page in the range (umhfs_vnop_read); one that appears meanwhile is a concurrent change, either answer is
 * right.
 */
static int
umhfs_dio_read(struct umhfs_node *np, uio_t uio)
{
	off_t eof = np->n_size, off = uio_offset(uio);
	user_ssize_t want;
	size_t bsz;
	char *buf;
	int error = 0;

	if (off >= eof) {
		return 0;
	}
	want = MIN(uio_resid(uio), (user_ssize_t)(eof - off));
	UMHFS_COH_ST(0);
	bsz = (size_t)MIN(want, (user_ssize_t)UMHFS_DIO_CHUNK);
	buf = umhfs_dio_buf_get(&bsz);
	if (buf == NULL) {
		return ENOMEM;
	}
	while (want > 0 && !error) {
		size_t n = (size_t)MIN(want, (user_ssize_t)bsz);
		int64_t r = um_ops->hfs_read(np->n_hfd, (uint64_t)uio_offset(uio), buf, n);
		if (r < 0) {
			error = (int)-r;
			break;
		}
		if ((size_t)r < n) {
			bzero(buf + r, n - (size_t)r);   /* host EOF below n_size: zeros, as VNOP_STRATEGY returns */
		}
		error = uiomove(buf, (int)n, uio);
		want -= (user_ssize_t)n;
	}
	umhfs_dio_buf_put(buf, bsz);
	return error;
}

/*
 * the rest of a write(2) through UBC, from the chunk [off, off + n) already copied into buf (bsz bytes; the
 * caller's uio is past it) and then the caller's uio, chunk by chunk through buf as well: the copy from user
 * memory never runs while cluster_write holds pages of this file busy, so a source buffer that maps the same file
 * (even the same pages) faults them in like any other. On error the call fails; the caller's uio may already be
 * past bytes that were not written (write(2) then returns the error, not a count).
 */
static int
umhfs_ubc_write_rest(vnode_t vp, char *buf, size_t bsz, off_t off, size_t n, uio_t uio, off_t *sizep, int ioflag)
{
	int error, perr;

	UMHFS_COH_ST(4);
	for (;;) {
		off_t oldeof = *sizep;
		error = umhfs_ubc_kwrite(vp, buf, off, n, sizep, ioflag);
		/* now, not after the last chunk: the next copy from user memory may read these bytes through a host view */
		perr = umhfs_write_thru(vp, off, off + (off_t)n, oldeof, *sizep);   /* also after an error: a part may be in */
		umhfs_dax_settle(vp);
		error = error ? error : perr;
		if (error || uio_resid(uio) <= 0) {
			break;
		}
		off = uio_offset(uio);
		n = (size_t)MIN(uio_resid(uio), (user_ssize_t)bsz);
		error = uiomove(buf, (int)n, uio);
		if (error) {
			break;
		}
	}
	UMHFS_COH_ST(3);
	return error;
}

/*
 * write(2) without UBC: uio -> bounce buffer -> host. Caller holds n_rwlock exclusive; *sizep is n_size and
 * grows with each host write. See "Coherence with UBC pages": each chunk is copied from the caller, then
 * its page range is guarded and checked; a chunk whose range has a UBC page goes, with the rest of the call,
 * through cluster_write into those pages (umhfs_ubc_write_rest).
 */
static int
umhfs_dio_write(vnode_t vp, struct umhfs_node *np, uio_t uio, off_t *sizep, int ioflag)
{
	user_ssize_t len = uio_resid(uio);
	size_t bsz = (size_t)MIN(len, (user_ssize_t)UMHFS_DIO_CHUNK);
	char *buf;
	int error = 0, viaubc = 0, tried = 0;
#ifdef UM_HOSTOPS_HFS_ATTR2
	int64_t (*w2)(um_hfd_t, uint64_t, const void *, uint64_t, struct um_hfs_attr *) = UMHFS_HOSTOP_SZ(hfs_write2);
	struct um_hfs_attr na;
	uint64_t wgen = 0;
	int have_na = 0;
#endif

	buf = umhfs_dio_buf_get(&bsz);
	if (buf == NULL) {
		return ENOMEM;
	}
#ifdef UM_HOSTOPS_HFS_ATTR2
	if (w2 != NULL) {
		wgen = umhfs_cache_gen(np->n_um);
	}
#endif
	while (uio_resid(uio) > 0 && !error) {
		off_t off = uio_offset(uio);
		size_t n = (size_t)MIN(uio_resid(uio), (user_ssize_t)bsz);
		int64_t r;
		error = uiomove(buf, (int)n, uio);
		if (error) {
			break;
		}
		umhfs_dio_guard(np, trunc_page_64(off), round_page_64(off + (off_t)n));
		if (!umhfs_range_absent(vp, off, (off_t)n)) {
			umhfs_dio_guard(np, 0, 0);
			error = umhfs_ubc_write_rest(vp, buf, bsz, off, n, uio, sizep, ioflag);
			viaubc = 1;
			break;
		}
		umhfs_wait_writes(vp);   /* under the guard no page of the range can appear, so none can start writing */
		tried = 1;
#ifdef UM_HOSTOPS_HFS_ATTR2
		if (w2 != NULL) {
			r = w2(np->n_hfd, (uint64_t)off, buf, n, &na);
			have_na = r > 0 && na.ino != 0;   /* the last chunk's attributes describe the file after the write */
		} else
#endif
		r = um_ops->hfs_write(np->n_hfd, (uint64_t)off, buf, n);
		if (r > 0 && off + r > *sizep) {
			*sizep = off + r;       /* before the guard ends: a page-in that waited for it takes this size */
		}
		umhfs_dio_guard(np, 0, 0);
		if (r > 0 && !np->n_zapped && uio_resid(uio) > 0) {
			umhfs_mutated(vp);      /* first change of the file: views move to its new inode before the next copy from user memory */
		}
		if (r < 0) {
			error = (int)-r;
		} else if ((size_t)r < n) {
			error = ENOSPC;     /* the host stopped short (disk full, quota): report it, keep what was written */
		}
	}
	umhfs_dio_buf_put(buf, bsz);
	if (!viaubc) {
		UMHFS_COH_ST(2);
	}
	if (tried) {   /* also after a failed host write: it may have changed the file */
#ifdef UM_HOSTOPS_HFS_ATTR2
		if (have_na && !error && !viaubc) {
			umhfs_mutated_attr(vp, &na, wgen);   /* a page push in between bumps the generation: not kept */
		} else
#endif
		umhfs_mutated(vp);
	}
	return error;
}

static int
umhfs_vnop_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);
	off_t off, len;
	int error;

	if (vnode_isdir(vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(vp)) {
		return EPERM;
	}
	if (uio_offset(ap->a_uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(ap->a_uio) == 0) {
		return 0;
	}
	lck_rw_lock_shared(np->n_rwlock);
	off = uio_offset(ap->a_uio);
	len = off < np->n_size ? MIN((off_t)uio_resid(ap->a_uio), np->n_size - off) : 0;
	/* the host only for a range without UBC pages; one with any goes through them (cluster_read) */
	if (umhfs_dio && (len == 0 || umhfs_range_absent(vp, off, len))) {
		if (len > 0) {
			umhfs_wait_writes(vp);   /* no page write of the file still running: see umhfs_wait_writes */
		}
		error = umhfs_dio_read(np, ap->a_uio);
	} else {
		if (umhfs_dio) {
			UMHFS_COH_ST(1);        /* the range has UBC pages: read them, as stock HFS/APFS */
		}
		error = cluster_read(vp, ap->a_uio, np->n_size, ap->a_ioflag | (umhfs_ra ? 0 : IO_RAOFF));
	}
	lck_rw_unlock_shared(np->n_rwlock);
	return error;
}

/*
 * setuid/setgid off on the host before a non-superuser write's data (umhfs_vnop_write), from the host's current
 * mode, so no other bit is overwritten. Caller holds n_rwlock exclusive. 0: off on the host (or were not set there).
 */
static int
umhfs_sugid_clear(vnode_t vp, struct umhfs_node *np)
{
	struct um_hfs_attr a;
	int error;

	error = umhfs_err(um_ops->hfs_getattr(np->n_hfd, &a));
	if (!error && (a.mode & (S_ISUID | S_ISGID))) {
		uint32_t m = a.mode & ALLPERMS & ~(uint32_t)(S_ISUID | S_ISGID);
		bzero(&a, sizeof(a));
		a.mode = m;
		error = umhfs_err(um_ops->hfs_setattr(np->n_hfd, &a, UM_HFS_SET_MODE));
		umhfs_inval(vp);                /* the next getattr re-reads the mode (and ctime) */
	}
	if (!error) {
		lck_mtx_lock(&np->n_lock);
		np->n_attr.mode &= ~(uint32_t)(S_ISUID | S_ISGID);   /* the next write does not clear them again */
		lck_mtx_unlock(&np->n_lock);
	}
	return error;
}

static int
umhfs_vnop_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct umhfs_node *np = VTOUMN(vp);
	vfs_context_t ctx = ap->a_context;
	int ioflag = ap->a_ioflag, error;
	off_t origsize, off;
	user_ssize_t resid;

	if (vnode_isdir(vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(vp)) {
		return EPERM;
	}
	if (vnode_vfsisrdonly(vp)) {
		return EROFS;
	}
	lck_rw_lock_exclusive(np->n_rwlock);
	origsize = np->n_size;
	if (ioflag & IO_APPEND) {
		uio_setoffset(uio, origsize);
	}
	off = uio_offset(uio);
	resid = uio_resid(uio);
	if (off < 0) {
		lck_rw_unlock_exclusive(np->n_rwlock);
		return EINVAL;
	}
	if (resid == 0) {
		lck_rw_unlock_exclusive(np->n_rwlock);
		return 0;
	}
	/*
	 * A write by a non-superuser clears setuid/setgid. Ordered as Linux, fail-safe: on the host, before the first
	 * data byte, from the host's current mode; if that fails, the write fails with nothing written. Never put back,
	 * also when the write then fails or is short (deviation from stock, which clears the in-core mode after the data
	 * when bytes were written; losing the bits is the safe direction). n_rwlock stays exclusive from the clear to the
	 * end of the data, and chmod/chown take it too (umhfs_vnop_setattr), so no mode change lands in between. This
	 * covers every data path of write(2) below (direct, umhfs_ubc_write_rest, cluster_write); mapped writes are as
	 * stock (no clear). The trigger is n_attr.mode: what this VM last set or read (a fill from before a mutation of
	 * this node is not kept, umhfs_attr_store_locked); setuid added on the host side is seen after the next fill.
	 * The data paths fault on the user buffer (uiomove) with n_rwlock exclusive held, as stock HFS under its cnode
	 * lock. That is safe only because no fault path (pagein, pageout, VNOP_STRATEGY) takes n_rwlock or waits on a
	 * guard this thread holds; keep it so.
	 */
	if (__improbable((__atomic_load_n(&np->n_attr.mode, __ATOMIC_RELAXED) & (S_ISUID | S_ISGID)) &&
	    !kauth_cred_issuser(vfs_context_ucred(ctx)))) {
		error = umhfs_sugid_clear(vp, np);
		if (error) {
			lck_rw_unlock_exclusive(np->n_rwlock);
			return error;
		}
	}
	__atomic_store_n(&np->n_writer, current_thread(), __ATOMIC_SEQ_CST);
	if (umhfs_dio) {
		error = umhfs_dio_write(vp, np, uio, &np->n_size, ioflag);
	} else {
		error = umhfs_cluster_write(vp, uio, &np->n_size, ioflag);
		int perr = umhfs_write_thru(vp, off, uio_offset(uio), origsize, np->n_size);
		error = error ? error : perr;
	}
	if (np->n_size != origsize) {
		(void)ubc_setsize(vp, np->n_size);   /* grows only (a failed write takes n_size back to >= origsize) */
	}
	__atomic_store_n(&np->n_writer, THREAD_NULL, __ATOMIC_SEQ_CST);
	umhfs_dax_settle(vp);
	lck_rw_unlock_exclusive(np->n_rwlock);
	if (umhfs_fs != NULL) {
		umhfs_fs->after(vp);    /* private mappings that still name the file of before the copy-up */
	}
	return error;
}

/*
 * Host sync only for a node changed on the host since its last host sync (UMHFS_C_DIRTY: data, metadata, or for a
 * directory its entries). vclean fsyncs every vnode it reclaims, so without the bit a read-only walk pays one host
 * fsync per file for nothing. The caller has pushed dirty UBC pages first (that sets the bit).
 * Darwin's levels. fsync(2) and the VFS syncs are UM_HFS_FSYNC_DATA (data to the device, no cache flush; the
 * host only starts writeback), fcntl F_FULLFSYNC is FULL (stable storage) and F_BARRIERFSYNC is BARRIER. A DATA sync
 * clears DIRTY but keeps UMHFS_C_UNSTABLE, so a later FULL/BARRIER still reaches the host. Without hfs_fsync2
 * (an older host) every level is hfs_fsync, which is FULL.
 */
int
umhfs_host_fsync(struct umhfs_node *np, uint32_t how)
{
	uint32_t need = how == UM_HFS_FSYNC_DATA ? UMHFS_C_DIRTY : UMHFS_C_DIRTY | UMHFS_C_UNSTABLE, had;
	int64_t (*fs2)(um_hfd_t, uint32_t) = NULL;
	uint32_t clr;
	int error;
#ifdef UM_HOSTOPS_HFS_FSYNC2
	fs2 = UMHFS_HOSTOP_SZ(hfs_fsync2);
#endif
	clr = fs2 != NULL ? need : UMHFS_C_DIRTY | UMHFS_C_UNSTABLE;
	lck_mtx_lock(&np->n_lock);
	had = np->n_cflags & clr;
	np->n_cflags &= ~clr;
	lck_mtx_unlock(&np->n_lock);
	if ((had & need) == 0 && !umhfs_fsync_all && !(__c11_atomic_load(&np->n_fsfl, __ATOMIC_RELAXED) & UMHFS_FS_ON)) {
		return 0;
	}
	error = umhfs_err(fs2 != NULL ? fs2(np->n_hfd, how) : um_ops->hfs_fsync(np->n_hfd));
	if (error) {
		lck_mtx_lock(&np->n_lock);
		np->n_cflags |= had;
		lck_mtx_unlock(&np->n_lock);
	}
	return error;
}

static int
umhfs_vnop_fsync(struct vnop_fsync_args *ap)
{
	vnode_t vp = ap->a_vp;
	int error = 0;
	if (vnode_isreg(vp) && !vnode_vfsisrdonly(vp)) {
		umhfs_tr(vp, "fsync", (uint64_t)ap->a_waitfor, 0, 0);
		error = ubc_msync(vp, 0, ubc_getsize(vp), NULL,
		    UBC_PUSHDIRTY | (ap->a_waitfor == MNT_WAIT ? UBC_SYNC : 0));
		if (!error && ap->a_waitfor == MNT_WAIT) {
			error = umhfs_msync_settle(vp);
		}
	}
	if (!error && ap->a_waitfor == MNT_WAIT) {
		error = umhfs_host_fsync(VTOUMN(vp), UM_HFS_FSYNC_DATA);
	}
	return error;
}

/* before a page of vp is filled from the host. The page is in the object already, so whoever turns the file on later sees it */
static void
umhfs_fs_gate(vnode_t vp, struct umhfs_node *np, int strategy)
{
	void *fs = __c11_atomic_load(&np->n_fs, __ATOMIC_SEQ_CST);

	if (__improbable(fs != NULL)) {
		umhfs_fs->gate(vp, fs, strategy);
	}
}

static int
umhfs_vnop_pagein(struct vnop_pagein_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);

	umhfs_fs_gate(vp, np, 0);
	/*
	 * cluster_pagein zeroes the page from the EOF it is given. A direct write that is running now did not see this
	 * page (it is in the object already) and may be moving EOF inside it: with the old EOF the page would keep zeros
	 * where the write put data. So first wait for that write, then take the size. The writer never faults while its
	 * guard is up (umhfs_dio_write), so this cannot deadlock. A later write finds the page and goes through it.
	 */
	if (umhfs_pgin_wait) {
		off_t was = np->n_size;
		umhfs_dio_wait(np, ap->a_f_offset, (off_t)ap->a_size);
		if (__improbable(np->n_size != was)) {
			UMHFS_COH_ST(10);
		}
	}
	return cluster_pagein(vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size, np->n_size, ap->a_flags);
}

static int
umhfs_vnop_pageout(struct vnop_pageout_args *ap)
{
	vnode_t vp = ap->a_vp;
	if (vnode_vfsisrdonly(vp)) {
		if (!(ap->a_flags & UPL_NOCOMMIT) && ap->a_pl) {
			(void)ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size,
			    UPL_ABORT_FREE_ON_EMPTY);
		}
		return EROFS;
	}
	umhfs_tr(vp, "pageout", (uint64_t)ap->a_f_offset, (uint64_t)ap->a_size, (uint64_t)ap->a_flags);
	int error = cluster_pageout(vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size,
	    VTOUMN(vp)->n_size, ap->a_flags);
	/*
	 * Not while a write(2) runs, by this thread or another: later runs of the same UPL are still held here, and the
	 * writer may need one of them. It settles itself at its end: this side sets n_mutated, then reads n_writer; the
	 * writer clears n_writer, then reads n_mutated, so one of the two zaps. A writer that starts after this look and
	 * needs a page of this UPL can still meet the zap: both then wait for at most UM_DAX_LATE_MS.
	 */
	if (__atomic_load_n(&VTOUMN(vp)->n_writer, __ATOMIC_SEQ_CST) == THREAD_NULL) {
		umhfs_dax_settle(vp);
	}
	return error;
}

/* "block number" == byte offset: the cluster layer never does arithmetic on it besides -1 checks */
static int
umhfs_vnop_blockmap(struct vnop_blockmap_args *ap)
{
	if (ap->a_bpn) {
		*ap->a_bpn = (daddr64_t)ap->a_foffset;
	}
	if (ap->a_run) {
		*ap->a_run = ap->a_size;
	}
	if (ap->a_poff) {
		*(int *)ap->a_poff = 0;
	}
	return 0;
}

static int
umhfs_vnop_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * PAGE_SIZE_64;
	return 0;
}

static int
umhfs_vnop_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / PAGE_SIZE_64);
	return 0;
}

/* one run of a strategy buffer at file offset off, at kernel address va: host -> va (rd) or va -> host, writes
   clamped to EOF (never extend the host file to page size); 0, or an errno; *wrote set if the host file changed */
static int
umhfs_strategy_run(struct umhfs_node *np, int rd, uint64_t off, char *va, uint32_t count, int *wrote)
{
	int64_t r;

	if (rd) {
		r = um_ops->hfs_read(np->n_hfd, off, va, count);
		if (r < 0) {
			return (int)-r;
		}
		if ((uint64_t)r < count) {
			bzero(va + r, count - (uint32_t)r);   /* hole / beyond host EOF */
		}
		return 0;
	}
	uint64_t eof = (uint64_t)np->n_size, len = 0;
	if (off < eof) {
		len = MIN((uint64_t)count, eof - off);
	}
	r = len ? um_ops->hfs_write(np->n_hfd, off, va, len) : 0;
	if (r > 0) {
		*wrote = 1;
		(void)__atomic_fetch_add(&umhfs_pgout_bytes, (uint64_t)r, __ATOMIC_RELAXED);
	}
	if (r < 0) {
		return (int)-r;
	}
	return (uint64_t)r < len ? EIO : 0;
}

#ifdef XNU_KERNEL_PRIVATE
extern void *um_phystokv(uint64_t pa);   /* xnu/machine/um/um_hostops.c: all of guest RAM is host-mapped there */
#endif

/*
 * the buffer's pages through the physmap, one host call per physically contiguous run: no kernel mapping is
 * made, so nothing here can fail for lack of kernel map space. Used when buf_map_range_with_prot fails (or always
 * with hostfs_strat_phys=1). Physmap stores are not pv-tracked, so a pagein through it dirties nothing.
 */
static int
umhfs_strategy_phys(buf_t bp, struct umhfs_node *np, int rd, uint64_t off, uint32_t count, int *wrote)
{
#ifdef XNU_KERNEL_PRIVATE
	upl_t upl = (upl_t)buf_upl(bp);
	upl_page_info_t *pl = upl != NULL ? ubc_upl_pageinfo(upl) : NULL;
	uint64_t uoff = (uint64_t)buf_uploffset(bp);
	uint32_t done = 0;

	if (pl == NULL) {
		return EINVAL;
	}
	UMHFS_COH_ST(6);
	while (done < count) {
		uint64_t at = uoff + done;
		int idx = (int)(at >> PAGE_SHIFT);
		ppnum_t pn = upl_phys_page(pl, idx);
		uint32_t pgo = (uint32_t)(at & PAGE_MASK), n = MIN((uint32_t)PAGE_SIZE - pgo, count - done);
		int error;

		if (pn == 0) {
			return EIO;
		}
		while (done + n < count && upl_phys_page(pl, idx + 1) == upl_phys_page(pl, idx) + 1) {
			idx++;
			n += MIN((uint32_t)PAGE_SIZE, count - done - n);
		}
		error = umhfs_strategy_run(np, rd, off + done, (char *)um_phystokv(ptoa_64(pn) + pgo), n, wrote);
		if (error) {
			return error;
		}
		done += n;
	}
	return 0;
#else
	(void)bp; (void)np; (void)rd; (void)off; (void)count; (void)wrote;
	return ENOTSUP;
#endif
}

static int
umhfs_vnop_strategy(struct vnop_strategy_args *ap)
{
	buf_t bp = ap->a_bp;
	vnode_t vp = buf_vnode(bp);
	struct umhfs_node *np = VTOUMN(vp);
	caddr_t va = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp);
	int rd = (buf_flags(bp) & B_READ) != 0, wrote = 0, error;

	if (rd) {
		umhfs_fs_gate(vp, np, 1);
		umhfs_dio_wait(np, (off_t)off, (off_t)count);   /* no fill from the host while a direct write runs */
	} else {
		umhfs_tr(vp, "strategy-write", off, count, (uint64_t)buf_flags(bp));
	}
	/*
	 * Map only this buffer's range of the UPL, and read-only when the data goes to the host. The xnu-um pmap
	 * cannot observe kernel stores, so it reports every page under a kernel-writable mapping as modified
	 * (xnu/machine/um/x86_64/um_pmap.c um_kernel_refmod). buf_map() maps the whole UPL read-write: a pageout
	 * left its pages dirty again (rewritten on every sync), and a read through a UPL that also held valid
	 * pages dirtied those (e.g. the code-signature tail F_ADDFILESIGS reads). See tests/hostfs/guest.
	 * if the mapping cannot be made, the physmap path moves the data instead of failing the I/O.
	 */
	error = umhfs_strat_phys ? ENOMEM : buf_map_range_with_prot(bp, &va, rd ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ);
	if (error && !umhfs_strat_phys) {
		UMHFS_COH_ST(7);
	}
	if (error) {
		if (!umhfs_strat_phys && umhfs_coh_st[7] < 8) {

			printf("hostfs: strategy: buf_map_range_with_prot error %d (off 0x%llx count %u): physmap path\n",
			    error, (unsigned long long)off, count);
		}
		error = umhfs_strategy_phys(bp, np, rd, off, count, &wrote);
	} else {
		error = umhfs_strategy_run(np, rd, off, va, count, &wrote);
		int uerr = buf_unmap_range(bp);
		if (uerr != 0) {
			printf("hostfs: strategy: buf_unmap_range error %d\n", uerr);   /* the mapping stays: a leak, not data */
		}
	}
	if (!error) {
		buf_setresid(bp, 0);
	}
	if (wrote) {
		umhfs_inval_node(np, 0);
		__atomic_store_n(&np->n_mutated, 1, __ATOMIC_SEQ_CST);   /* the zap: umhfs_dax_settle */
	}
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
	return error;
}

static int
umhfs_vnop_mmap(struct vnop_mmap_args *ap)
{
	umhfs_tr(ap->a_vp, "mmap", (uint64_t)ap->a_fflags, 0, 0);
	if ((ap->a_fflags & PROT_WRITE) && vnode_isreg(ap->a_vp)) {
		(void)__atomic_fetch_add(&VTOUMN(ap->a_vp)->n_wmaps, 1, __ATOMIC_SEQ_CST);   /* before ubc_map sets its flag */
	}
	return 0;
}

static int
umhfs_vnop_mnomap(struct vnop_mnomap_args *ap)
{
	if (vnode_isreg(ap->a_vp) && ubc_is_mapped_writable(ap->a_vp)) {
		(void)__atomic_fetch_add(&VTOUMN(ap->a_vp)->n_wmaps, 1, __ATOMIC_SEQ_CST);   /* before ubc_unmap clears its flag */
	}
	if (umhfs_fs != NULL && vnode_isreg(ap->a_vp)) {
		umhfs_fs->unmapped(ap->a_vp);
	}
	return 0;
}

static int
umhfs_vnop_select(__unused struct vnop_select_args *ap)
{
	return 1;       /* regular files and directories are always ready */
}

static int
umhfs_vnop_ioctl(struct vnop_ioctl_args *ap)
{
	/*
	 * FSIOC_GET_GRAFT_INFO (an APFS fsctl, passed through by fsctl(2)): no grafts on a hostfs volume, so 0 records
	 * and "not in a graft". cryptexd asks it on / at start ("get graft info num records") and aborted on ENOTTY,
	 * respawned by launchd every ~10 s (ReportCrash ~60 CPU-s per 3 min). The OS cryptex is reached through the
	 * /System/Cryptexes/OS symlink, not a graft (tools/macos-root/mklayout.py).
	 */
	if (ap->a_command == FSIOC_GET_GRAFT_INFO) {
		fsioc_get_graft_info_t *ggi = (fsioc_get_graft_info_t *)(void *)ap->a_data;
		ggi->ggi_count = 0;
		ggi->ggi_graft_index = 0;
		ggi->ggi_is_in_graft = 0;
		return 0;
	}
	/*
	 * The Spotlight/fseventsd volume times (sys/fsctl.h; HFS and APFS answer both). fseventsd's
	 * check_vol_last_mod_time asks them on <log dir>/fseventsd-uuid at every start, and on any error it destroys the
	 * volume's event logs and makes a new FSEvents UUID. Every CacheDelete/Spotlight client then replays from event 0
	 * (WallpaperAerials: 32.7 s at login). Mount time: this mount's. Last unmount time: hostfs keeps no record of
	 * it, so 0 ("unknown"). fseventsd then trusts its logs, as it does after a clean unmount. Changes the host
	 * makes to an export between boots are not in the event history.
	 */
	if (ap->a_command == SPOTLIGHT_IOC_GET_MOUNT_TIME || ap->a_command == SPOTLIGHT_IOC_GET_LAST_MTIME) {
		struct umhfs_mount *um = VTOUMN(ap->a_vp)->n_um;
		*(uint32_t *)(void *)ap->a_data = ap->a_command == SPOTLIGHT_IOC_GET_MOUNT_TIME ? um->um_mount_time : 0;
		return 0;
	}
	/*
	 * F_FULLFSYNC (stable storage) and F_BARRIERFSYNC (ordering), sent by fcntl(2) as VNOP_IOCTL without a
	 * VNOP_FSYNC first: push dirty UBC pages, then the host sync at that level. SQLite, CoreData and launchd's
	 * plist writes use them. ENOTTY here would give the caller's plain fsync(2), or for BARRIER the kernel's promotion
	 * to F_FULLFSYNC and a second ENOTTY.
	 */
	if (ap->a_command == F_FULLFSYNC || ap->a_command == F_BARRIERFSYNC) {
		vnode_t vp = ap->a_vp;
		int error = 0;
		if (vnode_vfsisrdonly(vp)) {
			return 0;
		}
		if (vnode_isreg(vp)) {
			umhfs_tr(vp, ap->a_command == F_FULLFSYNC ? "fullfsync" : "barrierfsync", 0, 0, 0);
			error = ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
			if (!error) {
				error = umhfs_msync_settle(vp);   /* as in umhfs_vnop_fsync */
			}
		}
		if (!error) {
			error = umhfs_host_fsync(VTOUMN(vp), ap->a_command == F_FULLFSYNC ? UM_HFS_FSYNC_FULL :
			    UM_HFS_FSYNC_BARRIER);
		}
		return error;
	}
	return ENOTTY;
}

/* ------------------------------------------------------------------ xattrs */

/*
 * the node's xattr name list, from one host listxattr per node, kept until a setxattr/removexattr through
 * the node; the host lists exactly the names its getxattr finds (hostfs.c). 1 if the list is cached (n_lock not
 * held on return), 0 if not (cache off, too long, or a mutation raced with the fill: ask the host).
 */
static int
umhfs_xattr_fill(struct umhfs_node *np)
{
	uint64_t gen;
	int64_t r;
	char *buf = NULL;

	if (!umhfs_xattr_cache) {
		return 0;
	}
	for (int pass = 0; pass < 2; pass++) {
		lck_mtx_lock(&np->n_lock);
		if (np->n_cflags & UMHFS_C_XATTR) {
			lck_mtx_unlock(&np->n_lock);
			return 1;
		}
		gen = umhfs_cache_gen(np->n_um);
		lck_mtx_unlock(&np->n_lock);
		if (pass) {
			return 0;
		}
		{
			/* one host call: the list into a UMHFS_XNAMES_MAX buffer (-ERANGE: longer, not cached), then an
			   exact-size copy */
			char *tmp = kalloc_data(UMHFS_XNAMES_MAX, Z_WAITOK);
			if (tmp == NULL) {
				return 0;
			}
			r = um_ops->hfs_listxattr(np->n_hfd, tmp, UMHFS_XNAMES_MAX);
			if (r < 0 || r > UMHFS_XNAMES_MAX || (r > 0 && tmp[r - 1] != 0)) {
				kfree_data(tmp, UMHFS_XNAMES_MAX);
				return 0;       /* too long, error, or malformed: no cache */
			}
			if (r > 0) {
				buf = kalloc_data((vm_size_t)r, Z_WAITOK);
				if (buf == NULL) {
					kfree_data(tmp, UMHFS_XNAMES_MAX);
					return 0;
				}
				bcopy(tmp, buf, (size_t)r);
			}
			kfree_data(tmp, UMHFS_XNAMES_MAX);
		}
		lck_mtx_lock(&np->n_lock);
		if (gen == umhfs_cache_gen(np->n_um) && !(np->n_cflags & UMHFS_C_XATTR)) {
			np->n_xnames = buf;
			np->n_xnlen = (uint32_t)r;
			np->n_cflags |= UMHFS_C_XATTR;
			buf = NULL;
		}
		lck_mtx_unlock(&np->n_lock);
		if (buf != NULL) {
			kfree_data(buf, (vm_size_t)r);
			buf = NULL;
		}
	}
	return 0;
}

/* 1 if the node's cached xattr name list says the host has no xattr `name` (the caller answers ENOATTR without a host
   call), 0 if it may exist */
static int
umhfs_xattr_absent(struct umhfs_node *np, const char *name)
{
	int absent = 0;

	if (!umhfs_xattr_fill(np)) {
		return 0;
	}
	lck_mtx_lock(&np->n_lock);
	if (np->n_cflags & UMHFS_C_XATTR) {
		const char *p = np->n_xnames, *end = np->n_xnames + np->n_xnlen;
		absent = 1;
		while (p != NULL && p < end) {
			size_t l = strnlen(p, (size_t)(end - p));
			if (strncmp(p, name, l + 1) == 0) {
				absent = 0;
				break;
			}
			p += l + 1;
		}
	}
	lck_mtx_unlock(&np->n_lock);
	return absent;
}

static int
umhfs_vnop_getxattr(struct vnop_getxattr_args *ap)
{
	um_hfd_t h = VTOUMN(ap->a_vp)->n_hfd;
	uio_t uio = ap->a_uio;
	int64_t r;
	off_t uoff;
	char *buf;
	int error;

	if (umhfs_xattr_absent(VTOUMN(ap->a_vp), ap->a_name)) {
		return ENOATTR;
	}
	r = um_ops->hfs_getxattr(h, ap->a_name, NULL, 0);
	if (r < 0) {
		return (int)-r;
	}
	if (uio == NULL) {
		*ap->a_size = (size_t)r;
		return 0;
	}
	if (r > UMHFS_XATTR_MAX) {
		return E2BIG;
	}
	uoff = uio_offset(uio);
	if (uoff < 0 || (uoff > 0 && strcmp(ap->a_name, XATTR_RESOURCEFORK_NAME) != 0)) {
		return EINVAL;
	}
	if (uoff == 0 && uio_resid(uio) < r && strcmp(ap->a_name, XATTR_RESOURCEFORK_NAME) != 0) {
		return ERANGE;
	}
	if (r == 0 || uoff >= r) {
		*ap->a_size = 0;
		return 0;
	}
	buf = kalloc_data((vm_size_t)r, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	{
		int64_t got = um_ops->hfs_getxattr(h, ap->a_name, buf, (uint64_t)r);
		if (got < 0) {
			error = (int)-got;
		} else {
			int64_t n = MIN(got - uoff, (int64_t)uio_resid(uio));
			error = n > 0 ? uiomove(buf + uoff, (int)n, uio) : 0;
			*ap->a_size = (size_t)(n > 0 ? n : 0);
		}
	}
	kfree_data(buf, (vm_size_t)r);
	return error;
}

static int
umhfs_vnop_setxattr(struct vnop_setxattr_args *ap)
{
	uio_t uio = ap->a_uio;
	user_ssize_t len = uio_resid(uio);
	char *buf = NULL;
	int64_t r;
	int error;

	if (vnode_vfsisrdonly(ap->a_vp)) {
		return EROFS;
	}
	if (uio_offset(uio) != 0) {
		return EINVAL;            /* no partial resource-fork writes */
	}
	if (len < 0 || len > UMHFS_XATTR_MAX) {
		return E2BIG;
	}
	if (len > 0) {
		buf = kalloc_data((vm_size_t)len, Z_WAITOK);
		if (buf == NULL) {
			return ENOMEM;
		}
		error = uiomove(buf, (int)len, uio);
		if (error) {
			kfree_data(buf, (vm_size_t)len);
			return error;
		}
	}
	r = um_ops->hfs_setxattr(VTOUMN(ap->a_vp)->n_hfd, ap->a_name, buf, (uint64_t)len,
	    (uint32_t)(ap->a_options & (XATTR_CREATE | XATTR_REPLACE)));
	if (buf) {
		kfree_data(buf, (vm_size_t)len);
	}
	umhfs_inval_node(VTOUMN(ap->a_vp), 1);      /* xattr names and ctime, also after a partial failure */
	if (r >= 0) {
		umhfs_mutated(ap->a_vp);
	}
	return umhfs_err(r);
}

/*
 * listxattr from the node's cached name list when there is one (ls -l asks for every entry's list; most have
 * none). The list is what hfs_listxattr returned, so the answer is the same.
 */
static int
umhfs_listxattr_cached(struct umhfs_node *np, uio_t uio, size_t *sizep, int *errorp)
{
	uint32_t len;
	char *buf;

	if (!umhfs_xattr_fill(np)) {
		return 0;
	}
	lck_mtx_lock(&np->n_lock);
	if (!(np->n_cflags & UMHFS_C_XATTR)) {
		lck_mtx_unlock(&np->n_lock);
		return 0;
	}
	len = np->n_xnlen;
	if (uio == NULL || len == 0) {
		lck_mtx_unlock(&np->n_lock);
		*sizep = len;
		*errorp = 0;
		return 1;
	}
	lck_mtx_unlock(&np->n_lock);
	if (uio_resid(uio) < (user_ssize_t)len) {
		*errorp = ERANGE;
		return 1;
	}
	buf = kalloc_data(len, Z_WAITOK);
	if (buf == NULL) {
		return 0;
	}
	lck_mtx_lock(&np->n_lock);
	if (!(np->n_cflags & UMHFS_C_XATTR) || np->n_xnlen != len) {
		lck_mtx_unlock(&np->n_lock);
		kfree_data(buf, len);
		return 0;               /* changed meanwhile: ask the host */
	}
	bcopy(np->n_xnames, buf, len);
	lck_mtx_unlock(&np->n_lock);
	*errorp = uiomove(buf, (int)len, uio);
	kfree_data(buf, len);
	return 1;
}

static int
umhfs_vnop_listxattr(struct vnop_listxattr_args *ap)
{
	um_hfd_t h = VTOUMN(ap->a_vp)->n_hfd;
	uio_t uio = ap->a_uio;
	int64_t r, got;
	char *buf;
	int error;

	if (umhfs_listxattr_cached(VTOUMN(ap->a_vp), uio, ap->a_size, &error)) {
		return error;
	}
	r = um_ops->hfs_listxattr(h, NULL, 0);
	if (r < 0) {
		return (int)-r;
	}
	if (uio == NULL) {
		*ap->a_size = (size_t)r;
		return 0;
	}
	if (r == 0) {
		return 0;
	}
	if (r > UMHFS_XLIST_MAX) {
		return EIO;             /* longer than any host (Linux) name list: a bad reply, never a huge allocation */
	}
	if (uio_resid(uio) < r) {
		return ERANGE;
	}
	/* sized by the host reply, so no Z_NOFAIL: a list over KHEAP_MAX_SIZE would panic the guest with it */
	buf = kalloc_data((vm_size_t)r, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	got = um_ops->hfs_listxattr(h, buf, (uint64_t)r);
	error = got < 0 ? (int)-got : got > r ? EIO : uiomove(buf, (int)got, uio);
	kfree_data(buf, (vm_size_t)r);
	return error;
}

static int
umhfs_vnop_removexattr(struct vnop_removexattr_args *ap)
{
	if (vnode_vfsisrdonly(ap->a_vp)) {
		return EROFS;
	}
	{
		int error = umhfs_err(um_ops->hfs_removexattr(VTOUMN(ap->a_vp)->n_hfd, ap->a_name));
		umhfs_inval_node(VTOUMN(ap->a_vp), 1);
		if (!error) {
			umhfs_mutated(ap->a_vp);
		}
		return error;
	}
}

/* ------------------------------------------------------------------ misc */

static int
umhfs_vnop_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 32767;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = PATH_MAX;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = (int32_t)vtoum(ap->a_vp)->um_case_sensitive;
		return 0;
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	case _PC_XATTR_SIZE_BITS:
		*ap->a_retval = 32;
		return 0;
	default:
		return EINVAL;
	}
}

static int
umhfs_vnop_inactive(struct vnop_inactive_args *ap)
{
	struct umhfs_node *np = VTOUMN(ap->a_vp);
	if (np && __atomic_load_n(&np->n_deleted, __ATOMIC_ACQUIRE) != 0) {
		vnode_recycle(ap->a_vp);
	}
	return 0;
}

static int
umhfs_vnop_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct umhfs_node *np = VTOUMN(vp);

	if (np == NULL) {
		return 0;
	}
	if (umhfs_fs != NULL && vnode_isreg(vp)) {
		umhfs_fs->reclaim(vp);      /* can be its last change, which umhfs_node_unhash notes */
	}
	umhfs_node_unhash(np);
	if (umhfs_dax != NULL && umhfs_dax->reclaim != NULL && vnode_isreg(vp)) {
		umhfs_dax->reclaim(vp);     /* before the host handle (and its DAX extents) goes */
	}
	(void)um_ops->hfs_close(np->n_hfd);
	umhfs_node_cache_free(np);
	vnode_removefsref(vp);
	vnode_clearfsnode(vp);
	lck_rw_free(np->n_rwlock, umhfs_lck_grp);
	lck_mtx_destroy(&np->n_lock, umhfs_node_grp);
	kfree_type(struct umhfs_node, np);
	return 0;
}

/* ------------------------------------------------------------------ vectors */

typedef int (*umhfs_vopfunc_t)(void *);
#define VOPF(f) ((umhfs_vopfunc_t)(void (*)(void))(f))

const static struct vnodeopv_entry_desc umhfs_vnodeop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = VOPF(vn_default_error) },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = VOPF(umhfs_vnop_lookup) },
	{ .opve_op = &vnop_create_desc, .opve_impl = VOPF(umhfs_vnop_create) },
	{ .opve_op = &vnop_mknod_desc, .opve_impl = VOPF(umhfs_vnop_mknod) },
	{ .opve_op = &vnop_mkdir_desc, .opve_impl = VOPF(umhfs_vnop_mkdir) },
	{ .opve_op = &vnop_symlink_desc, .opve_impl = VOPF(umhfs_vnop_symlink) },
	{ .opve_op = &vnop_remove_desc, .opve_impl = VOPF(umhfs_vnop_remove) },
	{ .opve_op = &vnop_rmdir_desc, .opve_impl = VOPF(umhfs_vnop_rmdir) },
	{ .opve_op = &vnop_rename_desc, .opve_impl = VOPF(umhfs_vnop_rename) },
	{ .opve_op = &vnop_renamex_desc, .opve_impl = VOPF(umhfs_vnop_renamex) },
	{ .opve_op = &vnop_link_desc, .opve_impl = VOPF(umhfs_vnop_link) },
	{ .opve_op = &vnop_open_desc, .opve_impl = VOPF(umhfs_vnop_open) },
	{ .opve_op = &vnop_close_desc, .opve_impl = VOPF(umhfs_vnop_close) },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = VOPF(umhfs_vnop_getattr) },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = VOPF(umhfs_vnop_setattr) },
	{ .opve_op = &vnop_read_desc, .opve_impl = VOPF(umhfs_vnop_read) },
	{ .opve_op = &vnop_write_desc, .opve_impl = VOPF(umhfs_vnop_write) },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = VOPF(umhfs_vnop_ioctl) },
	{ .opve_op = &vnop_select_desc, .opve_impl = VOPF(umhfs_vnop_select) },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = VOPF(umhfs_vnop_mmap) },
	{ .opve_op = &vnop_mnomap_desc, .opve_impl = VOPF(umhfs_vnop_mnomap) },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = VOPF(umhfs_vnop_fsync) },
	{ .opve_op = &vnop_readdir_desc, .opve_impl = VOPF(umhfs_vnop_readdir) },
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
	{ .opve_op = &vnop_getattrlistbulk_desc, .opve_impl = VOPF(umhfs_vnop_getattrlistbulk) },
#endif
	{ .opve_op = &vnop_readlink_desc, .opve_impl = VOPF(umhfs_vnop_readlink) },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = VOPF(umhfs_vnop_inactive) },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = VOPF(umhfs_vnop_reclaim) },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = VOPF(umhfs_vnop_pathconf) },
	{ .opve_op = &vnop_revoke_desc, .opve_impl = VOPF(nop_revoke) },
	{ .opve_op = &vnop_pagein_desc, .opve_impl = VOPF(umhfs_vnop_pagein) },
	{ .opve_op = &vnop_pageout_desc, .opve_impl = VOPF(umhfs_vnop_pageout) },
	{ .opve_op = &vnop_blockmap_desc, .opve_impl = VOPF(umhfs_vnop_blockmap) },
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = VOPF(umhfs_vnop_blktooff) },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = VOPF(umhfs_vnop_offtoblk) },
	{ .opve_op = &vnop_strategy_desc, .opve_impl = VOPF(umhfs_vnop_strategy) },
	{ .opve_op = &vnop_bwrite_desc, .opve_impl = VOPF(vn_bwrite) },
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = VOPF(umhfs_vnop_getxattr) },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = VOPF(umhfs_vnop_setxattr) },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = VOPF(umhfs_vnop_listxattr) },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = VOPF(umhfs_vnop_removexattr) },
	/* vnop_advlock: not needed, vfs_setlocklocal() makes the VFS call lf_advlock() itself */
	{ .opve_op = NULL, .opve_impl = NULL }
};
const struct vnodeopv_desc umhfs_vnodeop_opv_desc = {
	.opv_desc_vector_p = &umhfs_vnodeop_p, .opv_desc_ops = umhfs_vnodeop_entries
};

/* device-node placeholders: device semantics from specfs, metadata from the host */
const static struct vnodeopv_entry_desc umhfs_specop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = VOPF(vn_default_error) },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = VOPF(spec_lookup) },
	{ .opve_op = &vnop_open_desc, .opve_impl = VOPF(spec_open) },
	{ .opve_op = &vnop_close_desc, .opve_impl = VOPF(spec_close) },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = VOPF(umhfs_vnop_getattr) },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = VOPF(umhfs_vnop_setattr) },
	{ .opve_op = &vnop_read_desc, .opve_impl = VOPF(spec_read) },
	{ .opve_op = &vnop_write_desc, .opve_impl = VOPF(spec_write) },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = VOPF(spec_ioctl) },
	{ .opve_op = &vnop_select_desc, .opve_impl = VOPF(spec_select) },
	{ .opve_op = &vnop_revoke_desc, .opve_impl = VOPF(spec_revoke) },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = VOPF(spec_mmap) },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = VOPF(spec_fsync) },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = VOPF(umhfs_vnop_inactive) },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = VOPF(umhfs_vnop_reclaim) },
	{ .opve_op = &vnop_strategy_desc, .opve_impl = VOPF(spec_strategy) },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = VOPF(spec_pathconf) },
	{ .opve_op = &vnop_bwrite_desc, .opve_impl = VOPF(vn_bwrite) },
#ifdef BSD_KERNEL_PRIVATE   /* in-kernel build only: these specfs ops are not KPI */
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = VOPF(spec_blktooff) },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = VOPF(spec_offtoblk) },
	{ .opve_op = &vnop_blockmap_desc, .opve_impl = VOPF(spec_blockmap) },
#endif
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = VOPF(umhfs_vnop_getxattr) },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = VOPF(umhfs_vnop_setxattr) },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = VOPF(umhfs_vnop_listxattr) },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = VOPF(umhfs_vnop_removexattr) },
	{ .opve_op = NULL, .opve_impl = NULL }
};
const struct vnodeopv_desc umhfs_specop_opv_desc = {
	.opv_desc_vector_p = &umhfs_specop_p, .opv_desc_ops = umhfs_specop_entries
};

const static struct vnodeopv_entry_desc umhfs_fifoop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = VOPF(vn_default_error) },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = VOPF(fifo_lookup) },
	{ .opve_op = &vnop_open_desc, .opve_impl = VOPF(fifo_open) },
	{ .opve_op = &vnop_close_desc, .opve_impl = VOPF(fifo_close) },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = VOPF(umhfs_vnop_getattr) },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = VOPF(umhfs_vnop_setattr) },
	{ .opve_op = &vnop_read_desc, .opve_impl = VOPF(fifo_read) },
	{ .opve_op = &vnop_write_desc, .opve_impl = VOPF(fifo_write) },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = VOPF(fifo_ioctl) },
	{ .opve_op = &vnop_select_desc, .opve_impl = VOPF(fifo_select) },
	{ .opve_op = &vnop_revoke_desc, .opve_impl = VOPF(fifo_revoke) },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = VOPF(fifo_fsync) },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = VOPF(umhfs_vnop_inactive) },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = VOPF(umhfs_vnop_reclaim) },
	{ .opve_op = &vnop_strategy_desc, .opve_impl = VOPF(fifo_strategy) },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = VOPF(fifo_pathconf) },
	{ .opve_op = &vnop_advlock_desc, .opve_impl = VOPF(fifo_advlock) },
	{ .opve_op = &vnop_bwrite_desc, .opve_impl = VOPF(fifo_bwrite) },
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = VOPF(umhfs_vnop_getxattr) },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = VOPF(umhfs_vnop_setxattr) },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = VOPF(umhfs_vnop_listxattr) },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = VOPF(umhfs_vnop_removexattr) },
	{ .opve_op = NULL, .opve_impl = NULL }
};
const struct vnodeopv_desc umhfs_fifoop_opv_desc = {
	.opv_desc_vector_p = &umhfs_fifoop_p, .opv_desc_ops = umhfs_fifoop_entries
};

/*
 * DAX: the DAX pager (xnu/machine/um/x86_64/um_dax.c) asks whether vp is a regular UMHostFS file whose read-only
 * and private mappings may come from the DAX window, and gets the node's host handle and EOF. The handle is the
 * node's current one (after a copy-up the backend reopens it on the upper inode); the pager maps it with hfs_dax_map.
 */
int
umhfs_dax_info(vnode_t vp, um_hfd_t *hfd, uint64_t *size)
{
	mount_t mp = vnode_mount(vp);
	struct umhfs_node *np;
	char vfc[MFSNAMELEN];

	/*
	 * The VFS type name, not f_fstypename: an export mounted with UMHOSTFS_ARGS_F_FSTYPE_APFS (dslocal)
	 * reports "apfs" there but is still a UMHostFS mount whose files may come from the DAX window.
	 */
	if (mp == NULL || !vnode_isreg(vp) || vnode_isswap(vp)) {
		return ENOTSUP;
	}
	vnode_vfsname(vp, vfc);
	if (strncmp(vfc, UMHOSTFS_NAME, MFSNAMELEN) != 0) {
		return ENOTSUP;
	}
	np = VTOUMN(vp);
	if (np == NULL) {
		return ENOTSUP;
	}
	*hfd = np->n_hfd;
	*size = (uint64_t)np->n_size;
	return 0;
}

/* file mappings that belong to Linux (umhostfs.h): the calls of um_fs.c. The caller has an iocount */
int
umhfs_fs_info(vnode_t vp, struct umhfs_fs_ref *r)
{
	struct umhfs_node *np;

	if (umhfs_dax_info(vp, &r->hfd, &r->size) != 0) {
		return ENOTSUP;
	}
	np = VTOUMN(vp);
	r->fs = &np->n_fs;
	r->fl = &np->n_fsfl;
	r->rw = np->n_rwlock;
	r->can = umhfs_dio && !umhfs_strat_phys && np->n_size > 0;
	r->ro = vnode_vfsisrdonly(vp) != 0;
	return 0;
}

void
umhfs_fs_began(vnode_t vp)
{
	umhfs_mutated(vp);
}

void
umhfs_fs_ended(vnode_t vp)
{
	umhfs_inval(vp);
}

int
umhfs_dax_size(vnode_t vp, uint64_t known, um_hfd_t *hfd, uint64_t *size, uint32_t *mutated)
{
	struct um_hfs_attr a;
	int error = umhfs_dax_info(vp, hfd, size);

	if (error) {
		return error;
	}
	*mutated = __atomic_load_n(&VTOUMN(vp)->n_mutated, __ATOMIC_SEQ_CST);
	if (*size > known) {
		error = umhfs_err(um_ops->hfs_getattr(*hfd, &a));
		if (!error) {
			*size = MIN(*size, a.size);
		}
	}
	return error;
}
