/*
 * xnu-um hostfs: host-directory filesystem backend (Linux host side).
 *
 * - Handles are O_PATH file descriptors plus cached identity (dev, ino, host type). A regular file's handle
 *   becomes its data fd once it has one and no op holds it (hnode_settle): one host fd per open file.
 * - Every guest lookup is ONE path component resolved relative to a directory handle with
 *   openat2(RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS [| RESOLVE_NO_XDEV]) and
 *   O_NOFOLLOW, so the host never follows a guest symlink; XNU's namei resolves symlinks itself
 *   through hfs_readlink. ".." at the export root returns the root.
 * - Darwin metadata the host cannot represent for an unprivileged user (owner, setuid/sticky perms,
 *   st_flags, btime, device-node type + rdev) lives in the xattr user.xnu-um.meta.
 * - Darwin xattrs live in user.xnu-um.x.<name>; large values in a sidecar store
 *   <export>/.xnu-um/xattr/<id> referenced by user.xnu-um.r.<name>.
 * - Linux has no user.* xattrs on symlinks: their metadata is in <export>/.xnu-um/link (see link_store).
 * - Optional case-insensitive mode with a per-directory folded-name cache.
 * All results: >= 0 success, < 0 = -(Darwin errno).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "inproc.h"
#include "um_sighold.h"
#include "hostfs.h"
#include "hostfs_darwin.h"
#include "hostfs_internal.h"


#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#ifndef SYS_renameat2
#if defined(__x86_64__)
#define SYS_renameat2 316
#else
#define SYS_renameat2 276
#endif
#endif
#ifndef RESOLVE_NO_XDEV
#define RESOLVE_NO_XDEV       0x01
#define RESOLVE_NO_MAGICLINKS 0x02
#define RESOLVE_NO_SYMLINKS   0x04
#define RESOLVE_BENEATH       0x08
#endif
struct hfs_open_how {
	uint64_t flags, mode, resolve;
};
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#define RENAME_EXCHANGE  (1 << 1)
#endif
#define HOSTFS_XA_RW "user.xnu-um.rw"   /* sealed exports: directory starts a writable subtree */

/* ------------------------------------------------------------------ exports */

struct hexport {
	int      used;
	int      rootfd;           /* O_PATH|O_DIRECTORY on the export root */
	uint64_t dev, ino;         /* identity of the export root */
	uint64_t mnt_id;           /* statx stx_mnt_id of the export root (mnt_ok: the host reports it) */
	int      mnt_ok;
	int      storefd;          /* O_PATH on <root>/.xnu-um/xattr, -1 until first use */
	atomic_int linkfd;         /* O_PATH on <root>/.xnu-um/link, -1 not looked for yet, -2 there is none */
	uint32_t tree_id;          /* fixed at hostfs_export_add (hostfs_statfs reports it) */
	struct hostfs_export_opts o;
};

static struct hexport g_exp[HOSTFS_MAX_EXPORTS];
static uint32_t g_tree_next;   /* last tree id handed out (under g_exp_lock); ids are never reused */
static pthread_mutex_t g_exp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_xattr_lock = PTHREAD_MUTEX_INITIALIZER;   /* sidecar store consistency */
static atomic_int g_no_openat2;                                    /* 1 after openat2 returned ENOSYS */
static int g_trace_sealed;                                         /* XNU_UM_HOSTFS_TRACE_SEALED set (export_add) */
static int g_trace_err;                                            /* XNU_UM_HOSTFS_TRACE_ERR set (export_add) */
static FILE *g_trace_lookup;                                       /* XNU_UM_HOSTFS_TRACE_LOOKUP=<file> (export_add) */
static pthread_mutex_t g_trace_lookup_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_trace_io;                                             /* XNU_UM_HOSTFS_TRACE_IO set: R/W lines too */
static void
trace_lookup_flush(void)
{
	pthread_mutex_lock(&g_trace_lookup_lock);
	fflush(g_trace_lookup);
	pthread_mutex_unlock(&g_trace_lookup_lock);
}

/*
 * Pre-size the process fd table once (XNU_UM_HOSTFS_FDTABLE=<slots>, default 32768, in-process mode 65536, 0 = off). Every vnode holds an
 * O_PATH fd, so a boot grows the table through 128, 256, ..., 16384 slots. In a multithreaded process each Linux
 * expand_fdtable() waits for an RCU grace period (synchronize_rcu), and the lookup that triggers it stalls for
 * that long: 74-117 ms at each power of two on this host, 7 stalls (~0.65 s) before the shell on a text boot.
 * Opening one fd at slot N-1 and closing it grows the table once; a table never shrinks, and fork copies only up to
 * the highest open fd. Costs about 8 bytes of kernel memory per slot (256 KiB at 32768). It runs from a constructor,
 * before main() starts any thread, so this one expansion needs no grace period either (from hostfs_export_add it
 * took 90 ms: the host is multithreaded by then). In-process mode: a desktop has 42,000 descriptors, and all guest processes share this table. hostfs_export_add calls it again as a fallback (a no-op once done).
 */
static uint64_t mono_ns(void);

static void
fdtable_presize(void)
{
	static int done;
	const char *s = getenv("XNU_UM_HOSTFS_FDTABLE");
	const char *ip = getenv("XNU_UM_INPROC");       /* as um_ip_init: um_ip_on is not set yet */
	long want = s ? strtol(s, NULL, 0) : ip && *ip == '1' ? 65536 : 32768;
	struct rlimit rl;
	int fd, hi;
	uint64_t t0;
	if (done || want <= 1 || getrlimit(RLIMIT_NOFILE, &rl) != 0) {
		return;
	}
	done = 1;
	if (rl.rlim_cur < rl.rlim_max) {
		rl.rlim_cur = rl.rlim_max;   /* as hostfs_export_add does: every vnode holds up to 2 fds */
		(void)setrlimit(RLIMIT_NOFILE, &rl);
	}
	if (rl.rlim_cur != RLIM_INFINITY && (rlim_t)want > rl.rlim_cur) {
		want = (long)rl.rlim_cur;
	}
	t0 = mono_ns();
	fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		return;
	}
	hi = fcntl(fd, F_DUPFD_CLOEXEC, (int)(want - 1));
	if (hi >= 0) {
		close(hi);
	} else {
		fprintf(stderr, "hostfs: fd table not pre-sized to %ld slots: errno %d\n", want, errno);
	}
	close(fd);
	if (getenv("XNU_UM_HOSTFS_FDTABLE_LOG")) {
		fprintf(stderr, "hostfs: fd table pre-sized to %ld slots (fd %d, %.1f ms)\n", want, hi,
		    (double)(mono_ns() - t0) / 1e6);
	}
}

__attribute__((constructor)) static void
fdtable_presize_ctor(void)
{
	fdtable_presize();
}

/* ------------------------------------------------------------------ fd reserve */

/*
 * hostfs counts the fds its handles hold (an hnode's fd, iofd and retired_fd) in g_hfd and keeps them below the
 * open-file limit minus a reserve of max(4096, limit/8), so the rest of the process (address spaces, rings, sockets)
 * can still open fds when the guest holds many vnodes: a host process that ran out of fds panicked the guest at its
 * next process creation (as_create). A handle fd beyond the cap is refused with ENFILE; fds already held are never
 * closed for it. The limit is the soft RLIMIT_NOFILE (hostfs_export_add raises it to the hard limit), re-read every
 * 256 handle fd attempts and on every refusal, so a runtime change (prlimit) takes effect. Not counted: fds an op opens
 * and closes itself (a few per worker thread, inside the reserve) and export root fds (HOSTFS_MAX_EXPORTS at most).
 * The guest holds at most 2 x kern.maxvnodes (cap 24576) handle fds.
 */
#define HFD_RESERVE_MIN 4096
#define HFD_BOOT_NEED   49152          /* 2 x the guest's vnode cap */

static _Atomic int64_t g_hfd;          /* fds held by handles */
static _Atomic int64_t g_hfd_cap = INT64_MAX;
static _Atomic int64_t g_hfd_lim = -1;
static _Atomic uint64_t g_hfd_tick, g_hfd_refused;
static _Atomic int g_hfd_said;

static int64_t
hfd_cap_of(rlim_t lim, int64_t *res)
{
	int64_t l, r;
	if (lim == RLIM_INFINITY || lim > (rlim_t)(INT64_MAX / 2)) {
		*res = 0;
		return INT64_MAX;
	}
	l = (int64_t)lim;
	r = l / 8 > HFD_RESERVE_MIN ? l / 8 : HFD_RESERVE_MIN;
	*res = r;
	return l > r ? l - r : 0;
}

/* re-read the limit; returns the cap now in force */
static int64_t
hfd_reread(void)
{
	struct rlimit rl;
	int64_t res, cap;
	if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
		return atomic_load(&g_hfd_cap);
	}
	cap = hfd_cap_of(rl.rlim_cur, &res);
	atomic_store(&g_hfd_lim, rl.rlim_cur == RLIM_INFINITY ? -1 : (int64_t)rl.rlim_cur);
	atomic_store(&g_hfd_cap, cap);
	return cap;
}

/* take a slot for one new handle fd before keeping it: 0, or -1 (at the cap: refused, nothing taken) */
static int
hfd_take(void)
{
	int64_t cap = atomic_load_explicit(&g_hfd_cap, memory_order_relaxed), was;
	if ((atomic_fetch_add_explicit(&g_hfd_tick, 1, memory_order_relaxed) & 255) == 255) {
		cap = hfd_reread();
	}
	was = atomic_fetch_add(&g_hfd, 1);
	if (was < cap || was < (cap = hfd_reread())) {
		return 0;
	}
	atomic_fetch_sub(&g_hfd, 1);
	atomic_fetch_add_explicit(&g_hfd_refused, 1, memory_order_relaxed);
	if (!atomic_exchange(&g_hfd_said, 1)) {
		fprintf(stderr, "hostfs: handle fds reached the cap of %lld (open-file limit %lld minus the reserve): new "
		    "handles get ENFILE until the guest closes some; fds already open stay open\n", (long long)cap,
		    (long long)atomic_load(&g_hfd_lim));
	}
	return -1;
}

static void
hfd_drop(int k)
{
	atomic_fetch_sub(&g_hfd, k);
}

/* at hostfs_export_add, after the soft limit went up to the hard limit: the cap, and one line if it is short */
static void
hfd_init(void)
{
	static _Atomic int warned;
	struct rlimit rl;
	int64_t res, cap = hfd_reread();
	if (cap < HFD_BOOT_NEED && getrlimit(RLIMIT_NOFILE, &rl) == 0 && !atomic_exchange(&warned, 1)) {
		(void)hfd_cap_of(rl.rlim_cur, &res);
		fprintf(stderr, "hostfs: warning: the open-file limit %llu leaves %lld fds for hostfs handles after the "
		    "reserve of %lld, and a guest can hold up to %d (2 x its vnode cap): lookups may fail with ENFILE; "
		    "raise the hard limit (docker run --ulimit nofile=262144:262144)\n", (unsigned long long)rl.rlim_cur,
		    (long long)cap, (long long)res, HFD_BOOT_NEED);
	}
}

int64_t
hostfs_handle_fds(void)
{
	return atomic_load(&g_hfd);
}

uint64_t
hostfs_fd_refusals(void)
{
	return atomic_load(&g_hfd_refused);
}

/* ------------------------------------------------------------------ handles */

struct hnode {
	int      refs;             /* 1 for "open" + 1 per in-flight op */
	int      fd;               /* O_PATH (or a real fd for files we created; or fd_rd; or fd_io) */
	int      fd_io;            /* regular files: fd is the data fd, 1 O_RDONLY, 2 O_RDWR (0: it is not) */
	int      closed;           /* hostfs_close took the "open" reference (under g_tab_lock) */
	int      fd_rd;            /* fd is an O_RDONLY directory fd (lookup with UM_HFS_LOOKUP_DIRHINT): it is also
	                              the listing fd (no iofd) and xattrs are read through it, not /proc/self/fd */
	int      iofd;             /* real fd for data / getdents, -1 until needed */
	int      iofd_rw;
	int      retired_fd;       /* previous read-only iofd after an upgrade to rw */
	uint32_t exp;
	uint32_t hmode;            /* host st_mode at open (type is what matters) */
	uint32_t writable;         /* sealed exports: 1 inside a user.xnu-um.rw subtree (always 1 otherwise), or
	                              HN_WR_LAZY: a regular file outside one, own mark not read yet (node_ro reads it) */
	uint64_t dev, ino;
	int      io_traced;        /* XNU_UM_HOSTFS_TRACE_IO: the P line for this node is out */
	pthread_mutex_t lk;
};

#define HN_WR_LAZY 2u

static struct hnode **g_tab;
static uint32_t *g_gen;
static uint32_t g_cap, g_hint;
static uint64_t g_open;
static pthread_mutex_t g_tab_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t
derr(int linux_errno)
{
	return -(int64_t)hostfs_errno_l2d(linux_errno);
}

static void
procpath(int fd, char out[40])
{
	snprintf(out, 40, "/proc/self/fd/%d", fd);
}

static void
hnode_free(struct hnode *n)
{
	int k = 0;
	if (n->iofd >= 0) {
		close(n->iofd);
		k++;
	}
	if (n->retired_fd >= 0) {
		close(n->retired_fd);
		k++;
	}
	if (n->fd >= 0) {
		close(n->fd);
		k++;
	}
	if (k) {
		hfd_drop(k);
	}
	pthread_mutex_destroy(&n->lk);
	free(n);
}

/* takes ownership of fd */
static int64_t
handle_new(int fd, uint32_t exp, uint32_t hmode, uint64_t dev, uint64_t ino, uint32_t wr, int fd_rd, um_hfd_t *out)
{
	struct hnode *n;
	uint32_t i;
	if (hfd_take() < 0) {
		close(fd);
		return -D_ENFILE;
	}
	n = calloc(1, sizeof(*n));
	if (!n) {
		close(fd);
		hfd_drop(1);
		return -D_ENOMEM;
	}
	n->refs = 1;
	n->fd = fd;
	n->fd_rd = fd_rd;
	n->iofd = -1;
	n->retired_fd = -1;
	n->exp = exp;
	n->hmode = hmode;
	n->writable = wr;
	n->dev = dev;
	n->ino = ino;
	pthread_mutex_init(&n->lk, NULL);

	pthread_mutex_lock(&g_tab_lock);
	for (i = 0; i < g_cap; i++) {
		uint32_t j = (g_hint + i) % g_cap;
		if (!g_tab[j]) {
			i = j;
			goto found;
		}
	}
	{
		uint32_t ncap = g_cap ? g_cap * 2 : 1024;
		struct hnode **nt = realloc(g_tab, ncap * sizeof(*nt));
		uint32_t *ng;
		if (!nt) {
			goto nomem;
		}
		g_tab = nt;
		ng = realloc(g_gen, ncap * sizeof(*ng));
		if (!ng) {
			goto nomem;
		}
		g_gen = ng;
		memset(g_tab + g_cap, 0, (ncap - g_cap) * sizeof(*nt));
		memset(g_gen + g_cap, 0, (ncap - g_cap) * sizeof(*ng));
		i = g_cap;
		g_cap = ncap;
	}
found:
	g_tab[i] = n;
	g_gen[i] = (g_gen[i] + 1) & 0x7fffffffu;
	if (g_gen[i] == 0) {
		g_gen[i] = 1;
	}
	g_hint = i + 1;
	g_open++;
	*out = (um_hfd_t)(((uint64_t)g_gen[i] << 32) | (uint64_t)(i + 1));
	pthread_mutex_unlock(&g_tab_lock);
	return 0;
nomem:
	pthread_mutex_unlock(&g_tab_lock);
	hnode_free(n);
	return -D_ENOMEM;
}

static struct hnode *
hget(um_hfd_t h)
{
	struct hnode *n = NULL;
	uint64_t v = (uint64_t)h;
	uint32_t idx = (uint32_t)(v & 0xffffffffu), gen = (uint32_t)(v >> 32);
	if (h <= 0 || idx == 0) {
		return NULL;
	}
	pthread_mutex_lock(&g_tab_lock);
	if (idx - 1 < g_cap && g_tab[idx - 1] && g_gen[idx - 1] == gen) {
		n = g_tab[idx - 1];
		n->refs++;
	}
	pthread_mutex_unlock(&g_tab_lock);
	return n;
}

/*
 * called under g_tab_lock when only the "open" reference is left, so no op holds the node and none can start
 * (hget takes the same lock). A regular file's data fd becomes its handle fd and the old handle (the O_PATH fd, or
 * the read-only data fd after a write opened a read-write one) is closed, and so is a retired read-only fd: one host
 * fd per open file instead of two or three. Any fd of the file serves as the handle: for a regular file the rest of
 * this file uses n->fd only through /proc/self/fd paths, AT_EMPTY_PATH calls and statx, which work the same on an
 * O_PATH fd and on an opened one (an open through /proc/self/fd checks the file's permissions, never the fd's mode,
 * and works on an unlinked or renamed file). DAX dups share the open file, so they are unaffected. hostfs has no
 * POSIX record locks that a close could drop. Returns the number of fds in out[] the caller closes after unlocking.
 */
static int
hnode_settle(struct hnode *n, int out[2])
{
	int k = 0;
	if (n->retired_fd >= 0) {
		out[k++] = n->retired_fd;
		n->retired_fd = -1;
	}
	if (n->iofd >= 0 && S_ISREG(n->hmode)) {
		out[k++] = n->fd;
		n->fd = n->iofd;
		n->fd_io = n->iofd_rw ? 2 : 1;
		n->iofd = -1;
		n->iofd_rw = 0;
	}
	return k;
}

static void
hput(struct hnode *n)
{
	int last, k = 0, cl[2];
	pthread_mutex_lock(&g_tab_lock);
	last = (--n->refs == 0);
	if (n->refs == 1 && !n->closed && (n->retired_fd >= 0 || (n->iofd >= 0 && S_ISREG(n->hmode)))) {
		k = hnode_settle(n, cl);
	}
	pthread_mutex_unlock(&g_tab_lock);
	if (k) {
		for (int i = 0; i < k; i++) {
			close(cl[i]);
		}
		hfd_drop(k);
	}
	if (last) {
		hnode_free(n);
	}
}

int64_t
UM_HCALL hostfs_close(um_hfd_t h)
{
	uint64_t v = (uint64_t)h;
	uint32_t idx = (uint32_t)(v & 0xffffffffu), gen = (uint32_t)(v >> 32);
	struct hnode *n = NULL;
	int last = 0;
	if (h <= 0 || idx == 0) {
		return -D_EBADF;
	}
	pthread_mutex_lock(&g_tab_lock);
	if (idx - 1 < g_cap && g_tab[idx - 1] && g_gen[idx - 1] == gen) {
		n = g_tab[idx - 1];
		g_tab[idx - 1] = NULL;
		g_open--;
		n->closed = 1;
		last = (--n->refs == 0);
	}
	pthread_mutex_unlock(&g_tab_lock);
	if (!n) {
		return -D_EBADF;
	}
	if (last) {
		hnode_free(n);
	}
	return 0;
}

int
hostfs_uses_openat2(void)
{
	return !atomic_load(&g_no_openat2);
}

uint64_t
hostfs_open_handles(void)
{
	uint64_t r;
	pthread_mutex_lock(&g_tab_lock);
	r = g_open;
	pthread_mutex_unlock(&g_tab_lock);
	return r;
}

static struct hexport *
nexp(struct hnode *n)
{
	return &g_exp[n->exp];
}

static int
is_root(struct hnode *n)
{
	struct hexport *e = nexp(n);
	return n->dev == e->dev && n->ino == e->ino;
}

static uint32_t rw_mark(int fd);

/*
 * 1 if mutating 'n' (its data, attributes, xattrs or, for a directory, its entries) is refused.
 * XNU_UM_HOSTFS_TRACE_SEALED=1 logs every refusal caused by sealed=1 (op, host path) to stderr.
 */
