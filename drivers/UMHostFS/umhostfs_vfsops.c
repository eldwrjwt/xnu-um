/*
 * UMHostFS: VFS operations, node hash, registration, root-device glue.
 *
 * Structure follows the in-tree XNU miscfs filesystems (bsd/miscfs/devfs, nullfs, mockfs);
 * no code is copied from them.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd   (xnu/build/um-cc.py: compile with the flags of XNU's own bsd objects)
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/ubc.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/kauth.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

#include "umhostfs.h"

lck_grp_t *umhfs_lck_grp, *umhfs_node_grp;  /* of um_lock and the rest; of every n_lock */
static lck_mtx_t *umhfs_tree_mtx;      /* umhfs_trees */
static LIST_HEAD(, umhfs_tree) umhfs_trees = LIST_HEAD_INITIALIZER(umhfs_trees);

/* the tree with key (umhfs_tree_key), with a new reference (created on first use); NULL: out of memory */
static struct umhfs_tree *
umhfs_tree_get(uint64_t key)
{
	struct umhfs_tree *t, *nt;
	lck_mtx_lock(umhfs_tree_mtx);
	LIST_FOREACH(t, &umhfs_trees, t_link) {
		if (t->t_key == key) {
			t->t_refs++;
			break;
		}
	}
	lck_mtx_unlock(umhfs_tree_mtx);
	if (t != NULL) {
		return t;
	}
	nt = kalloc_type(struct umhfs_tree, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	nt->t_hash = kalloc_type(struct umhfs_hashhead, UMHOSTFS_HASHSIZE, Z_WAITOK | Z_ZERO);  /* > 16 KiB: no Z_NOFAIL */
	if (nt->t_hash == NULL) {
		kfree_type(struct umhfs_tree, nt);
		return NULL;
	}
	nt->t_key = key;
	nt->t_refs = 1;
	nt->t_lock = lck_mtx_alloc_init(umhfs_lck_grp, LCK_ATTR_NULL);
	lck_mtx_lock(umhfs_tree_mtx);
	LIST_FOREACH(t, &umhfs_trees, t_link) {
		if (t->t_key == key) {
			t->t_refs++;
			break;
		}
	}
	if (t == NULL) {
		LIST_INSERT_HEAD(&umhfs_trees, nt, t_link);
		t = nt;
		nt = NULL;
	}
	lck_mtx_unlock(umhfs_tree_mtx);
	if (nt != NULL) {               /* lost a race with another mount of the same export */
		kfree_type(struct umhfs_hashhead, UMHOSTFS_HASHSIZE, nt->t_hash);
		lck_mtx_free(nt->t_lock, umhfs_lck_grp);
		kfree_type(struct umhfs_tree, nt);
	}
	return t;
}

/* drop a mount's reference; the last one frees the tree (its hash is empty by then: the mount's vnodes are gone) */
static void
umhfs_tree_put(struct umhfs_tree *t)
{
	lck_mtx_lock(umhfs_tree_mtx);
	if (--t->t_refs != 0) {
		t = NULL;
	} else {
		LIST_REMOVE(t, t_link);
	}
	lck_mtx_unlock(umhfs_tree_mtx);
	if (t != NULL) {
		kfree_type(struct umhfs_hashhead, UMHOSTFS_HASHSIZE, t->t_hash);
		lck_mtx_free(t->t_lock, umhfs_lck_grp);
		kfree_type(struct umhfs_tree, t);
	}
}

/*
 * The tree of a new mount of export ex: the export, or with a host that reports one, the host's tree id,
 * which several exports may share.
 */
static uint64_t
umhfs_tree_key(uint32_t ex, const struct um_hfs_statfs *st)
{
#ifdef UM_HOSTOPS_HFS_TREE_ID
	if (st->tree_id != 0) {
		return (1ull << 32) | st->tree_id;
	}
#endif
	(void)st;
	return ex;
}

#define UMHFS_SHARE_MNTFLAGS ((uint64_t)(MNT_RDONLY | MNT_NOSUID | MNT_NODEV | MNT_NOEXEC))

/*
 * A node of another mount of the tree that a lookup through um may return (struct umhfs_tree): a regular file,
 * unless the caller is about to unlink or rename it, of a mount with the same access flags as um's.
 */
static int
umhfs_node_shared(const struct umhfs_node *np, const struct umhfs_mount *um, const struct componentname *cnp)
{
	return np->n_vtype == VREG && (cnp == NULL || (cnp->cn_nameiop != DELETE && cnp->cn_nameiop != RENAME)) &&
	    ((vfs_flags(np->n_um->um_mp) ^ vfs_flags(um->um_mp)) & UMHFS_SHARE_MNTFLAGS) == 0;
}
static vfstable_t umhfs_vfstable;
static int umhfs_bmajor = -1;
static int umhfs_root_published;   /* umhostfs_boot_init: root nub (IOMedia or dummy slot) published */

/* ------------------------------------------------------------------ boot args */

int
umhostfs_root_requested(uint32_t *export_id)
{
	char rd[64];
	if (!PE_parse_boot_argn("rd", rd, sizeof(rd)) && !PE_parse_boot_argn("rootdev", rd, sizeof(rd))) {
		return 0;
	}
	if (strncmp(rd, UMHOSTFS_NAME, sizeof(UMHOSTFS_NAME) - 1) != 0) {
		return 0;
	}
	if (export_id) {
		const char *p = rd + sizeof(UMHOSTFS_NAME) - 1;
		uint32_t id = 0;
		while (*p >= '0' && *p <= '9') {
			id = id * 10 + (uint32_t)(*p++ - '0');
		}
		*export_id = id;
	}
	return 1;
}

/* ------------------------------------------------------------------ node hash */

enum vtype
umhfs_mode_vtype(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG: return VREG;
	case S_IFDIR: return VDIR;
	case S_IFLNK: return VLNK;
	case S_IFCHR: return VCHR;
	case S_IFBLK: return VBLK;
	case S_IFIFO: return VFIFO;
	case S_IFSOCK: return VSOCK;
	default: return VNON;
	}
}

