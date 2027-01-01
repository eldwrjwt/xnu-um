/*
 * UMHostFS: XNU VFS plugin exposing an xnu-um host export directory (struct um_hostops hfs_* ops).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMHOSTFS_H
#define UMHOSTFS_H

#include <sys/types.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/queue.h>
#include <kern/locks.h>

#include <um/hostops.h>

/* the host-ops table, set by the um machine layer at boot (xnu/ owns the definition) */
extern const struct um_hostops *um_ops;

#define UMHOSTFS_NAME        "hostfs"
#define UMHOSTFS_IOSIZE      (128 * 1024)      /* preferred I/O size reported to the VFS / cluster layer */
#define UMHOSTFS_HASHSIZE    4096u             /* node hash buckets per mount (power of two; 32 KiB): ~17k vnodes at
                                                  MEM=1G make chains of ~4 on the root mount, not ~16 */

/* Extension of the hostops contract; the host side already implements it. */
#ifndef UM_HFS_SET_RDEV
#define UM_HFS_SET_RDEV 256u
#endif

/* mount(2) data for "mount -t hostfs" (fixed size, same layout for 32/64-bit callers) */
#define UMHOSTFS_ARGS_VERSION 1u
struct umhostfs_args {
	uint32_t version;       /* UMHOSTFS_ARGS_VERSION */
	uint32_t export_id;     /* host export number (hfs_root argument) */
	uint32_t flags;         /* UMHOSTFS_ARGS_F_* */
	uint32_t reserved;
};

/*
 * UMHOSTFS_ARGS_F_FSTYPE_APFS: statfs reports f_fstypename "apfs" for this mount. For the Data-volume mount
 * at /System/Volumes/Data (tools/mount_hostfs): applekeystored (keystore-init) statfs()es that path and only
 * takes f_mntfromname as the Data volume's device when the type is "apfs"; otherwise it later strcmp()s a NULL
 * name against getmntinfo() and crashes. Only the reported name changes; the mount stays a hostfs mount.
 */
#define UMHOSTFS_ARGS_F_FSTYPE_APFS 0x1u
/*
 * UMHOSTFS_ARGS_F_DEVNAME: f_mntfromname is "/dev/hostfsN" instead of "hostfsN", the shape of a real APFS
 * volume's "/dev/disk3s5". For the dslocal mount (export 2 at /private/var/db/dslocal, tools/mount_hostfs, with
 * UMHOSTFS_ARGS_F_FSTYPE_APFS): opendirectoryd's SecureToken setup (PlistFile, _securetoken_helpers_initialize) does
 * IOBSDNameMatching(strrchr(f_mntfromname, '/') + 1) once statfs reports "apfs", so a from-name without a '/' hands
 * (char *)1 to strlen. With the '/' it gets "hostfsN", finds no such IOMedia and goes on without it. A separate bit,
 * so the Data mount (export 1, applekeystored) keeps its "hostfs1".
 */
#define UMHOSTFS_ARGS_F_DEVNAME 0x2u
/*
 * UMHOSTFS_ARGS_F_ROOTEXPORT: mount the export the root file system was mounted from (boot-arg
 * rd=hostfsN); export_id is ignored. EINVAL when / is not a hostfs export.
 */
#define UMHOSTFS_ARGS_F_ROOTEXPORT 0x4u

/*
 * Version 2: struct umhostfs_args followed by a NUL-terminated subdir, a relative path of directories
 * inside the export that becomes the mount's root ("" = the export root). Each component is looked up from the
 * export root; ".", ".." and anything that is not a directory (a symlink included) fail with EINVAL / ENOTDIR.
 * For the Preboot mount (tools/mount_hostfs): CarbonCore's FSNode universe init (FSNodeStorageGetAndLockCurrentUniverse)
 * statfs()es "/" and "/System/Volumes/Preboot/" and registers each as a volume, aborting with "FileIDTree: volume for
 * device id ... already exists" when both report the same f_fsid. On macOS Preboot is its own APFS volume; here the
 * same host directory, mounted a second time with its own fsid, gives the same answer.
 */
