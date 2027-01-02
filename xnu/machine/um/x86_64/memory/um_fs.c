/*
 * um_fs.c - mappings of unsigned UMHostFS files belong to Linux: the state of a file, on and off (um_fs.h).
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_protos.h>
#include <vm/vm_protos_internal.h>
#include <vm/vm_ubc.h>
#include <vm/vm_fault_xnu.h>
#include <vm/vm_fault_internal.h>
#include <vm/pmap.h>
#include <um/hostops.h>
#include "um_private.h"
#include "um_kb.h"
#include <um/hostops_b.h>
#include "um_hosted.h"
#include "um_native_kind.h"
#include "um_fs.h"

/* bsd KPI (no bsd headers in an osfmk TU), as um_dax.c */
extern uint32_t vnode_vid(struct vnode *);
extern int vnode_getwithvid(struct vnode *, uint32_t);
extern int vnode_put(struct vnode *);
extern struct vnode *vnode_drop(struct vnode *);
extern void vnode_hold(struct vnode *);
extern struct cs_blob *ubc_get_cs_blobs(struct vnode *);
extern int ubc_msync(struct vnode *, long long, long long, long long *, int);
extern int ubc_pages_resident(struct vnode *);
extern int ubc_is_mapped(const struct vnode *, int *);
extern long long ubc_getsize(struct vnode *);
#define UM_UBC_PUSHDIRTY  0x01          /* bsd/sys/ubc.h */
#define UM_UBC_INVALIDATE 0x04
#define UM_UBC_SYNC       0x08

/* UMHostFS (drivers/UMHostFS/umhostfs.h): same layout there. Weak: a kernel without UMHostFS links, and no file goes on */
struct umhfs_fs_ref {
	void * _Atomic   *fs;           /* our struct um_fs of the node, or NULL */
	_Atomic uint32_t *fl;           /* UMHFS_FS_* */
	lck_rw_t         *rw;           /* n_rwlock */
	um_hfd_t          hfd;
	uint64_t          size;
	uint32_t          can;          /* not empty, read and written without pages in its object */
	uint32_t          ro;           /* on a read-only mount */
};
struct umhfs_fs_hooks {
	void (*gate)(struct vnode *vp, void *fs, int strategy);
	void (*unmapped)(struct vnode *vp);
	void (*reclaim)(struct vnode *vp);
	void (*moved)(struct vnode *vp);
	int (*shrink)(struct vnode *vp, int look);
	void (*after)(struct vnode *vp);
	uint32_t copy_at_open;
};
#define UMHFS_FS_ON     0x1u
#define UMHFS_FS_NEVER  0x2u
#define UMHFS_FS_HOLD   0x4u
#define UMHFS_FS_MOVED  0x8u            /* another host file may be behind the node since this was cleared (copy-up) */
extern const struct umhfs_fs_hooks *umhfs_fs __attribute__((weak));
extern int umhfs_fs_info(struct vnode *vp, struct umhfs_fs_ref *r) __attribute__((weak));
extern void umhfs_fs_began(struct vnode *vp) __attribute__((weak));
extern void umhfs_fs_ended(struct vnode *vp) __attribute__((weak));

static TUNABLE(uint32_t, um_fs_arg, "um_fs", 0);
static TUNABLE(uint32_t, um_fs_ro_arg, "um_fs_ro", 0);
static TUNABLE(uint32_t, um_fs_priv_arg, "um_fs_priv", 0);
static bool um_fs_wr, um_fs_rd, um_fs_pr;       /* the three kinds */
bool um_fs_on;
static const struct um_slot_ops_b1 *um_fs_ops;
LCK_GRP_DECLARE(um_fs_grp, "um_fs");

struct um_fs_pm {
	struct um_fs_pm *next;
	pmap_t           pmap;
};
enum { UM_FS_IDLE, UM_FS_OPENING, UM_FS_OPEN, UM_FS_CLOSING };
struct um_fs_job;
static void um_fs_job_gone(struct um_fs_job *j);
struct um_fs {
	lck_mtx_t        lock;
	struct um_fs_pm *pms;           /* um_nreg_lock: pmaps that have, or had, a shared range of this file */
	struct vnode    *vp;
	uint32_t         state, slot;   /* lock. slot is good while OPEN */
	uint32_t         again;         /* faults on a range that was there, since the last new range */
	uint32_t         inside;        /* SIGBUS inside the file, since the last new range */
	uint32_t         grants;        /* ranges ever made, for the tests */
	uint32_t         paged;         /* lock: grants in a row that found a page in F; no range made in between */
	uint32_t         privs;         /* lock: private ranges made since the last take-back of all */
	bool             taking;        /* lock: a take-back of all is at work */
	bool             spoiled;       /* lock: XNU asked for a page during this OPENING */
	bool             rw;            /* lock, while OPEN: the slot is open for writing too, so no copy-up is to come */
	bool             due;           /* lock: moved() came and private ranges are still to come back */
	struct um_fs_job *job;          /* the thread call's for this file, made with it: moved() allocates nothing */
};
/* the open files, for the checker; changed with the file's fs lock held */
LCK_MTX_DECLARE(um_fs_slots_lock, &um_fs_grp);
static struct um_fs **um_fs_slots;

/* [0] shared ranges made that can write, [1] their bytes, [2] files put on, [3] copied up by that, [4] their bytes, [5] files with pages pushed out first,
   [6] read-only ranges, [7] their bytes, [8] private ranges, [9] faults on a range already there, [10] longest off (ns), [11] SIGBUS past the end,
   [12] bytes of private ranges, [13] refused by um_hosted.c, [14] take-backs of all private ranges of a file, [15] ranges that one left (must be 0),
   [16] private ranges given back to XNU's path by a SIGBUS, [17] files taken off because faults on a range that is
      there did not end (must be 0),
   [18] entries opened when they were mapped */
#define UM_FS_NST 19
static uint64_t um_fs_st[UM_FS_NST];
static uint64_t um_fs_offs[UM_FW_N];    /* files that were on and went off, by reason */
enum { NO_NONE, NO_FLAG, NO_READONLY, NO_KIND, NO_MACHO, NO_SIGNED, NO_MOVED, NO_PAGES, NO_COPY, NO_HOST, NO_WRITER, NO_MAP, NO_SIZE, NO_N };
static uint64_t um_fs_no[NO_N];         /* a touch that got no range, by reason */
#define ST(i, n)  os_atomic_add(&um_fs_st[i], (uint64_t)(n), relaxed)
#define NO(i)     os_atomic_inc(&um_fs_no[i], relaxed)
#define COOKIE(f) (UM_FS_PA | (uint64_t)(f)->slot << UM_FS_SLOT_SHIFT)

/* ------------------------------------------------------------------ off */

/*
 * f->lock held, and again at the return; not in between. Every Linux mapping of the file goes; when this returns no program and no kernel copy
 * reaches it. While it waits for the host and for copies no lock of ours is held, only the state CLOSING. Whoever comes meanwhile waits for the end.
 */