static int
node_ro(struct hnode *n, const char *op)
{
	struct hexport *e = nexp(n);
	if (e->o.read_only) {
		return 1;
	}
	if (!e->o.sealed) {
		return 0;
	}
	uint32_t w = __atomic_load_n(&n->writable, __ATOMIC_RELAXED);
	if (w == HN_WR_LAZY) {
		/* the mark of a regular file only matters for a mutation: read it here, once, not at every lookup */
		w = rw_mark(n->fd);
		__atomic_store_n(&n->writable, w, __ATOMIC_RELAXED);
	}
	if (w) {
		return 0;
	}
	if (g_trace_sealed && op) {
		char pp[40], path[4096];
		ssize_t l;
		snprintf(pp, sizeof(pp), "/proc/self/fd/%d", n->fd);
		l = readlink(pp, path, sizeof(path) - 1);
		path[l > 0 ? l : 0] = 0;
		fprintf(stderr, "hostfs: sealed: EROFS %s %s\n", op, path);
	}
	return 1;
}

/* ------------------------------------------------------------------ low-level helpers */

static int
xstatx(int fd, struct statx *st)
{
	return statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW,
	           STATX_BASIC_STATS | STATX_BTIME | STATX_MNT_ID, st);
}

/* open one component below dirfd; never follows symlinks; returns fd or -errno (Linux) */
static int
open_beneath(struct hexport *e, int dirfd, const char *name, int flags, mode_t mode)
{
	int fd;
	if (!atomic_load(&g_no_openat2)) {
		struct hfs_open_how how;
		memset(&how, 0, sizeof(how));
		how.flags = (uint64_t)(flags | O_NOFOLLOW | O_CLOEXEC);
		how.mode = (flags & O_CREAT) ? mode : 0;
		how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS |
		    (e->o.allow_xdev ? 0 : RESOLVE_NO_XDEV);
		fd = (int)syscall(SYS_openat2, dirfd, name, &how, sizeof(how));
		if (fd >= 0) {
			return fd;
		}
		if (errno != ENOSYS) {
			/* RESOLVE_NO_SYMLINKS reports a trailing symlink with ELOOP only without O_PATH;
			   with O_PATH|O_NOFOLLOW the link itself is returned. */
			return -errno;
		}
		atomic_store(&g_no_openat2, 1);
	}
	/* Fallback (kernel < 5.6 or emulator without openat2): 'name' is a validated single
	   component, O_NOFOLLOW stops a trailing symlink, so nothing can escape. */
	fd = openat(dirfd, name, flags | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) {
		return -errno;
	}
	if (!e->o.allow_xdev) {
		struct statx st;
		if (xstatx(fd, &st) == 0 && makedev(st.stx_dev_major, st.stx_dev_minor) != e->dev) {
			close(fd);
			return -EXDEV;
		}
	}
	return fd;
}

/*
 * lookup's open of one component: a plain openat(O_PATH|O_NOFOLLOW). 'name' passed hostfs_name_ok and is not "." or
 * "..", so it is a single component that cannot leave dirfd, and O_NOFOLLOW returns a trailing symlink itself, as
 * open_beneath does. The one thing openat2 adds here is RESOLVE_NO_XDEV: wrap_fd (chk_mnt) compares the mount id
 * instead. A name that does not exist costs ~3 us this way against ~4.5-5.5 us with openat2 on an overlayfs export
 * (scratch lkbench, 20k names); about 40% of the lookups of a boot are such misses.
 */