/*
 * Return a vnode (with an iocount) for host handle h. Consumes h: if a vnode for this inode already
 * exists, h is closed and the existing vnode returned.
 * a and gen are of the host call that gave h. A new node takes its size from a, so a must not be older than the last
 * change made through a node of this file that is gone. If any node changed after gen was reclaimed (t_lostgen), the
 * host is asked once more. Once is enough: the new node is in the hash by then, every other lookup of the file waits
 * for it. The name-cache enter keeps gen: the name was not looked up again.
 */
int
umhfs_node_get(struct umhfs_mount *um, um_hfd_t h, const struct um_hfs_attr *a, uint64_t gen, vnode_t dvp,
    struct componentname *cnp, int ngflags, vnode_t *vpp)
{
	const int nckind = (ngflags & UMHFS_NG_CREATE) ? UMHFS_NC_CREATE : UMHFS_NC_POS;
	struct umhfs_hashhead *bucket = &um->um_hash[a->ino & (UMHOSTFS_HASHSIZE - 1)];
	struct umhfs_node *np, *shared;
	struct vnode_fsparam vfsp;
	vnode_t vp;
	uint32_t vid;
	int error, old;

	*vpp = NULLVP;
again:
	lck_mtx_lock(um->um_lock);
	shared = NULL;
	LIST_FOREACH(np, bucket, n_hash) {
		if (np->n_ino == a->ino) {
			if (np->n_um == um) {
				break;
			}
			if (shared == NULL && umhfs_node_shared(np, um, cnp)) {
				shared = np;
			}
		}
	}
	if (np == NULL) {
		np = shared;
	}
	if (np) {
		if (np->n_flags & UMHFS_N_CREATING) {
			np->n_flags |= UMHFS_N_WANT;
			(void)msleep(np, um->um_lock, PINOD | PDROP, "umhfsnew", NULL);
			goto again;
		}
		vp = np->n_vp;
		vid = vnode_vid(vp);
		lck_mtx_unlock(um->um_lock);
		if (vnode_getwithvid(vp, vid) != 0) {
			/* being reclaimed: reclaim removes it from the hash, retry shortly */
			struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000 * 1000 };
			lck_mtx_lock(um->um_lock);
			(void)msleep(&um->um_hash, um->um_lock, PINOD | PDROP, "umhfsrcl", &ts);
			goto again;
		}
		(void)um_ops->hfs_close(h);
		lck_mtx_lock(&np->n_lock);
		umhfs_attr_store_locked(np, a, gen);     /* the lookup reply is the newest view of the node */
		lck_mtx_unlock(&np->n_lock);
		if (cnp && dvp && (cnp->cn_flags & MAKEENTRY)) {
			umhfs_cache_enter_gen(um, dvp, vp, cnp, gen, nckind);   /* skipped if a mutation raced the reply */
		}
		*vpp = vp;
		return 0;
	}

	np = kalloc_type(struct umhfs_node, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	np->n_um = um;
	np->n_hfd = h;
	np->n_ino = a->ino;
	lck_mtx_init(&np->n_lock, umhfs_node_grp, LCK_ATTR_NULL);
	umhfs_attr_store_locked(np, a, gen);     /* nobody else has the node yet: n_lock is not needed */
	np->n_size = (off_t)a->size;
	np->n_vtype = (uint32_t)umhfs_mode_vtype(a->mode);
	np->n_flags = UMHFS_N_CREATING;
	np->n_rwlock = lck_rw_alloc_init(umhfs_lck_grp, LCK_ATTR_NULL);
	LIST_INSERT_HEAD(bucket, np, n_hash);
	old = um->um_tree->t_lostgen > gen;
	lck_mtx_unlock(um->um_lock);

	if (old) {
		struct um_hfs_attr now;
		uint64_t agen = umhfs_cache_gen(um);

		error = umhfs_err(um_ops->hfs_getattr(h, &now));
		if (error) {
			goto fail;
		}
		lck_mtx_lock(&np->n_lock);
		umhfs_attr_store_locked(np, &now, agen);
		lck_mtx_unlock(&np->n_lock);
		np->n_size = (off_t)now.size;
	}
	bzero(&vfsp, sizeof(vfsp));
	vfsp.vnfs_mp = um->um_mp;
	vfsp.vnfs_vtype = (enum vtype)np->n_vtype;
	vfsp.vnfs_str = UMHOSTFS_NAME;
	vfsp.vnfs_dvp = dvp;
	vfsp.vnfs_fsnode = np;
	vfsp.vnfs_markroot = (ngflags & UMHFS_NG_ROOT) != 0;
	vfsp.vnfs_marksystem = 0;
	vfsp.vnfs_filesize = np->n_size;
	vfsp.vnfs_cnp = cnp;
	/* no name-cache entry from vnode_create (cache_enter_create is unguarded): the guarded enter follows below; the
	   vnode stays VNCACHEABLE and still gets v_name / v_parent from vnfs_cnp / vnfs_dvp */
	vfsp.vnfs_flags = VNFS_NOCACHE;
	switch (vfsp.vnfs_vtype) {
	case VCHR:
	case VBLK:
		vfsp.vnfs_vops = umhfs_specop_p;
		vfsp.vnfs_rdev = (dev_t)a->rdev;
		break;
	case VFIFO:
		vfsp.vnfs_vops = umhfs_fifoop_p;
		break;
	case VNON:
		error = EIO;
		goto fail;
	default:
		vfsp.vnfs_vops = umhfs_vnodeop_p;
		break;
	}
	error = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &vfsp, &vp);
	if (error) {
		goto fail;
	}
	vnode_addfsref(vp);
	lck_mtx_lock(um->um_lock);
	np->n_vp = vp;
	if (np->n_flags & UMHFS_N_WANT) {
		wakeup(np);
	}
	np->n_flags &= ~(UMHFS_N_CREATING | UMHFS_N_WANT);
	lck_mtx_unlock(um->um_lock);
	if (cnp && dvp && (cnp->cn_flags & MAKEENTRY)) {
		umhfs_cache_enter_gen(um, dvp, vp, cnp, gen, nckind);   /* skipped if a mutation raced the reply */
	}
	*vpp = vp;
	return 0;