static void
um_fs_off_locked(struct um_fs *f, struct umhfs_fs_ref *r, enum um_fs_why why)
{
	struct um_fs_pm *m;

	while (f->state == UM_FS_CLOSING) {
		(void)lck_mtx_sleep(&f->lock, LCK_SLEEP_DEFAULT, (event_t)&f->state, THREAD_UNINT);
	}
	if (f->state != UM_FS_OPEN) {
		return;
	}
	f->state = UM_FS_CLOSING;       /* no grant from here: pms only gets shorter */
	lck_mtx_unlock(&f->lock);
	const uint64_t t0 = um_ops->now_ns();
	um_nreg_take();
	while ((m = f->pms) != NULL) {
		const pmap_t p = m->pmap;
		f->pms = m->next;
		/* no pin: the last thread of p is gone and p on its way out (pmap_destroy); nothing runs there any more */
		const bool pin = um_pmap_pin(p);
		um_nreg_drop();
		if (pin) {
			lck_mtx_assert(&f->lock, LCK_MTX_ASSERT_NOTOWNED);
			lck_mtx_assert(&um_fs_slots_lock, LCK_MTX_ASSERT_NOTOWNED);
			um_pmap_fs_unmap(p, COOKIE(f), 1ull << UM_FS_SLOT_SHIFT);
		}
		kfree_type(struct um_fs_pm, m);
		um_nreg_take();
		if (pin) {
			um_pmap_unpin(p);
		}
	}
	um_nreg_drop();
	lck_mtx_lock(&um_fs_slots_lock);
	um_fs_slots[f->slot] = NULL;
	lck_mtx_unlock(&um_fs_slots_lock);
	(void)um_fs_ops->fs_close(f->slot);
	if (f->rw) {
		umhfs_fs_ended(f->vp);  /* times and size as the host has them now; dirty for fsync. Before ON goes: an fsync must see one of the two */
	}
	os_atomic_andnot(r->fl, UMHFS_FS_ON, seq_cst);
	os_atomic_inc(&um_fs_offs[why], relaxed);
	os_atomic_max(&um_fs_st[10], um_ops->now_ns() - t0, relaxed);
	lck_mtx_lock(&f->lock);
	f->state = UM_FS_IDLE;
	thread_wakeup((event_t)&f->state);
}

/* set flags, then off. The flags come first: whoever makes or finds the file's state later sees them (um_fs_prepare, um_fs_grant) */
static void
um_fs_off(struct vnode *vp, uint32_t flags, enum um_fs_why why)
{
	struct umhfs_fs_ref r;

	if (umhfs_fs_info(vp, &r) != 0) {
		return;
	}
	os_atomic_or(r.fl, flags, seq_cst);
	struct um_fs *f = os_atomic_load(r.fs, seq_cst);
	if (f != NULL) {
		lck_mtx_lock(&f->lock);
		um_fs_off_locked(f, &r, why);
		lck_mtx_unlock(&f->lock);
	}
}

/*
 * XNU is about to read a page of vp into its object, where the page is already (busy). Either um_fs_prepare has not begun: then the grant, which
 * comes later and looks at the object, finds the page. Or it has: then that opening comes to nothing, and a file that is on goes off. Neither keeps
 * it off: the next touch tries again, and a touch that gets no range is done by vm_fault, so the program goes on in any case (a file that
 * is read, written and mapped by many at once is opened over and over).
 */
static void
um_fs_gate(struct vnode *vp, void *fs, int strategy)
{
	struct um_fs *f = fs;
	struct umhfs_fs_ref r;

	lck_mtx_lock(&f->lock);
	if (f->state != UM_FS_IDLE && umhfs_fs_info(vp, &r) == 0) {
		f->spoiled = true;
		um_fs_off_locked(f, &r, strategy ? UM_FW_STRATEGY : UM_FW_PAGEIN);
	}
	lck_mtx_unlock(&f->lock);
}

/*
 * VNOP_MNOMAP, and the same for the DAX window: the last mapping of the one object is gone. The other may still be mapped, then its ranges come back
 * at the next touch (one more fault each). A new start for what only held the file off
 */
static void
um_fs_unmapped(struct vnode *vp)
{
	struct umhfs_fs_ref r;

	um_fs_off(vp, 0, UM_FW_UNMAPPED);
	if (umhfs_fs_info(vp, &r) == 0) {
		os_atomic_andnot(r.fl, UMHFS_FS_HOLD, seq_cst);
	}
}

static void
um_fs_reclaim(struct vnode *vp)
{
	struct umhfs_fs_ref r;

	um_fs_off(vp, UMHFS_FS_NEVER, UM_FW_RECLAIM);
	if (umhfs_fs_info(vp, &r) == 0) {
		struct um_fs *f = os_atomic_xchg(r.fs, NULL, seq_cst);
		if (f != NULL) {
			um_fs_job_gone(f->job);
			lck_mtx_destroy(&f->lock, &um_fs_grp);
			kfree_type(struct um_fs, f);
		}
	}
}

/*
 * The private ranges of vp go back to XNU, changed pages and all; also those that another caller is just taking back. False: one is left.
 * It may hold n_rwlock: a take-back takes the object, the program's list and its page map, and maps what it took back, as a fault does. It can wait
 * for free pages, so never from a thread that makes them (um_fs_moved)
 */
static bool
um_fs_privs_off(struct vnode *vp)
{
	struct umhfs_fs_ref r;
	struct um_fs *f;
	uint32_t left = 0;

	if (umhfs_fs_info(vp, &r) != 0 || (f = os_atomic_load(r.fs, seq_cst)) == NULL) {
		return true;
	}
	lck_mtx_lock(&f->lock);
	while (f->taking) {
		(void)lck_mtx_sleep(&f->lock, LCK_SLEEP_DEFAULT, (event_t)&f->taking, THREAD_UNINT);
	}
	if (f->privs == 0) {
		f->due = false;         /* a take-back that was at work took all there were */
	} else {
		f->taking = true;
		f->privs = 0;
		lck_mtx_unlock(&f->lock);
		ST(14, 1);
		left = um_fs_take_back(vp);
		lck_mtx_lock(&f->lock);
		if (left != 0) {
			ST(15, left);
			f->privs++;             /* asked again next time */
		}
		f->due = f->privs != 0;         /* set until here: after() waits for a take-back at work; a range made meanwhile keeps it */
		f->taking = false;
		thread_wakeup((event_t)&f->taking);
	}
	lck_mtx_unlock(&f->lock);
	return left == 0;
}

/*
 * What is left for a thread of its own, which holds no lock: references to maps, whose last one may end a map and with it mappings of the very file
 * that the caller has locked; and files whose private ranges are still to come back. A file's job is made with its um_fs and lives on its own: when
 * the file goes while the job is queued or at work, the thread frees it.
 */
enum { UM_FJ_IDLE, UM_FJ_QUEUED, UM_FJ_RUNNING };
struct um_fs_job {
	struct um_fs_job *next;
	vm_map_t         *maps;         /* NULL: a file */
	uint32_t          n, size;
	struct um_tasks   ts;           /* with maps: task references to give back */
	struct vnode     *vp;           /* with a hold while queued or at work */
	uint32_t          vid;
	uint8_t           state;        /* um_fs_jobs_lock, a file's job: UM_FJ_* */
	bool              again;        /* um_fs_jobs_lock: moved() came while it was at work */
	bool              orphan;       /* um_fs_jobs_lock: the file's um_fs is gone; the thread frees the job */
};
static LCK_MTX_DECLARE(um_fs_jobs_lock, &um_fs_grp);
static struct um_fs_job *um_fs_jobs;
static struct thread_call um_fs_jobs_tc;

/* um_fs_jobs_lock held */
static void
um_fs_job_push_locked(struct um_fs_job *j)
{
	j->next = um_fs_jobs;
	um_fs_jobs = j;
}

static void
um_fs_jobs_arm(uint32_t ms)
{
	uint64_t at;

	if (ms == 0) {
		(void)thread_call_enter(&um_fs_jobs_tc);
	} else {
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &at);
		(void)thread_call_enter_delayed(&um_fs_jobs_tc, at);
	}
}

void
um_fs_refs_put(vm_map_t *maps, uint32_t n, uint32_t size, struct um_tasks *ts)
{
	struct um_fs_job *j = kalloc_type(struct um_fs_job, Z_WAITOK | Z_ZERO | Z_NOFAIL);

	j->maps = maps;
	j->n = n;
	j->size = size;
	j->ts = *ts;
	*ts = (struct um_tasks){ 0 };
	lck_mtx_lock(&um_fs_jobs_lock);
	um_fs_job_push_locked(j);
	lck_mtx_unlock(&um_fs_jobs_lock);
	um_fs_jobs_arm(0);
}