static int
lookup_open(int dirfd, const char *name)
{
	int fd = openat(dirfd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	return fd >= 0 ? fd : -errno;
}

static int
meta_get_fd(int fd, uint32_t hmode, struct hostfs_meta *m)
{
	char pp[40], buf[256];
	ssize_t r;
	memset(m, 0, sizeof(*m));
	if (!S_ISREG(hmode) && !S_ISDIR(hmode)) {
		return 0;           /* symlinks: link_meta_get */
	}
	procpath(fd, pp);
	r = getxattr(pp, HOSTFS_XA_META, buf, sizeof(buf));
	if (r < 0) {
		return (errno == ENODATA || errno == ENOTSUP) ? 0 : -errno;
	}
	if (hostfs_meta_decode(buf, (size_t)r, m) != 0) {
		memset(m, 0, sizeof(*m));   /* malformed: fall back to host values */
	}
	return 0;
}

/* sealed exports: 1 if 'fd' (directory or regular file) carries HOSTFS_XA_RW (starts a writable subtree) */
static uint32_t
rw_mark(int fd)
{
	char pp[40];
	procpath(fd, pp);
	return getxattr(pp, HOSTFS_XA_RW, NULL, 0) >= 0;
}

/* rw_mark for an fd that is not O_PATH (fd_rd nodes): fgetxattr, no /proc/self/fd walk */
static uint32_t
rw_mark_rdfd(int fd)
{
	return fgetxattr(fd, HOSTFS_XA_RW, NULL, 0) >= 0;
}

static int
meta_put_fd(int fd, const struct hostfs_meta *m)
{
	char pp[40], buf[256];
	int len = hostfs_meta_encode(m, buf, sizeof(buf));
	if (len < 0) {
		return -EOVERFLOW;
	}
	procpath(fd, pp);
	if (UM_SIGHELD(setxattr(pp, HOSTFS_XA_META, buf, (size_t)len, 0)) < 0) {   /* may copy the file up: um_sighold.h */
		return -errno;
	}
	return 0;
}

/* meta_get_fd for a regular file's fd opened for I/O (not O_PATH): fgetxattr, no /proc/self/fd path walk */
static int
meta_get_iofd(int fd, struct hostfs_meta *m)
{
	char buf[256];
	ssize_t r;
	memset(m, 0, sizeof(*m));
	r = fgetxattr(fd, HOSTFS_XA_META, buf, sizeof(buf));
	if (r < 0) {
		return (errno == ENODATA || errno == ENOTSUP) ? 0 : -errno;
	}
	if (hostfs_meta_decode(buf, (size_t)r, m) != 0) {
		memset(m, 0, sizeof(*m));
	}
	return 0;
}

/* meta_put_fd for an fd opened for I/O (not O_PATH): fsetxattr, no /proc/self/fd path walk */
static int
meta_put_iofd(int fd, const struct hostfs_meta *m)
{
	char buf[256];
	int len = hostfs_meta_encode(m, buf, sizeof(buf));
	if (len < 0) {
		return -EOVERFLOW;
	}
	if (UM_SIGHELD(fsetxattr(fd, HOSTFS_XA_META, buf, (size_t)len, 0)) < 0) {
		return -errno;
	}
	return 0;
}

static int64_t
ts_ns(const struct statx_timestamp *t)
{
	return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec;
}

/*
 * Metadata of symlinks. Linux allows no user.* xattrs on them, so the record (the text of HOSTFS_XA_META) is in
 * <export>/.xnu-um/link, as the target of a symlink named "<inode>.<birth time>": one call reads it, and a rename
 * replaces it whole, so no lock is needed. Linux may give a freed inode number to a new symlink within one tick of its
 * clock, so with the same birth time too: a create here drops what it finds under the new name, and whoever removes the
 * last name keeps the symlink open until its record is gone, so the number is not free before that. Only a symlink that
 * the host itself makes can get a record of one that the host removed in the same tick. A symlink without a record has
 * the export's default owner and mode 0755. Returns the folder's fd or -errno; only with create is a missing one made.
 */
static int
link_store(struct hexport *e, int create)
{
	int d, x, er, was = atomic_load(&e->linkfd);
	if (was >= 0) {
		return was;
	}
	if (was == -2 && !create) {
		return -ENOENT;
	}
	if (create) {
		(void)mkdirat(e->rootfd, HOSTFS_STORE_DIR, 0700);
	}
	d = openat(e->rootfd, HOSTFS_STORE_DIR, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	er = errno;
	x = -1;
	if (d >= 0) {
		if (create) {
			(void)mkdirat(d, "link", 0700);
		}
		x = openat(d, "link", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		er = errno;
		close(d);
	}
	if (x < 0) {
		if (er == ENOENT) {
			was = -1;
			(void)atomic_compare_exchange_strong(&e->linkfd, &was, -2);
		}
		return -er;
	}
	was = atomic_load(&e->linkfd);
	while (was < 0 && !atomic_compare_exchange_weak(&e->linkfd, &was, x)) {
	}
	if (was >= 0) {
		close(x);                       /* another thread was first */
		return was;
	}
	if (create) {
		for (uint32_t i = 0; i < HOSTFS_MAX_EXPORTS; i++) {
			int none = -2;          /* other exports of this folder look again */
			if (g_exp[i].used && g_exp[i].dev == e->dev && g_exp[i].ino == e->ino) {
				(void)atomic_compare_exchange_strong(&g_exp[i].linkfd, &none, -1);
			}
		}
	}
	return x;
}

#define LINK_NAME 48
/* the record's name; 0 if the host file system keeps no birth time: such symlinks have no record */
static int
link_name(const struct statx *st, char nm[LINK_NAME])
{
	if (!(st->stx_mask & STATX_BTIME)) {
		return 0;
	}
	snprintf(nm, LINK_NAME, "%llx.%llx", (unsigned long long)st->stx_ino, (unsigned long long)ts_ns(&st->stx_btime));
	return 1;
}

/* 0, also without a record (m is empty then), or -errno when it could not be read: not to be taken for "no record" */
static int
link_meta_get(struct hexport *e, const struct statx *st, struct hostfs_meta *m)
{
	char nm[LINK_NAME], buf[256];
	ssize_t r;
	int s;
	memset(m, 0, sizeof(*m));
	if (!link_name(st, nm)) {
		return 0;
	}
	s = link_store(e, 0);
	r = s < 0 ? s : readlinkat(s, nm, buf, sizeof(buf));
	if (r < 0) {
		int er = s < 0 ? -s : errno;
		/* none there, or something of the host's own in its place */
		return er == ENOENT || er == ENOTDIR || er == ELOOP || er == EACCES || er == EINVAL ? 0 : -er;
	}
	if (hostfs_meta_decode(buf, (size_t)r, m) != 0) {
		memset(m, 0, sizeof(*m));
	}
	return 0;
}

static void
link_meta_drop(struct hexport *e, const struct statx *st)
{
	char nm[LINK_NAME];
	int s = link_store(e, 0);
	if (s >= 0 && link_name(st, nm)) {
		(void)unlinkat(s, nm, 0);
	}
}

static int
link_meta_put(struct hexport *e, const struct statx *st, const struct hostfs_meta *m)
{
	static _Atomic unsigned tmpno;
	static _Atomic int said;
	char nm[LINK_NAME], tmp[LINK_NAME], buf[256];
	int er, len, s;
	s = link_name(st, nm) ? link_store(e, 1) : -ENOTSUP;
	if (s < 0) {
		/* nowhere to keep it (a read-only export root, no birth times): accepted, the defaults stay */
		if (!atomic_exchange(&said, 1)) {
			fprintf(stderr, "hostfs: owner and mode of symbolic links are not kept in this folder (%s)\n", strerror(-s));
		}
		return 0;
	}
	len = hostfs_meta_encode(m, buf, sizeof(buf) - 1);
	if (len < 0) {
		return -EOVERFLOW;
	}
	buf[len] = 0;
	if (symlinkat(buf, s, nm) == 0) {
		return 0;
	}
	if (errno != EEXIST) {
		return -errno;
	}
	snprintf(tmp, sizeof(tmp), "t%d.%u", (int)getpid(), atomic_fetch_add(&tmpno, 1));
	(void)unlinkat(s, tmp, 0);              /* left by an earlier run that was ended here */
	if (symlinkat(buf, s, tmp) < 0) {
		return -errno;
	}
	if (renameat(s, tmp, s, nm) < 0) {
		er = errno;
		(void)unlinkat(s, tmp, 0);
		return -er;
	}
	return 0;
}

static void
fill_attr(struct hexport *e, const struct statx *st, const struct hostfs_meta *m, struct um_hfs_attr *a)
{
	memset(a, 0, sizeof(*a));
	a->ino = st->stx_ino;
	a->size = st->stx_size;
	a->blocks = st->stx_blocks;
	a->nlink = st->stx_nlink;
	a->mode = hostfs_compose_mode(st->stx_mode, m);
	if (S_ISLNK(st->stx_mode)) {
		a->mode = D_S_IFLNK | ((m->have & HM_MODE) ? m->mode & D_ALLPERMS : 0755);
	}
	a->uid = (m->have & HM_UID) ? m->uid : e->o.default_uid;
	a->gid = (m->have & HM_GID) ? m->gid : e->o.default_gid;
	a->flags = (m->have & HM_FLAGS) ? m->flags : 0;
	a->atime_ns = ts_ns(&st->stx_atime);
	a->mtime_ns = ts_ns(&st->stx_mtime);
	a->ctime_ns = ts_ns(&st->stx_ctime);
	if (m->have & HM_BTIME) {
		a->btime_ns = m->btime_ns;
	} else if (st->stx_mask & STATX_BTIME) {
		a->btime_ns = ts_ns(&st->stx_btime);
	} else {
		a->btime_ns = a->mtime_ns < a->ctime_ns ? a->mtime_ns : a->ctime_ns;
	}
	a->rdev = (m->have & HM_RDEV) ? m->rdev : 0;
	if ((a->mode & D_S_IFMT) != D_S_IFCHR && (a->mode & D_S_IFMT) != D_S_IFBLK) {
		a->rdev = 0;
	}
	a->gen = 0;
}

/* byfd: fd is not O_PATH (an fd_rd directory): the metadata xattr by fgetxattr (same value and errors) */
static int64_t
attr_of_fd2(struct hexport *e, int fd, struct um_hfs_attr *a, struct statx *pst, int byfd)
{
	struct statx st;
	struct hostfs_meta m;
	int r;
	if (xstatx(fd, &st) < 0) {
		return derr(errno);
	}
	if (S_ISLNK(st.stx_mode)) {
		r = link_meta_get(e, &st, &m);
	} else {
		r = (byfd && (S_ISREG(st.stx_mode) || S_ISDIR(st.stx_mode))) ? meta_get_iofd(fd, &m) :
		    meta_get_fd(fd, st.stx_mode, &m);
	}
	if (r < 0) {
		return derr(-r);
	}
	if (a) {
		fill_attr(e, &st, &m, a);
	}
	if (pst) {
		*pst = st;
	}
	return 0;
}

static int64_t
attr_of_fd(struct hexport *e, int fd, struct um_hfs_attr *a, struct statx *pst)
{
	return attr_of_fd2(e, fd, a, pst, 0);
}

/*
 * wrap an fd we just opened into a handle (+ attributes). chk_mnt: fd came from lookup_open (a plain openat, which
 * follows a mount point): refuse an object on another mount with EXDEV, as RESOLVE_NO_XDEV would.
 * Sealed exports read a directory's writable mark here (its children inherit it); a regular file's waits for node_ro.
 */
static int64_t
wrap_fd(uint32_t exp, int fd, uint32_t wr, int chk_mnt, int fd_rd, um_hfd_t *out, struct um_hfs_attr *attr)
{
	struct statx st;
	int64_t r = attr_of_fd2(&g_exp[exp], fd, attr, &st, fd_rd);
	if (r < 0) {
		close(fd);
		return r;
	}
	if (chk_mnt && !g_exp[exp].o.allow_xdev && (!(st.stx_mask & STATX_MNT_ID) || st.stx_mnt_id != g_exp[exp].mnt_id)) {
		close(fd);
		return -D_EXDEV;
	}
	if (g_exp[exp].o.sealed && !wr) {
		if (S_ISDIR(st.stx_mode)) {
			wr = fd_rd ? rw_mark_rdfd(fd) : rw_mark(fd);
		} else if (S_ISREG(st.stx_mode)) {
			wr = HN_WR_LAZY;
		}
	}
	return handle_new(fd, exp, st.stx_mode, makedev(st.stx_dev_major, st.stx_dev_minor), st.stx_ino,
	           g_exp[exp].o.sealed ? wr : 1, fd_rd, out);
}

/*
 * Sealed exports: is the directory 'fd' (O_PATH) inside a writable subtree? Walks up to the export
 * root looking for HOSTFS_XA_RW. Only needed for "..", which cannot inherit from the looked-up node.
 */
static uint32_t
rw_walk(struct hexport *e, int fd)
{
	int cur = dup(fd);
	uint32_t wr = 0;
	for (int depth = 0; cur >= 0 && depth < 4096; depth++) {
		struct statx st;
		int up;
		if (rw_mark(cur)) {
			wr = 1;
			break;
		}
		if (xstatx(cur, &st) < 0 || (makedev(st.stx_dev_major, st.stx_dev_minor) == e->dev && st.stx_ino == e->ino)) {
			break;
		}
		up = openat(cur, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
		close(cur);
		cur = up;
	}
	if (cur >= 0) {
		close(cur);
	}
	return wr;
}

/* get a real fd for data access. Returns fd (owned by the node) or -errno (Linux). */
static int
get_iofd(struct hnode *n, int want_rw)
{
	char pp[40];
	int fd, ro;
	if (n->fd_rd && !want_rw) {
		return n->fd;               /* directory opened O_RDONLY at lookup: no second fd */
	}
	ro = node_ro(n, NULL);
	pthread_mutex_lock(&n->lk);
	if (n->iofd >= 0 && (!want_rw || n->iofd_rw)) {
		fd = n->iofd;
		pthread_mutex_unlock(&n->lk);
		return fd;
	}
	if (n->fd_io && (!want_rw || n->fd_io == 2)) {
		fd = n->fd;                 /* the handle is the data fd (hnode_settle) */
		pthread_mutex_unlock(&n->lk);
		return fd;
	}
	if (want_rw && ro) {
		pthread_mutex_unlock(&n->lk);
		(void)node_ro(n, "write");
		return -EROFS;
	}
	procpath(n->fd, pp);
	if (S_ISDIR(n->hmode)) {
		if (hfd_take() < 0) {
			pthread_mutex_unlock(&n->lk);
			return -ENFILE;
		}
		fd = openat(n->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);   /* as fold_build: no /proc walk */
		if (fd < 0 && errno == EACCES) {
			fd = open(pp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		}
		if (fd >= 0) {
			n->iofd = fd;
			n->iofd_rw = 0;
		} else {
			hfd_drop(1);
		}
		pthread_mutex_unlock(&n->lk);
		return fd >= 0 ? fd : -errno;
	}
	if (!S_ISREG(n->hmode)) {
		/* never re-open a symlink through /proc: that would follow it on the host */
		pthread_mutex_unlock(&n->lk);
		return -EINVAL;
	}
	/* Reads get an O_RDONLY fd even where writes are allowed; the first write upgrades it (retired_fd). An
	 * eager O_RDWR open is itself a write on some hosts: on an overlayfs export (tools/run-macos.sh OVL=)
	 * it copies the whole file up into the upper layer, so every binary read in a writable subtree was copied. */
	int om = want_rw ? O_RDWR : O_RDONLY;
	if (hfd_take() < 0) {
		pthread_mutex_unlock(&n->lk);
		return -ENFILE;
	}
	/* for writing: may copy the file up (um_sighold.h) */
	fd = want_rw ? UM_SIGHELD(open(pp, om | O_CLOEXEC | O_NOCTTY)) : open(pp, om | O_CLOEXEC | O_NOCTTY);
	if (fd < 0 && !ro && errno == EACCES) {
		/* host perms lost u+rw (e.g. tree not produced by hostfs-import): restore them */
		struct statx st;
		if (xstatx(n->fd, &st) == 0 && UM_SIGHELD(chmod(pp, (st.stx_mode & 07777 & ~07000u) | 0600)) == 0) {
			fd = UM_SIGHELD(open(pp, om | O_CLOEXEC | O_NOCTTY));
		}
	}
	if (fd >= 0) {
		if (n->iofd >= 0) {
			n->retired_fd = n->iofd;   /* may still be in use by a concurrent pread */
		}
		n->iofd = fd;
		n->iofd_rw = want_rw;
	} else {
		hfd_drop(1);
	}
	pthread_mutex_unlock(&n->lk);
	return fd >= 0 ? fd : -errno;
}

/* ------------------------------------------------------------------ case-insensitive name cache */

/*
 * A boot to the shell misses names in ~3500 directories (a logged-in session ~6500): 512 tables rebuilt ~1500 of
 * them after LRU eviction (~55 ms of directory reads per boot). 4096 tables, as 512 sets of 8 found by a hash of
 * (dev, ino), so a lookup scans 8 slots and not all of them. A table keeps only the bytes its names use.
 */
#define FOLD_WAYS 8u
#define FOLD_SETS 512u
#define FOLD_DIRS (FOLD_WAYS * FOLD_SETS)

struct fold_dir {
	uint64_t dev, ino;
	int64_t  mtime, ctime;
	uint64_t lru;
	uint32_t count, nslots;
	uint32_t ecap;          /* entries name/fname/fnlen have room for */
	char   **name;          /* actual names */
	char   **fname;         /* folded names (not NUL terminated; fnlen) */
	uint16_t *fnlen;
	uint32_t *slot;         /* open-addressing index -> entry+1 */
	char    *blob;          /* the names read by fold_build */
	size_t   blen;          /* bytes of blob in use; an entry whose name lies outside it was added by fold_insert
	                           (one allocation each: name + fname) and is freed when it goes */
	size_t   bytes;         /* heap held (names + arrays), for the XNU_UM_HOSTFS_TRACE_LOOKUP "F" line and the cap */
};

/*
 * Byte cap on top of the 4096 tables: when the tables together hold more than g_fold_max bytes, the least recently
 * used ones (across sets) are dropped down to 7/8 of the cap, so a cache near the cap does not scan per build. The
 * directory being looked up or updated is never dropped, so one directory bigger than the cap alone can exceed it
 * (dropping it would rebuild it on every miss). 8 MiB is about 6x a logged-in session's fold cache;
 * XNU_UM_HOSTFS_FOLD_MAX_KB (read at export add; 0 = no byte cap) overrides it for tests.
 */
#define FOLD_MAX_DEFAULT (8ull << 20)

/*
 * One lock for each set of tables, so programs that work in different folders do not wait for each other. It is
 * held over the whole of a change: resolve the name, look at the folder's stamp, change the folder on the host,
 * update the table. So no change of names by this process comes between two of these steps, and a stamp that is
 * not the table's means that somebody outside changed the folder, or that its mode or attributes changed: then the
 * table goes. It also keeps two names that differ in case only from both being created. Order: a rename takes the
 * sets of its two folders by address; fold_trim only tries the others; nothing else is taken inside. Rebuilding a
 * table and the copy of a lower file by a rename happen under it: those who wait are changes in, and lookups of
 * missing names in, folders of the same set.
 */
static struct fold_dir g_fold[FOLD_DIRS];
static pthread_mutex_t g_fold_lock[FOLD_SETS];   /* all zero is PTHREAD_MUTEX_INITIALIZER */
static _Atomic uint64_t g_fold_tick;
static _Atomic uint64_t g_fold_max = FOLD_MAX_DEFAULT;
static _Atomic uint64_t g_fold_total;            /* sum of g_fold[].bytes */
static _Atomic uint64_t g_fold_ntab;             /* tables with nslots != 0 */
static _Atomic uint64_t g_fold_evict;            /* tables dropped by the byte cap */
static atomic_flag g_fold_trimming = ATOMIC_FLAG_INIT;
static struct {                                  /* fold_find activity, hostfs_fold_counts */
	_Atomic uint64_t finds, found, builds, stale, ways;
} g_fold_n;

static void
fold_count(_Atomic uint64_t *c, uint64_t n)
{
	atomic_fetch_add_explicit(c, n, memory_order_relaxed);
}

static uint64_t
fold_read(_Atomic uint64_t *c)
{
	return atomic_load_explicit(c, memory_order_relaxed);
}

/* d->bytes changes by delta, and the total with it (the set's lock held) */
static void
fold_acct(struct fold_dir *d, int64_t delta)
{
	d->bytes += (size_t)delta;
	fold_count(&g_fold_total, (uint64_t)delta);
}

/* fold_find activity since start (O(1)); any pointer may be NULL */
void
hostfs_fold_counts(uint64_t *finds, uint64_t *found, uint64_t *builds, uint64_t *stale, uint64_t *way_evictions)
{
	if (finds)
		*finds = fold_read(&g_fold_n.finds);
	if (found)
		*found = fold_read(&g_fold_n.found);
	if (builds)
		*builds = fold_read(&g_fold_n.builds);
	if (stale)
		*stale = fold_read(&g_fold_n.stale);
	if (way_evictions)
		*way_evictions = fold_read(&g_fold_n.ways);
}

/* running fold cache counters (O(1)); any pointer may be NULL */
void
hostfs_fold_stats(uint64_t *tables, uint64_t *bytes, uint64_t *max_bytes, uint64_t *evictions)
{
	if (tables)
		*tables = fold_read(&g_fold_ntab);
	if (bytes)
		*bytes = fold_read(&g_fold_total);
	if (max_bytes)
		*max_bytes = fold_read(&g_fold_max);
	if (evictions)
		*evictions = fold_read(&g_fold_evict);
}

/* read-only memory counters for the leak census; the locks are taken one after the other, never nested */
void
hostfs_mem_stats(uint64_t *tab_cap, uint64_t *fold_tables, uint64_t *fold_bytes)
{
	uint64_t nt = 0, nb = 0;
	if (tab_cap) {
		pthread_mutex_lock(&g_tab_lock);
		*tab_cap = g_cap;
		pthread_mutex_unlock(&g_tab_lock);
	}
	if (!fold_tables && !fold_bytes)
		return;
	for (uint32_t i = 0; i < FOLD_SETS; i++) {
		pthread_mutex_lock(&g_fold_lock[i]);
		for (uint32_t k = i * FOLD_WAYS; k < (i + 1) * FOLD_WAYS; k++) {
			nt += g_fold[k].nslots != 0;
			nb += g_fold[k].bytes;
		}
		pthread_mutex_unlock(&g_fold_lock[i]);
	}
	if (fold_tables)
		*fold_tables = nt;
	if (fold_bytes)
		*fold_bytes = nb;
}

static uint32_t
fnv1a(const char *s, size_t n)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) {
		h = (h ^ (unsigned char)s[i]) * 16777619u;
	}
	return h;
}

/* first slot of the set that holds directory (dev, ino) */
static struct fold_dir *
fold_set(uint64_t dev, uint64_t ino)
{
	uint64_t h = (ino ^ (dev * 0x9e3779b97f4a7c15ull)) * 0xff51afd7ed558ccdull;
	return &g_fold[((h >> 32) % FOLD_SETS) * FOLD_WAYS];
}

static pthread_mutex_t *
fold_mutex(const struct hnode *n)
{
	return &g_fold_lock[(size_t)(fold_set(n->dev, n->ino) - g_fold) / FOLD_WAYS];
}

/* the locks of the folders a and b, which may be the same folder or share a lock */
static void
fold_lock(const struct hnode *a, const struct hnode *b)
{
	pthread_mutex_t *x = fold_mutex(a), *y = fold_mutex(b);

	pthread_mutex_lock(x < y ? x : y);
	if (x != y) {
		pthread_mutex_lock(x < y ? y : x);
	}
}

static void
fold_unlock(const struct hnode *a, const struct hnode *b)
{
	pthread_mutex_t *x = fold_mutex(a), *y = fold_mutex(b);

	pthread_mutex_unlock(x);
	if (x != y) {
		pthread_mutex_unlock(y);
	}
}

/* entry name p was added by fold_insert (its own allocation), not read into the blob by fold_build */
static int
fold_own(const struct fold_dir *d, const char *p)
{
	uintptr_t a = (uintptr_t)p, b = (uintptr_t)d->blob;
	return !(a >= b && a < b + d->blen);
}

static void
fold_dir_clear(struct fold_dir *d)
{
	if (d->name) {
		for (uint32_t i = 0; i < d->count; i++) {
			if (fold_own(d, d->name[i])) {
				free(d->name[i]);
			}
		}
	}
	free(d->name);
	free(d->fname);
	free(d->fnlen);
	free(d->slot);
	free(d->blob);
	if (d->nslots) {
		fold_count(&g_fold_ntab, -1ull);
	}
	fold_count(&g_fold_total, -(uint64_t)d->bytes);
	memset(d, 0, sizeof(*d));
}

/*
 * Byte cap: drop least recently used tables, never one of the folders a and b, until the total is at most 7/8 of
 * g_fold_max. The caller holds the locks of a and b (NULL: none). One pass over the 4096 slots collects the 16
 * oldest tables. Another set's lock is only tried, for its owner may wait for ours; a table in use just now is not
 * the oldest one anyway. One thread at a time; the others leave it to that one.
 */
struct fold_old {
	uint32_t i;
	uint64_t lru;
};

static int
fold_is(const struct fold_dir *d, const struct hnode *n)
{
	return n && d->dev == n->dev && d->ino == n->ino;
}

/* the lock of set s for fold_trim: 1 the caller of fold_trim has it, 2 taken now, 0 not to be had */
static int
fold_trim_lock(uint32_t s, const struct hnode *a, const struct hnode *b)
{
	pthread_mutex_t *m = &g_fold_lock[s];

	if ((a && m == fold_mutex(a)) || (b && m == fold_mutex(b))) {
		return 1;
	}
	return pthread_mutex_trylock(m) == 0 ? 2 : 0;
}

static void
fold_trim(const struct hnode *a, const struct hnode *b)
{
	enum { FOLD_TRIM_BATCH = 16 };
	const uint64_t max = fold_read(&g_fold_max), low = max - max / 8;

	if (!max || fold_read(&g_fold_total) <= max || atomic_flag_test_and_set(&g_fold_trimming)) {
		return;
	}
	while (fold_read(&g_fold_total) > low) {
		struct fold_old v[FOLD_TRIM_BATCH];
		uint32_t nv = 0, gone = 0;

		for (uint32_t s = 0; s < FOLD_SETS; s++) {
			const int l = fold_trim_lock(s, a, b);

			for (uint32_t i = s * FOLD_WAYS; l && i < (s + 1) * FOLD_WAYS; i++) {
				const struct fold_dir *d = &g_fold[i];
				uint32_t k;

				if (!d->nslots || fold_is(d, a) || fold_is(d, b) ||
				    (nv == FOLD_TRIM_BATCH && d->lru >= v[nv - 1].lru)) {
					continue;
				}
				/* in lru order, the newest falls off a full batch */
				k = nv < FOLD_TRIM_BATCH ? nv++ : nv - 1;
				while (k > 0 && v[k - 1].lru > d->lru) {
					v[k] = v[k - 1];
					k--;
				}
				v[k].i = i;
				v[k].lru = d->lru;
			}
			if (l == 2) {
				pthread_mutex_unlock(&g_fold_lock[s]);
			}
		}
		for (uint32_t k = 0; k < nv && fold_read(&g_fold_total) > low; k++) {
			const uint32_t s = v[k].i / FOLD_WAYS;
			const int l = fold_trim_lock(s, a, b);

			/* still the same table? A tick is given out once */
			if (l && g_fold[v[k].i].nslots && g_fold[v[k].i].lru == v[k].lru) {
				fold_dir_clear(&g_fold[v[k].i]);
				fold_count(&g_fold_evict, 1);
				gone++;
			}
			if (l == 2) {
				pthread_mutex_unlock(&g_fold_lock[s]);
			}
		}
		if (!gone) {
			break;   /* only the kept folders are left, or the others are in use: the next call looks */
		}
	}
	atomic_flag_clear(&g_fold_trimming);
}

/* drop the table of folder n (its lock held) */
static void
fold_drop(const struct hnode *n)
{
	struct fold_dir *set = fold_set(n->dev, n->ino);

	for (uint32_t i = 0; i < FOLD_WAYS; i++) {
		if (set[i].count + set[i].nslots && fold_is(&set[i], n)) {
			fold_dir_clear(&set[i]);
		}
	}
}

/* the same for a caller without the lock */
static void
fold_invalidate(const struct hnode *n)
{
	fold_lock(n, n);
	fold_drop(n);
	fold_unlock(n, n);
}

/* build the folded-name table for directory node n into d (the lock of n held) */
static int
fold_build(struct hnode *n, const struct statx *dst, struct fold_dir *d)
{
	char pp[40];
	size_t cap = 0, used = 0, ecap = 0;
	char *blob = NULL;
	size_t *noff = NULL, *foff = NULL;
	uint16_t *flen = NULL;
	uint32_t cnt = 0;
	enum { FOLD_DENTS = 32768 };
	char *buf;           /* heap, not stack: hostops may run on a small stack */
	int fd, root = is_root(n);

	/* reopen the O_PATH fd for reading: "." relative to it skips the /proc magic-link walk (~2 us of the ~8 us open);
	   the /proc path remains for a directory the host user cannot search (that walk needs exec permission, the magic
	   link does not) */
	fd = openat(n->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 && errno == EACCES) {
		procpath(n->fd, pp);
		fd = open(pp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	}
	if (fd < 0) {
		return -errno;
	}
	buf = malloc(FOLD_DENTS);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	for (;;) {
		long nr = syscall(SYS_getdents64, fd, buf, FOLD_DENTS);
		if (nr < 0) {
			int e = errno;
			close(fd);
			free(buf);
			free(blob); free(noff); free(foff); free(flen);
			return -e;
		}
		if (nr == 0) {
			break;
		}
		for (long off = 0; off < nr;) {
			struct dirent64 *de = (struct dirent64 *)(buf + off);
			size_t nl = strlen(de->d_name);
			off += de->d_reclen;
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
			    (root && !strcmp(de->d_name, HOSTFS_STORE_DIR))) {
				continue;
			}
			if (used + nl + 1 + HOSTFS_FOLD_MAX(nl) > cap) {
				size_t nc = cap ? cap * 2 : 65536;
				char *nb;
				while (nc < used + nl + 1 + HOSTFS_FOLD_MAX(nl)) {
					nc *= 2;
				}
				nb = realloc(blob, nc);
				if (!nb) {
					goto nomem;
				}
				blob = nb;
				cap = nc;
			}
			if (cnt == ecap) {
				size_t ne = ecap ? ecap * 2 : 256;
				size_t *a = realloc(noff, ne * sizeof(*a)), *b;
				uint16_t *c;
				if (!a) {
					goto nomem;
				}
				noff = a;
				b = realloc(foff, ne * sizeof(*b));
				if (!b) {
					goto nomem;
				}
				foff = b;
				c = realloc(flen, ne * sizeof(*c));
				if (!c) {
					goto nomem;
				}
				flen = c;
				ecap = ne;
			}
			memcpy(blob + used, de->d_name, nl + 1);
			noff[cnt] = used;
			used += nl + 1;
			{
				size_t fl = hostfs_fold(de->d_name, nl, blob + used, HOSTFS_FOLD_MAX(nl));
				foff[cnt] = used;
				flen[cnt] = (uint16_t)fl;
				used += fl;
			}
			cnt++;
		}
	}
	close(fd);
	free(buf);
	buf = NULL;

	if (blob && used < cap) {
		char *nb = realloc(blob, used ? used : 1);   /* keep what the names use, not the doubled capacity */
		if (nb) {
			blob = nb;
		}
	}
	memset(d, 0, sizeof(*d));
	d->dev = n->dev;
	d->ino = n->ino;
	d->mtime = ts_ns(&dst->stx_mtime);
	d->ctime = ts_ns(&dst->stx_ctime);
	d->count = cnt;
	d->ecap = cnt ? cnt : 1;
	d->nslots = 16;
	while (d->nslots < cnt * 2) {
		d->nslots *= 2;
	}
	d->blob = blob ? blob : malloc(1);
	d->blen = blob ? used : 0;
	d->name = calloc(cnt ? cnt : 1, sizeof(char *));
	d->fname = calloc(cnt ? cnt : 1, sizeof(char *));
	d->fnlen = calloc(cnt ? cnt : 1, sizeof(uint16_t));
	d->slot = calloc(d->nslots, sizeof(uint32_t));
	if (!d->blob || !d->name || !d->fname || !d->fnlen || !d->slot) {
		d->nslots = 0;   /* not counted in g_fold_ntab yet */
		fold_dir_clear(d);
		free(noff); free(foff); free(flen);
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < cnt; i++) {
		uint32_t h;
		d->name[i] = d->blob + noff[i];
		d->fname[i] = d->blob + foff[i];
		d->fnlen[i] = flen[i];
		h = fnv1a(d->fname[i], d->fnlen[i]) & (d->nslots - 1);
		while (d->slot[h]) {
			h = (h + 1) & (d->nslots - 1);
		}
		d->slot[h] = i + 1;
	}
	d->bytes = used + (size_t)d->ecap * (2 * sizeof(char *) + sizeof(uint16_t)) + (size_t)d->nslots * sizeof(uint32_t);
	fold_count(&g_fold_total, d->bytes);
	fold_count(&g_fold_ntab, 1);
	free(noff); free(foff); free(flen);
	return 0;
nomem:
	close(fd);
	free(buf);
	free(blob); free(noff); free(foff); free(flen);
	return -ENOMEM;
}

/*
 * Find an existing entry of directory n whose folded name equals fold(name). The lock of n is held, so the stamp read
 * here is newer than every change this process made to n.
 * On success copies the actual name into out (NAME_MAX+1) and returns 1; 0 if none; <0 -errno.
 */
static int
fold_find(struct hnode *n, const char *name, char *out)
{
	struct statx st;
	struct fold_dir *d = NULL, *victim = NULL, *set = fold_set(n->dev, n->ino);
	char fbuf[HOSTFS_FOLD_MAX(255)];
	size_t nl = strlen(name), fl;
	uint32_t h;
	int r = 0;

	if (xstatx(n->fd, &st) < 0) {
		return -errno;
	}
	fl = hostfs_fold(name, nl, fbuf, sizeof(fbuf));
	if (fl == (size_t)-1) {
		return -ENAMETOOLONG;
	}
	fold_count(&g_fold_n.finds, 1);
	for (uint32_t i = 0; i < FOLD_WAYS; i++) {
		struct fold_dir *c = &set[i];
		if (c->nslots && c->dev == n->dev && c->ino == n->ino) {
			if (c->mtime == ts_ns(&st.stx_mtime) && c->ctime == ts_ns(&st.stx_ctime)) {
				d = c;
			} else {
				fold_dir_clear(c);
				fold_count(&g_fold_n.stale, 1);
			}
			break;
		}
	}
	if (!d) {
		for (uint32_t i = 0; i < FOLD_WAYS; i++) {
			if (!set[i].nslots) {
				victim = &set[i];
				break;
			}
			if (!victim || set[i].lru < victim->lru) {
				victim = &set[i];
			}
		}
		fold_count(&g_fold_n.ways, victim->nslots != 0);   /* set full: its LRU way goes */
		fold_count(&g_fold_n.builds, 1);
		fold_dir_clear(victim);
		r = fold_build(n, &st, victim);
		if (r < 0) {
			return r;
		}
		d = victim;
	}
	d->lru = atomic_fetch_add_explicit(&g_fold_tick, 1, memory_order_relaxed) + 1;
	h = fnv1a(fbuf, fl) & (d->nslots - 1);
	r = 0;
	while (d->slot[h]) {
		uint32_t i = d->slot[h] - 1;
		if (d->fnlen[i] == fl && memcmp(d->fname[i], fbuf, fl) == 0) {
			strcpy(out, d->name[i]);
			fold_count(&g_fold_n.found, 1);
			r = 1;
			break;
		}
		h = (h + 1) & (d->nslots - 1);
	}
	return r;
}

/* add one name to a built table (its lock held): arrays and index grow by doubling, so a directory that gets
   many new files costs O(1) per create instead of a rebuild every so many names (a rebuild reads the whole
   directory: 20k creates in one directory made each lookup miss much slower). 0 or -ENOMEM. */
static int
fold_insert(struct fold_dir *d, const char *name, size_t nl, const char *fbuf, size_t fl)
{
	if (d->count + 1 > d->ecap) {
		uint32_t ne = d->ecap * 2;
		char **a = realloc(d->name, ne * sizeof(*a)), **b;
		uint16_t *c;
		if (!a) {
			return -ENOMEM;
		}
		d->name = a;
		if (!(b = realloc(d->fname, ne * sizeof(*b)))) {
			return -ENOMEM;
		}
		d->fname = b;
		if (!(c = realloc(d->fnlen, ne * sizeof(*c)))) {
			return -ENOMEM;
		}
		d->fnlen = c;
		fold_acct(d, (int64_t)(ne - d->ecap) * (int64_t)(2 * sizeof(char *) + sizeof(uint16_t)));
		d->ecap = ne;
	}
	if ((d->count + 1) * 2 > d->nslots) {
		uint32_t ns = d->nslots * 2, *sl = calloc(ns, sizeof(*sl));
		if (!sl) {
			return -ENOMEM;
		}
		for (uint32_t i = 0; i < d->count; i++) {
			uint32_t h = fnv1a(d->fname[i], d->fnlen[i]) & (ns - 1);
			while (sl[h]) {
				h = (h + 1) & (ns - 1);
			}
			sl[h] = i + 1;
		}
		free(d->slot);
		d->slot = sl;
		fold_acct(d, (int64_t)(ns - d->nslots) * (int64_t)sizeof(uint32_t));
		d->nslots = ns;
	}
	char *b = malloc(nl + 1 + fl);
	if (!b) {
		return -ENOMEM;
	}
	memcpy(b, name, nl + 1);
	memcpy(b + nl + 1, fbuf, fl);
	fold_acct(d, (int64_t)(nl + 1 + fl));
	uint32_t i = d->count++, h = fnv1a(b + nl + 1, fl) & (d->nslots - 1);
	d->name[i] = b;
	d->fname[i] = b + nl + 1;
	d->fnlen[i] = (uint16_t)fl;
	while (d->slot[h]) {
		h = (h + 1) & (d->nslots - 1);
	}
	d->slot[h] = i + 1;
	return 0;
}

static int fold_del(struct fold_dir *d, const char *name, const char *fbuf, size_t fl);

/* name exists in directory fd on the host: 1, 0 (ENOENT), or -1 (cannot tell) */
static int
fold_host_has(int fd, const char *name)
{
	struct statx st;
	if (statx(fd, name, AT_SYMLINK_NOFOLLOW, STATX_TYPE, &st) == 0) {
		return 1;
	}
	return errno == ENOENT ? 0 : -1;
}

/*
 * Make a built table's entry for the exact name agree with the host (the table's lock held; has: fold_host_has()
 * taken under that same hold): drop any entry of that name, then add one if the name exists. So a name is never in
 * the table twice. A second entry would outlive the name's removal: a ghost, and then the next create of that name
 * fails with EEXIST while lookups say ENOENT, which XNU's open(O_CREAT) retries forever. 0 or -ENOMEM.
 */
static int
fold_sync(struct fold_dir *d, const char *name, const char *fbuf, size_t fl, int has)
{
	(void)fold_del(d, name, fbuf, fl);
	return has ? fold_insert(d, name, strlen(name), fbuf, fl) : 0;
}

/*
 * drop the entry named exactly 'name' (folded: fbuf/fl) from a built table (its lock held). 0, or -ENOENT
 * when the table has no such entry. Backward-shift deletion keeps the linear-probing index free of tombstones, so
 * probe runs stay as short as after a build however long a directory churns; the last entry moves into the hole of
 * the arrays. A name fold_insert added is freed here, so create/remove churn does not grow the table.
 */
static int
fold_del(struct fold_dir *d, const char *name, const char *fbuf, size_t fl)
{
	uint32_t mask = d->nslots - 1, h = fnv1a(fbuf, fl) & mask, i, last;

	for (;; h = (h + 1) & mask) {
		if (!d->slot[h]) {
			return -ENOENT;
		}
		i = d->slot[h] - 1;
		if (d->fnlen[i] == fl && memcmp(d->fname[i], fbuf, fl) == 0 && strcmp(d->name[i], name) == 0) {
			break;
		}
	}
	for (uint32_t j = h;;) {
		uint32_t e, k;
		j = (j + 1) & mask;
		if (!d->slot[j]) {
			break;
		}
		e = d->slot[j] - 1;
		k = fnv1a(d->fname[e], d->fnlen[e]) & mask;
		if (((j - k) & mask) >= ((j - h) & mask)) {   /* the hole h lies on e's probe path from its home k */
			d->slot[h] = d->slot[j];
			h = j;
		}
	}
	d->slot[h] = 0;
	if (fold_own(d, d->name[i])) {
		fold_acct(d, -(int64_t)(strlen(d->name[i]) + 1 + d->fnlen[i]));
		free(d->name[i]);
	}
	last = --d->count;
	if (i != last) {
		d->name[i] = d->name[last];
		d->fname[i] = d->fname[last];
		d->fnlen[i] = d->fnlen[last];
		h = fnv1a(d->fname[i], d->fnlen[i]) & mask;
		while (d->slot[h] != last + 1) {
			h = (h + 1) & mask;
		}
		d->slot[h] = i + 1;
	}
	return 0;
}

/*
 * The table of folder n just before a change of n (the lock of n held until fold_note_names): NULL if there is
 * none, or if its stamp is not the folder's, for then somebody outside has changed the folder and the table goes
 * now. Without this look the change would give the table a new stamp and hide what the other one did. What somebody
 * outside does between this look and the one in fold_note_names stays hidden until the folder changes again; that is
 * the time of the change itself, for a rename that copies a file up the time of the copy.
 */
static struct fold_dir *
fold_pre_get(const struct hnode *n)
{
	struct fold_dir *set = fold_set(n->dev, n->ino);
	struct statx st;

	for (uint32_t i = 0; i < FOLD_WAYS; i++) {
		struct fold_dir *c = &set[i];

		if (!c->nslots || !fold_is(c, n)) {
			continue;
		}
		if (xstatx(n->fd, &st) == 0 && c->mtime == ts_ns(&st.stx_mtime) && c->ctime == ts_ns(&st.stx_ctime)) {
			return c;
		}
		fold_count(&g_fold_n.stale, 1);
		fold_drop(n);
		return NULL;
	}
	return NULL;
}

/* one name of the table c of folder n as the host has it now; 0 if that is not known or memory is short */
static int
fold_note_one(const struct hnode *n, struct fold_dir *c, const char *name)
{
	char fbuf[HOSTFS_FOLD_MAX(255)];
	const size_t fl = hostfs_fold(name, strlen(name), fbuf, sizeof(fbuf));
	const int has = fl == (size_t)-1 ? -1 : fold_host_has(n->fd, name);

	return has >= 0 && fold_sync(c, name, fbuf, fl, has) == 0;
}

/*
 * After a successful change that took 'gone' (if not NULL) out of folder n and put 'added' (if not NULL) in: bring
 * the table c from fold_pre_get (NULL: nothing to do) up to date instead of reading the whole folder again. Both
 * names are checked on the host, which also keeps both names of a rename between two hard links of one file, a
 * call that changes nothing. If anything fails the table is dropped and the next lookup of a missing name builds
 * it again.
 */
static void
fold_note_names(const struct hnode *n, struct fold_dir *c, const char *gone, const char *added)
{
	struct statx st;

	if (!c) {
		return;
	}
	if (xstatx(n->fd, &st) != 0 || (gone && !fold_note_one(n, c, gone)) || (added && !fold_note_one(n, c, added))) {
		fold_drop(n);
		return;
	}
	c->mtime = ts_ns(&st.stx_mtime);
	c->ctime = ts_ns(&st.stx_ctime);
}

/* same directory (the fold tables are per (dev, ino)) */
static int
same_dir(const struct hnode *a, const struct hnode *b)
{
	return a->dev == b->dev && a->ino == b->ino;
}

/* map a guest name to the actual host name in dir n, whose lock is held if the export is case-insensitive */
static const char *
ci_resolve(struct hnode *n, const char *name, char *buf)
{
	struct statx st;
	if (!nexp(n)->o.case_insensitive) {
		return name;
	}
	if (statx(n->fd, name, AT_SYMLINK_NOFOLLOW, STATX_TYPE, &st) == 0) {
		return name;   /* exact match wins (case-preserving) */
	}
	if (fold_find(n, name, buf) == 1) {
		return buf;
	}
	return name;
}

/* ------------------------------------------------------------------ sidecar xattr store */

static int
store_fd(struct hexport *e)
{
	int d, x;
	if (e->storefd >= 0) {
		return e->storefd;
	}
	(void)mkdirat(e->rootfd, HOSTFS_STORE_DIR, 0700);
	d = openat(e->rootfd, HOSTFS_STORE_DIR, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (d < 0) {
		return -errno;
	}
	(void)mkdirat(d, "xattr", 0700);
	x = openat(d, "xattr", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	close(d);
	if (x < 0) {
		return -errno;
	}
	e->storefd = x;
	return x;
}

static int
sidecar_id_ok(const char *id, size_t n)
{
	if (n != 16) {
		return 0;
	}
	for (size_t i = 0; i < n; i++) {
		if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) {
			return 0;
		}
	}
	return 1;
}

/*
 * An overlay copies the sidecar ids of a lower file along with it. If that file had two names, each name is a file of its
 * own afterwards, and both refer to one sidecar. So a sidecar only goes with the file it was written for. One without
 * that mark (of an import, or older) stays: it costs room, never data. owner: the file as it is now.
 */
static void
sidecar_unlink(struct hexport *e, const struct statx *owner, const char *id)
{
	char nm[LINK_NAME], of[LINK_NAME];
	int fd, s = store_fd(e);
	if (s < 0 || !link_name(owner, nm) || (fd = openat(s, id, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
		return;
	}
	if (fgetxattr(fd, HOSTFS_XA_OWNER, of, sizeof(of)) == (ssize_t)strlen(nm) && !memcmp(of, nm, strlen(nm))) {
		(void)unlinkat(s, id, 0);
	}
	close(fd);
}

/* collect sidecar ids referenced by an inode (to drop them when its last link goes away) */
#define SC_MAX 64
struct sclist {
	int link;                       /* the object that loses a name, held open so that its inode stays, or -1 */
	int n;
	char id[SC_MAX][17];
};

static void
sidecars_of(int fd, struct sclist *l)
{
	enum { SC_NAMES = 8192 };
	char pp[40], *names = malloc(SC_NAMES);   /* heap: see fold_build */
	ssize_t len;
	l->n = 0;
	if (!names) {
		return;
	}
	procpath(fd, pp);
	len = listxattr(pp, names, SC_NAMES);
	for (ssize_t off = 0; len > 0 && off < len && l->n < SC_MAX;) {
		const char *nm = names + off;
		size_t nl = strlen(nm);
		off += (ssize_t)nl + 1;
		if (!strncmp(nm, HOSTFS_XA_SIDECAR, sizeof(HOSTFS_XA_SIDECAR) - 1)) {
			char v[32];
			ssize_t vl = getxattr(pp, nm, v, sizeof(v));
			if (vl > 0 && sidecar_id_ok(v, (size_t)vl)) {
				memcpy(l->id[l->n], v, 16);
				l->id[l->n][16] = 0;
				l->n++;
			}
		}
	}
	free(names);
}

static void
sidecars_keep(struct sclist *l)                 /* nothing was removed */
{
	if (l->link >= 0) {
		close(l->link);
		l->link = -1;
	}
}

/*
 * Before dir/name goes away: hold its object, a regular file or a symlink. Whether that was its last name is only known
 * afterwards (sidecars_drop): a link from another folder can be made, or another name be removed, at any time before.
 */
static void
sidecars_if_last(struct hexport *e, int dirfd, const char *name, struct sclist *l)
{
	struct statx st;
	int fd;
	l->n = 0;
	l->link = -1;
	fd = open_beneath(e, dirfd, name, O_PATH, 0);
	if (fd < 0) {
		return;
	}
	if (xstatx(fd, &st) == 0) {
		if (S_ISREG(st.stx_mode) || (S_ISLNK(st.stx_mode) && link_store(e, 0) >= 0)) {
			l->link = fd;
			return;
		}
	}
	close(fd);
}

/* the name is gone. An object without names never gets one again (link(2) refuses it), so what it kept can go */
static void
sidecars_drop(struct hexport *e, struct sclist *l)
{
	struct statx st;
	if (l->link >= 0 && xstatx(l->link, &st) == 0 && st.stx_nlink == 0) {
		if (S_ISREG(st.stx_mode)) {
			sidecars_of(l->link, l);
		}
		if (l->n > 0 || S_ISLNK(st.stx_mode)) {
			pthread_mutex_lock(&g_xattr_lock);
			for (int i = 0; i < l->n; i++) {
				sidecar_unlink(e, &st, l->id[i]);
			}
			if (S_ISLNK(st.stx_mode)) {
				link_meta_drop(e, &st);
			}
			pthread_mutex_unlock(&g_xattr_lock);
		}
	}
	sidecars_keep(l);
}

/* ------------------------------------------------------------------ exports API */

int64_t
hostfs_export_add(uint32_t id, const char *path, const struct hostfs_export_opts *opts)
{
	struct statx st;
	struct rlimit rl;
	int fd;
	if (id >= HOSTFS_MAX_EXPORTS || !path) {
		return -D_EINVAL;
	}
	fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		return derr(errno);
	}
	if (xstatx(fd, &st) < 0) {
		int e = errno;
		close(fd);
		return derr(e);
	}
	pthread_mutex_lock(&g_exp_lock);
	if (g_exp[id].used) {
		pthread_mutex_unlock(&g_exp_lock);
		close(fd);
		return -D_EBUSY;
	}
	memset(&g_exp[id], 0, sizeof(g_exp[id]));
	if (opts) {
		g_exp[id].o = *opts;
	}
	if (!g_exp[id].o.xattr_inline_max) {
		g_exp[id].o.xattr_inline_max = 1024;
	}
	g_exp[id].rootfd = fd;
	g_exp[id].dev = makedev(st.stx_dev_major, st.stx_dev_minor);
	g_exp[id].ino = st.stx_ino;
	g_exp[id].mnt_ok = (st.stx_mask & STATX_MNT_ID) != 0 && !getenv("XNU_UM_HOSTFS_NO_OPENAT2");
	g_exp[id].mnt_id = st.stx_mnt_id;
	g_exp[id].storefd = -1;
	atomic_store(&g_exp[id].linkfd, -1);
	/* an export with the same root and options as a live one shares its tree id; any other gets a new
	   one. Fixed here, so an unexport and a later export elsewhere can never give two trees one id. */
	g_exp[id].tree_id = 0;
	for (uint32_t j = 0; j < HOSTFS_MAX_EXPORTS; j++) {
		if (j != id && g_exp[j].used && g_exp[j].dev == g_exp[id].dev && g_exp[j].ino == g_exp[id].ino &&
		    !memcmp(&g_exp[j].o, &g_exp[id].o, sizeof(g_exp[id].o))) {
			g_exp[id].tree_id = g_exp[j].tree_id;
			break;
		}
	}
	if (g_exp[id].tree_id == 0) {
		g_exp[id].tree_id = ++g_tree_next;
	}
	g_exp[id].used = 1;
	pthread_mutex_unlock(&g_exp_lock);
	g_trace_sealed = getenv("XNU_UM_HOSTFS_TRACE_SEALED") != NULL;
	g_trace_err = getenv("XNU_UM_HOSTFS_TRACE_ERR") ? atoi(getenv("XNU_UM_HOSTFS_TRACE_ERR")) : 0;
	pthread_mutex_lock(&g_trace_lookup_lock);
	if (!g_trace_lookup && getenv("XNU_UM_HOSTFS_TRACE_LOOKUP")) {
		g_trace_lookup = fopen(getenv("XNU_UM_HOSTFS_TRACE_LOOKUP"), "a");
		if (g_trace_lookup) {
			atexit(trace_lookup_flush);
		}
	}
	g_trace_io = g_trace_lookup && getenv("XNU_UM_HOSTFS_TRACE_IO");
	pthread_mutex_unlock(&g_trace_lookup_lock);
	if (getenv("XNU_UM_HOSTFS_NO_OPENAT2")) {
		atomic_store(&g_no_openat2, 1);   /* test hook: exercise the openat() fallback */
	}
	{
		const char *fm = getenv("XNU_UM_HOSTFS_FOLD_MAX_KB");   /* fold cache byte cap (0 = none), see fold_trim */
		uint64_t mx = fm ? strtoull(fm, NULL, 10) << 10 : FOLD_MAX_DEFAULT;
		atomic_store(&g_fold_max, mx);
		fold_trim(NULL, NULL);
	}
	/* every vnode holds up to 2 fds: use the hard limit */
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
		rl.rlim_cur = rl.rlim_max;
		(void)setrlimit(RLIMIT_NOFILE, &rl);
	}
	fdtable_presize();
	hfd_init();
	return 0;
}

int64_t
hostfs_export_remove(uint32_t id)
{
	if (id >= HOSTFS_MAX_EXPORTS) {
		return -D_EINVAL;
	}
	pthread_mutex_lock(&g_exp_lock);
	if (!g_exp[id].used) {
		pthread_mutex_unlock(&g_exp_lock);
		return -D_ENOENT;
	}
	close(g_exp[id].rootfd);
	if (g_exp[id].storefd >= 0) {
		close(g_exp[id].storefd);
	}
	if (atomic_load(&g_exp[id].linkfd) >= 0) {
		close(atomic_load(&g_exp[id].linkfd));
	}
	g_exp[id].used = 0;
	pthread_mutex_unlock(&g_exp_lock);
	for (uint32_t i = 0; i < FOLD_SETS; i++) {
		pthread_mutex_lock(&g_fold_lock[i]);
		for (uint32_t k = i * FOLD_WAYS; k < (i + 1) * FOLD_WAYS; k++) {
			fold_dir_clear(&g_fold[k]);
		}
		pthread_mutex_unlock(&g_fold_lock[i]);
	}
	return 0;
}

/* ------------------------------------------------------------------ ops */

#define GET(n, h) struct hnode *n = hget(h); if (!n) return -D_EBADF
/* XNU_UM_HOSTFS_TRACE_ERR=1: log every failing op except ENOENT/ENOATTR/EEXIST (Darwin errno, host path); =2: all */
static void
trace_err(const char *op, const struct hnode *n, int64_t r)
{
	char pp[40], path[4096];
	ssize_t l;
	snprintf(pp, sizeof(pp), "/proc/self/fd/%d", n->fd);
	l = readlink(pp, path, sizeof(path) - 1);
	path[l > 0 ? l : 0] = 0;
	fprintf(stderr, "hostfs: err %s = %lld %s\n", op, (long long)r, path);
}
#define RET(n, v) do { int64_t _r = (v); \
	if (g_trace_err && _r < 0 && (g_trace_err > 1 || (_r != -D_ENOENT && _r != -D_ENOATTR && _r != -D_EEXIST))) \
		trace_err(__func__, n, _r); \
	hput(n); return _r; } while (0)

int64_t
UM_HCALL hostfs_root(uint32_t export_id, um_hfd_t *out)
{
	int fd;
	if (export_id >= HOSTFS_MAX_EXPORTS || !g_exp[export_id].used || !out) {
		return -D_ENXIO;
	}
	fd = openat(g_exp[export_id].rootfd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		return derr(errno);
	}
	return wrap_fd(export_id, fd, 0, 0, 0, out, NULL);
}

/*
 * XNU_UM_HOSTFS_TRACE_LOOKUP=<file> (profiling only, off by default): one line per hfs_lookup,
 *   "L <t_ms> <dir dev:ino> <result> <open_us> <fold_us> <wrap_us> <name>"
 * t_ms is CLOCK_MONOTONIC; open = lookup_open (open_beneath without a host mount id), fold = the case-insensitive
 * scan after ENOENT, wrap = statx + meta xattr (+ a sealed directory's rw mark) + handle. Every 4096 L lines an
 * "F <t_ms> <tables> <bytes>" line gives the fold cache size. Lines are buffered; the file is flushed every 32 lines
 * and at exit.
 */
static uint64_t
mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void
trace_lookup(const struct hnode *n, const char *name, int64_t r, uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3)
{
	static unsigned cnt;
	pthread_mutex_lock(&g_trace_lookup_lock);
	fprintf(g_trace_lookup, "L %.3f %llx:%llu %lld %.1f %.1f %.1f %s\n", (double)t0 / 1e6, (unsigned long long)n->dev,
	    (unsigned long long)n->ino, (long long)r, (double)(t1 - t0) / 1e3, (double)(t2 - t1) / 1e3,
	    (double)(t3 - t2) / 1e3, name);
	if ((++cnt & 4095) == 0) {
		/* fold tables, bytes */
		fprintf(g_trace_lookup, "F %.3f %llu %llu\n", (double)t0 / 1e6,
		    (unsigned long long)fold_read(&g_fold_ntab), (unsigned long long)fold_read(&g_fold_total));
	}
	if ((cnt & 31) == 0) {
		fflush(g_trace_lookup);
	}
	pthread_mutex_unlock(&g_trace_lookup_lock);
}

/*
 * XNU_UM_HOSTFS_TRACE_IO=1 (with XNU_UM_HOSTFS_TRACE_LOOKUP=<file>): every hfs_read / hfs_write adds
 * "R|W t_ms dev:ino off len done" to the same file, and the first one on a node adds "P dev:ino <host path>"
 * (readlink of the data fd). Used to measure how much hostfs file data the host caches next to the guest's UBC.
 */
static void
trace_io(struct hnode *n, char op, int fd, uint64_t off, uint64_t len, int64_t done)
{
	static unsigned cnt;
	char pp[40], path[4096];
	ssize_t pl = -1;
	pthread_mutex_lock(&g_trace_lookup_lock);
	if (!n->io_traced) {
		n->io_traced = 1;
		procpath(fd, pp);
		pl = readlink(pp, path, sizeof(path) - 1);
		if (pl >= 0) {
			path[pl] = 0;
			fprintf(g_trace_lookup, "P %llx:%llu %s\n", (unsigned long long)n->dev, (unsigned long long)n->ino, path);
		}
	}
	fprintf(g_trace_lookup, "%c %.3f %llx:%llu %llu %llu %lld\n", op, (double)mono_ns() / 1e6,
	    (unsigned long long)n->dev, (unsigned long long)n->ino, (unsigned long long)off, (unsigned long long)len,
	    (long long)done);
	if ((++cnt & 31) == 0) {
		fflush(g_trace_lookup);
	}
	pthread_mutex_unlock(&g_trace_lookup_lock);
}

static int64_t hostfs_lookup_impl(um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr,
    uint64_t *tt);

int64_t
UM_HCALL hostfs_lookup(um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr)
{
	uint64_t tt[4] = { 0, 0, 0, 0 };
	int64_t r;
	struct hnode *n;
	if (!g_trace_lookup) {
		return hostfs_lookup_impl(dir, name, flags, out, attr, NULL);
	}
	tt[0] = mono_ns();
	r = hostfs_lookup_impl(dir, name, flags, out, attr, tt);
	tt[3] = mono_ns();
	tt[1] = tt[1] ? tt[1] : tt[3];
	tt[2] = tt[2] ? tt[2] : tt[1];
	if ((n = hget(dir)) != NULL) {
		trace_lookup(n, name ? name : "", r, tt[0], tt[1], tt[2], tt[3]);
		hput(n);
	}
	return r;
}

/* UM_HFS_LOOKUP_DIRHINT use: on unless XNU_UM_HOSTFS_DIRHINT=0; tries / directory opens kept, in the op stats */
static _Atomic uint64_t g_dh_try, g_dh_hit;
#ifdef UM_HFS_LOOKUP_DIRHINT
static int
dirhint_on(void)
{
	static _Atomic int on = -1;
	int v = atomic_load_explicit(&on, memory_order_relaxed);
	if (v < 0) {
		const char *p = getenv("XNU_UM_HOSTFS_DIRHINT");
		v = !(p && *p == '0');
		if (atomic_exchange(&on, v) < 0 && !v) {
			fprintf(stderr, "hostfs: lookup directory hint ignored (XNU_UM_HOSTFS_DIRHINT=0)\n");
		}
	}
	return v;
}
#endif

static int64_t
hostfs_lookup_impl(um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr,
    uint64_t *tt)
{
	struct hexport *e;
	char act[NAME_MAX + 1];
	int fd, chk = 0;
	uint32_t wr;
	(void)flags;
	GET(n, dir);
	e = nexp(n);
	if (!out || !hostfs_name_ok(name)) {
		RET(n, name && strlen(name) > 255 ? -D_ENAMETOOLONG : -D_EINVAL);
	}
	if (!S_ISDIR(n->hmode)) {
		RET(n, -D_ENOTDIR);
	}
	wr = n->writable;                  /* "." and children inherit; ".." is recomputed below */
	if (!strcmp(name, ".") || (!strcmp(name, "..") && is_root(n))) {
		fd = openat(n->fd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
	} else if (!strcmp(name, "..")) {
		/* n is strictly below the export root, so its parent is inside the export */
		fd = openat(n->fd, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
		if (fd >= 0 && e->o.sealed) {
			wr = rw_walk(e, fd);
		}
	} else {
		if (is_root(n) && !strcmp(name, HOSTFS_STORE_DIR)) {
			RET(n, -D_ENOENT);
		}
		chk = e->mnt_ok || e->o.allow_xdev;
#ifdef UM_HFS_LOOKUP_DIRHINT
		if ((flags & UM_HFS_LOOKUP_DIRHINT) && chk && dirhint_on()) {
			/* The guest expects a directory: open it for reading now, so the listing needs no second open, one fd
			   closes at the end and xattrs go by fd. Same containment as lookup_open (one component, O_NOFOLLOW,
			   wrap_fd's mount check). Any failure (not a directory, a symlink, permission, gone, another mount)
			   falls through to the ordinary lookup, which gives the result and errno. */
			int dfd = openat(n->fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			atomic_fetch_add_explicit(&g_dh_try, 1, memory_order_relaxed);
			if (dfd >= 0) {
				int64_t r = wrap_fd(n->exp, dfd, wr, chk, 1, out, attr);   /* closes dfd on failure */
				if (r == -D_ENFILE) {
					RET(n, r);       /* at the fd cap: the ordinary lookup would be refused as well */
				}
				if (r >= 0) {
					atomic_fetch_add_explicit(&g_dh_hit, 1, memory_order_relaxed);
					RET(n, r);
				}
			}
		}
#endif
		fd = chk ? lookup_open(n->fd, name) : open_beneath(e, n->fd, name, O_PATH, 0);
		if (tt) {
			tt[1] = mono_ns();
		}
		if (fd == -ENOENT && e->o.case_insensitive) {
			int r;

			fold_lock(n, n);
			r = fold_find(n, name, act);
			fold_trim(n, n);         /* it may have built a table */
			fold_unlock(n, n);
			if (r == 1) {
				fd = chk ? lookup_open(n->fd, act) : open_beneath(e, n->fd, act, O_PATH, 0);
			}
		}
		if (tt) {
			tt[2] = mono_ns();
		}
		if (fd < 0) {
			RET(n, derr(-fd));
		}
	}
	if (fd < 0) {
		RET(n, derr(errno));
	}
	if (tt && !tt[1]) {
		tt[1] = tt[2] = mono_ns();
	}
	RET(n, wrap_fd(n->exp, fd, wr, chk, 0, out, attr));
}

int64_t
UM_HCALL hostfs_getattr(um_hfd_t f, struct um_hfs_attr *attr)
{
	GET(n, f);
	if (!attr) {
		RET(n, -D_EINVAL);
	}
	RET(n, attr_of_fd2(nexp(n), n->fd, attr, NULL, n->fd_rd));
}

int64_t
UM_HCALL hostfs_setattr(um_hfd_t f, const struct um_hfs_attr *a, uint32_t mask)
{
	char pp[40];
	int64_t r = 0;
	GET(n, f);
	if (!a) {
		RET(n, -D_EINVAL);
	}
	if (node_ro(n, "setattr")) {
		RET(n, -D_EROFS);
	}
	procpath(n->fd, pp);
	if (mask & UM_HFS_SET_FLAGS) {
		if (a->flags & HOSTFS_FLAGS_UNSUPPORTED) {
			RET(n, -D_ENOTSUP);
		}
	}
	if (mask & UM_HFS_SET_SIZE) {
		int fd;
		if (S_ISDIR(n->hmode)) {
			RET(n, -D_EISDIR);
		}
		if (!S_ISREG(n->hmode)) {
			RET(n, -D_EINVAL);
		}
		fd = get_iofd(n, 1);
		if (fd < 0) {
			RET(n, derr(-fd));
		}
		if (ftruncate(fd, (off_t)a->size) < 0) {
			RET(n, derr(errno));
		}
	}
	if (mask & (UM_HFS_SET_ATIME | UM_HFS_SET_MTIME)) {
		struct timespec ts[2];
		ts[0].tv_nsec = UTIME_OMIT;
		ts[1].tv_nsec = UTIME_OMIT;
		ts[0].tv_sec = ts[1].tv_sec = 0;
		if (mask & UM_HFS_SET_ATIME) {
			ts[0].tv_sec = a->atime_ns / 1000000000LL;
			ts[0].tv_nsec = a->atime_ns % 1000000000LL;
			if (ts[0].tv_nsec < 0) {
				ts[0].tv_nsec += 1000000000LL;
				ts[0].tv_sec--;
			}
		}
		if (mask & UM_HFS_SET_MTIME) {
			ts[1].tv_sec = a->mtime_ns / 1000000000LL;
			ts[1].tv_nsec = a->mtime_ns % 1000000000LL;
			if (ts[1].tv_nsec < 0) {
				ts[1].tv_nsec += 1000000000LL;
				ts[1].tv_sec--;
			}
		}
		if (UM_SIGHELD(utimensat(n->fd, "", ts, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) < 0) {
			RET(n, derr(errno));
		}
	}
	if (mask & (UM_HFS_SET_MODE | UM_HFS_SET_UID | UM_HFS_SET_GID | UM_HFS_SET_FLAGS |
	    UM_HFS_SET_BTIME | UM_HFS_SET_RDEV)) {
		struct hostfs_meta m;
		struct statx st;
		int rr;
		/* a regular file that already has an I/O fd (opened, created): fd-based xattr and chmod calls instead of
		   paths through /proc/self/fd (xattrs and the mode do not depend on the fd's access mode) */
		int iofd = -1;
		if (S_ISREG(n->hmode)) {
			pthread_mutex_lock(&n->lk);
			iofd = n->iofd >= 0 ? n->iofd : n->fd_io ? n->fd : -1;
			pthread_mutex_unlock(&n->lk);
		}
		if (xstatx(n->fd, &st) < 0) {
			RET(n, derr(errno));
		}
		if (S_ISLNK(n->hmode)) {
			/* set the modification time it has: this moves the change time, as chmod does, and on an overlay it
			   copies a lower symlink up first, which would change the birth time in the record's name later.
			   Before Linux 5.8 this call fails: then a later copy-up loses the record (the defaults come back) */
			struct timespec ts[2] = { { .tv_nsec = UTIME_OMIT },
			    { .tv_sec = st.stx_mtime.tv_sec, .tv_nsec = st.stx_mtime.tv_nsec } };
			(void)UM_SIGHELD(utimensat(n->fd, "", ts, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW));
			if (xstatx(n->fd, &st) < 0) {
				RET(n, derr(errno));
			}
			rr = link_meta_get(nexp(n), &st, &m);
		} else {
			rr = iofd >= 0 ? meta_get_iofd(iofd, &m) : meta_get_fd(n->fd, n->hmode, &m);
		}
		if (rr < 0) {
			RET(n, derr(-rr));
		}
		if (!(m.have & HM_MODE)) {
			m.mode = S_ISLNK(n->hmode) ? (D_S_IFLNK | 0755) : st.stx_mode & (S_IFMT | 07777);
			m.have |= HM_MODE;
		}
		if (mask & UM_HFS_SET_MODE) {
			m.mode = (m.mode & D_S_IFMT) | (a->mode & D_ALLPERMS);
			if (!S_ISLNK(n->hmode) && UM_SIGHELD(iofd >= 0 ? fchmod(iofd, hostfs_host_perms(a->mode, 0)) :
			    chmod(pp, hostfs_host_perms(a->mode, S_ISDIR(n->hmode)))) < 0) {
				RET(n, derr(errno));
			}
		}
		if (mask & UM_HFS_SET_UID) {
			m.uid = a->uid;
			m.have |= HM_UID;
		}
		if (mask & UM_HFS_SET_GID) {
			m.gid = a->gid;
			m.have |= HM_GID;
		}
		if (mask & UM_HFS_SET_FLAGS) {
			m.flags = a->flags;
			m.have |= HM_FLAGS;
		}
		if (mask & UM_HFS_SET_BTIME) {
			m.btime_ns = a->btime_ns;
			m.have |= HM_BTIME;
		}
		if (mask & UM_HFS_SET_RDEV) {
			m.rdev = a->rdev;
			m.have |= HM_RDEV;
		}
		rr = S_ISLNK(n->hmode) ? link_meta_put(nexp(n), &st, &m) :
		    iofd >= 0 ? meta_put_iofd(iofd, &m) : meta_put_fd(n->fd, &m);
		if (rr < 0) {
			r = derr(-rr);
		}
		if (S_ISLNK(n->hmode) && xstatx(n->fd, &st) == 0 && st.stx_nlink == 0) {
			link_meta_drop(nexp(n), &st);   /* removed meanwhile: nobody else would drop it */
		}
	}
	RET(n, r);
}

/*
 * Test-only fault hook (tests/hostfs/test_rdfault.c builds hostfs.c with -DHOSTFS_TEST_FAULT, a guest test host
 * with -DHOSTFS_TEST_FAULT -DHOSTFS_TEST_FAULT_SIZE=S -DHOSTFS_TEST_FAULT_OFF=O; no shipped build defines it, and
 * then HFS_TEST_PREAD is plain pread). hostfs_read's pread delivers the bytes before hostfs_test_rdfail_off and
 * fails with hostfs_test_rdfail_errno from that offset on; with hostfs_test_rdfail_size >= 0 only on files of
 * exactly that size. The first injected fault prints one line.
 */
#ifdef HOSTFS_TEST_FAULT
#ifndef HOSTFS_TEST_FAULT_SIZE
#define HOSTFS_TEST_FAULT_SIZE (-1)
#endif
#ifndef HOSTFS_TEST_FAULT_OFF
#define HOSTFS_TEST_FAULT_OFF (-1)
#endif
int64_t hostfs_test_rdfail_off = HOSTFS_TEST_FAULT_OFF;
int64_t hostfs_test_rdfail_size = HOSTFS_TEST_FAULT_SIZE;
int hostfs_test_rdfail_errno = EIO;
_Atomic uint64_t hostfs_test_rdfail_hits;

static ssize_t
hfs_test_pread(int fd, void *b, size_t n, off_t o)
{
	struct stat st;
	if (hostfs_test_rdfail_off >= 0 && (int64_t)o + (int64_t)n > hostfs_test_rdfail_off &&
	    (hostfs_test_rdfail_size < 0 || (fstat(fd, &st) == 0 && st.st_size == hostfs_test_rdfail_size))) {
		if ((int64_t)o >= hostfs_test_rdfail_off) {
			if (atomic_fetch_add(&hostfs_test_rdfail_hits, 1) == 0) {
				fprintf(stderr, "hostfs: TEST FAULT: pread at %lld fails with errno %d (first injection)\n",
				    (long long)o, hostfs_test_rdfail_errno);
			}
			errno = hostfs_test_rdfail_errno;
			return -1;
		}
		n = (size_t)(hostfs_test_rdfail_off - (int64_t)o);
	}
	return pread(fd, b, n, o);
}
#define HFS_TEST_PREAD hfs_test_pread
#else
#define HFS_TEST_PREAD pread
#endif

int64_t
UM_HCALL hostfs_read(um_hfd_t f, uint64_t off, void *buf, uint64_t len)
{
	uint64_t done = 0;
	int fd;
	GET(n, f);
	if (S_ISDIR(n->hmode)) {
		RET(n, -D_EISDIR);
	}
	if (off > (uint64_t)INT64_MAX) {
		RET(n, -D_EINVAL);
	}
	fd = get_iofd(n, 0);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	while (done < len) {
		size_t chunk = (len - done) > (1u << 30) ? (1u << 30) : (size_t)(len - done);
		ssize_t r = HFS_TEST_PREAD(fd, um_ip_touch_w((char *)buf + done, chunk), chunk, (off_t)(off + done));
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			/* An error after some bytes is still an error. Callers take a short count for end of file and
			   zero-fill the rest (VNOP_STRATEGY, direct reads), so returning 'done' here would turn an I/O error into
			   zeros. A short count now always means pread returned 0: the host file ends there. */
			RET(n, derr(errno));
		}
		if (r == 0) {
			break;
		}
		done += (uint64_t)r;
	}
	if (g_trace_io) {
		trace_io(n, 'R', fd, off, len, (int64_t)done);
	}
	RET(n, (int64_t)done);
}

int64_t
UM_HCALL hostfs_write(um_hfd_t f, uint64_t off, const void *buf, uint64_t len)
{
	uint64_t done = 0;
	int fd;
	GET(n, f);
	if (S_ISDIR(n->hmode)) {
		RET(n, -D_EISDIR);
	}
	if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) {
		RET(n, -D_EFBIG);
	}
	fd = get_iofd(n, 1);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	while (done < len) {
		size_t chunk = (len - done) > (1u << 30) ? (1u << 30) : (size_t)(len - done);
		ssize_t r = pwrite(fd, um_ip_touch((const char *)buf + done, chunk), chunk, (off_t)(off + done));
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (done) {
				break;
			}
			RET(n, derr(errno));
		}
		done += (uint64_t)r;
	}
	if (g_trace_io) {
		trace_io(n, 'W', fd, off, len, (int64_t)done);
	}
	RET(n, (int64_t)done);
}

int64_t
UM_HCALL hostfs_create(um_hfd_t dir, const char *name, uint32_t mode, uint32_t type, const char *link_target,
    um_hfd_t *out, struct um_hfs_attr *attr)
{
	struct hexport *e;
	struct hostfs_meta m;
	char act[NAME_MAX + 1];
	struct fold_dir *pre = NULL;
	uint32_t fmt = mode & D_S_IFMT;
	int fd = -1, r, ci;
	GET(n, dir);
	e = nexp(n);
	ci = e->o.case_insensitive != 0;
	if (!out || !hostfs_name_ok(name) || !strcmp(name, ".") || !strcmp(name, "..")) {
		RET(n, name && strlen(name) > 255 ? -D_ENAMETOOLONG : -D_EINVAL);
	}
	if (!S_ISDIR(n->hmode)) {
		RET(n, -D_ENOTDIR);
	}
	if (node_ro(n, "create")) {
		RET(n, -D_EROFS);
	}
	if (is_root(n) && !strcmp(name, HOSTFS_STORE_DIR)) {
		RET(n, -D_EPERM);
	}
	if (!fmt) {
		fmt = hostfs_vtype_to_ifmt(type);
	}
	if (!fmt || fmt == D_S_IFWHT) {
		RET(n, -D_EINVAL);
	}
	if (fmt == D_S_IFLNK && (!link_target || strnlen(link_target, PATH_MAX) >= PATH_MAX)) {
		RET(n, -D_EINVAL);
	}
	if (ci) {
		fold_lock(n, n);
		r = fold_find(n, name, act);
		if (r == 1) {
			fold_unlock(n, n);
			RET(n, -D_EEXIST);
		}
		pre = fold_pre_get(n);
	}
	memset(&m, 0, sizeof(m));
	m.have = HM_MODE;
	m.mode = fmt | (mode & D_ALLPERMS);

	switch (fmt) {
	case D_S_IFDIR:
		fd = mkdirat(n->fd, name, hostfs_host_perms(mode, 1)) < 0 ? -errno :
		    open_beneath(e, n->fd, name, O_PATH | O_DIRECTORY, 0);
		break;
	case D_S_IFLNK:
		fd = symlinkat(link_target, n->fd, name) < 0 ? -errno : open_beneath(e, n->fd, name, O_PATH, 0);
		m.have = 0;
		break;
	case D_S_IFREG:
	case D_S_IFCHR:
	case D_S_IFBLK:
	case D_S_IFIFO:
	case D_S_IFSOCK:
		/* special files become regular placeholders: their type lives in user.xnu-um.meta */
		fd = open_beneath(e, n->fd, name, O_CREAT | O_EXCL | O_RDWR,
		    fmt == D_S_IFREG ? hostfs_host_perms(mode, 0) : 0600);
		break;
	default:
		fd = -EINVAL;
	}
	if (!ci) {
		fold_invalidate(n);              /* the same folder may be in a case-insensitive export too */
	} else {
		if (fd < 0) {
			fold_drop(n);
		} else {
			fold_note_names(n, pre, NULL, name);
		}
		fold_trim(n, n);                 /* the table may be new, or have grown */
		fold_unlock(n, n);
	}
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	/* the create fd of a regular file or placeholder is O_RDWR: fd-based calls, no /proc/self/fd path walk. A regular
	   file's host umask is undone below, after the statx, and only if it took bits away (it usually does not) */
	if (fmt == D_S_IFDIR) {
		char pp[40];
		procpath(fd, pp);
		(void)chmod(pp, hostfs_host_perms(mode, 1));
	}
	if (m.have && (r = (fmt == D_S_IFDIR ? meta_put_fd(fd, &m) : meta_put_iofd(fd, &m))) < 0) {
		close(fd);
		(void)unlinkat(n->fd, name, fmt == D_S_IFDIR ? AT_REMOVEDIR : 0);
		fold_invalidate(n);
		RET(n, derr(-r));
	}
	{
		/* the attributes from statx and the meta just written (attr_of_fd would read it back) */
		struct statx st;
		int64_t rr;
		if (xstatx(fd, &st) < 0) {
			rr = derr(errno);
			close(fd);
			RET(n, rr);
		}
		if (fmt == D_S_IFLNK) {
			link_meta_drop(e, &st);         /* of an earlier symlink, see link_store */
		}
		if (fmt == D_S_IFREG && (st.stx_mode & 07777) != hostfs_host_perms(mode, 0)) {
			(void)fchmod(fd, hostfs_host_perms(mode, 0));                 /* undo the host umask */
			if (xstatx(fd, &st) < 0) {
				rr = derr(errno);
				close(fd);
				RET(n, rr);
			}
		}
		if (attr) {
			fill_attr(e, &st, &m, attr);
		}
		rr = handle_new(fd, n->exp, st.stx_mode, makedev(st.stx_dev_major, st.stx_dev_minor), st.stx_ino, 1, 0, out);
		if (rr == 0 && fmt == D_S_IFREG) {
			/* the creating fd is O_RDWR: it is also the data fd (it was a dup of it, a second fd) */
			struct hnode *c = hget(*out);
			if (c) {
				pthread_mutex_lock(&c->lk);
				c->fd_io = 2;
				pthread_mutex_unlock(&c->lk);
				hput(c);
			}
		}
		RET(n, rr);
	}
}

int64_t
UM_HCALL hostfs_remove(um_hfd_t dir, const char *name, uint32_t is_dir)
{
	struct hexport *e;
	struct sclist sc;
	char act[NAME_MAX + 1];
	const char *nm;
	int er, ci;
	GET(n, dir);
	e = nexp(n);
	ci = e->o.case_insensitive != 0;
	if (!hostfs_name_ok(name) || !strcmp(name, ".") || !strcmp(name, "..")) {
		RET(n, -D_EINVAL);
	}
	if (node_ro(n, "remove")) {
		RET(n, -D_EROFS);
	}
	if (is_root(n) && !strcmp(name, HOSTFS_STORE_DIR)) {
		RET(n, -D_ENOENT);
	}
	if (ci) {
		fold_lock(n, n);
	}
	nm = ci_resolve(n, name, act);
	sc.n = 0;
	sc.link = -1;
	if (!is_dir) {
		sidecars_if_last(e, n->fd, nm, &sc);
	}
	{
		struct fold_dir *pre = ci ? fold_pre_get(n) : NULL;

		er = unlinkat(n->fd, nm, is_dir ? AT_REMOVEDIR : 0) < 0 ? errno : 0;
		if (!ci) {
			fold_invalidate(n);
		} else {
			if (er) {
				fold_drop(n);
			} else {
				fold_note_names(n, pre, nm, NULL);   /* drop the name from the table, no rebuild */
			}
			fold_trim(n, n);
			fold_unlock(n, n);
		}
	}
	if (er) {
		if (!is_dir && er == EISDIR) {
			er = EPERM;          /* Darwin unlink(2) of a directory */
		}
		sidecars_keep(&sc);
		RET(n, derr(er));
	}
	sidecars_drop(e, &sc);
	RET(n, 0);
}

int64_t
UM_HCALL hostfs_rename(um_hfd_t fromdir, const char *from, um_hfd_t todir, const char *to, uint32_t flags)
{
	struct hexport *e;
	struct hnode *t;
	struct sclist sc;
	struct fold_dir *fpre = NULL, *tpre = NULL;
	char fact[NAME_MAX + 1], tact[NAME_MAX + 1];
	const char *fnm;
	unsigned lflags = 0;
	int r, ci;
	GET(f, fromdir);
	e = nexp(f);
	ci = e->o.case_insensitive != 0;
	t = hget(todir);
	if (!t) {
		RET(f, -D_EBADF);
	}
	if (t->exp != f->exp) {
		hput(t);
		RET(f, -D_EXDEV);
	}
	if (!hostfs_name_ok(from) || !hostfs_name_ok(to) || !strcmp(from, ".") || !strcmp(from, "..") ||
	    !strcmp(to, ".") || !strcmp(to, "..")) {
		hput(t);
		RET(f, -D_EINVAL);
	}
	if (node_ro(f, "rename-from") || node_ro(t, "rename-to")) {
		hput(t);
		RET(f, -D_EROFS);   /* sealed: both parent directories must be writable */
	}
	if ((is_root(f) && !strcmp(from, HOSTFS_STORE_DIR)) || (is_root(t) && !strcmp(to, HOSTFS_STORE_DIR))) {
		hput(t);
		RET(f, -D_EPERM);
	}
	if (flags & D_RENAME_SECLUDE) {
		hput(t);
		RET(f, -D_ENOTSUP);
	}
	if ((flags & D_RENAME_SWAP) && (flags & D_RENAME_EXCL)) {
		hput(t);
		RET(f, -D_EINVAL);
	}
	if (flags & D_RENAME_SWAP) {
		lflags |= RENAME_EXCHANGE;
	}
	if (flags & D_RENAME_EXCL) {
		lflags |= RENAME_NOREPLACE;
	}
	/* RENAME_NOFOLLOW_ANY / RENAME_RESOLVE_BENEATH are enforced by XNU's namei; nothing to do. */

	if (ci) {
		fold_lock(f, t);
	}
	fnm = ci_resolve(f, from, fact);
	sc.n = 0;
	sc.link = -1;
	if (ci) {
		r = fold_find(t, to, tact);
		if (r == 1 && strcmp(tact, to) != 0) {
			int same = (same_dir(f, t) && !strcmp(tact, fnm));
			if (!same) {
				if (flags & D_RENAME_EXCL) {
					r = EEXIST;
					goto out;
				}
				if (!(flags & D_RENAME_SWAP)) {
					/* replace the existing case variant, then give it the requested case */
					sidecars_if_last(e, t->fd, tact, &sc);
					r = (int)UM_SIGHELD(syscall(SYS_renameat2, f->fd, fnm, t->fd, tact, 0));
					if (r == 0) {
						r = (int)UM_SIGHELD(syscall(SYS_renameat2, t->fd, tact, t->fd, to, 0));
					}
					r = r < 0 ? errno : 0;
					fold_drop(f);
					fold_drop(t);
					goto out;
				}
				to = tact;  /* swap with the existing variant under its own name */
			}
		}
	}
	if (!(flags & D_RENAME_SWAP)) {
		sidecars_if_last(e, t->fd, to, &sc);
	}
	if (ci) {
		fpre = fold_pre_get(f);
		tpre = same_dir(f, t) ? NULL : fold_pre_get(t);
	}
	r = (int)UM_SIGHELD(syscall(SYS_renameat2, f->fd, fnm, t->fd, to, lflags));   /* a file rename copies it up */
	if (r < 0 && errno == EINVAL && lflags == RENAME_NOREPLACE) {
		/* filesystem without renameat2 flag support: emulate EXCL (best effort, not atomic) */
		struct statx st;
		if (statx(t->fd, to, AT_SYMLINK_NOFOLLOW, STATX_TYPE, &st) == 0) {
			errno = EEXIST;
		} else {
			r = (int)UM_SIGHELD(syscall(SYS_renameat2, f->fd, fnm, t->fd, to, 0));
		}
	}
	r = r < 0 ? errno : 0;
	if (!ci) {
		fold_invalidate(f);
		fold_invalidate(t);
	} else if (r) {
		fold_drop(f);
		fold_drop(t);
	} else if (flags & D_RENAME_SWAP) {
		/* an exchange keeps every name where it was: only the stamps move */
		fold_note_names(f, fpre, NULL, NULL);
		fold_note_names(t, tpre, NULL, NULL);
	} else if (same_dir(f, t)) {
		fold_note_names(f, fpre, fnm, to);
	} else {
		fold_note_names(f, fpre, fnm, NULL);
		fold_note_names(t, tpre, NULL, to);
	}
out:
	if (ci) {
		fold_trim(f, t);
		fold_unlock(f, t);
	}
	if (r) {
		hput(t);
		sidecars_keep(&sc);
		RET(f, derr(r));
	}
	sidecars_drop(e, &sc);
	hput(t);
	RET(f, 0);
}

int64_t
UM_HCALL hostfs_link(um_hfd_t fh, um_hfd_t todir, const char *to)
{
	struct hexport *e;
	struct hnode *t;
	struct fold_dir *pre = NULL;
	char pp[40], act[NAME_MAX + 1];
	int r, ci;
	GET(n, fh);
	e = nexp(n);
	ci = e->o.case_insensitive != 0;
	t = hget(todir);
	if (!t) {
		RET(n, -D_EBADF);
	}
	if (t->exp != n->exp) {
		hput(t);
		RET(n, -D_EXDEV);
	}
	if (!hostfs_name_ok(to) || !strcmp(to, ".") || !strcmp(to, "..")) {
		hput(t);
		RET(n, -D_EINVAL);
	}
	if (node_ro(t, "link-dir") || node_ro(n, "link-src")) {
		hput(t);
		RET(n, -D_EROFS);   /* sealed: no new name for a sealed inode, no entry in a sealed dir */
	}
	if (S_ISDIR(n->hmode)) {
		hput(t);
		RET(n, -D_EPERM);              /* no directory hard links on the host */
	}
	if (is_root(t) && !strcmp(to, HOSTFS_STORE_DIR)) {
		hput(t);
		RET(n, -D_EPERM);
	}
	if (ci) {
		fold_lock(t, t);
		if (fold_find(t, to, act) == 1) {
			fold_unlock(t, t);
			hput(t);
			RET(n, -D_EEXIST);
		}
		pre = fold_pre_get(t);
	}
	/* AT_EMPTY_PATH needs CAP_DAC_READ_SEARCH on older kernels; /proc + AT_SYMLINK_FOLLOW does not
	   (and for an O_PATH symlink fd the magic link resolves to the symlink itself). */
	r = UM_SIGHELD(linkat(n->fd, "", t->fd, to, AT_EMPTY_PATH));   /* copies the file up */
	if (r < 0 && (errno == ENOENT || errno == EPERM || errno == EINVAL)) {
		procpath(n->fd, pp);
		r = UM_SIGHELD(linkat(AT_FDCWD, pp, t->fd, to, AT_SYMLINK_FOLLOW));
	}
	r = r < 0 ? errno : 0;
	if (!ci) {
		fold_invalidate(t);
	} else {
		if (r) {
			fold_drop(t);
		} else {
			fold_note_names(t, pre, NULL, to);
		}
		fold_trim(t, t);
		fold_unlock(t, t);
	}
	hput(t);
	RET(n, r ? derr(r) : 0);
}

int64_t
UM_HCALL hostfs_readlink(um_hfd_t f, char *buf, uint64_t len)
{
	ssize_t r;
	GET(n, f);
	if (!S_ISLNK(n->hmode)) {
		RET(n, -D_EINVAL);
	}
	r = readlinkat(n->fd, "", um_ip_touch_w(buf, (size_t)len), len > SSIZE_MAX ? SSIZE_MAX : (size_t)len);
	RET(n, r < 0 ? derr(errno) : (int64_t)r);
}

static int64_t xa_get_pp(struct hexport *e, const char *pp, const char *name, void *buf, uint64_t len);

#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
/*
 * the Darwin xattr facts of one hfs_readdirplusx entry (fd: its O_PATH open, hmode: its host mode): one
 * listxattr, then a getxattr only for the FinderInfo / ResourceFork it lists. Same names and values as
 * hostfs_listxattr / hostfs_getxattr on the entry; an unreadable list leaves *x "no xattrs".
 */
static void
rdx_xattrs(struct hexport *e, int fd, uint32_t hmode, struct um_hfs_direntplusx *x)
{
	char pp[40], sbuf[2048], *names = sbuf;
	ssize_t hl;
	int fi = 0, rs = 0;
	if (!S_ISREG(hmode) && !S_ISDIR(hmode)) {
		return;             /* as hostfs_listxattr: none on symlinks and special files */
	}
	procpath(fd, pp);
	hl = listxattr(pp, sbuf, sizeof(sbuf));
	if (hl < 0 && errno == ERANGE) {
		hl = listxattr(pp, NULL, 0);
		names = hl > 0 ? malloc((size_t)hl) : NULL;
		hl = names ? listxattr(pp, names, (size_t)hl) : -1;
	}
	for (ssize_t off = 0; off < hl;) {
		const char *nm = names + off, *dn = NULL;
		off += (ssize_t)strnlen(nm, (size_t)(hl - off)) + 1;
		if (!strncmp(nm, HOSTFS_XA_DARWIN, sizeof(HOSTFS_XA_DARWIN) - 1)) {
			dn = nm + sizeof(HOSTFS_XA_DARWIN) - 1;
		} else if (!strncmp(nm, HOSTFS_XA_SIDECAR, sizeof(HOSTFS_XA_SIDECAR) - 1)) {
			dn = nm + sizeof(HOSTFS_XA_SIDECAR) - 1;
		}
		if (!dn || !*dn) {
			continue;
		}
		x->xflags |= UM_HFS_X_ANY;
		fi |= !strcmp(dn, "com.apple.FinderInfo");
		rs |= !strcmp(dn, "com.apple.ResourceFork");
	}
	if (names != sbuf) {
		free(names);
	}
	if (fi && xa_get_pp(e, pp, "com.apple.FinderInfo", x->finderinfo, sizeof(x->finderinfo)) ==
	    (int64_t)sizeof(x->finderinfo)) {
		x->xflags |= UM_HFS_X_FINDERINFO;
	} else {
		memset(x->finderinfo, 0, sizeof(x->finderinfo));
	}
	if (rs) {
		int64_t r = xa_get_pp(e, pp, "com.apple.ResourceFork", NULL, 0);
		if (r >= 0) {
			x->xflags |= UM_HFS_X_RSRC;
			x->rsrc_length = (uint64_t)r;
		}
	}
}
#endif

#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
/*
 * Fast listing (on by default, saves host CPU; XNU_UM_HOSTFS_FASTLIST=0 turns it
 * off): the attributes of a listed entry by its name instead of through an O_PATH fd of its own: statx, two xattr
 * calls and a second statx instead of 6 calls (no openat2, close or /proc walk). Used in directories this export
 * cannot change (sealed, no user.xnu-um.rw mark). Another export or a host process may still change them (export 2
 * is writable inside export 1's tree), so nothing here follows a symlink, and the second statx must show the same
 * file, unchanged. Entries with Darwin xattrs (rare), another mount, a change or any error return -1: the caller then
 * takes the usual path.
 * The names are resolved against the thread's own working directory: the first use gives the calling thread a private
 * one (unshare(CLONE_FS)), and fastlist_end puts the original directory back before the op returns. Threads this
 * thread creates later share that private one: they may see it move while a listing runs, so host code on such threads
 * must keep using absolute paths or directory fds.
 */
static _Thread_local int tl_cwd = -1;       /* 1: private cwd; -2: not possible here */
static _Atomic int fastlist_cwd = -1;       /* the original working directory: one fd for the process, never closed */

static int
fastlist_on(void)
{
	static _Atomic int on = -1;
	int v = atomic_load_explicit(&on, memory_order_relaxed);
	if (v < 0) {
		const char *p = getenv("XNU_UM_HOSTFS_FASTLIST");
		v = !(p && *p == '0');   /* on unless XNU_UM_HOSTFS_FASTLIST=0 */
		if (atomic_exchange(&on, v) < 0 && !v) {
			fprintf(stderr, "hostfs: fast listing off (XNU_UM_HOSTFS_FASTLIST=0)\n");
		}
	}
	return v;
}

static int
fastlist_begin(int dirfd)
{
	if (tl_cwd == -1) {
		/* No lock or pthread_once: in-process mode can wait there forever. A thread installs the fd before it gets a
		   private directory, so whoever still finds none here is in the original one. */
		if (atomic_load(&fastlist_cwd) < 0) {
			int fd = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC), none = -1;
			if (fd >= 0 && !atomic_compare_exchange_strong(&fastlist_cwd, &none, fd)) {
				close(fd);
			}
		}
		if (atomic_load(&fastlist_cwd) < 0 || unshare(CLONE_FS) < 0) {
			static _Atomic int said;
			int er = errno;
			if (!atomic_exchange(&said, 1)) {
				fprintf(stderr, "hostfs: fast listing: no private working directory (%s): usual listing\n",
				    strerror(er));
			}
			tl_cwd = -2;
		} else {
			tl_cwd = 1;
		}
	}
	return tl_cwd > 0 && fchdir(dirfd) == 0;
}

static void
fastlist_end(void)
{
	if (fchdir(atomic_load(&fastlist_cwd)) != 0) {
		fprintf(stderr, "hostfs: fast listing: cannot restore the working directory: %s\n", strerror(errno));
	}
}

static int
fastlist_ent(struct hexport *e, const char *name, struct um_hfs_attr *at)
{
	const unsigned int mask = STATX_BASIC_STATS | STATX_BTIME | STATX_MNT_ID;
	struct statx st, s2;
	struct hostfs_meta m;
	char pp[NAME_MAX + 3], buf[256], names[1024];
	ssize_t r;
	if (statx(AT_FDCWD, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, mask, &st) < 0 ||
	    !(st.stx_mask & STATX_MNT_ID) || st.stx_mnt_id != e->mnt_id) {
		return -1;
	}
	memset(&m, 0, sizeof(m));
	if (S_ISREG(st.stx_mode) || S_ISDIR(st.stx_mode)) {
		snprintf(pp, sizeof(pp), "./%s", name);
		r = lgetxattr(pp, HOSTFS_XA_META, buf, sizeof(buf));
		if (r < 0) {
			if (errno != ENODATA && errno != ENOTSUP) {
				return -1;
			}
		} else if (hostfs_meta_decode(buf, (size_t)r, &m) != 0) {
			memset(&m, 0, sizeof(m));   /* as meta_get_fd */
		}
		r = llistxattr(pp, names, sizeof(names));
		if (r < 0) {
			return -1;
		}
		for (ssize_t off = 0; off < r; off += (ssize_t)strnlen(names + off, (size_t)(r - off)) + 1) {
			if (!strncmp(names + off, HOSTFS_XA_DARWIN, sizeof(HOSTFS_XA_DARWIN) - 1) ||
			    !strncmp(names + off, HOSTFS_XA_SIDECAR, sizeof(HOSTFS_XA_SIDECAR) - 1)) {
				return -1;
			}
		}
		if (statx(AT_FDCWD, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, mask, &s2) < 0 ||
		    s2.stx_ino != st.stx_ino || s2.stx_dev_major != st.stx_dev_major || s2.stx_dev_minor != st.stx_dev_minor ||
		    s2.stx_mnt_id != st.stx_mnt_id || s2.stx_mode != st.stx_mode ||
		    s2.stx_ctime.tv_sec != st.stx_ctime.tv_sec || s2.stx_ctime.tv_nsec != st.stx_ctime.tv_nsec) {
			return -1;
		}
	} else if (S_ISLNK(st.stx_mode) && link_meta_get(e, &st, &m) < 0) {
		return -1;
	}
	fill_attr(e, &st, &m, at);
	return 0;
}
#endif

/*
 * hfs_readdir, and with plus (hfs_readdirplus) the same entries as struct um_hfs_direntplus records that
 * also carry what hfs_lookup would return for each name: one host call per buffer instead of a guest lookup + getattr
 * round trip per entry.
 */
static int64_t
readdir_common(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len, int plus)
{
	struct hexport *e;
	enum { RD_DENTS = 16384 };
	char *tmp;           /* heap: see fold_build */
	uint64_t used = 0;
	int fd, root, full = 0, fast = 0;
	GET(n, dir);
	e = nexp(n);
	if (!cookie || !buf) {
		RET(n, -D_EINVAL);
	}
	if (!S_ISDIR(n->hmode)) {
		RET(n, -D_ENOTDIR);
	}
	fd = get_iofd(n, 0);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	root = is_root(n);
	tmp = malloc(RD_DENTS);
	if (!tmp) {
		RET(n, -D_ENOMEM);
	}
	pthread_mutex_lock(&n->lk);          /* the fd offset is shared state */
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	if (plus && fastlist_on() && e->o.sealed && e->mnt_ok && !e->o.allow_xdev && node_ro(n, NULL)) {
		fast = fastlist_begin(fd);
	}
#endif
	if (lseek(fd, (off_t)*cookie, SEEK_SET) < 0) {
		int er = errno;
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
		if (fast) {
			fastlist_end();
		}
#endif
		pthread_mutex_unlock(&n->lk);
		free(tmp);
		RET(n, derr(er));
	}
	while (!full) {
		long nr = syscall(SYS_getdents64, fd, tmp, RD_DENTS);
		if (nr < 0) {
			int er = errno;
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
			if (fast) {
				fastlist_end();
			}
#endif
			pthread_mutex_unlock(&n->lk);
			free(tmp);
			if (used) {
				RET(n, (int64_t)used);
			}
			RET(n, derr(er));
		}
		if (nr == 0) {
			break;
		}
		for (long off = 0; off < nr;) {
			struct dirent64 *de = (struct dirent64 *)(tmp + off);
			struct um_hfs_dirent *o;
			size_t nl = strlen(de->d_name);
			uint64_t rl = (offsetof(struct um_hfs_dirent, name) + nl + 1 + 7) & ~(uint64_t)7;
			uint64_t ino = de->d_ino;
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
			if (plus) {
				rl = (offsetof(struct um_hfs_direntplus, name) + nl + 1 + 7) & ~(uint64_t)7;
			}
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
			if (plus == 2) {
				rl = (offsetof(struct um_hfs_direntplusx, name) + nl + 1 + 7) & ~(uint64_t)7;
			}
#endif
			off += de->d_reclen;
			if (root && !strcmp(de->d_name, HOSTFS_STORE_DIR)) {
				*cookie = (uint64_t)de->d_off;
				continue;
			}
			if (root && !strcmp(de->d_name, "..")) {
				ino = e->ino;
			}
			if (used + rl > len) {
				full = 1;
				break;
			}
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
			if (plus) {
				struct um_hfs_attr at;
				int32_t aerr = -D_EINVAL;          /* "." and "..": use hfs_lookup */
				uint8_t type = de->d_type;
				char *nm;
				size_t noff;
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
				struct um_hfs_direntplusx x;
				memset(&x, 0, offsetof(struct um_hfs_direntplusx, name));
#endif
				memset(&at, 0, sizeof(at));
				if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
					/* aerr stays EINVAL */
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
				} else if (fast && fastlist_ent(e, de->d_name, &at) == 0) {
					aerr = 0;
					type = (uint8_t)((at.mode & D_S_IFMT) >> 12);
					ino = at.ino;
#endif
				} else {
					/* exactly hostfs_lookup's open: confined, no symlink following, RESOLVE_NO_XDEV */
					int cfd = open_beneath(e, n->fd, de->d_name, O_PATH, 0);
					if (cfd < 0) {
						aerr = (int32_t)derr(-cfd);
					} else {
						struct statx cst;
						aerr = (int32_t)attr_of_fd(e, cfd, &at, &cst);
						if (aerr == 0) {
							type = (uint8_t)((at.mode & D_S_IFMT) >> 12);   /* IFTODT */
							ino = at.ino;
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
							if (plus == 2) {
								rdx_xattrs(e, cfd, cst.stx_mode, &x);
							}
#endif
						}
						close(cfd);
					}
				}
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
				if (plus == 2) {
					struct um_hfs_direntplusx *px = (struct um_hfs_direntplusx *)(void *)((char *)buf + used);
					x.attr = at;
					x.attr_err = aerr;
					x.type = type;
					x.ino = ino;
					x.next_cookie = (uint64_t)de->d_off;
					x.reclen = (uint16_t)rl;
					x.namelen = (uint8_t)nl;
					memcpy(px, &x, offsetof(struct um_hfs_direntplusx, name));
					nm = px->name;
					noff = offsetof(struct um_hfs_direntplusx, name);
				} else
#endif
				{
					struct um_hfs_direntplus *p = (struct um_hfs_direntplus *)(void *)((char *)buf + used);
					p->attr = at;
					p->attr_err = aerr;
					p->type = type;
					p->ino = ino;
					p->next_cookie = (uint64_t)de->d_off;
					p->reclen = (uint16_t)rl;
					p->namelen = (uint8_t)nl;
					nm = p->name;
					noff = offsetof(struct um_hfs_direntplus, name);
				}
				memcpy(nm, de->d_name, nl + 1);
				memset(nm + nl + 1, 0, rl - noff - nl - 1);
				used += rl;
				*cookie = (uint64_t)de->d_off;
				continue;
			}
#endif
			o = (struct um_hfs_dirent *)((char *)buf + used);
			o->ino = ino;
			o->next_cookie = (uint64_t)de->d_off;
			o->reclen = (uint16_t)rl;
			o->type = de->d_type;        /* DT_* values are identical on Linux and Darwin */
			o->namelen = (uint8_t)nl;
			memcpy(o->name, de->d_name, nl + 1);
			memset(o->name + nl + 1, 0, rl - offsetof(struct um_hfs_dirent, name) - nl - 1);
			used += rl;
			*cookie = (uint64_t)de->d_off;
		}
	}
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	if (fast) {
		fastlist_end();
	}
#endif
	pthread_mutex_unlock(&n->lk);
	free(tmp);
	if (full && used == 0) {
		RET(n, -D_EINVAL);             /* buffer cannot hold a single record */
	}
	(void)plus;
	RET(n, (int64_t)used);
}

int64_t
UM_HCALL hostfs_readdir(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len)
{
	return readdir_common(dir, cookie, buf, len, 0);
}

#ifdef UM_HOSTOPS_HFS_READDIRPLUS
int64_t
UM_HCALL hostfs_readdirplus(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len)
{
	return readdir_common(dir, cookie, buf, len, 1);
}
#endif

#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
/* hfs_readdirplus + each entry's FinderInfo, resource fork length and "has xattrs" (struct um_hfs_direntplusx) */
int64_t
UM_HCALL hostfs_readdirplusx(um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len)
{
	return readdir_common(dir, cookie, buf, len, 2);
}
#endif

/* ---- xattrs ---- */

static int
xa_name(const char *prefix, const char *name, char *out, size_t cap)
{
	size_t nl;
	if (!name || !name[0]) {
		return -D_EINVAL;
	}
	nl = strnlen(name, D_XATTR_MAXNAMELEN + 1);
	if (nl > D_XATTR_MAXNAMELEN) {
		return -D_ENAMETOOLONG;
	}
	if (snprintf(out, cap, "%s%s", prefix, name) >= (int)cap) {
		return -D_ENAMETOOLONG;
	}
	return 0;
}

static int
xa_sidecar_id(const char *pp, const char *rname, char id[17])
{
	ssize_t vl = getxattr(pp, rname, id, 17);
	if (vl < 0) {
		return -errno;
	}
	if (!sidecar_id_ok(id, (size_t)vl)) {
		return -EIO;
	}
	id[16] = 0;
	return 0;
}

/* a sidecar read failed at step: the guest gets EIO; XNU_UM_HOSTFS_TRACE_ERR logs the host errno behind it
   (0: short read) and the sidecar id */
static int
sidecar_eio(const char *step, int host_errno, const char *id)
{
	if (g_trace_err) {
		fprintf(stderr, "hostfs: sidecar %s %s: host errno %d (%s) -> EIO\n", step, id, host_errno,
		    host_errno ? strerror(host_errno) : "short read");
	}
	return -D_EIO;
}

/* hfs_getxattr of Darwin xattr name on the object at pp (a /proc/self/fd path of a regular file or directory of e) */
static int64_t
xa_get_pp(struct hexport *e, const char *pp, const char *name, void *buf, uint64_t len)
{
	char xn[160], rn[160], id[17];
	ssize_t r;
	int rr;
	if ((rr = xa_name(HOSTFS_XA_DARWIN, name, xn, sizeof(xn))) < 0 ||
	    (rr = xa_name(HOSTFS_XA_SIDECAR, name, rn, sizeof(rn))) < 0) {
		return rr;
	}
	r = getxattr(pp, xn, um_ip_touch_w(buf, (size_t)len), (buf && len) ? (size_t)len : 0);
	if (r >= 0) {
		return r;
	}
	if (errno != ENODATA) {
		return derr(errno);
	}
	pthread_mutex_lock(&g_xattr_lock);
	rr = xa_sidecar_id(pp, rn, id);
	if (rr == 0) {
		int s = store_fd(e), sfd;
		struct stat st;
		if (s < 0 || (sfd = openat(s, id, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			int er = s < 0 ? -s : errno;
			pthread_mutex_unlock(&g_xattr_lock);
			return sidecar_eio(s < 0 ? "store" : "open", er, id);
		}
		if (fstat(sfd, &st) < 0) {
			int er = errno;
			close(sfd);
			pthread_mutex_unlock(&g_xattr_lock);
			return sidecar_eio("fstat", er, id);
		}
		if (!buf || !len) {
			r = st.st_size;
		} else if ((uint64_t)st.st_size > len) {
			r = -D_ERANGE;
		} else {
			uint64_t done = 0;
			int er = 0;
			while (done < (uint64_t)st.st_size) {
				ssize_t k = pread(sfd, um_ip_touch_w((char *)buf + done, (size_t)st.st_size - done), (size_t)st.st_size - done, (off_t)done);
				if (k <= 0) {
					er = k < 0 ? errno : 0;
					break;
				}
				done += (uint64_t)k;
			}
			r = done == (uint64_t)st.st_size ? (ssize_t)done : sidecar_eio("read", er, id);
		}
		close(sfd);
		pthread_mutex_unlock(&g_xattr_lock);
		return r;
	}
	pthread_mutex_unlock(&g_xattr_lock);
	return rr == -ENODATA ? -D_ENOATTR : derr(-rr);
}

int64_t
UM_HCALL hostfs_getxattr(um_hfd_t f, const char *name, void *buf, uint64_t len)
{
	char pp[40];
	GET(n, f);
	if (!name || !name[0]) {
		RET(n, -D_EINVAL);
	}
	if (strnlen(name, D_XATTR_MAXNAMELEN + 1) > D_XATTR_MAXNAMELEN) {
		RET(n, -D_ENAMETOOLONG);
	}
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, -D_ENOATTR);
	}
	procpath(n->fd, pp);
	RET(n, xa_get_pp(nexp(n), pp, name, buf, len));
}

int64_t
UM_HCALL hostfs_setxattr(um_hfd_t f, const char *name, const void *buf, uint64_t len, uint32_t flags)
{
	struct hexport *e;
	struct statx st;
	char pp[40], xn[160], rn[160], oldid[17], dummy[1];
	int rr, exists, have_old;
	GET(n, f);
	e = nexp(n);
	if ((rr = xa_name(HOSTFS_XA_DARWIN, name, xn, sizeof(xn))) < 0 ||
	    (rr = xa_name(HOSTFS_XA_SIDECAR, name, rn, sizeof(rn))) < 0) {
		RET(n, rr);
	}
	if (node_ro(n, "setxattr")) {
		RET(n, -D_EROFS);
	}
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, -D_ENOTSUP);
	}
	if (len && !buf) {
		RET(n, -D_EINVAL);
	}
	if ((flags & D_XATTR_CREATE) && (flags & D_XATTR_REPLACE)) {
		RET(n, -D_EINVAL);
	}
	procpath(n->fd, pp);
	pthread_mutex_lock(&g_xattr_lock);
	have_old = xa_sidecar_id(pp, rn, oldid) == 0;
	exists = have_old || getxattr(pp, xn, dummy, 0) >= 0;
	if ((flags & D_XATTR_CREATE) && exists) {
		pthread_mutex_unlock(&g_xattr_lock);
		RET(n, -D_EEXIST);
	}
	if ((flags & D_XATTR_REPLACE) && !exists) {
		pthread_mutex_unlock(&g_xattr_lock);
		RET(n, -D_ENOATTR);
	}
	rr = -1;
	if (len <= e->o.xattr_inline_max) {
		const void *tb = len ? um_ip_touch(buf, (size_t)len) : "";   /* may fault: outside the hold */
		rr = UM_SIGHELD(setxattr(pp, xn, tb, (size_t)len, 0));
		if (rr < 0 && errno != E2BIG && errno != ENOSPC && errno != ERANGE) {
			int er = errno;
			pthread_mutex_unlock(&g_xattr_lock);
			RET(n, derr(er));
		}
	}
	if (rr == 0) {
		if (have_old) {
			(void)UM_SIGHELD(removexattr(pp, rn));
			if (xstatx(n->fd, &st) == 0) {
				sidecar_unlink(e, &st, oldid);
			}
		}
	} else {
		/* sidecar: write a new file, then switch the reference */
		uint8_t rnd[8];
		char id[17], of[LINK_NAME];
		int s = store_fd(e), sfd;
		uint64_t done = 0;
		if (s < 0) {
			pthread_mutex_unlock(&g_xattr_lock);
			RET(n, derr(-s));
		}
		/* the system call: glibc's vdso path keeps its state behind a private lock, in memory only one process has */
		if (syscall(SYS_getrandom, rnd, sizeof(rnd), 0) != (long)sizeof(rnd)) {
			pthread_mutex_unlock(&g_xattr_lock);
			RET(n, -D_EIO);
		}
		for (int i = 0; i < 8; i++) {
			snprintf(id + 2 * i, 3, "%02x", rnd[i]);
		}
		sfd = openat(s, id, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (sfd < 0) {
			int er = errno;
			pthread_mutex_unlock(&g_xattr_lock);
			RET(n, derr(er));
		}
		while (done < len) {
			ssize_t k = pwrite(sfd, um_ip_touch((const char *)buf + done, (size_t)(len - done)), (size_t)(len - done), (off_t)done);
			if (k < 0) {
				int er = errno;
				close(sfd);
				(void)unlinkat(s, id, 0);
				pthread_mutex_unlock(&g_xattr_lock);
				RET(n, derr(er));
			}
			done += (uint64_t)k;
		}
		if (UM_SIGHELD(setxattr(pp, rn, id, 16, 0)) < 0) {
			int er = errno;
			close(sfd);
			(void)unlinkat(s, id, 0);
			pthread_mutex_unlock(&g_xattr_lock);
			RET(n, derr(er));
		}
		(void)UM_SIGHELD(removexattr(pp, xn));
		if (xstatx(n->fd, &st) == 0) {          /* only now: the change above may have copied the file up */
			static _Atomic int said;
			if ((!link_name(&st, of) || fsetxattr(sfd, HOSTFS_XA_OWNER, of, strlen(of), 0) < 0) &&
			    !atomic_exchange(&said, 1)) {
				fprintf(stderr, "hostfs: this folder's file system has no birth times or takes no mark: large "
				    "extended attributes that are replaced or removed stay in its store\n");
			}
			if (have_old) {
				sidecar_unlink(e, &st, oldid);
			}
		}
		close(sfd);
	}
	pthread_mutex_unlock(&g_xattr_lock);
	RET(n, 0);
}

/* the node's xattr names: by fd for an fd_rd directory (same names), else through /proc/self/fd */
#define LX(n, pp, b, l) ((n)->fd_rd ? flistxattr((n)->fd, (b), (l)) : listxattr((pp), (b), (l)))

int64_t
UM_HCALL hostfs_listxattr(um_hfd_t f, char *buf, uint64_t len)
{
	char pp[40];
	char *names = NULL;
	ssize_t hl;
	uint64_t out = 0;
	int64_t r = 0;
	GET(n, f);
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, 0);
	}
	procpath(n->fd, pp);
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	if (fastlist_on() && (names = malloc(1024)) != NULL && (hl = LX(n, pp, names, 1024)) >= 0) {
		goto have;                  /* the usual case: the names fit, one call instead of two */
	}