fail:
	lck_mtx_lock(um->um_lock);
	LIST_REMOVE(np, n_hash);
	if (np->n_flags & UMHFS_N_WANT) {
		wakeup(np);
	}
	lck_mtx_unlock(um->um_lock);
	(void)um_ops->hfs_close(h);
	lck_rw_free(np->n_rwlock, umhfs_lck_grp);
	lck_mtx_destroy(&np->n_lock, umhfs_node_grp);
	kfree_type(struct umhfs_node, np);
	return error;
}

/* the vnode of a hashed node for ino, with an iocount, or NULLVP (none, or being created/reclaimed) */
vnode_t
umhfs_node_find(struct umhfs_mount *um, uint64_t ino)
{
	struct umhfs_node *np;
	vnode_t vp = NULLVP;
	uint32_t vid = 0;
	lck_mtx_lock(um->um_lock);
	LIST_FOREACH(np, &um->um_hash[ino & (UMHOSTFS_HASHSIZE - 1)], n_hash) {
		if (np->n_ino == ino && (np->n_um == um || (vp == NULLVP && umhfs_node_shared(np, um, NULL)))) {
			if (!(np->n_flags & UMHFS_N_CREATING) && np->n_vp != NULLVP) {
				vp = np->n_vp;
				vid = vnode_vid(vp);
			}
			if (np->n_um == um) {
				break;
			}
		}
	}
	lck_mtx_unlock(um->um_lock);
	if (vp != NULLVP && vnode_getwithvid(vp, vid) != 0) {
		vp = NULLVP;
	}
	return vp;
}

/* called from reclaim */
void
umhfs_node_unhash(struct umhfs_node *np)
{
	struct umhfs_mount *um = np->n_um;
	struct umhfs_rdc *rc;
	lck_mtx_lock(um->um_lock);
	LIST_REMOVE(np, n_hash);
	rc = umhfs_rdc_lost(np);
	wakeup(&um->um_hash);
	lck_mtx_unlock(um->um_lock);
	umhfs_rdc_free(rc);
}

/* ------------------------------------------------------------------ vfsops */

static int
umhfs_start(__unused mount_t mp, __unused int flags, __unused vfs_context_t ctx)
{
	return 0;
}

/* volume UUID input of a mount (umhfs_vol_uuid): FNV-1a 64 of its subdir, "" (or none) for the export root */
static uint64_t
umhfs_vol_key(const char *subdir)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (const char *p = subdir != NULL ? subdir : ""; *p != '\0'; p++) {
		h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
	}
	return h;
}

/*
 * Walk subdir (args version 2) down from the export root *h, one hfs_lookup per component. *h is replaced by the
 * subdir's handle; on error it is closed. Directories only: ".", ".." and non-directories (symlinks too: hfs_lookup
 * does not follow them) are refused, so the mount root stays inside the export.
 */
static int
umhfs_open_subdir(um_hfd_t *h, const char *subdir)
{
	char comp[NAME_MAX + 1];
	const char *p = subdir;
	um_hfd_t cur = *h, next;
	struct um_hfs_attr a;
	int error = 0;

	while (*p != '\0') {
		size_t n = 0;
		while (*p == '/') {
			p++;
		}
		while (p[n] != '\0' && p[n] != '/') {
			n++;
		}
		if (n == 0) {
			break;
		}
		if (n > NAME_MAX || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) {
			error = EINVAL;
			break;
		}
		memcpy(comp, p, n);
		comp[n] = '\0';
		p += n;
		error = umhfs_err(um_ops->hfs_lookup(cur, comp, 0, &next, &a));
		if (error) {
			break;
		}
		(void)um_ops->hfs_close(cur);
		cur = next;
		if ((a.mode & S_IFMT) != S_IFDIR) {
			error = ENOTDIR;
			break;
		}
	}
	if (error) {
		(void)um_ops->hfs_close(cur);
		return error;
	}
	*h = cur;
	return 0;
}