/* the private ranges of vp come back in the thread call. The caller has an iocount; allocates nothing */
static void
um_fs_job_file(struct um_fs *f, struct vnode *vp)
{
	struct um_fs_job *const j = f->job;
	bool queued = false, used = false;

	vnode_hold(vp);                 /* before the lock; given up again when the job has one already */
	lck_mtx_lock(&um_fs_jobs_lock);
	if (j->state == UM_FJ_IDLE) {
		j->vp = vp;
		j->vid = vnode_vid(vp);
		j->again = false;
		j->state = UM_FJ_QUEUED;
		um_fs_job_push_locked(j);
		queued = used = true;
	} else if (j->state == UM_FJ_RUNNING) {
		j->again = true;
	}
	lck_mtx_unlock(&um_fs_jobs_lock);
	if (!used) {
		(void)vnode_drop(vp);
	}
	if (queued) {
		um_fs_jobs_arm(0);
	}
}

/* VNOP_RECLAIM: the file's um_fs goes. A job that is queued or at work is the thread's from here */
static void
um_fs_job_gone(struct um_fs_job *j)
{
	lck_mtx_lock(&um_fs_jobs_lock);
	const bool idle = j->state == UM_FJ_IDLE;
	j->orphan = !idle;
	lck_mtx_unlock(&um_fs_jobs_lock);
	if (idle) {
		kfree_type(struct um_fs_job, j);
	}
}

static void
um_fs_jobs_run(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	struct um_fs_job *j, *next;
	uint32_t arm = UINT32_MAX;

	lck_mtx_lock(&um_fs_jobs_lock);
	j = um_fs_jobs;
	um_fs_jobs = NULL;
	for (struct um_fs_job *k = j; k != NULL; k = k->next) {
		if (k->maps == NULL) {
			k->state = UM_FJ_RUNNING;
			k->again = false;
		}
	}
	lck_mtx_unlock(&um_fs_jobs_lock);
	for (; j != NULL; j = next) {
		next = j->next;
		if (j->maps != NULL) {
			for (uint32_t i = 0; i < j->n; i++) {
				vm_map_deallocate(j->maps[i]);
			}
			kfree_type(vm_map_t, j->size, j->maps);
			if (j->ts.t != NULL) {
				um_tasks_put(&j->ts);
			}
			kfree_type(struct um_fs_job, j);
			continue;
		}
		struct vnode *const vp = j->vp;
		bool done = true, got = false;
		lck_mtx_lock(&um_fs_jobs_lock);
		const bool orphan = j->orphan;
		lck_mtx_unlock(&um_fs_jobs_lock);
		if (!orphan && vnode_getwithvid(vp, j->vid) == 0) {
			got = true;
			done = um_fs_privs_off(vp);
			(void)vnode_put(vp);    /* from here the file may go: j is looked at under the lock only */
		}
		lck_mtx_lock(&um_fs_jobs_lock);
		const bool mine = j->orphan, more = !mine && got && (!done || j->again);
		if (more) {                     /* no memory just now, or moved again: until it is done, or the mappings or the file are gone */
			j->state = UM_FJ_QUEUED;
			um_fs_job_push_locked(j);
			arm = MIN(arm, done ? 0u : 100u);
		} else if (!mine) {
			j->state = UM_FJ_IDLE;
		}
		lck_mtx_unlock(&um_fs_jobs_lock);
		if (!more) {
			(void)vnode_drop(vp);
		}
		if (mine) {
			kfree_type(struct um_fs_job, j);
		}
	}
	if (arm != UINT32_MAX) {
		um_fs_jobs_arm(arm);
	}
}

/*
 * The first change through the node: on an overlay root another host file is behind it from here on. A slot that is open for reading only may
 * still name the old one, and private ranges do: their pages that were never written would show the old file for ever, and after a fork or another
 * conversion the new one. So they come back to XNU too, whose DAX window shows the new file by now. The caller may hold n_rwlock, or be a page-out
 * thread: the take-back may wait for free pages, so it is left to the thread call, and a write(2) or truncate does it itself at its end (um_fs_after)
 */
static void
um_fs_moved(struct vnode *vp)
{
	struct umhfs_fs_ref r;

	if (umhfs_fs_info(vp, &r) != 0) {
		return;
	}
	os_atomic_or(r.fl, UMHFS_FS_MOVED, seq_cst);
	struct um_fs *f = os_atomic_load(r.fs, seq_cst);
	if (f != NULL) {
		lck_mtx_lock(&f->lock);
		if (f->state == UM_FS_OPEN && !f->rw) {
			um_fs_off_locked(f, &r, UM_FW_MOVED);
		}
		const bool privs = f->privs != 0 || f->taking;
		f->due = f->due || privs;
		lck_mtx_unlock(&f->lock);
		if (privs) {
			um_fs_job_file(f, vp);
		}
	}
}

/*
 * The end of a write(2) or of a change of size; no lock held. Private ranges that moved() left to the thread call come back now, so the writer
 * finds the new bytes in them when it returns; a take-back that is at work already is waited for. Otherwise nothing
 */
static void
um_fs_after(struct vnode *vp)
{
	struct umhfs_fs_ref r;
	struct um_fs *f;

	if (umhfs_fs_info(vp, &r) == 0 && (f = os_atomic_load(r.fs, seq_cst)) != NULL && os_atomic_load(&f->due, relaxed)) {
		(void)um_fs_privs_off(vp);      /* what is left, the thread call does */
	}
}

#if XNU_UM_TESTS
static TUNABLE(uint32_t, um_fs_take_miss, "um_fs_take_miss", 0);     /* so many take-backs for a truncate do nothing before one does */
#endif
/*
 * Before the file gets shorter: Linux would throw away the changed pages of a private mapping past the new end. look: n_rwlock is held exclusive, so
 * no new range comes; is there one? Otherwise they are taken back, with no lock held. Not 0: one is, or may be, left
 */
static int
um_fs_shrink(struct vnode *vp, int look)
{
	struct umhfs_fs_ref r;
	struct um_fs *f;

	if (umhfs_fs_info(vp, &r) != 0 || (f = os_atomic_load(r.fs, seq_cst)) == NULL) {
		return 0;
	}
	if (look) {
		lck_mtx_lock(&f->lock);
		const bool any = f->privs != 0 || f->taking;
		lck_mtx_unlock(&f->lock);
		return any;
	}
#if XNU_UM_TESTS
	static uint32_t calls;
	if (um_fs_take_miss != 0 && os_atomic_inc_orig(&calls, relaxed) % (um_fs_take_miss + 1) != um_fs_take_miss) {
		return 1;
	}
#endif
	if (um_fs_privs_off(vp)) {
		return 0;
	}
	delay(20000);
	return 1;
}
static struct umhfs_fs_hooks um_fs_hooks = { .gate = um_fs_gate, .unmapped = um_fs_unmapped, .reclaim = um_fs_reclaim, .moved = um_fs_moved,
	                                           .shrink = um_fs_shrink, .after = um_fs_after };

void
um_fs_never(struct vnode *vp, enum um_fs_why why)
{
	if (um_fs_on) {
		um_fs_off(vp, UMHFS_FS_NEVER, why);     /* no new range from here: a grant that was under way has ended, it holds the file's lock */
		(void)um_fs_privs_off(vp);
	}
}

/*
 * The caller has a usecount only, so the number: a forced unmount may be at the vnode. While F is mapped nothing happens here: its ranges
 * are good, and a HOLD may belong to a delayed copy of F that is just being made. F's last unmap does it then; each side clears its own mark of
 * being mapped before it looks at the other's
 */