#define UMHOSTFS_ARGS_VERSION2 2u
#define UMHOSTFS_SUBDIR_MAX    256u
struct umhostfs_args2 {
	struct umhostfs_args hdr;      /* hdr.version = UMHOSTFS_ARGS_VERSION2 */
	char subdir[UMHOSTFS_SUBDIR_MAX];
};

/*
 * Version 3: version 2 followed by fsevparent, a NUL-terminated directory path inside the export (walked like subdir,
 * from the export root; "" = none). If set, the mount root's entry ".fseventsd" (lookup, create, remove, rename)
 * lives in that directory instead of the mount root. For the Data mount (tools/mount_hostfs): its root is the run
 * root, the same host directory as "/", and is sealed (docs/hostfs.md). So fseventsd cannot create
 * /System/Volumes/Data/.fseventsd (EROFS). It runs the Data volume without an event store, makes a new FSEvents UUID
 * every boot, and every CacheDelete/Spotlight client replays from event 0 at login. A writable /.fseventsd in the
 * root would be shared by "/" and Data. "/" keeps fseventsd's own read-only-root fallback, /private/var/db/fseventsd.
 * mount_hostfs passes "System/Volumes/Data": the writable directory that the Data mount covers in "/"'s namespace,
 * so the store is the Data volume's alone.
 */
#define UMHOSTFS_ARGS_VERSION3 3u
#define UMHFS_FSEVENTSD        ".fseventsd"
struct umhostfs_args3 {
	struct umhostfs_args hdr;      /* hdr.version = UMHOSTFS_ARGS_VERSION3 */
	char subdir[UMHOSTFS_SUBDIR_MAX];
	char fsevparent[UMHOSTFS_SUBDIR_MAX];
};

/*
 * an appended (optional) host op, or NULL when the host's table is too small to have it (include/um/hostops.h:
 * appended ops are read only after checking ops->size). hfs_setattr2 / hfs_write2 return the object's attributes
 * after the change, so the getattr that would follow is not needed.
 */
#ifdef UM_HOSTOPS_HFS_ATTR2
#define UMHFS_HOSTOP_SZ(f) (um_ops->size >= offsetof(struct um_hostops, f) + sizeof(um_ops->f) ? um_ops->f : NULL)
#endif

struct umhfs_node;
LIST_HEAD(umhfs_hashhead, umhfs_node);

/*
 * One per export: the node hash, um_lock and the mutation generations, shared by every mount of that export. The
 * root and its /System/Volumes/Preboot mount (export 0 rooted at a subdirectory) reach the same host files:
 * launchd and the first daemons map the dyld shared cache through the root mount (/System/Cryptexes/OS ->
 * System/Volumes/Preboot/..., before mount_hostfs mounts Preboot), everything later through the Preboot mount. A hash
 * per mount would give the cache file two vnodes, so two DAX pagers on one host extent, one without the code signature
 * (CODE SIGNING panic). So a lookup finds a live regular file's node whichever mount created it (umhfs_node_get): one
 * vnode per host file while any vnode for it is alive. Directories, symlinks and other types
 * keep a node per mount (".." and mount crossing stay per mount), and so does a regular file looked up for DELETE or
 * RENAME (unlink/rename refuse a vnode of another mount: EBUSY/EXDEV).
 * with a host that reports statfs tree_id, the tree is the host's tree id rather than the export, so
 * exports with interchangeable handles (same host root and options: run-macos.sh's export 0 and the Data
 * export 1) share one too, and a firmlinked file open through / and through /System/Volumes/Data is one vnode.
 * A node is only shared between mounts whose MNT_RDONLY/NOSUID/NODEV/NOEXEC agree (the VFS checks the
 * vnode's own mount). Cost: link(2)/clonefile(2) of a shared vnode into a directory of the other mount get
 * EXDEV (callers copy instead), and fstatfs/fsevents of it report the mount that created it.
 */