#endif
	for (;;) {
		hl = LX(n, pp, NULL, 0);
		if (hl < 0) {
			free(names);
			RET(n, derr(errno));
		}
		free(names);
		names = malloc((size_t)hl + 1);
		if (!names) {
			RET(n, -D_ENOMEM);
		}
		hl = LX(n, pp, names, (size_t)hl);
		if (hl >= 0) {
			break;
		}
		if (errno != ERANGE) {
			free(names);
			RET(n, derr(errno));
		}
	}
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
have:
#endif
	for (ssize_t off = 0; off < hl;) {
		const char *nm = names + off, *dn = NULL;
		size_t nl = strlen(nm);
		off += (ssize_t)nl + 1;
		if (!strncmp(nm, HOSTFS_XA_DARWIN, sizeof(HOSTFS_XA_DARWIN) - 1)) {
			dn = nm + sizeof(HOSTFS_XA_DARWIN) - 1;
		} else if (!strncmp(nm, HOSTFS_XA_SIDECAR, sizeof(HOSTFS_XA_SIDECAR) - 1)) {
			dn = nm + sizeof(HOSTFS_XA_SIDECAR) - 1;
		}
		if (!dn || !*dn) {
			continue;
		}
		nl = strlen(dn) + 1;
		if (buf && len) {
			if (out + nl > len) {
				r = -D_ERANGE;
				break;
			}
			memcpy(buf + out, dn, nl);
		}
		out += nl;
	}
	free(names);
	RET(n, r < 0 ? r : (int64_t)out);
}