void
um_fs_dax_unmapped(struct vnode *vp, uint32_t vid)
{
	if (vnode_getwithvid(vp, vid) == 0) {
		if (!ubc_is_mapped(vp, NULL)) {
			um_fs_unmapped(vp);
		}
		(void)vnode_put(vp);
	}
}

/* pmap_destroy: no thread, no pin and no new one. The records went with the rest of the pmap */
void
um_fs_pmap_gone(pmap_t pmap)
{
	if (!um_fs_on) {
		return;
	}
	lck_mtx_lock(&um_fs_slots_lock);
	for (uint32_t s = 0; s < UM_FS_SLOTS; s++) {
		struct um_fs *f = um_fs_slots[s];
		if (f == NULL) {
			continue;
		}
		struct um_fs_pm *gone = NULL;
		um_nreg_take();
		for (struct um_fs_pm **pp = &f->pms; *pp != NULL; pp = &(*pp)->next) {
			if ((*pp)->pmap == pmap) {
				gone = *pp;
				*pp = gone->next;
				break;
			}
		}
		um_nreg_drop();
		if (gone != NULL) {
			kfree_type(struct um_fs_pm, gone);
		}
	}
	lck_mtx_unlock(&um_fs_slots_lock);
}

static struct vnode *
um_fs_object_vnode(vm_object_t o)
{
	return o == VM_OBJECT_NULL || o->internal || o->pager == MEMORY_OBJECT_NULL ? NULL : vnode_pager_lookup_vnode(o->pager);
}

/* a delayed copy is about to be made of object: from then on every write must come through vm_fault */
void
um_fs_object_off(vm_object_t object, enum um_fs_why why)
{
	struct vnode *vp = um_fs_on ? um_fs_object_vnode(object) : NULL;

	if (vp != NULL && vnode_getwithvid(vp, vnode_vid(vp)) == 0) {        /* with the number: does not wait behind a forced unmount, which may wait for our entry; its reclaim turns the file off */
		if (why == UM_FW_EXEC) {
			um_fs_never(vp, why);   /* what is executed is never written by Linux behind XNU's back */
		} else {
			um_fs_off(vp, UMHFS_FS_HOLD, why);
		}
		(void)vnode_put(vp);
	}
}

/* um_fs_look's hold becomes an iocount, or, when the vnode is another file by now, nothing. The hold ends here either way */
static bool
um_fs_vnode_take(const struct um_fs_ent *e)
{
	const bool ok = vnode_getwithvid(e->vp, e->vid) == 0;
	(void)vnode_drop(e->vp);
	return ok;
}

/* every file mapped in [start, end) of map; up to the first hole, where stock gives up too. No lock held */
void
um_fs_range_off(vm_map_t map, uint64_t start, uint64_t end, enum um_fs_why why)
{
	struct um_fs_ent e;

	if (!um_fs_on || map == VM_MAP_NULL || map == kernel_map) {
		return;
	}
	for (uint64_t va = trunc_page_64(start); va < end; va = e.end) {
		const int k = um_fs_look(map, va, &e, true);
		if (k < 0) {
			return;
		}
		/* sharing with another task matters for F only: from D each task gets its own ranges, or the window */
		if (k == UM_FE_NONE) {
			continue;
		}
		if (k != UM_FE_FILE && why != UM_FW_EXEC) {
			(void)vnode_drop(e.vp);
		} else if (um_fs_vnode_take(&e)) {
			if (why == UM_FW_EXEC) {
				um_fs_never(e.vp, why);
			} else {
				um_fs_off(e.vp, UMHFS_FS_HOLD, why);
			}
			(void)vnode_put(e.vp);
		}
	}
}

/* ------------------------------------------------------------------ on */

/* may this be a Mach-O or fat file, by its first four bytes (the rule of the DAX idle cap)? A read error: it may */
static bool
um_fs_macho(um_hfd_t hfd)
{
	uint32_t m = 0;

	return um_ops->hfs_read(hfd, 0, &m, sizeof(m)) < 0 || (m & 0xfffffffeu) == 0xfeedfaceu || (m & 0xfeffffffu) == 0xcefaedfeu ||
	       (m & 0xfffffffeu) == 0xcafebabeu || (m & 0xfeffffffu) == 0xbebafecau;
}

/* what alone keeps a file off, looked at each time. No lock needed */
static uint32_t
um_fs_bad(struct vnode *vp, const struct umhfs_fs_ref *r)
{
	return ubc_get_cs_blobs(vp) != NULL ? NO_SIGNED : um_fs_macho(r->hfd) ? NO_MACHO : NO_NONE;
}

/*
 * The file's state, open: its slot exists and its pages in XNU are gone. NULL: not this file, or not now. No lock is held and none across the waits
 * (page writes, DAX zap), only the caller's iocount. write: the entry is one of F that may be written one day; only such a one opens the file for
 * writing, which copies an overlay file up: nothing is copied up for a reader. One that is open for reading goes off first.
 */