struct umhfs_tree {
	LIST_ENTRY(umhfs_tree) t_link;     /* umhfs_trees (umhostfs_vfsops.c), under umhfs_tree_mtx */
	uint64_t          t_key;            /* export id, or (1 << 32) | the host's statfs tree_id */
	uint32_t          t_refs;           /* mounts using it */
	lck_mtx_t        *t_lock;           /* every sharing mount's um_lock */
	struct umhfs_hashhead *t_hash;      /* every sharing mount's um_hash (UMHOSTFS_HASHSIZE buckets) */
	uint64_t          t_mutgen;         /* atomic: bumped by every host mutation through these mounts (umhfs_mut_next).
	                                       A cache fill whose host call started before a bump is not kept. */
	uint64_t          t_lostgen;        /* highest n_lastmut of a node reclaimed so far: a listing filled before it
	                                       may hold attributes that changed through a vnode that is gone now, and so
	                                       may a lookup reply for a new node (umhfs_node_get) */
};

/*
 * file IDs as the guest sees them. Like APFS and HFS+, the root directory of every hostfs mount is file ID 2
 * (kHFSRootFolderID) and its parent is 1 (kHFSRootParentID); CarbonCore's FileIDTree (CoreServices, when it builds
 * its volume table in-process) aborts on a volume whose root is not 2. The host inode of the root and host inode 2
 * swap places, so the mapping stays one to one. Inside UMHostFS (node hash, n_ino, um_root_ino) inodes stay host
 * inodes; only getattr, readdir, getattrlistbulk and VFS_VGET translate.
 */
#define UMHFS_ROOT_FILEID   2ull
#define UMHFS_ROOT_PARENTID 1ull

struct umhfs_mount {
	mount_t           um_mp;
	uint32_t          um_export;
	uint32_t          um_case_sensitive;
	vnode_t           um_rootvp;        /* held with a usecount while mounted */
	uint64_t          um_root_ino;
	uint64_t          um_vol_key;       /* FNV-1a 64 of the mount's subdir ("" = export root): volume UUID input */
	struct umhfs_tree *um_tree;       /* shared with the other mounts of this export */
	lck_mtx_t        *um_lock;          /* um_tree->t_lock: um_hash, n_flags, the listing caches and t_lostgen */
	struct umhfs_hashhead *um_hash;
	uint32_t          um_mount_time;    /* wall-clock seconds at mount (SPOTLIGHT_IOC_GET_MOUNT_TIME) */
	uint32_t          um_has_fsev;      /* args version 3: um_fsev_dir holds the root's ".fseventsd" */
	um_hfd_t          um_fsev_dir;      /* host handle of the fsevparent directory (closed at unmount) */
	/* listing cache (umhostfs_vnops.c, umhfs_rdc_*), under um_lock */
	uint32_t          um_rdc_bytes;     /* bytes of listing chunks cached on this mount */
	TAILQ_HEAD(, umhfs_node) um_rdcq;   /* directories with a listing cache, least recently used first */
};

/* the host directory that holds `name` for a lookup/create/remove/rename in dvp (args version 3, umhostfs.h) */
#define UMHFS_DIRH(um, dvp, name) \
	(((um)->um_has_fsev && vnode_isvroot(dvp) && strcmp((name), UMHFS_FSEVENTSD) == 0) ? \
	(um)->um_fsev_dir : VTOUMN(dvp)->n_hfd)

/* host inode -> guest file ID, and back (a swap of the root's host inode and 2) */
static inline uint64_t
umhfs_fileid_out(const struct umhfs_mount *um, uint64_t hino)
{
	return hino == um->um_root_ino ? UMHFS_ROOT_FILEID : hino == UMHFS_ROOT_FILEID ? um->um_root_ino : hino;
}

static inline uint64_t
umhfs_fileid_in(const struct umhfs_mount *um, uint64_t fid)
{
	return fid == UMHFS_ROOT_FILEID ? um->um_root_ino : fid == um->um_root_ino ? UMHFS_ROOT_FILEID : fid;
}

#define UMHFS_N_CREATING  0x01    /* vnode_create in progress */
#define UMHFS_N_WANT      0x02    /* someone sleeps on the node */