static int
umhfs_mount(mount_t mp, __unused vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	struct umhfs_mount *um;
	struct umhostfs_args args;
	struct um_hfs_attr attr;
	struct um_hfs_statfs st;
	struct vfsstatfs *sfs;
	um_hfd_t root;
	vnode_t rvp;
	char *subdir = NULL, *fsevparent = NULL;
	um_hfd_t fsevdir = -1;
	int error, is_root = (vfs_flags(mp) & MNT_ROOTFS) != 0;

	if (vfs_isupdate(mp)) {
		/* rw <-> ro: the host side is stateless per handle; just follow the VFS flags */
		return 0;
	}
	if (um_ops == NULL || um_ops->hfs_root == NULL) {
		return ENODEV;
	}
	bzero(&args, sizeof(args));
	if (is_root && data == USER_ADDR_NULL) {
		/* vfs_mountroot() tries every root-capable fs: only claim root when asked to */
		if (!umhostfs_root_requested(&args.export_id)) {
			return EINVAL;
		}
		{
			int ro = 0;
			if (!PE_parse_boot_argn("hostfs_ro", &ro, sizeof(ro)) || ro == 0) {
				/* a host directory has no separate Data volume: root is writable unless asked */
				vfs_clearflags(mp, MNT_RDONLY);
			}
		}
	} else if (data != USER_ADDR_NULL) {
		error = copyin(data, &args, sizeof(args));
		if (error) {
			return error;
		}
		if (args.version == UMHOSTFS_ARGS_VERSION2 || args.version == UMHOSTFS_ARGS_VERSION3) {
			subdir = kalloc_data(UMHOSTFS_SUBDIR_MAX, Z_WAITOK | Z_ZERO | Z_NOFAIL);
			error = copyin(data + offsetof(struct umhostfs_args2, subdir), subdir, UMHOSTFS_SUBDIR_MAX);
			if (error == 0 && strnlen(subdir, UMHOSTFS_SUBDIR_MAX) == UMHOSTFS_SUBDIR_MAX) {
				error = ENAMETOOLONG;
			}
			if (error == 0 && args.version == UMHOSTFS_ARGS_VERSION3) {
				fsevparent = kalloc_data(UMHOSTFS_SUBDIR_MAX, Z_WAITOK | Z_ZERO | Z_NOFAIL);
				error = copyin(data + offsetof(struct umhostfs_args3, fsevparent), fsevparent, UMHOSTFS_SUBDIR_MAX);
				if (error == 0 && strnlen(fsevparent, UMHOSTFS_SUBDIR_MAX) == UMHOSTFS_SUBDIR_MAX) {
					error = ENAMETOOLONG;
				}
			}
			if (error) {
				goto out_subdir;
			}
		} else if (args.version != UMHOSTFS_ARGS_VERSION) {
			return EINVAL;
		}
		if ((args.flags & UMHOSTFS_ARGS_F_ROOTEXPORT) && !umhostfs_root_requested(&args.export_id)) {
			error = EINVAL;
			goto out_subdir;
		}
	}

	error = umhfs_err(um_ops->hfs_root(args.export_id, &root));
	if (error) {
		printf("hostfs: export %u: hfs_root failed: %d\n", args.export_id, error);
		goto out_subdir;
	}
	if (subdir != NULL && (error = umhfs_open_subdir(&root, subdir)) != 0) {
		printf("hostfs: export %u: subdir %s: %d\n", args.export_id, subdir, error);
		goto out_subdir;
	}
	if ((error = umhfs_err(um_ops->hfs_getattr(root, &attr))) != 0 ||
	    (error = umhfs_err(um_ops->hfs_statfs(root, &st))) != 0) {
		(void)um_ops->hfs_close(root);
		goto out_subdir;
	}
	if (fsevparent != NULL && fsevparent[0] != '\0') {
		/* not fatal: without it the mount behaves as before (fseventsd gets EROFS on a sealed root) */
		int e2 = umhfs_err(um_ops->hfs_root(args.export_id, &fsevdir));
		if (e2 == 0 && (e2 = umhfs_open_subdir(&fsevdir, fsevparent)) != 0) {
			fsevdir = -1;          /* umhfs_open_subdir closed it */
		}
		if (e2 != 0) {
			fsevdir = -1;
			printf("hostfs: export %u: fsevparent %s: %d (ignored)\n", args.export_id, fsevparent, e2);
		}
	}

	um = kalloc_type(struct umhfs_mount, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	um->um_mp = mp;
	um->um_export = args.export_id;
	um->um_case_sensitive = st.case_sensitive;
	um->um_root_ino = attr.ino;
	um->um_vol_key = umhfs_vol_key(subdir);
	{
		struct timeval tv;
		microtime(&tv);
		um->um_mount_time = (uint32_t)tv.tv_sec;
	}
	um->um_fsev_dir = fsevdir;
	um->um_has_fsev = fsevdir >= 0;
	fsevdir = -1;                          /* owned by um now */
	TAILQ_INIT(&um->um_rdcq);
	um->um_tree = umhfs_tree_get(umhfs_tree_key(args.export_id, &st));
	if (um->um_tree == NULL) {
		error = ENOMEM;
		(void)um_ops->hfs_close(root);
		if (um->um_has_fsev) {
			(void)um_ops->hfs_close(um->um_fsev_dir);
		}
		kfree_type(struct umhfs_mount, um);
		goto out_subdir;
	}
	um->um_lock = um->um_tree->t_lock;
	um->um_hash = um->um_tree->t_hash;

	vfs_setfsprivate(mp, um);
	vfs_getnewfsid(mp);
	vfs_setlocklocal(mp);          /* advisory locks (fcntl/flock/OFD) handled by the VFS lockf layer */
	sfs = vfs_statfs(mp);
	if (args.flags & UMHOSTFS_ARGS_F_DEVNAME) {
		snprintf(sfs->f_mntfromname, sizeof(sfs->f_mntfromname), "/dev/%s%u", UMHOSTFS_NAME, args.export_id);
	} else if (args.export_id) {
		snprintf(sfs->f_mntfromname, sizeof(sfs->f_mntfromname), "%s%u", UMHOSTFS_NAME, args.export_id);
	} else {
		strlcpy(sfs->f_mntfromname, UMHOSTFS_NAME, sizeof(sfs->f_mntfromname));
	}
	if (subdir != NULL && subdir[0] != '\0') {
		/* "hostfs:/System/Volumes/Preboot": a from-name distinct from the export's root mount */
		strlcat(sfs->f_mntfromname, ":/", sizeof(sfs->f_mntfromname));
		strlcat(sfs->f_mntfromname, subdir, sizeof(sfs->f_mntfromname));
	}
	if (args.flags & UMHOSTFS_ARGS_F_FSTYPE_APFS) {
		strlcpy(sfs->f_fstypename, "apfs", sizeof(sfs->f_fstypename));
	}

	error = umhfs_node_get(um, root, &attr, umhfs_cache_gen(um), NULLVP, NULL, 1, &rvp);
	if (error) {
		if (um->um_has_fsev) {
			(void)um_ops->hfs_close(um->um_fsev_dir);
		}
		vfs_setfsprivate(mp, NULL);
		umhfs_tree_put(um->um_tree);
		kfree_type(struct umhfs_mount, um);
		goto out_subdir;
	}
	um->um_rootvp = rvp;
	vnode_ref(rvp);
	vnode_put(rvp);
	{
		int named = (args.flags & UMHOSTFS_ARGS_F_DEVNAME) || (subdir != NULL && subdir[0] != '\0');
		printf("hostfs: mounted export %u (%s, %s)%s%s%s%s%s%s%s\n", args.export_id,
		    st.case_sensitive ? "case-sensitive" : "case-insensitive",
		    vfs_isrdonly(mp) ? "ro" : "rw", is_root ? " as root" : "",
		    (args.flags & UMHOSTFS_ARGS_F_FSTYPE_APFS) ? ", f_fstypename apfs" : "",
		    named ? ", f_mntfromname " : "", named ? sfs->f_mntfromname : "",
		    um->um_has_fsev ? ", .fseventsd in " : "", um->um_has_fsev ? fsevparent : "",
		    um->um_tree->t_refs > 1 ? (um->um_tree->t_key >> 32 ?
		    ", regular-file vnodes shared with the host tree's other mounts" :
		    ", regular-file vnodes shared with the export's other mounts") : "");
	}
	(void)ctx;
	error = 0;
out_subdir:
	if (fsevdir >= 0) {
		(void)um_ops->hfs_close(fsevdir);
	}
	if (fsevparent != NULL) {
		kfree_data(fsevparent, UMHOSTFS_SUBDIR_MAX);
	}
	if (subdir != NULL) {
		kfree_data(subdir, UMHOSTFS_SUBDIR_MAX);
	}
	return error;
}

static int
umhfs_unmount(mount_t mp, int mntflags, __unused vfs_context_t ctx)
{
	struct umhfs_mount *um = VFSTOUM(mp);
	int flags = (mntflags & MNT_FORCE) ? FORCECLOSE : 0;
	int error;

	error = vflush(mp, um->um_rootvp, flags);
	if (error) {
		return error;
	}
	if (vnode_isinuse(um->um_rootvp, 1) && !(flags & FORCECLOSE)) {
		return EBUSY;
	}
	vnode_rele(um->um_rootvp);
	um->um_rootvp = NULLVP;
	(void)vflush(mp, NULLVP, FORCECLOSE);

	if (um->um_has_fsev) {
		(void)um_ops->hfs_close(um->um_fsev_dir);
	}
	vfs_setfsprivate(mp, NULL);
	umhfs_tree_put(um->um_tree);
	kfree_type(struct umhfs_mount, um);
	return 0;
}

static int
umhfs_root(mount_t mp, vnode_t *vpp, __unused vfs_context_t ctx)
{
	struct umhfs_mount *um = VFSTOUM(mp);
	int error = vnode_get(um->um_rootvp);
	*vpp = error ? NULLVP : um->um_rootvp;
	return error;
}

/*
 * Volume UUID (getattrlist ATTR_VOL_UUID, statfs f_uuid). Apple frameworks key per-volume state on it: CacheDelete
 * (-[CacheDeleteVolume uuid]) refuses a volume without one, and WallpaperAerialsExtension then crash-loops. It is
 * derived, not stored, from (UMHFS_VOL_UUID_VERSION, export id, FNV-1a of the mount's subdir), all of which the
 * boot configuration fixes: identical on every boot of every run root over the same exports (fresh overlay uppers
 * included), and distinct between the root, Preboot, Data and dslocal mounts. Version 1 used the host inode of the
 * mount's root, which an overlay root takes from its upper dir, so every fresh upper got a new UUID. Bump
 * UMHFS_VOL_UUID_VERSION only on purpose: a new value resets FSEvents/Spotlight/CacheDelete per-volume state once.
 * It is marked as an RFC 9562 version 8 (vendor-defined) UUID, which is what it is.
 */
#define UMHFS_VOL_UUID_VERSION 2ull
static uint64_t
umhfs_mix64(uint64_t z)
{
	z += 0x9e3779b97f4a7c15ull;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static void
umhfs_vol_uuid(const struct umhfs_mount *um, uint8_t out[16])
{
	uint64_t hi = umhfs_mix64(umhfs_mix64(umhfs_mix64(0x786e752d756d6873ull /* "xnu-umhs" */ ^ UMHFS_VOL_UUID_VERSION) ^
	    um->um_export) ^ um->um_vol_key);
	uint64_t lo = umhfs_mix64(hi ^ 0x766f6c2d75756964ull /* "vol-uuid" */);
	for (int i = 0; i < 8; i++) {
		out[i] = (uint8_t)(hi >> (56 - 8 * i));
		out[8 + i] = (uint8_t)(lo >> (56 - 8 * i));
	}
	out[6] = (uint8_t)((out[6] & 0x0f) | 0x80);   /* version 8 */
	out[8] = (uint8_t)((out[8] & 0x3f) | 0x80);   /* RFC 9562 variant */
}

static int
umhfs_getattr(mount_t mp, struct vfs_attr *fsap, __unused vfs_context_t ctx)
{
	struct umhfs_mount *um = VFSTOUM(mp);
	struct um_hfs_statfs st;
	struct umhfs_node *rnp = VTOUMN(um->um_rootvp);
	int error;

	error = umhfs_err(um_ops->hfs_statfs(rnp->n_hfd, &st));
	if (error) {
		return error;
	}
	VFSATTR_RETURN(fsap, f_bsize, (uint32_t)st.bsize);
	VFSATTR_RETURN(fsap, f_iosize, UMHOSTFS_IOSIZE);
	VFSATTR_RETURN(fsap, f_blocks, st.blocks);
	VFSATTR_RETURN(fsap, f_bfree, st.bfree);
	VFSATTR_RETURN(fsap, f_bavail, st.bavail);
	VFSATTR_RETURN(fsap, f_bused, st.blocks - st.bfree);
	VFSATTR_RETURN(fsap, f_files, st.files);
	VFSATTR_RETURN(fsap, f_ffree, st.ffree);
	/*
	 * Object counts (ATTR_VOL_OBJCOUNT/FILECOUNT/DIRCOUNT). A host export cannot count its own files cheaply, so
	 * these are the host file system's inodes in use (an upper bound for this volume) and no separate directory
	 * count. They must be answered: getattrlist fails with EINVAL on any unsupported requested volume attribute,
	 * and CacheDelete's VolUUID asks for FILECOUNT and DIRCOUNT together with ATTR_VOL_UUID.
	 */
	VFSATTR_RETURN(fsap, f_objcount, st.files > st.ffree ? st.files - st.ffree : 0);
	VFSATTR_RETURN(fsap, f_filecount, st.files > st.ffree ? st.files - st.ffree : 0);
	VFSATTR_RETURN(fsap, f_dircount, 0);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	VFSATTR_RETURN(fsap, f_quota, 0);       /* none; XNU lists both for every volume */
	VFSATTR_RETURN(fsap, f_reserved, 0);

	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *c = &fsap->f_capabilities;
		c->capabilities[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_SPARSE_FILES |
		    VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE |
		    VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_64BIT_OBJECT_IDS |
		    /* fsgetpath()/volfs: umhfs_vget resolves ids of vnodes still in the node hash (the
		       common case for a just-stat'ed file); unknown ids give ENOENT. */
		    VOL_CAP_FMT_PATH_FROM_ID |
		    (um->um_case_sensitive ? VOL_CAP_FMT_CASE_SENSITIVE : 0);
		c->valid[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS |
		    VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_JOURNAL_ACTIVE | VOL_CAP_FMT_NO_ROOT_TIMES |
		    VOL_CAP_FMT_SPARSE_FILES | VOL_CAP_FMT_ZERO_RUNS | VOL_CAP_FMT_CASE_SENSITIVE |
		    VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE |
		    VOL_CAP_FMT_OPENDENYMODES | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_PATH_FROM_ID |
		    VOL_CAP_FMT_NO_VOLUME_SIZES | VOL_CAP_FMT_DECMPFS_COMPRESSION | VOL_CAP_FMT_64BIT_OBJECT_IDS |
		    VOL_CAP_FMT_DIR_HARDLINKS | VOL_CAP_FMT_DOCUMENT_ID | VOL_CAP_FMT_WRITE_GENERATION_COUNT |
		    VOL_CAP_FMT_NO_IMMUTABLE_FILES | VOL_CAP_FMT_NO_PERMISSIONS | VOL_CAP_FMT_SHARED_SPACE |
		    VOL_CAP_FMT_VOL_GROUPS | VOL_CAP_FMT_SEALED;
		c->capabilities[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_ATTR |
		    VOL_CAP_INT_RENAME_SWAP | VOL_CAP_INT_RENAME_EXCL;
		c->valid[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_SEARCHFS | VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_NFSEXPORT | VOL_CAP_INT_READDIRATTR |
		    VOL_CAP_INT_EXCHANGEDATA | VOL_CAP_INT_COPYFILE | VOL_CAP_INT_ALLOCATE | VOL_CAP_INT_VOL_RENAME |
		    VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_SECURITY | VOL_CAP_INT_USERACCESS |
		    VOL_CAP_INT_MANLOCK | VOL_CAP_INT_NAMEDSTREAMS | VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_CLONE |
		    VOL_CAP_INT_SNAPSHOT | VOL_CAP_INT_RENAME_SWAP | VOL_CAP_INT_RENAME_EXCL |
		    VOL_CAP_INT_RENAME_OPENFAIL | VOL_CAP_INT_RENAME_SECLUDE;
		c->capabilities[VOL_CAPABILITIES_RESERVED1] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED1] = 0;
		c->capabilities[VOL_CAPABILITIES_RESERVED2] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED2] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_attributes)) {
		vol_attributes_attr_t *at = &fsap->f_attributes;
		/*
		 * native: the value comes from this file system; valid: also what XNU derives for every file. Both must
		 * say what getattrlist really returns (tests/hostfs/guest, step volattr). XNU adds only part of its own
		 * set to the answer, so a missing bit reads as unsupported: CoreServicesInternal of macOS 27 masks all its
		 * requests with the root volume's answer, and without ATTR_CMN_FULLPATH no file had a canonical path.
		 * No value here, so not listed: backup and added time, entry count, private size, clone id, extended flags,
		 * real device and real file system id (XNU asks the file system for both).
		 */
		at->nativeattr.commonattr =
		    ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | ATTR_CMN_OBJTAG |
		    ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_CRTIME |
		    ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID | ATTR_CMN_GRPID |
		    ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID | ATTR_CMN_PARENTID |
		    ATTR_CMN_DATA_PROTECT_FLAGS;
		at->validattr.commonattr = at->nativeattr.commonattr | ATTR_CMN_USERACCESS | ATTR_CMN_FULLPATH;
		at->nativeattr.volattr =
		    ATTR_VOL_FSTYPE | ATTR_VOL_SIGNATURE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE |
		    ATTR_VOL_SPACEAVAIL | ATTR_VOL_IOBLOCKSIZE | ATTR_VOL_OBJCOUNT | ATTR_VOL_FILECOUNT |
		    ATTR_VOL_DIRCOUNT | ATTR_VOL_MOUNTPOINT | ATTR_VOL_FSSUBTYPE | ATTR_VOL_SPACEUSED |
		    ATTR_VOL_NAME | ATTR_VOL_MOUNTFLAGS | ATTR_VOL_MOUNTEDDEVICE | ATTR_VOL_CAPABILITIES |
		    ATTR_VOL_ATTRIBUTES | ATTR_VOL_INFO | ATTR_VOL_UUID |
		    ATTR_VOL_QUOTA_SIZE | ATTR_VOL_RESERVED_SIZE;
		at->validattr.volattr = at->nativeattr.volattr | ATTR_VOL_OWNER;
		at->nativeattr.dirattr = ATTR_DIR_ALLOCSIZE | ATTR_DIR_IOBLOCKSIZE | ATTR_DIR_DATALENGTH;
		at->validattr.dirattr = at->nativeattr.dirattr | ATTR_DIR_LINKCOUNT | ATTR_DIR_MOUNTSTATUS;
		at->nativeattr.fileattr =
		    ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE | ATTR_FILE_IOBLOCKSIZE |
		    ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH | ATTR_FILE_DATAALLOCSIZE;
		at->validattr.fileattr = at->nativeattr.fileattr | ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE;
		at->nativeattr.forkattr = ATTR_CMNEXT_LINKID;
		at->validattr.forkattr = ATTR_CMNEXT_LINKID | ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_NOFIRMLINKPATH;
		VFSATTR_SET_SUPPORTED(fsap, f_attributes);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name)) {
		strlcpy(fsap->f_vol_name, um->um_export ? UMHOSTFS_NAME : "Macintosh HD", MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_uuid)) {
		umhfs_vol_uuid(um, fsap->f_uuid);
		VFSATTR_SET_SUPPORTED(fsap, f_uuid);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_signature)) {
		VFSATTR_RETURN(fsap, f_signature, 0x554d);   /* 'UM' */
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_carbon_fsid)) {
		VFSATTR_RETURN(fsap, f_carbon_fsid, 0);
	}
	return 0;
}