static struct um_fs *
um_fs_prepare(struct vnode *vp, struct umhfs_fs_ref *r, bool write)
{
	struct um_fs *f = os_atomic_load(r->fs, seq_cst);
	int64_t slot = -1;
	uint32_t copied = 0;

	if (os_atomic_load(r->fl, seq_cst) & (UMHFS_FS_NEVER | UMHFS_FS_HOLD)) {
		NO(NO_FLAG);
		return NULL;
	}
	if (f == NULL) {
		struct um_fs *n = kalloc_type(struct um_fs, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		lck_mtx_init(&n->lock, &um_fs_grp, LCK_ATTR_NULL);
		n->vp = vp;
		n->job = kalloc_type(struct um_fs_job, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		void *was = NULL;
		if (os_atomic_cmpxchgv(r->fs, NULL, (void *)n, &was, seq_cst)) {
			f = n;
		} else {
			kfree_type(struct um_fs_job, n->job);
			lck_mtx_destroy(&n->lock, &um_fs_grp);
			kfree_type(struct um_fs, n);
			f = was;
		}
	}
	lck_mtx_lock(&f->lock);
	for (;;) {
		if (f->state == UM_FS_OPENING || f->state == UM_FS_CLOSING) {
			(void)lck_mtx_sleep(&f->lock, LCK_SLEEP_DEFAULT, (event_t)&f->state, THREAD_UNINT);
		} else if (f->state == UM_FS_OPEN && write && !f->rw) {
			um_fs_off_locked(f, r, UM_FW_WRITER);
		} else {
			break;
		}
	}
	if (f->state == UM_FS_OPEN || (os_atomic_load(r->fl, seq_cst) & (UMHFS_FS_NEVER | UMHFS_FS_HOLD))) {
		const bool open = f->state == UM_FS_OPEN;
		lck_mtx_unlock(&f->lock);
		if (!open) {
			NO(NO_FLAG);
		}
		return open ? f : NULL;
	}
	f->state = UM_FS_OPENING;
	f->spoiled = false;
	os_atomic_andnot(r->fl, UMHFS_FS_MOVED, seq_cst);
	lck_mtx_unlock(&f->lock);

	uint32_t no = um_fs_bad(vp, r);
	if (no == NO_SIGNED) {
		os_atomic_or(r->fl, UMHFS_FS_NEVER, seq_cst);
	} else if (no == NO_NONE) {
		if (ubc_pages_resident(vp)) {
			ST(5, 1);
			if (ubc_msync(vp, 0, ubc_getsize(vp), NULL, UM_UBC_PUSHDIRTY | UM_UBC_INVALIDATE | UM_UBC_SYNC) != 0) {
				no = NO_PAGES;  /* a page could not be written: it stays, and the file with it */
			}
		}
		if (no == NO_NONE) {            /* may copy the whole file up: no slot meanwhile (um_kb_host=1) */
			struct um_kb_pair *const p = um_kb_host_begin(__builtin_frame_address(0));
			slot = um_fs_ops->fs_open(r->hfd, write, &copied);
			um_kb_host_end(p);
		}
		if (no == NO_NONE && slot < 0) {
			no = NO_HOST;
		} else if (slot >= 0 && write) {
			umhfs_fs_began(vp);
			ST(3, copied);
			ST(4, copied ? r->size : 0);
		}
	}
	if (no != NO_NONE) {
		NO(no);
	}

	lck_mtx_lock(&f->lock);
	const uint32_t fl = os_atomic_load(r->fl, seq_cst);
	/* copied up just now: the fd may be of the old file. Or XNU has a page again. Not a reason to stay off */
	const bool moved = slot >= 0 && ((!write && (fl & UMHFS_FS_MOVED)) || f->spoiled);
	if (slot >= 0 && !moved && !(fl & (UMHFS_FS_NEVER | UMHFS_FS_HOLD))) {
		f->slot = (uint32_t)slot;
		f->state = UM_FS_OPEN;
		f->rw = write;
		f->again = 0;
		f->inside = 0;
		os_atomic_or(r->fl, UMHFS_FS_ON, seq_cst);
		lck_mtx_lock(&um_fs_slots_lock);
		um_fs_slots[slot] = f;
		lck_mtx_unlock(&um_fs_slots_lock);
		ST(2, 1);
	} else {
		if (slot >= 0) {
			(void)um_fs_ops->fs_close((uint32_t)slot);
		}
		if (moved) {
			NO(NO_MOVED);
		} else {
			os_atomic_or(r->fl, UMHFS_FS_HOLD, seq_cst);    /* asked once, not at every fault */
		}
		f->state = UM_FS_IDLE;
	}
	const bool open = f->state == UM_FS_OPEN;
	thread_wakeup((event_t)&f->state);
	lck_mtx_unlock(&f->lock);
	return open ? f : NULL;
}

struct um_fs_gr {
	struct um_fs        *f;
	struct umhfs_fs_ref *r;
	struct vnode        *vp;
	struct um_fs_pm     *m;         /* for the list; NULL when used */
	struct um_nobj      *h;         /* for a private range (um_fs_adopt); NULL when used */
	uint64_t             va;
	uint32_t             access;
	enum um_fs_kind      kind;
};
#define UM_FS_BUSY 2

/* may this entry get a range for this access, as far as the entry goes? */
static bool
um_fs_ent_ok(const struct um_fs_ent *e, uint32_t access)
{
	if (!e->plain || (e->prot & VM_PROT_EXECUTE) || !(e->prot & VM_PROT_READ) || ((access & UM_PROT_WRITE) && !(e->prot & VM_PROT_WRITE))) {
		return false;
	}
	switch (e->kind) {
	case UM_FE_FILE:
		return (e->maxprot & VM_PROT_WRITE) ? um_fs_wr : um_fs_rd;
	case UM_FE_DAX:
		return um_fs_rd && !(e->prot & VM_PROT_WRITE);
	case UM_FE_PRIV:
		return um_fs_pr && e->fresh && (e->prot & VM_PROT_WRITE);
	default:
		return false;
	}
}

/*
 * The entry is locked, shared for a shared range, exclusive for a private one: what it maps and allows stays. All conditions are looked at here, each
 * time, with the fs lock held; every change that ends one of them takes that lock after it (gate, copy, signature, execute) and then finds this
 * range. The rights are the entry's own.
 */
static int
um_fs_grant(void *ctx, vm_map_t map, const struct um_fs_ent *e)
{
	struct um_fs_gr *g = ctx;
	struct um_fs *f = g->f;
	const pmap_t pmap = vm_map_pmap(map);
	const uint64_t off = e->off, size = e->end - e->start;
	bool priv;
	int ret = 0;

	if (e->vp != g->vp || e->kind != g->kind || !um_fs_ent_ok(e, g->access)) {
		return 0;
	}
	if (((e->start | e->end | off) & PAGE_MASK) != 0 || off + size < off || off + size >= 1ull << UM_FS_SLOT_SHIFT) {
		NO(NO_SIZE);
		return 0;
	}
	lck_mtx_lock(&f->lock);
	const bool write = e->kind == UM_FE_FILE && (e->maxprot & VM_PROT_WRITE);
	if (f->state != UM_FS_OPEN || (write && !f->rw) || (os_atomic_load(g->r->fl, seq_cst) & (UMHFS_FS_NEVER | UMHFS_FS_HOLD))) {
		goto out;
	}
	const uint32_t hw = um_pmap_fs_at(pmap, g->va, &priv);
	if (hw != 0 && ((g->access & UM_PROT_WRITE) == 0 || (hw & UM_PROT_WRITE))) {
		/* another thread was first. If it does not end, the mapping is not what the record says */
		ST(9, 1);
		ret = 1;
		if (++f->again > 100000) {
			ST(17, 1);
			os_atomic_or(g->r->fl, UMHFS_FS_HOLD, seq_cst);
			um_fs_off_locked(f, g->r, UM_FW_SPIN);
		}
		goto out;
	}
	if (e->kind == UM_FE_PRIV && um_pmap_fs_around_busy(pmap)) {
		ret = UM_FS_BUSY;               /* it began while the entry was read-only. One that begins now finds a private entry with the right to write */
		goto out;
	}
	if (!lck_rw_try_lock_shared(g->r->rw)) {
		ret = UM_FS_BUSY;               /* a write or truncate runs; it could be bringing pages into the object */
		goto out;
	}
	uint32_t no = um_fs_bad(g->vp, g->r);   /* then vm_fault is next: a page-in of F turns the file off, and a never-file loses what it has here */
	if (no == NO_NONE && e->kind == UM_FE_FILE) {
		vm_object_lock_shared(e->object);
		no = e->object->vo_copy != VM_OBJECT_NULL || e->object->shadow != VM_OBJECT_NULL ? NO_COPY :
		    e->object->resident_page_count != 0 ? NO_PAGES : NO_NONE;
		vm_object_unlock(e->object);
	} else if (no == NO_NONE && ubc_pages_resident(g->vp)) {
		no = NO_PAGES;
	}
	if (no != NO_NONE) {
		NO(no);
	}
	const bool paged = no == NO_PAGES;      /* its gate waits for the fs lock, or is still to come. As there: off, not held off */
	/* but a wired page never leaves F: each try would throw out the other pages, and an instruction that needs two of them would never end */
	const bool stuck = paged && ++f->paged >= 64;
	if (paged && !stuck) {
		ret = 0;
	} else if (no != NO_NONE) {
		f->paged = 0;
		os_atomic_or(g->r->fl, UMHFS_FS_HOLD, seq_cst);
	} else if (e->kind == UM_FE_PRIV) {
		if (um_fs_adopt(map, e, COOKIE(f) | UM_FS_PRIV | off, &g->h)) {
			ST(8, 1);
			ST(12, size);
			f->privs++;
			f->grants++;
			f->paged = 0;
			ret = 1;
		} else {
			ST(13, 1);
		}
	} else {
		/* on the list first: an off that comes next finds the pmap */
		um_nreg_take();
		struct um_fs_pm *m = f->pms;
		while (m != NULL && m->pmap != pmap) {
			m = m->next;
		}
		if (m == NULL) {
			g->m->pmap = pmap;
			g->m->next = f->pms;
			f->pms = g->m;
			g->m = NULL;
		}
		um_nreg_drop();
		const vm_prot_t p = e->prot & (write ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ);
		if (um_pmap_fs_map(pmap, e->start, e->end, COOKIE(f) | off, p) == KERN_SUCCESS) {
			ST(write ? 0 : 6, 1);
			ST(write ? 1 : 7, size);
			f->again = 0;
			f->inside = 0;
			f->grants++;
			f->paged = 0;
			ret = 1;
		} else {
			NO(NO_MAP);
		}
	}
	lck_rw_unlock_shared(g->r->rw);
	if (paged) {
		um_fs_off_locked(f, g->r, UM_FW_PAGEIN);
	}
out:
	lck_mtx_unlock(&f->lock);
	return ret;
}

/*
 * No range came of it. The last map may have gone while the file went on, and its VNOP_MNOMAP found nothing to turn off: a file that is on without
 * any range since then goes off here, or it would keep its slot. With one, that range's own end brings a VNOP_MNOMAP. While the DAX window
 * has it mapped it may stay on: um_fs_dax_unmapped comes after that
 */
static void
um_fs_unused(struct um_fs *f, struct umhfs_fs_ref *r)
{
	lck_mtx_lock(&f->lock);
	if (f->state == UM_FS_OPEN) {
		um_nreg_take();
		const bool none = f->pms == NULL;
		um_nreg_drop();
		if (none && !um_dax_vp_mapped(f->vp)) {
			um_fs_off_locked(f, r, UM_FW_UNMAPPED);
		}
	}
	lck_mtx_unlock(&f->lock);
}

int
um_fs_fault(vm_map_t map, uint64_t va, uint32_t access)
{
	struct um_fs_ent e;
	struct umhfs_fs_ref r;
	int ret = 0;

	if (!um_fs_on || map == kernel_map || map != current_map() || (access & UM_PROT_EXEC) || !um_pmap_fs_ok(vm_map_pmap(map)) ||
	    !preemption_enabled() || !ml_get_interrupts_enabled() || current_thread()->vm_map_lock_ctx_held != NULL) {
		return 0;
	}
	va = trunc_page_64(va);
	for (uint32_t tries = 0; tries < 10; tries++) {
		if (um_fs_look(map, va, &e, true) <= 0) {
			return 0;
		}
		if (!um_fs_ent_ok(&e, access)) {
			if (e.plain && !(e.prot & VM_PROT_EXECUTE) && !(e.maxprot & VM_PROT_WRITE) && !um_fs_rd) {
				NO(NO_READONLY);
			}
			(void)vnode_drop(e.vp);
			return 0;
		}
		if (!um_fs_vnode_take(&e)) {
			return 0;
		}
		const bool write = e.kind == UM_FE_FILE && (e.maxprot & VM_PROT_WRITE);
		ret = 0;
		if (umhfs_fs_info(e.vp, &r) != 0 || !r.can || (write && r.ro)) {
			NO(NO_KIND);
		} else {
			struct um_fs_gr g = { .r = &r, .vp = e.vp, .va = va, .access = access, .kind = e.kind };
			g.f = um_fs_prepare(e.vp, &r, write);
			if (g.f != NULL) {
				g.m = kalloc_type(struct um_fs_pm, Z_WAITOK | Z_NOFAIL);
				if (e.kind == UM_FE_PRIV) {
					g.h = um_fs_nobj_new();         /* here: a page-out thread may wait for the fs lock that the grant holds */
					um_pmap_fs_around_wait(vm_map_pmap(map));
					ret = um_fs_locked_ex(map, e.start, e.end, um_fs_grant, &g);
					um_fs_nobj_free(g.h);
				} else {
					ret = um_fs_locked(map, va, um_fs_grant, &g);
				}
				if (g.m != NULL) {
					kfree_type(struct um_fs_pm, g.m);
				}
				if (ret == 0 || (ret == UM_FS_BUSY && tries == 9)) {    /* not at every try */
					um_fs_unused(g.f, &r);
				}
			}
		}
		(void)vnode_put(e.vp);
		if (ret != UM_FS_BUSY) {
			return ret;
		}
		mutex_pause(tries);
	}
	NO(NO_WRITER);          /* perhaps this very thread writes the file, from its own mapping: the normal way, which turns the file off */
	return 0;
}

void
um_fs_open(vm_map_t map, uint64_t start, uint64_t end)
{
	for (uint64_t va = trunc_page_64(start), to = 0; va < end && map == current_map(); va = to) {
		vm_map_ilk_lock_shared(map);
		const vm_map_entry_t e = vm_map_is_sealed(map) ? VM_MAP_ENTRY_NULL : vm_map_lookup(map, va);
		to = e != VM_MAP_ENTRY_NULL ? e->vme_end : 0;
		vm_map_ilk_unlock_shared(map);
		if (to <= va) {
			return;
		}
		ST(18, um_fs_fault(map, va, UM_PROT_READ) != 0);
	}
}

/* where a bad access was: 1: past the last page of the file, 2: the range is gone and nothing is there, 3: inside the file, 0: not on such a range */
static int
um_fs_where(vm_map_t map, uint64_t va, const struct um_fs_ent *e, const struct umhfs_fs_ref *r, bool *priv)
{
	if (um_pmap_fs_at(vm_map_pmap(map), trunc_page_64(va), priv) == 0) {
		return pmap_find_phys(vm_map_pmap(map), va) == 0 ? 2 : 0;
	}
	return e->off + (trunc_page_64(va) - e->start) >= round_page_64(r->size) ? 1 : 3;
}

/*
 * SIGBUS on a file mapping: no page of the file there. Past the last page that is the answer a Mac gives. Inside the file (no space on the host's
 * disk, an I/O error, a file that is no longer as long as we think) XNU's own path finds out and says so: a shared range goes, with the file, and the
 * program touches the page again; a private one gives this page back in vm_fault.
 */
int
um_fs_sigbus(vm_map_t map, uint64_t va)
{
	struct um_fs_ent e;
	struct umhfs_fs_ref r;
	bool priv = false;
	int ret = 0;

	if (!um_fs_on || um_fs_look(map, trunc_page_64(va), &e, true) <= 0 || !um_fs_vnode_take(&e)) {
		return 0;
	}
	if (umhfs_fs_info(e.vp, &r) == 0) {
		/* a truncate changes the host's size first and ours a moment later: let it end. Nothing is held here, a user thread stands at its fault */
		lck_rw_lock_shared(r.rw);
		(void)umhfs_fs_info(e.vp, &r);
		lck_rw_unlock_shared(r.rw);
		ret = um_fs_where(map, va, &e, &r, &priv);
		if (ret == 1) {
			ST(11, 1);
		} else if (ret == 3 && !priv) {
			/* inside: grown again meanwhile, or an error that stays. Only the second one comes back and back */
			struct um_fs *f = os_atomic_load(r.fs, seq_cst);
			if (f == NULL || os_atomic_inc(&f->inside, relaxed) > 16) {
				um_fs_off(e.vp, UMHFS_FS_HOLD, UM_FW_SIGBUS);
			}
			ret = 2;
		}
	}
	(void)vnode_put(e.vp);
	if (ret == 3) {
		ST(16, 1);
		ret = vm_fault(map, trunc_page_64(va), VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_ABORTSAFE, NULL, 0) == KERN_SUCCESS ? 2 : 1;
		if (ret == 1 && thread_should_abort(current_thread())) {
			ret = 2;                /* not an answer about the page */
		}
	}
	return ret;
}

/* The caller may hold n_rwlock (a write(2) from the file's own mapping): never waited for here, and the entry neither */
int
um_fs_copy_failed(vm_map_t map, uint64_t va)
{
	struct um_fs_ent e;
	struct umhfs_fs_ref r;
	bool priv;
	int ret = 0;

	const int k = um_fs_look(map, trunc_page_64(va), &e, false);
	if (k <= 0 || !um_fs_vnode_take(&e)) {
		return k == UM_FE_BUSY ? 2 : 0;
	}
	if (umhfs_fs_info(e.vp, &r) == 0) {
		ret = um_fs_where(map, va, &e, &r, &priv);
		ret = ret == 3 ? 2 : ret;
	}
	(void)vnode_put(e.vp);
	return ret;
}

/* vm_fault_um_around stays away from an entry that a private range may take over (um_pmap_fs_around) */
bool
um_fs_around_begin(vm_map_t map, pmap_t pmap, uint64_t va)
{
	struct um_fs_ent e;

	if (!um_fs_pr) {
		return true;
	}
	um_pmap_fs_around(pmap, 1);
	const int k = um_fs_look(map, va, &e, false);
	if (k > UM_FE_NONE) {
		(void)vnode_drop(e.vp);
	}
	if (k == UM_FE_PRIV || k == UM_FE_BUSY) {
		um_pmap_fs_around(pmap, -1);
		return false;
	}
	return true;
}

void
um_fs_around_end(pmap_t pmap)
{
	if (um_fs_pr) {
		um_pmap_fs_around(pmap, -1);
	}
}

/* ------------------------------------------------------------------ switch, */

void
um_fs_enable(const struct um_slot_ops_b1 *ops)
{
	/* fs_maps is a test op: only the checker asks for it */
	const bool host = ops != NULL && UM_SLOT_OPS_HAS(ops, fs_open) && UM_SLOT_OPS_HAS(ops, fs_close) && UM_SLOT_OPS_HAS(ops, ip_self) &&
	    UM_SLOT_OPS_HAS(ops, ucopy_range);

	if (um_fs_arg == 0 && um_fs_ro_arg == 0 && um_fs_priv_arg == 0) {
		return;
	}
	if (um_ip_on != 0 && host) {
		um_ip_self = ops->ip_self;
	}
	if (um_ip_on == 0 || &umhfs_fs == NULL || umhfs_fs_info == NULL || !host || !um_pmap_fs_possible()) {
		printf("xnu-um: um_fs not possible here (in-process mode %d UMHostFS %d host %d pmap %d): off\n", um_ip_on != 0, &umhfs_fs != NULL,
		    host, um_pmap_fs_possible());
		return;
	}
	thread_call_setup_with_options(&um_fs_jobs_tc, um_fs_jobs_run, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	um_fs_slots = kalloc_type(struct um_fs *, UM_FS_SLOTS, Z_WAITOK | Z_ZERO);
	if (um_fs_slots == NULL) {
		printf("xnu-um: um_fs: no memory: off\n");
		return;
	}
	ops->ucopy_range(um_uc_lo, um_uc_hi, um_uc_fix);
	um_fs_ops = ops;
	um_fs_wr = um_fs_arg != 0;
	um_fs_rd = um_fs_ro_arg != 0;
	um_fs_pr = um_fs_priv_arg != 0 && um_hosted_on;
	um_fs_hooks.copy_at_open = um_fs_pr;    /* so no page-out of a mapped write copies a file up: private ranges come back at the open */
	umhfs_fs = &um_fs_hooks;
	os_atomic_store(&um_fs_on, true, release);
	printf("xnu-um: um_fs on: mappings of unsigned files belong to Linux: shared %d, read-only %d, private %d\n", um_fs_wr,
	    um_fs_rd, um_fs_pr);
}

#if XNU_UM_TESTS
/* differences the checker found: must stay 0 */
enum { UM_FD_NOMAP, UM_FD_EXTRA, UM_FD_PAGES, UM_FD_SIGNED, UM_FD_N };
static uint64_t um_fs_diff[UM_FD_N];
static uint64_t um_fs_craced;   /* looks taken again only because a range was made, and was gone again, between the two */
uint32_t um_pmap_fs_list(pmap_t pmap, struct um_fs_map *out, uint32_t max, um_as_t *as, uint64_t *gen);
int um_fs_stats(char *buf, size_t len);
uint64_t um_fs_file(struct vnode *vp);
int um_fs_check_run(char *buf, size_t len);

int
um_fs_stats(char *buf, size_t len)
{
	static const char *const wn[UM_FW_N] = { "pagein", "strategy", "copy", "exec", "remap", "sign", "loader", "sigbus", "spin", "unmapped", "reclaim",
		"moved", "writer" };
	static const char *const nn[NO_N] = { "none", "flag", "readonly", "kind", "macho", "signed", "disturbed", "pages", "copy", "host", "writer", "map", "size" };
	static const char *const sn[UM_FS_NST] = { "ranges", "bytes", "files_on", "copyup", "copyup_bytes", "pushed", "ro_ranges", "ro_bytes", "priv_ranges",
		"again", "off_max_ns", "past_end", "priv_bytes", "priv_refused", "take_backs", "take_left",
		    "priv_sigbus", "loops", "opened" };
	static const char *const dn[UM_FD_N] = { "nomap", "extra", "pages", "signed" };
	int n = scnprintf(buf, len, "on %d wr %d ro %d priv %d", um_fs_on, um_fs_wr, um_fs_rd, um_fs_pr);

#define PUT(name, v) n += scnprintf(buf + n, len - (size_t)n, " %s %llu", name, (unsigned long long)(v))
	for (int i = 0; i < UM_FS_NST; i++) {
		PUT(sn[i], um_fs_st[i]);
	}
	/* kernel copies on the program's own address; then the ones that went over the stack */
	PUT("copies", um_fs_copies[0]);
	PUT("copies_ended", um_fs_copies[1]);
	PUT("steps", um_fs_copies[2]);
	PUT("steps_ended", um_fs_copies[3]);
	n += scnprintf(buf + n, len - (size_t)n, " | refused:");
	for (int i = 0; i < UM_FS_REF_N; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %llu", (unsigned long long)um_fs_ref[i]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " | off:");
	for (int i = 0; i < UM_FW_N; i++) {
		PUT(wn[i], um_fs_offs[i]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " | no:");
	for (int i = 0; i < NO_N; i++) {
		PUT(nn[i], um_fs_no[i]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " | DIFF:");
	for (int i = 0; i < UM_FD_N; i++) {
		PUT(dn[i], um_fs_diff[i]);
	}
	PUT("raced", um_fs_craced);
#undef PUT
	return n;
}

/* one file, for tests: bits 0-1 the state (UM_FS_*), 4-6 its flags, 32.. how many ranges it ever got. The caller has an iocount */
uint64_t
um_fs_file(struct vnode *vp)
{
	struct umhfs_fs_ref r;
	uint64_t v = 0;

	if (!um_fs_on || umhfs_fs_info(vp, &r) != 0) {
		return 0;
	}
	const uint32_t fl = os_atomic_load(r.fl, seq_cst);
	v = (uint64_t)(fl & 7u) << 4;
	struct um_fs *f = os_atomic_load(r.fs, seq_cst);
	if (f != NULL) {
		lck_mtx_lock(&f->lock);
		v |= f->state | (uint64_t)f->grants << 32;
		lck_mtx_unlock(&f->lock);
	}
	return v;
}

/* join neighbours that continue each other: Linux and the records may cut one range differently */
static uint32_t
um_fs_join(struct um_fs_map *m, uint32_t n)
{
	uint32_t k = 0;

	for (uint32_t i = 0; i < n; i++) {
		if (k != 0 && m[k - 1].end == m[i].va && m[k - 1].prot == m[i].prot && m[k - 1].pa + (m[k - 1].end - m[k - 1].va) == m[i].pa) {
			m[k - 1].end = m[i].end;
		} else {
			m[k++] = m[i];
		}
	}
	return k;
}

#define UM_FC_MAX 256u
bool um_pa_is_dax(uint64_t pa);         /* um_dax.c */
extern uint64_t physmap_base;           /* where the kernel sees a physical address, the window too */

/*
 * XNU's own window (um_dax.c) maps the same files, read-only, and Linux's list can not tell the two apart. Takes out each piece that XNU's page
 * table has page by page from the window, and the kernel's own view of the window, which is in every process of this mode; a range of um_fs has nothing in it, and a private piece is never the window. *out: how many. The rest stays in its order.
 * Not seen: an old mapping of um_fs at an address where the page table now has the window of another file or offset
 */
static uint32_t
um_fs_no_window(pmap_t p, struct um_fs_map *m, uint32_t n, uint32_t *out)
{
	uint32_t k = 0;

	for (uint32_t i = 0; i < n; i++) {
		const uint64_t pa = pmap_find_pa(p, m[i].va);
		bool window = m[i].prot == UM_PROT_READ && !(m[i].pa & UM_FS_PRIV) && um_pa_is_dax(pa);
		for (uint64_t va = m[i].va; window && va < m[i].end; va += PAGE_SIZE) {
			window = pmap_find_pa(p, va) == pa + (va - m[i].va);
		}
		window = window || (m[i].prot == UM_PROT_READ && !(m[i].pa & UM_FS_PRIV) && um_pa_is_dax(m[i].va - physmap_base) &&
		    um_pa_is_dax(m[i].end - 1 - physmap_base));
		if (!window) {
			m[k++] = m[i];
		}
	}
	*out = n - k;
	return k;
}

/*
 * The records against what Linux really maps, both ways, for every process, and each open file against XNU: no page in its object, no signature. A
 * running process can change between the two looks; so the records are taken again, and the look counts only when they did not change and no range was
 * made meanwhile: one that came and went would leave equal records and still be in Linux's list. XNU's own page table can change too:
 * a difference counts when it is still there at the eighth look.
 */
int
um_fs_check_run(char *buf, size_t len)
{
	struct um_fs_map *a = kalloc_data(3 * UM_FC_MAX * sizeof(*a), Z_WAITOK), *b = a + UM_FC_MAX, *h = b + UM_FC_MAX;
	vm_map_t *maps = kalloc_type(vm_map_t, UM_FS_MAPS, Z_WAITOK | Z_NOFAIL);
	uint32_t nm, procs = 0, ranges = 0, busy = 0, over = 0, files = 0, bad = 0, window = 0;
	int n = 0;

	if (a == NULL) {
		n = scnprintf(buf, len, "no memory: bad 1");
		kfree_type(vm_map_t, UM_FS_MAPS, maps);
		return n;
	}
	if (!um_fs_on) {
		n = scnprintf(buf, len, "off");
		goto out;
	}
	if (!UM_SLOT_OPS_HAS(um_fs_ops, fs_maps)) {             /* a host without test ops: nothing was checked, so no "bad" figure */
		n = scnprintf(buf, len, "no host op");
		goto out;
	}
	struct um_tasks ts;
	um_tasks_take(&ts, "um_fs_check_run");
	nm = um_fs_maps(&ts, maps, UM_FS_MAPS);
	um_tasks_put(&ts);                      /* no lock held here */
	for (uint32_t i = 0; i < nm; i++) {
		const pmap_t p = vm_map_pmap(maps[i]);
		bool same = false;
		uint32_t na = 0, an = 0, hn = 0, w = 0;
		int64_t nh = 0;
		for (int t = 0; t < 8 && !same; t++) {
			um_as_t as, as2;
			uint64_t g, g2;
			na = um_pmap_fs_list(p, a, UM_FC_MAX, &as, &g);
			if (as == 0) {
				break;
			}
			nh = um_fs_ops->fs_maps(as, h, UM_FC_MAX);
			const uint32_t nb = um_pmap_fs_list(p, b, UM_FC_MAX, &as2, &g2);
			same = nh >= 0 && as == as2 && na == nb && memcmp(a, b, MIN(na, UM_FC_MAX) * sizeof(*a)) == 0;
			um_fs_craced += same && g != g2;
			same = same && g == g2;
			if (same && na <= UM_FC_MAX && nh <= UM_FC_MAX) {
				an = um_fs_join(a, na);
				hn = um_fs_join(h, um_fs_no_window(p, h, (uint32_t)nh, &w));
				same = t == 7 || (an == hn && memcmp(a, h, an * sizeof(*a)) == 0);
			}
			if (!same) {
				mutex_pause(t);
			}
		}
		vm_map_deallocate(maps[i]);
		if (!same) {
			busy += na != 0;
			continue;
		}
		if (na > UM_FC_MAX || nh > UM_FC_MAX) {
			over++;
			continue;
		}
		procs += na != 0;
		ranges += na;
		window += w;
		uint32_t x = 0, y = 0;
		while (x < an || y < hn) {
			if (x < an && y < hn && memcmp(&a[x], &h[y], sizeof(*a)) == 0) {
				x++;
				y++;
				continue;
			}
			const bool rec = y >= hn || (x < an && a[x].va <= h[y].va);
			const struct um_fs_map *m = rec ? &a[x] : &h[y];
			um_fs_diff[rec ? UM_FD_NOMAP : UM_FD_EXTRA]++;
			if (bad++ < 4) {
				n += scnprintf(buf + n, len - (size_t)n, "%s 0x%llx-0x%llx pa 0x%llx prot %llu; ", rec ? "NOT-IN-LINUX" : "NOT-IN-RECORDS",
				    (unsigned long long)m->va, (unsigned long long)m->end, (unsigned long long)m->pa, (unsigned long long)m->prot);
			}
			if (rec) {
				x++;
			} else {
				y++;
			}
		}
	}
	lck_mtx_lock(&um_fs_slots_lock);
	for (uint32_t s = 0; s < UM_FS_SLOTS; s++) {
		struct um_fs *f = um_fs_slots[s];
		if (f == NULL || !lck_mtx_try_lock(&f->lock)) {
			continue;               /* on its way on or off */
		}
		struct umhfs_fs_ref r;
		/* a truncate inside a page puts an empty page into the object for a moment, with n_rwlock held exclusive */
		if (f->state != UM_FS_OPEN || umhfs_fs_info(f->vp, &r) != 0 || !lck_rw_try_lock_shared(r.rw)) {
			lck_mtx_unlock(&f->lock);
			continue;
		}
		files++;
		/* pages: only a gate that waits for this very lock may have put one there; it is seen as such the second time */
		if (ubc_pages_resident(f->vp)) {
			lck_rw_unlock_shared(r.rw);
			lck_mtx_unlock(&f->lock);
			mutex_pause(2);
			if (um_fs_slots[s] == f && lck_mtx_try_lock(&f->lock)) {
				if (f->state == UM_FS_OPEN && umhfs_fs_info(f->vp, &r) == 0 && lck_rw_try_lock_shared(r.rw)) {
					if (ubc_pages_resident(f->vp)) {
						um_fs_diff[UM_FD_PAGES]++;
						bad++;
					}
					lck_rw_unlock_shared(r.rw);
				}
				lck_mtx_unlock(&f->lock);
			}
			continue;
		}
		if (ubc_get_cs_blobs(f->vp) != NULL) {
			um_fs_diff[UM_FD_SIGNED]++;
			bad++;
		}
		lck_rw_unlock_shared(r.rw);
		lck_mtx_unlock(&f->lock);
	}
	lck_mtx_unlock(&um_fs_slots_lock);
	n += scnprintf(buf + n, len - (size_t)n, "procs %u ranges %u window %u files %u busy %u over %u bad %u", procs, ranges, window,
	    files, busy, over, bad);
out:
	kfree_type(vm_map_t, UM_FS_MAPS, maps);
	kfree_data(a, 3 * UM_FC_MAX * sizeof(*a));
	return n;
}
#endif /* XNU_UM_TESTS */