struct umhfs_node {
	LIST_ENTRY(umhfs_node) n_hash;
	struct umhfs_mount *n_um;
	vnode_t            n_vp;
	um_hfd_t           n_hfd;       /* host handle (closed on reclaim) */
	uint64_t           n_ino;
	uint32_t           n_flags;     /* UMHFS_N_*, under um_lock */
	uint32_t           n_deleted;   /* atomic, set once: last link removed, recycle on inactive */
	uint32_t           n_vtype;
	lck_mtx_t          n_lock;      /* n_attr, the caches and n_dio_*. Held for a few instructions, never over a host
	                                   call. Files that share nothing do not wait for each other here. Never together
	                                   with um_lock */
	lck_rw_t          *n_rwlock;    /* exclusive: size changes (write/truncate); shared: read */
	off_t              n_size;      /* authoritative EOF for regular files (UBC may be ahead of the host) */
	struct um_hfs_attr n_attr;      /* last attributes seen from the host */
	int64_t            n_atime_ns;  /* in-memory access time newer than the host's (0: none); see
	                                   umhfs_vnop_setattr: implicit atime updates never reach the host */
	uint32_t           n_zapped;    /* the DAX zap that n_mutated calls for has finished (umhfs_dax_settle) */
	thread_t           n_writer;    /* the thread in write(2) on this file: it zaps after its whole push */
	uint32_t           n_mutated;   /* the host file was changed through this node (umhfs_mutated: DAX zap) */
	/* caches, under n_lock. Every host mutation made through this VM invalidates them (umhfs_inval);
	   exports are per-VM overlay uppers over read-only shared lowers, so nothing else changes them. A TTL
	   (boot-arg hostfs_attr_ms) still bounds the attribute cache for hosts that edit a run root by hand. */
	uint32_t           n_cflags;    /* UMHFS_C_* */
	uint32_t           n_xnlen;     /* bytes of n_xnames (NUL-separated Darwin xattr names) */
	uint64_t           n_attr_at;   /* mach_absolute_time() of the n_attr fill that set UMHFS_C_ATTR */
	char              *n_xnames;    /* cached listxattr result when UMHFS_C_XATTR (NULL: no xattrs) */
	uint64_t           n_lastmut;   /* t_mutgen of the last host mutation through this node (umhfs_inval_node): written
	                                   under n_lock, the listing cache reads it without (umhfs_lastmut) */
	struct umhfs_rdc  *n_rdc;       /* under um_lock. Directories: cached hfs_readdirplus(x) chunks, or NULL */
	TAILQ_ENTRY(umhfs_node) n_rdcq; /* on um_rdcq while n_rdc != NULL */
	/* see umhostfs_vnops.c "Coherence with UBC pages"; under n_lock: the page range [n_dio_beg, n_dio_end) a
	   direct host write is writing right now (empty: none; writes hold n_rwlock exclusive, so one at a time).
	   VNOP_STRATEGY reads of that range wait on &n_dio_wait until it is over. */
	off_t              n_dio_beg, n_dio_end;
	uint32_t           n_dio_wait;
	uint32_t           n_wmaps;     /* atomic: +1 when a mapping that may write is made, and when the last of them goes (umhfs_dax_wmaps) */
	/* file mappings that belong to Linux (below). Only changed by atomic operations of um_fs.c */
	void * _Atomic     n_fs;
	_Atomic uint32_t   n_fsfl;      /* UMHFS_FS_* */
};

#define UMHFS_C_ATTR   0x1u         /* n_attr is current (within the TTL) */
#define UMHFS_C_XATTR  0x2u         /* n_xnames/n_xnlen list every xattr the host has for this node */
#define UMHFS_C_DIRTY  0x4u         /* changed on the host since the last host fsync (data, metadata or entries) */
#define UMHFS_C_UNSTABLE 0x8u       /* changed since the last host FULL/BARRIER sync (DATA syncs keep it) */
#define UMHFS_XNAMES_MAX 1024u      /* largest listxattr result kept per node */