struct umhfs_sync_arg {
	int waitfor;
	int error;
};

static int
umhfs_sync_cb(vnode_t vp, void *arg)
{
	struct umhfs_sync_arg *sa = arg;
	if (vnode_isreg(vp) && ubc_getsize(vp) > 0) {
		int e = ubc_msync(vp, 0, ubc_getsize(vp), NULL,
		    UBC_PUSHDIRTY | (sa->waitfor == MNT_WAIT ? UBC_SYNC : 0));
		if (e == 0 && sa->waitfor == MNT_WAIT) {
			e = umhfs_host_fsync(VTOUMN(vp), UM_HFS_FSYNC_DATA);     /* only nodes changed since their last host fsync */
		}
		if (e) {
			sa->error = e;
		}
	}
	return VNODE_RETURNED;
}

static int
umhfs_sync(mount_t mp, int waitfor, __unused vfs_context_t ctx)
{
	struct umhfs_sync_arg sa = { .waitfor = waitfor, .error = 0 };
	if (vfs_isrdonly(mp)) {
		return 0;
	}
	(void)vnode_iterate(mp, 0, umhfs_sync_cb, &sa);
	return sa.error;
}

/* Host handles cannot be re-opened by inode number (no open_by_handle_at for an unprivileged host):
   only vnodes still in the node hash can be found by id. */