int64_t
UM_HCALL hostfs_removexattr(um_hfd_t f, const char *name)
{
	struct hexport *e;
	struct statx st;
	char pp[40], xn[160], rn[160], id[17];
	int rr, gone = 0;
	GET(n, f);
	e = nexp(n);
	if ((rr = xa_name(HOSTFS_XA_DARWIN, name, xn, sizeof(xn))) < 0 ||
	    (rr = xa_name(HOSTFS_XA_SIDECAR, name, rn, sizeof(rn))) < 0) {
		RET(n, rr);
	}
	if (node_ro(n, "removexattr")) {
		RET(n, -D_EROFS);
	}
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, -D_ENOATTR);
	}
	procpath(n->fd, pp);
	pthread_mutex_lock(&g_xattr_lock);
	if (UM_SIGHELD(removexattr(pp, xn)) == 0) {
		gone = 1;
	} else if (errno != ENODATA) {
		int er = errno;
		pthread_mutex_unlock(&g_xattr_lock);
		RET(n, derr(er));
	}
	if (xa_sidecar_id(pp, rn, id) == 0) {
		(void)UM_SIGHELD(removexattr(pp, rn));
		if (xstatx(n->fd, &st) == 0) {
			sidecar_unlink(e, &st, id);
		}
		gone = 1;
	}
	pthread_mutex_unlock(&g_xattr_lock);
	RET(n, gone ? 0 : -D_ENOATTR);
}