/*
 * DAX boundary (the file window). The DAX pager (xnu/machine/um um_dax.c) sets umhfs_dax;
 * NULL means no DAX, and every hook below is then a no-op. UMHostFS calls:
 *   zap(vp, start, end)  remove every mapping of the vnode's DAX pages in [start, end) (end INT64_MAX: to EOF and
 *                        beyond) and drop those pages from its DAX object; the next fault maps the range again with
 *                        hfs_dax_map on the node's handle. Called (1) before a truncate that shrinks the file: the
 *                        host mapping beyond the new EOF would SIGBUS; (2) after the first host mutation through a
 *                        node (data, size, mode/owner/times, xattrs): on an overlay root that mutation copies the file
 *                        up to a new host inode, so pages mapped from the old one are stale. May sleep. (2) can
 *                        run from VNOP_STRATEGY (pageout of a MAP_SHARED writable mapping): zap must not wait on
 *                        the vnode's UBC object or its busy pages.
 *   reclaim(vp)          VNOP_RECLAIM, before the host handle is closed: tear down the vnode's DAX object.
 * read()/write() need nothing more: they go to the same host page cache the DAX pages are.
 */
struct umhfs_dax_hooks {
	void (*zap)(vnode_t vp, off_t start, off_t end);
	void (*reclaim)(vnode_t vp);
};
extern const struct umhfs_dax_hooks *umhfs_dax;
/* for the DAX pager: is vp a regular UMHostFS file, and its host handle and EOF (0, or ENOTSUP) */
int umhfs_dax_info(vnode_t vp, um_hfd_t *hfd, uint64_t *size);
/* for the DAX pager, before a view of vp is handed out: dirty UBC pages to the host (0, or an errno: no view) */
int umhfs_dax_push(vnode_t vp);
/* as umhfs_dax_info, but *size is not past the host file's end either (asked only when the file is longer than known bytes:
   a write(2) through UBC moves the EOF before its bytes are on the host). *mutated: read first; 0: a copy-up may still come */
int umhfs_dax_size(vnode_t vp, uint64_t known, um_hfd_t *hfd, uint64_t *size, uint32_t *mutated);
/* changes when a mapping that may write to vp is made or has gone. Read it after ubc_is_mapped_writable() */
uint32_t umhfs_dax_wmaps(vnode_t vp);

/*
 * File mappings that belong to Linux (xnu/machine/um um_fs.h): while a file is on, programs map the host file itself and the vnode's UBC
 * object has no page. um_fs.c sets umhfs_fs when one of its boot-args is given; NULL: every hook is a no-op.
 *   gate(vp, n_fs, strategy)  VNOP_PAGEIN and the read half of VNOP_STRATEGY, before the page is filled: turns the file off and waits until no
 *                             program and no kernel copy reaches the host file through a mapping. The pages are busy; takes no n_rwlock.
 *   unmapped(vp)              VNOP_MNOMAP.
 *   reclaim(vp)               VNOP_RECLAIM, before the host handle is closed.
 *   moved(vp)                 the first change through the node (copy-up), after the DAX zap; n_rwlock may be held. Waits for nothing
 *                             long: what may wait for memory is left to a thread, or to after().
 *   shrink(vp, look)          before the file gets shorter. look: n_rwlock held exclusive, only says whether Linux would throw away changed
 *                             pages of a private mapping now (not 0). Otherwise no lock held: takes these pages back; not 0: not all yet.
 *   after(vp)                 the end of a write(2) or of a change of size, no lock held: what moved() left comes back now.
 *   copy_at_open              not 0: an open for writing opens the host file for writing at once, which copies an overlay file up there
 *                             and not later in a page-out of a mapped write; after() follows.
 * read() and write() go straight to the host file while the object has no pages; they need nothing.
 */