static int
umhfs_vget(mount_t mp, ino64_t ino, vnode_t *vpp, __unused vfs_context_t ctx)
{
	struct umhfs_mount *um = VFSTOUM(mp);
	struct umhfs_node *np;
	vnode_t vp = NULLVP;
	uint32_t vid = 0;

	*vpp = NULLVP;
	if ((uint64_t)ino == UMHFS_ROOT_PARENTID) {
		return ENOENT;                  /* the root's parent: not an object */
	}
	ino = (ino64_t)umhfs_fileid_in(um, (uint64_t)ino);   /* guest file ID -> host inode */
	lck_mtx_lock(um->um_lock);
	LIST_FOREACH(np, &um->um_hash[(uint64_t)ino & (UMHOSTFS_HASHSIZE - 1)], n_hash) {
		if (np->n_ino == (uint64_t)ino && !(np->n_flags & UMHFS_N_CREATING) &&
		    (np->n_um == um || (vp == NULLVP && umhfs_node_shared(np, um, NULL)))) {
			vp = np->n_vp;
			vid = vnode_vid(vp);
			if (np->n_um == um) {
				break;
			}
		}
	}
	lck_mtx_unlock(um->um_lock);
	if (vp == NULLVP || vnode_getwithvid(vp, vid) != 0) {
		/* ENOENT, not ENOTSUP: PATH_FROM_ID is advertised, so callers (fsgetpath, dyld,
		   CoreServices) must see "no such object" and fall back to path lookup. */
		return ENOENT;
	}
	*vpp = vp;
	return 0;
}