int64_t
UM_HCALL hostfs_fsync(um_hfd_t f)
{
	int fd;
	GET(n, f);
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, 0);
	}
	fd = get_iofd(n, 0);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	RET(n, fsync(fd) < 0 ? derr(errno) : 0);
}

#ifdef UM_HOSTOPS_HFS_FSYNC2
/*
 * Darwin's three sync levels. fsync(2) on macOS moves the data to the drive without a cache flush; only
 * F_FULLFSYNC asks for stable storage, and F_BARRIERFSYNC for ordering. Linux fsync on the export (ext4/xfs/overlay)
 * commits the journal and flushes the device cache: that is F_FULLFSYNC, and it is much too dear for fsync(2).
 * DATA: the guest's "drive" is this host kernel. hfs_write data is in the host page cache when the op returns, so it
 * survives a guest or VM crash and is lost only when the host goes down, as a drive's volatile cache. DATA therefore
 * only starts writeback of the file's dirty pages (sync_file_range WRITE, no wait), like a drive draining its cache.
 * A sync_file_range that waits for the writes costs as much as fsync on network block storage (tests/hostfs has the
 * fsync bench), so it buys nothing over FULL. XNU_UM_HOSTFS_FSYNC_DATA=wait (host env) makes
 * DATA wait (WAIT_BEFORE|WRITE|WAIT_AFTER), =full makes it fsync (like FULL). Directories: nothing to write.
 * FULL: fsync. BARRIER: fdatasync (Linux has no userspace write barrier without a flush).
 */