struct umhfs_fs_hooks {
	void (*gate)(vnode_t vp, void *fs, int strategy);
	void (*unmapped)(vnode_t vp);
	void (*reclaim)(vnode_t vp);
	void (*moved)(vnode_t vp);
	int (*shrink)(vnode_t vp, int look);
	void (*after)(vnode_t vp);
	uint32_t copy_at_open;
};
#define UMHFS_FS_ON     0x1u        /* mapped, or may be, by programs directly: the host changes the file's times on its own */
#define UMHFS_FS_NEVER  0x2u        /* has or gets a signature, or is executed */
#define UMHFS_FS_HOLD   0x4u        /* stays off until nobody maps it */
#define UMHFS_FS_MOVED  0x8u        /* moved() came */
extern const struct umhfs_fs_hooks *umhfs_fs;
struct umhfs_fs_ref {
	void * _Atomic   *fs;
	_Atomic uint32_t *fl;
	lck_rw_t         *rw;           /* n_rwlock */
	um_hfd_t          hfd;
	uint64_t          size;
	uint32_t          can;          /* not empty, read and written without pages in its object */
	uint32_t          ro;           /* on a read-only mount */
};
int  umhfs_fs_info(vnode_t vp, struct umhfs_fs_ref *r);     /* 0, or ENOTSUP: no regular UMHostFS file */
void umhfs_fs_began(vnode_t vp);    /* the host opened the file for writing: as after the first write (copy-up, DAX zap) */
void umhfs_fs_ended(vnode_t vp);    /* no program can write to it any more: attributes from the host again, dirty for fsync */

/*
 * A host mutation happened: the new generation. A mutator calls this after its host call, and before it purges names.
 * Sequentially consistent, as the read in umhfs_cache_gen: who reads the new value makes its host call after the
 * change.
 */
static inline uint64_t
umhfs_mut_next(struct umhfs_tree *t)
{
	return __atomic_add_fetch(&t->t_mutgen, 1, __ATOMIC_SEQ_CST);
}

static inline uint64_t
umhfs_lastmut(const struct umhfs_node *np)
{
	return __atomic_load_n(&np->n_lastmut, __ATOMIC_ACQUIRE);
}

#define VTOUMN(vp) ((struct umhfs_node *)vnode_fsnode(vp))
#define VFSTOUM(mp) ((struct umhfs_mount *)vfs_fsprivate(mp))

/* umhostfs_vfsops.c */
extern lck_grp_t *umhfs_lck_grp, *umhfs_node_grp;
/* umhfs_node_get flags (the old isroot argument: callers passing 0 / 1 keep their meaning) */
#define UMHFS_NG_ROOT    0x1     /* the mount's root vnode */
#define UMHFS_NG_CREATE  0x2     /* called by a create vnop: counts a skipped name-cache enter as "create" */
int  umhfs_node_get(struct umhfs_mount *um, um_hfd_t h, const struct um_hfs_attr *a, uint64_t gen, vnode_t dvp,
    struct componentname *cnp, int ngflags, vnode_t *vpp);
/*
 * Guarded name-cache enter (umhostfs_vnops.c): for a host reply whose call began at gen; call WITHOUT um_lock.
 * kind is the UMHFS_NC_* counter a skip is charged to (debug.umhfs_nc).
 */
#define UMHFS_NC_POS     1       /* positive, from a lookup */
#define UMHFS_NC_NEG     2       /* negative, from a lookup */
#define UMHFS_NC_CREATE  3       /* positive, from a create vnop */
void umhfs_cache_enter_gen(struct umhfs_mount *um, vnode_t dvp, vnode_t vp, struct componentname *cnp,
    uint64_t gen, int kind);
/* kernel (bsd/sys/vnode_internal.h; xnu/patches/um/vfs-cache-enter-if-gen.patch for the first) */
int  cache_enter_if_gen(vnode_t dvp, vnode_t vp, struct componentname *cnp, const uint64_t *genp, uint64_t gen);
void name_cache_lock(void);
void name_cache_unlock(void);
/* node caches (umhostfs_vnops.c) */
uint64_t umhfs_cache_gen(struct umhfs_mount *um);          /* take before a host call whose reply fills a cache */
void umhfs_attr_store_locked(struct umhfs_node *np, const struct um_hfs_attr *a, uint64_t gen);   /* n_lock held */
void umhfs_cache_init(void);                               /* after the boot-args are parsed, once */
void umhfs_node_cache_free(struct umhfs_node *np);         /* reclaim */
int  umhfs_host_fsync(struct umhfs_node *np, uint32_t how);  /* host sync of a dirty node; how:
                                                              UM_HFS_FSYNC_DATA / FULL / BARRIER */