static int
umhfs_init(__unused struct vfsconf *vfsp)
{
	return 0;
}

struct vfsops umhfs_vfsops = {
	.vfs_mount = umhfs_mount,
	.vfs_start = umhfs_start,
	.vfs_unmount = umhfs_unmount,
	.vfs_root = umhfs_root,
	.vfs_getattr = umhfs_getattr,
	.vfs_sync = umhfs_sync,
	.vfs_vget = umhfs_vget,
	.vfs_init = umhfs_init,
};

/* ------------------------------------------------------------------ root "device" */

/*
 * vfs_mountroot() always builds a VBLK vnode for rootdev and the VFS issues DKIOC* ioctls on it
 * (vfs_init_io_attributes) through bdevsw[major(rootdev)], so rootdev must name a real bdevsw slot.
 * This one is a dummy: hostfs never does I/O through it.
 */
static int
umhfs_bdev_openclose(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
umhfs_bdev_strategy(buf_t bp)
{
	buf_seterror(bp, ENXIO);
	buf_biodone(bp);
}

static int
umhfs_bdev_ioctl(__unused dev_t dev, __unused u_long cmd, __unused caddr_t data, __unused int flag,
    __unused struct proc *p)
{
	return ENOTTY;
}

static int
umhfs_bdev_psize(__unused dev_t dev)
{
	return 0;
}

static const struct bdevsw umhfs_bdevsw = {
	.d_open = umhfs_bdev_openclose,
	.d_close = umhfs_bdev_openclose,
	.d_strategy = umhfs_bdev_strategy,
	.d_ioctl = umhfs_bdev_ioctl,
	.d_dump = eno_dump,
	.d_psize = umhfs_bdev_psize,
	.d_type = D_DISK,
};

/* ------------------------------------------------------------------ registration */

int
umhostfs_boot_init(void)
{
	struct vnodeopv_desc *descs[3];
	struct vfs_fsentry vfe;
	int error;
	uint32_t export_id = 0;

	if (umhfs_vfstable != NULL) {
		return 0;
	}
	if (umhfs_lck_grp == NULL) {
		umhfs_lck_grp = lck_grp_alloc_init("hostfs", LCK_GRP_ATTR_NULL);
		umhfs_node_grp = lck_grp_alloc_init("hostfs-node", LCK_GRP_ATTR_NULL);
		umhfs_tree_mtx = lck_mtx_alloc_init(umhfs_lck_grp, LCK_ATTR_NULL);
	}
	(void)PE_parse_boot_argn("hostfs_trace", &umhfs_trace, sizeof(umhfs_trace));
	(void)PE_parse_boot_argn("hostfs_dio", &umhfs_dio, sizeof(umhfs_dio));
	(void)PE_parse_boot_argn("hostfs_ra", &umhfs_ra, sizeof(umhfs_ra));
	(void)PE_parse_boot_argn("hostfs_attr_ms", &umhfs_attr_ms, sizeof(umhfs_attr_ms));
	(void)PE_parse_boot_argn("hostfs_xattr_cache", &umhfs_xattr_cache, sizeof(umhfs_xattr_cache));
	(void)PE_parse_boot_argn("hostfs_fsync_all", &umhfs_fsync_all, sizeof(umhfs_fsync_all));
	(void)PE_parse_boot_argn("hostfs_bulk", &umhfs_bulk, sizeof(umhfs_bulk));
	(void)PE_parse_boot_argn("hostfs_bulk_log", &umhfs_bulk_log, sizeof(umhfs_bulk_log));
	(void)PE_parse_boot_argn("hostfs_rdc_kb", &umhfs_rdc_kb, sizeof(umhfs_rdc_kb));
	umhfs_cache_init();
#ifdef XNU_KERNEL_PRIVATE
	/*
	 * One file cache, the host's (docs/hostfs.md): no guest read-ahead. hostfs is the only file-backed filesystem, so
	 * this global switch (kern.speculative_reads_disabled; vm_object_cluster_size and cluster_read check it) is
	 * the hostfs setting: page faults bring in only the faulting page, and nothing lands on the speculative queue.
	 */
	if (!umhfs_ra) {
		speculative_reads_disabled = 1;
	}
#endif
	printf("hostfs: read/write %s UBC, guest read-ahead %s (boot-args hostfs_dio=%d hostfs_ra=%d)\n",
	    umhfs_dio ? "bypass" : "through", umhfs_ra ? "on" : "off", umhfs_dio, umhfs_ra);
	printf("hostfs: attribute cache %d ms, xattr name cache %s, host fsync %s (boot-args hostfs_attr_ms=%d "
	    "hostfs_xattr_cache=%d hostfs_fsync_all=%d)\n", umhfs_attr_ms, umhfs_xattr_cache ? "on" : "off",
	    umhfs_fsync_all ? "always" : "dirty nodes only", umhfs_attr_ms, umhfs_xattr_cache, umhfs_fsync_all);
	printf("hostfs: getattrlistbulk %s (boot-arg hostfs_bulk=%d)\n",
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
	    !umhfs_bulk ? "VFS emulation" : (um_ops != NULL && um_ops->hfs_readdirplus != NULL) ? "native (hfs_readdirplus)" :
	    "VFS emulation (host has no hfs_readdirplus)",
#else
	    "VFS emulation (built without hfs_readdirplus)",
#endif
	    umhfs_bulk);
	descs[0] = __DECONST(struct vnodeopv_desc *, &umhfs_vnodeop_opv_desc);
	descs[1] = __DECONST(struct vnodeopv_desc *, &umhfs_specop_opv_desc);
	descs[2] = __DECONST(struct vnodeopv_desc *, &umhfs_fifoop_opv_desc);
	bzero(&vfe, sizeof(vfe));
	vfe.vfe_vfsops = &umhfs_vfsops;
	vfe.vfe_vopcnt = 3;
	vfe.vfe_opvdescs = descs;
	strlcpy(vfe.vfe_fsname, UMHOSTFS_NAME, sizeof(vfe.vfe_fsname));
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM | VFS_TBLLOCALVOL |
	    VFS_TBL64BITREADY | VFS_TBLNATIVEXATTR | VFS_TBLREADDIR_EXTENDED | VFS_TBLCANMOUNTROOT |
	    VFS_TBLGENERICMNTARGS;
	error = vfs_fsadd(&vfe, &umhfs_vfstable);
	if (error) {
		printf("hostfs: vfs_fsadd failed: %d\n", error);
		umhfs_vfstable = NULL;
		return error;
	}

	if (umhostfs_root_requested(&export_id) && !umhfs_root_published) {
		/* the root device is a real IOMedia (umhostfs_rootdev.cpp; its thread publishes the nub); the
		   dummy bdevsw slot is the fallback */
		umhfs_root_published = 1;
		if (umhostfs_publish_root_media() != 0) {
			umhostfs_root_fallback();
		}
	}
	return 0;
}

/* the older root device: a dummy bdevsw slot behind the nub (no IOMedia; hostfs_media=0 or no BSD client) */
void
umhostfs_root_fallback(void)
{
	int error;

	if (umhfs_bmajor >= 0) {
		return;
	}
	umhfs_bmajor = bdevsw_add(-1, &umhfs_bdevsw);
	if (umhfs_bmajor < 0) {
		printf("hostfs: no free bdevsw slot for the root device\n");
		return;
	}
	error = umhostfs_publish_root_nub(umhfs_bmajor, 0);
	if (error) {
		printf("hostfs: cannot publish root device nub: %d\n", error);
	}
}

/*
 * Static-kernel hook with the bsd pseudo-device init signature: a config/MASTER line
 *   pseudo-device	umhostfs	1	init	umhostfs_pseudo_init
 * makes bsd_autoconf() call it, i.e. after vfsinit() and IOKit start, before setconf()/vfs_mountroot().
 */
int
umhostfs_pseudo_init(int count)
{
	(void)count;
	return umhostfs_boot_init();
}

int
umhostfs_fini(void)
{
	int error;
	if (umhfs_vfstable == NULL) {
		return 0;
	}
	error = vfs_fsremove(umhfs_vfstable);
	if (error) {
		return error;
	}
	umhfs_vfstable = NULL;
	umhfs_dio_cache_drain();
	return 0;
}