static int fsync_data_mode = -1;   /* 0 start writeback, 1 wait for it, 2 fsync */

int64_t
UM_HCALL hostfs_fsync2(um_hfd_t f, uint32_t how)
{
	int fd, r, m = __atomic_load_n(&fsync_data_mode, __ATOMIC_RELAXED);
	if (m < 0) {
		const char *e = getenv("XNU_UM_HOSTFS_FSYNC_DATA");
		m = e == NULL ? 0 : strcmp(e, "wait") == 0 ? 1 : strcmp(e, "full") == 0 ? 2 : 0;
		__atomic_store_n(&fsync_data_mode, m, __ATOMIC_RELAXED);
	}
	if (how == UM_HFS_FSYNC_DATA && m == 2) {
		how = UM_HFS_FSYNC_FULL;
	}
	GET(n, f);
	if (how > UM_HFS_FSYNC_BARRIER) {
		RET(n, -D_EINVAL);
	}
	if (!S_ISREG(n->hmode) && !S_ISDIR(n->hmode)) {
		RET(n, 0);
	}
	if (how == UM_HFS_FSYNC_DATA && !S_ISREG(n->hmode)) {
		RET(n, 0);
	}
	fd = get_iofd(n, 0);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	if (how == UM_HFS_FSYNC_DATA) {
		r = sync_file_range(fd, 0, 0, m == 1 ? SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
		    SYNC_FILE_RANGE_WAIT_AFTER : SYNC_FILE_RANGE_WRITE);
	} else if (how == UM_HFS_FSYNC_BARRIER) {
		r = fdatasync(fd);
	} else {
		r = fsync(fd);
	}
	RET(n, r < 0 ? derr(errno) : 0);
}
#endif