#ifndef UM_HFS_FSYNC_DATA
#define UM_HFS_FSYNC_DATA    0u   /* a hostops.h without fsync levels: every level is a host fsync */
#define UM_HFS_FSYNC_FULL    1u
#define UM_HFS_FSYNC_BARRIER 2u
#endif
void umhfs_node_unhash(struct umhfs_node *np);
vnode_t umhfs_node_find(struct umhfs_mount *um, uint64_t ino);   /* iocount, or NULLVP */
enum vtype umhfs_mode_vtype(uint32_t mode);

/* umhostfs_vnops.c */
extern int umhfs_trace;          /* boot-arg hostfs_trace=1: log data-path / setattr call sites (debug) */
extern int umhfs_dio;            /* boot-arg hostfs_dio [1]: read(2)/write(2) bypass UBC (umhostfs_vnops.c) */
extern int umhfs_ra;             /* boot-arg hostfs_ra [0]: 1 keeps guest read-ahead and fault clustering */
extern int umhfs_attr_ms;        /* boot-arg hostfs_attr_ms [1000]: attribute cache TTL; 0 turns the cache off */
extern int umhfs_xattr_cache;    /* boot-arg hostfs_xattr_cache [1]: cache each node's xattr name list */
extern int umhfs_bulk;           /* boot-arg hostfs_bulk [1]: native getattrlistbulk from hfs_readdirplus */
extern int umhfs_rdc_kb;          /* boot-arg hostfs_rdc_kb [1024]: listing cache per mount, KiB (0: off) */
struct umhfs_rdc;
struct umhfs_rdc *umhfs_rdc_lost(struct umhfs_node *np); /* reclaim, under um_lock: np's mutations may be forgotten;
                                                             returns np's listing cache for umhfs_rdc_free */
void umhfs_rdc_free(struct umhfs_rdc *rc);               /* not under um_lock; NULL is a no-op */
extern int umhfs_bulk_log;       /* boot-arg hostfs_bulk_log [0]: log masks getattrlistbulk leaves to the VFS emulation */
extern int umhfs_fsync_all;      /* boot-arg hostfs_fsync_all [0]: 1 sends every MNT_WAIT fsync to the host */
#ifdef XNU_KERNEL_PRIVATE
extern int speculative_reads_disabled;   /* bsd/vfs/vfs_cluster.c (kern.speculative_reads_disabled) */
#endif
extern int(**umhfs_vnodeop_p)(void *);
extern int(**umhfs_specop_p)(void *);
extern int(**umhfs_fifoop_p)(void *);
extern const struct vnodeopv_desc umhfs_vnodeop_opv_desc;
extern const struct vnodeopv_desc umhfs_specop_opv_desc;
extern const struct vnodeopv_desc umhfs_fifoop_opv_desc;
extern struct vfsops umhfs_vfsops;

static inline int
umhfs_err(int64_t r)
{
	return r < 0 ? (int)-r : 0;
}

/* entry points (umhostfs_vfsops.c) */
__BEGIN_DECLS
/* register the filesystem (vfs_fsadd) and, if booting with rd=hostfs[N], the root device nub.
   Idempotent. Call after vfsinit() and before bsd_init() mounts root. */
int  umhostfs_boot_init(void);
/* unregister (kext unload); fails with EBUSY while mounted */
int  umhostfs_fini(void);
/* umhostfs_vnops.c: free the cached dio bounce buffers; umhostfs_fini calls it after vfs_fsremove */
void umhfs_dio_cache_drain(void);
/* same as umhostfs_boot_init(), for a bsd pseudo-device "init" entry */
int  umhostfs_pseudo_init(int count);
/* boot-arg check: returns 1 and the export id if rd= / rootdev= is "hostfs" or "hostfs<N>" */
int  umhostfs_root_requested(uint32_t *export_id);
/* umhostfs_rootdev.cpp: publish IOService "BSD Name"=hostfs so IOFindBSDRoot() finds a root device */
int  umhostfs_publish_root_nub(int bmajor, int bminor);   /* umhostfs_rootdev.cpp */
int  umhostfs_publish_root_media(void);                    /* 0: nub follows from a thread; -1: fall back */
void umhostfs_root_fallback(void);                        /* dummy bdevsw slot as the root device */
__END_DECLS

#endif /* UMHOSTFS_H */