int64_t
UM_HCALL hostfs_statfs(um_hfd_t f, struct um_hfs_statfs *st)
{
	struct statfs s;
	GET(n, f);
	if (!st) {
		RET(n, -D_EINVAL);
	}
	if (fstatfs(n->fd, &s) < 0) {
		RET(n, derr(errno));
	}
	memset(st, 0, sizeof(*st));
	st->bsize = s.f_frsize ? (uint64_t)s.f_frsize : (uint64_t)s.f_bsize;
	st->blocks = s.f_blocks;
	st->bfree = s.f_bfree;
	st->bavail = s.f_bavail;
	st->files = s.f_files;
	st->ffree = s.f_ffree;
	st->case_sensitive = nexp(n)->o.case_insensitive ? 0 : 1;
#ifdef UM_HOSTOPS_HFS_TREE_ID
	st->tree_id = nexp(n)->tree_id;
#endif
	RET(n, 0);
}

/* DAX: a new O_RDONLY|O_CLOEXEC fd of regular file f (the caller owns it), or -(Darwin errno) */
int64_t
hostfs_dup_rdfd(um_hfd_t f)
{
	int fd;
	GET(n, f);
	if (!S_ISREG(n->hmode)) {
		RET(n, -D_ENOTSUP);
	}
	fd = get_iofd(n, 0);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	RET(n, fd < 0 ? derr(errno) : fd);
}

/* fs_open (hostops_b.h), for reading: a newly opened fd, not a dup of the node's own. That one may be from before a copy-up, and overlayfs maps the
   real file an fd was opened on, although it reads the new one */
int64_t
hostfs_new_rdfd(um_hfd_t f)
{
	char pp[40];
	int fd, hi;
	GET(n, f);
	if (!S_ISREG(n->hmode)) {
		RET(n, -D_ENOTSUP);
	}
	procpath(n->fd, pp);
	fd = open(pp, O_RDONLY | O_CLOEXEC | O_NOCTTY);
	if (fd < 0) {
		RET(n, derr(errno));
	}
	hi = fcntl(fd, F_DUPFD_CLOEXEC, 64);
	const int64_t r = hi < 0 ? derr(errno) : hi;
	close(fd);
	RET(n, r);
}

/* fs_open (hostops_b.h): the same for reading and writing. On an overlay root the first such open copies the file up */
int64_t
hostfs_dup_rwfd(um_hfd_t f)
{
	int fd;
	GET(n, f);
	if (!S_ISREG(n->hmode)) {
		RET(n, -D_ENOTSUP);
	}
	fd = get_iofd(n, 1);
	if (fd < 0) {
		RET(n, derr(-fd));
	}
	fd = fcntl(fd, F_DUPFD_CLOEXEC, 64);
	RET(n, fd < 0 ? derr(errno) : fd);
}

#ifdef UM_HOSTOPS_HFS_ATTR2
/*
 * hfs_setattr / hfs_write and then the attributes the next hfs_getattr would return, in one host call (the
 * guest skips that getattr). The op's result is returned unchanged; *out is zero unless the op succeeded and the
 * attributes could be read.
 */
int64_t
UM_HCALL hostfs_setattr2(um_hfd_t f, const struct um_hfs_attr *a, uint32_t mask, struct um_hfs_attr *out)
{
	int64_t r;
	if (!out) {
		return -D_EINVAL;
	}
	memset(out, 0, sizeof(*out));
	r = hostfs_setattr(f, a, mask);
	if (r == 0 && hostfs_getattr(f, out) < 0) {
		memset(out, 0, sizeof(*out));
	}
	return r;
}

int64_t
UM_HCALL hostfs_write2(um_hfd_t f, uint64_t off, const void *buf, uint64_t len, struct um_hfs_attr *out)
{
	int64_t r;
	if (!out) {
		return -D_EINVAL;
	}
	memset(out, 0, sizeof(*out));
	r = hostfs_write(f, off, buf, len);
	if (r > 0 && hostfs_getattr(f, out) < 0) {
		memset(out, 0, sizeof(*out));
	}
	return r;
}
#endif


/*
 * Op statistics: where each hfs op class spends its time, on-CPU (thread CPU time) or
 * waiting (wall minus CPU: I/O, page cache misses, locks). XNU_UM_HOSTFS_OPSTATS=N (host env) wraps every op of the
 * table; it prints "hostfs-opstats" lines to stderr every N seconds (N >= 1; 0 or unset: off) and at exit. Cost per
 * op when on: one CLOCK_MONOTONIC (vDSO) and one CLOCK_THREAD_CPUTIME_ID (a syscall, ~0.3 us) read on each side.
 * Wall-time buckets: <10 us, <100 us, <1 ms, >=1 ms, i.e. which classes have waits long enough to pay for an async
 * submit (~20-30 us).
 */
enum { OS_ROOT, OS_LOOKUP, OS_GETATTR, OS_SETATTR, OS_READ, OS_WRITE, OS_CREATE, OS_REMOVE, OS_RENAME, OS_LINK, OS_READLINK, OS_READDIR, OS_READDIRPLUS, OS_SETATTR2, OS_WRITE2, OS_READDIRPLUSX, OS_GETXATTR, OS_SETXATTR, OS_LISTXATTR, OS_REMOVEXATTR, OS_FSYNC, OS_FSYNC2, OS_STATFS, OS_CLOSE, OS_FSYNC2_DATA, OS_FSYNC2_FULL, OS_FSYNC2_BARRIER, OS_N };
static const char *const os_names[OS_N] = { "root", "lookup", "getattr", "setattr", "read", "write", "create", "remove", "rename", "link", "readlink", "readdir", "readdirplus", "setattr2", "write2", "readdirplusx", "getxattr", "setxattr", "listxattr", "removexattr", "fsync", "fsync2", "statfs", "close", "fsync2_data", "fsync2_full", "fsync2_barrier" };
static struct { _Atomic uint64_t n, wall_ns, cpu_ns, bytes, b[4]; } os_tab[OS_N];
static uint64_t os_period_ns;
static _Atomic uint64_t os_last_ns;

static uint64_t
os_now(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void
os_print(const char *why)
{
	char line[256];
	fprintf(stderr, "hostfs-opstats %s: op n wall_ms cpu_ms wait_ms mean_wall_us mean_cpu_us bytes | <10us <100us <1ms >=1ms\n",
	    why);
	for (int k = 0; k < OS_N; k++) {
		uint64_t n = atomic_load(&os_tab[k].n), w = atomic_load(&os_tab[k].wall_ns), c = atomic_load(&os_tab[k].cpu_ns);
		if (n == 0) {
			continue;
		}
		snprintf(line, sizeof(line), "hostfs-opstats %s: %s %llu %.1f %.1f %.1f %.1f %.1f %llu | %llu %llu %llu %llu\n", why,
		    os_names[k], (unsigned long long)n, (double)w / 1e6, (double)c / 1e6, (double)(w > c ? w - c : 0) / 1e6,
		    (double)w / 1e3 / (double)n, (double)c / 1e3 / (double)n, (unsigned long long)atomic_load(&os_tab[k].bytes),
		    (unsigned long long)atomic_load(&os_tab[k].b[0]), (unsigned long long)atomic_load(&os_tab[k].b[1]),
		    (unsigned long long)atomic_load(&os_tab[k].b[2]), (unsigned long long)atomic_load(&os_tab[k].b[3]));
		fputs(line, stderr);
	}
	fprintf(stderr, "hostfs-opstats %s: handle fds %lld cap %lld refused %llu\n", why, (long long)atomic_load(&g_hfd),
	    (long long)atomic_load(&g_hfd_cap), (unsigned long long)atomic_load(&g_hfd_refused));
	if (atomic_load(&g_dh_try)) {
		fprintf(stderr, "hostfs-opstats %s: dirhint tries %llu opened %llu\n", why,
		    (unsigned long long)atomic_load(&g_dh_try), (unsigned long long)atomic_load(&g_dh_hit));
	}
}

static void
os_atexit(void)
{
	os_print("exit");
}

static void
os_end(int k, uint64_t w0, uint64_t c0, int64_t r, int io)
{
	uint64_t w1 = os_now(CLOCK_MONOTONIC), c1 = os_now(CLOCK_THREAD_CPUTIME_ID), w = w1 - w0, last;
	atomic_fetch_add(&os_tab[k].n, 1);
	atomic_fetch_add(&os_tab[k].wall_ns, w);
	atomic_fetch_add(&os_tab[k].cpu_ns, c1 > c0 ? c1 - c0 : 0);
	if (io && r > 0) {
		atomic_fetch_add(&os_tab[k].bytes, (uint64_t)r);
	}
	atomic_fetch_add(&os_tab[k].b[w < 10000 ? 0 : w < 100000 ? 1 : w < 1000000 ? 2 : 3], 1);
	last = atomic_load(&os_last_ns);
	if (w1 - last >= os_period_ns && atomic_compare_exchange_strong(&os_last_ns, &last, w1)) {
		os_print("periodic");
	}
}
static int64_t
UM_HCALL os_root(uint32_t e, um_hfd_t *o)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_root(e, o);
	os_end(OS_ROOT, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_lookup(um_hfd_t d, const char *nm, uint32_t fl, um_hfd_t *o, struct um_hfs_attr *a)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_lookup(d, nm, fl, o, a);
	os_end(OS_LOOKUP, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_getattr(um_hfd_t f, struct um_hfs_attr *a)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_getattr(f, a);
	os_end(OS_GETATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_setattr(um_hfd_t f, const struct um_hfs_attr *a, uint32_t m)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_setattr(f, a, m);
	os_end(OS_SETATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_read(um_hfd_t f, uint64_t off, void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_read(f, off, b, l);
	os_end(OS_READ, w0, c0, r, 1);
	return r;
}
static int64_t
UM_HCALL os_write(um_hfd_t f, uint64_t off, const void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_write(f, off, b, l);
	os_end(OS_WRITE, w0, c0, r, 1);
	return r;
}
static int64_t
UM_HCALL os_create(um_hfd_t d, const char *nm, uint32_t mo, uint32_t ty, const char *lt, um_hfd_t *o,
	struct um_hfs_attr *a)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_create(d, nm, mo, ty, lt, o, a);
	os_end(OS_CREATE, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_remove(um_hfd_t d, const char *nm, uint32_t isd)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_remove(d, nm, isd);
	os_end(OS_REMOVE, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_rename(um_hfd_t fd_, const char *fr, um_hfd_t td, const char *to, uint32_t fl)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_rename(fd_, fr, td, to, fl);
	os_end(OS_RENAME, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_link(um_hfd_t f, um_hfd_t td, const char *to)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_link(f, td, to);
	os_end(OS_LINK, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_readlink(um_hfd_t f, char *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_readlink(f, b, l);
	os_end(OS_READLINK, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_readdir(um_hfd_t d, uint64_t *c, void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_readdir(d, c, b, l);
	os_end(OS_READDIR, w0, c0, r, 0);
	return r;
}
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
static int64_t
UM_HCALL os_readdirplus(um_hfd_t d, uint64_t *c, void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_readdirplus(d, c, b, l);
	os_end(OS_READDIRPLUS, w0, c0, r, 0);
	return r;
}
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
static int64_t
UM_HCALL os_setattr2(um_hfd_t f, const struct um_hfs_attr *a, uint32_t m, struct um_hfs_attr *o)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_setattr2(f, a, m, o);
	os_end(OS_SETATTR2, w0, c0, r, 0);
	return r;
}
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
static int64_t
UM_HCALL os_write2(um_hfd_t f, uint64_t off, const void *b, uint64_t l, struct um_hfs_attr *o)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_write2(f, off, b, l, o);
	os_end(OS_WRITE2, w0, c0, r, 1);
	return r;
}
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
static int64_t
UM_HCALL os_readdirplusx(um_hfd_t d, uint64_t *c, void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_readdirplusx(d, c, b, l);
	os_end(OS_READDIRPLUSX, w0, c0, r, 0);
	return r;
}
#endif
static int64_t
UM_HCALL os_getxattr(um_hfd_t f, const char *nm, void *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_getxattr(f, nm, b, l);
	os_end(OS_GETXATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_setxattr(um_hfd_t f, const char *nm, const void *b, uint64_t l, uint32_t fl)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_setxattr(f, nm, b, l, fl);
	os_end(OS_SETXATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_listxattr(um_hfd_t f, char *b, uint64_t l)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_listxattr(f, b, l);
	os_end(OS_LISTXATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_removexattr(um_hfd_t f, const char *nm)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_removexattr(f, nm);
	os_end(OS_REMOVEXATTR, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_fsync(um_hfd_t f)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_fsync(f);
	os_end(OS_FSYNC, w0, c0, r, 0);
	return r;
}
#ifdef UM_HOSTOPS_HFS_FSYNC2
static int64_t
UM_HCALL os_fsync2(um_hfd_t f, uint32_t how)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_fsync2(f, how);
	os_end((how == UM_HFS_FSYNC_DATA ? OS_FSYNC2_DATA : how == UM_HFS_FSYNC_FULL ? OS_FSYNC2_FULL : OS_FSYNC2_BARRIER), w0, c0, r, 0);
	return r;
}
#endif
static int64_t
UM_HCALL os_statfs(um_hfd_t f, struct um_hfs_statfs *st)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_statfs(f, st);
	os_end(OS_STATFS, w0, c0, r, 0);
	return r;
}
static int64_t
UM_HCALL os_close(um_hfd_t f)
{
	uint64_t w0 = os_now(CLOCK_MONOTONIC), c0 = os_now(CLOCK_THREAD_CPUTIME_ID);
	int64_t r = hostfs_close(f);
	os_end(OS_CLOSE, w0, c0, r, 0);
	return r;
}

void
hostfs_fill_ops(struct um_hostops *ops)
{
	ops->hfs_root = hostfs_root;
	ops->hfs_lookup = hostfs_lookup;
	ops->hfs_getattr = hostfs_getattr;
	ops->hfs_setattr = hostfs_setattr;
	ops->hfs_read = hostfs_read;
	ops->hfs_write = hostfs_write;
	ops->hfs_create = hostfs_create;
	ops->hfs_remove = hostfs_remove;
	ops->hfs_rename = hostfs_rename;
	ops->hfs_link = hostfs_link;
	ops->hfs_readlink = hostfs_readlink;
	ops->hfs_readdir = hostfs_readdir;
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
	ops->hfs_readdirplus = hostfs_readdirplus;
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
	ops->hfs_setattr2 = hostfs_setattr2;
	ops->hfs_write2 = hostfs_write2;
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	ops->hfs_readdirplusx = hostfs_readdirplusx;
#endif
	ops->hfs_getxattr = hostfs_getxattr;
	ops->hfs_setxattr = hostfs_setxattr;
	ops->hfs_listxattr = hostfs_listxattr;
	ops->hfs_removexattr = hostfs_removexattr;
	ops->hfs_fsync = hostfs_fsync;
#ifdef UM_HOSTOPS_HFS_FSYNC2
	ops->hfs_fsync2 = hostfs_fsync2;
#endif
	ops->hfs_statfs = hostfs_statfs;
	ops->hfs_close = hostfs_close;
	{
		const char *e = getenv("XNU_UM_HOSTFS_OPSTATS");
		long sec = e != NULL ? strtol(e, NULL, 10) : 0;
		if (sec > 0) {
			os_period_ns = (uint64_t)sec * 1000000000ull;
			atomic_store(&os_last_ns, os_now(CLOCK_MONOTONIC));
			ops->hfs_root = os_root;
			ops->hfs_lookup = os_lookup;
			ops->hfs_getattr = os_getattr;
			ops->hfs_setattr = os_setattr;
			ops->hfs_read = os_read;
			ops->hfs_write = os_write;
			ops->hfs_create = os_create;
			ops->hfs_remove = os_remove;
			ops->hfs_rename = os_rename;
			ops->hfs_link = os_link;
			ops->hfs_readlink = os_readlink;
			ops->hfs_readdir = os_readdir;
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
			ops->hfs_readdirplus = os_readdirplus;
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
			ops->hfs_setattr2 = os_setattr2;
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
			ops->hfs_write2 = os_write2;
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
			ops->hfs_readdirplusx = os_readdirplusx;
#endif
			ops->hfs_getxattr = os_getxattr;
			ops->hfs_setxattr = os_setxattr;
			ops->hfs_listxattr = os_listxattr;
			ops->hfs_removexattr = os_removexattr;
			ops->hfs_fsync = os_fsync;
#ifdef UM_HOSTOPS_HFS_FSYNC2
			ops->hfs_fsync2 = os_fsync2;
#endif
			ops->hfs_statfs = os_statfs;
			ops->hfs_close = os_close;
			atexit(os_atexit);
			fprintf(stderr, "hostfs: op stats every %ld s (XNU_UM_HOSTFS_OPSTATS)\n", sec);
		}
	}
}
