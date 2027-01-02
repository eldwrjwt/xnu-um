/*
 * xnu-um host runtime: spawn and supervise sandboxed helper processes (interface in um_helper.h).
 *
 * The spawn runs on the helper's own supervisor thread: vfork, then in the child (raw syscalls only, the memory is
 * the runtime's) the fixed fd layout (0 /dev/null, 1-2 stderr, 3 control socket, 4.. cfg->fds), default signal dispositions, PR_SET_PDEATHSIG(SIGKILL) tied to the supervisor
 * thread, rlimits (DATA, NOFILE, CORE 0), oom_score_adj, a new user+net+ipc+mount namespace with an identity uid/gid
 * map (user+ipc+mount only for a helper with cfg->keep_net), then execve with a filtered environment. A CLOEXEC
 * status pipe reports the namespace result and any failure before exec. The supervisor then polls the pidfd,
 * cfg->watch_fd and the control socket.
 * The runtime keeps the RAM memfd without CLOEXEC on purpose (stubs inherit it), so the child closes every fd above
 * the fixed layout with close_range; nothing reaches the helper by accident.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "um_helper.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef P_PIDFD
#define P_PIDFD 3
#endif
/* mount_setattr (Linux 5.12; the same number on x86_64 and arm64), without <linux/mount.h> beside <sys/mount.h> */
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif
#define UM_MOUNT_ATTR_RDONLY 0x1u
#define UM_MOUNT_ATTR_NOSUID 0x2u
#define UM_MOUNT_ATTR_NODEV  0x4u
#define UM_MOUNT_ATTR_NOEXEC 0x8u
struct um_mount_attr { uint64_t attr_set, attr_clr, propagation, userns_fd; };
/* the root's two optional directories (rw_dir, ro_dir): open_tree and move_mount (Linux 5.2), openat2 (5.6); the
   same numbers on x86_64 and arm64 */
#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_move_mount
#define SYS_move_mount 429
#endif
#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#define UM_OPEN_TREE_CLONE           1u
#define UM_MOVE_MOUNT_F_EMPTY_PATH   0x4u
#define UM_RESOLVE_NO_MAGICLINKS     0x02u
#define UM_RESOLVE_NO_SYMLINKS       0x04u
#ifndef STATX_ATTR_MOUNT_ROOT
#define STATX_ATTR_MOUNT_ROOT 0x2000
#endif
struct um_open_how { uint64_t flags, mode, resolve; };

extern char **environ;

enum { ROP_DIR, ROP_FILE, ROP_BIND, ROP_DEV, ROP_LINK, ROP_RWDIR, ROP_RODIR };
#define ROOT_OPS_MAX 192
#define ROOT_BUF     32768

struct um_helper {
	struct um_helper_cfg cfg;
	char name[64], path[4096];
	char *argv[34], *envp[129];
	char envbuf[16384];
	char uidmap[64], gidmap[64];
	int ctl, ctl_child, devnull, pidfd, status_pipe[2];
	pid_t pid;
	int isolated;
	pthread_t sup;
	char *rxbuf; /* UM_HELPER_MSG_MAX */
	/* spawn handshake */
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int spawned, spawn_err;
	const char *spawn_why;
	/* cfg->root: the plan build_root makes in the parent; the child only runs it (raw syscalls, no allocation) */
	struct root_op {
		int kind;
		unsigned long flags;
		const char *src, *dst;
		dev_t dev;              /* ROP_RWDIR / ROP_RODIR: the directory the parent checked */
		ino_t ino;
	} rops[ROOT_OPS_MAX];
	int nrops, nbinds, ndevs;
	const char *rbase;          /* where the root tmpfs is mounted in the child's own mount namespace */
	char rbuf[ROOT_BUF];
	size_t roff;
	char rmissing[512];         /* ro entries left out (logged) */
};

/* ---------------- child (after vfork: no libc state changes, only syscalls) ---------------- */
struct child_report { int ns_ok; int stage; int err; int op; }; /* op: the failing root step (-1: none) */

static void child_fail(int sp, struct child_report *r, int stage)
{
	r->stage = stage;
	r->err = errno;
	(void)!write(sp, r, sizeof(*r));
	_exit(127);
}

static void child_write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		(void)!write(fd, s, strlen(s));
		close(fd);
	}
}

static int child_write_file_ok(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, s, strlen(s));
	close(fd);
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

/* ROP_RWDIR / ROP_RODIR in the child: open o->src without following any symlink, take only the directory the parent
   checked (same device and inode), check owner and mode again on this descriptor, clone a bind of it (open_tree),
   set the flags on the clone, move it to o->dst, then read the flags back from o->dst. 0, or -1 with errno set. */
static int child_dir(const struct root_op *o)
{
	const int rw = o->kind == ROP_RWDIR;
	struct um_open_how how = { O_PATH | O_DIRECTORY | O_CLOEXEC, 0, UM_RESOLVE_NO_SYMLINKS | UM_RESOLVE_NO_MAGICLINKS };
	struct stat st;
	struct statx sx;
	struct statvfs v;
	int fd = (int)syscall(SYS_openat2, AT_FDCWD, o->src, &how, sizeof(how)), t = -1, ok = 0;
	if (fd < 0)
		return -1;
	errno = EPERM;
	if (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_dev != o->dev || st.st_ino != o->ino)
		goto out;
	if (rw ? (st.st_uid != getuid() || (st.st_mode & 07777) != 0700) : (st.st_mode & 022) != 0)
		goto out;
	if (!rw && (statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx) ||
	            !(sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) || (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT)))
		goto out;
	struct um_mount_attr ma = { UM_MOUNT_ATTR_NOSUID | UM_MOUNT_ATTR_NODEV | (rw ? UM_MOUNT_ATTR_NOEXEC : UM_MOUNT_ATTR_RDONLY),
	                            rw ? UM_MOUNT_ATTR_RDONLY : 0, 0, 0 };
	t = (int)syscall(SYS_open_tree, fd, "", UM_OPEN_TREE_CLONE | O_CLOEXEC | AT_EMPTY_PATH);
	if (t < 0 || syscall(SYS_mount_setattr, t, "", AT_EMPTY_PATH, &ma, sizeof(ma)) ||
	    syscall(SYS_move_mount, t, "", AT_FDCWD, o->dst, UM_MOVE_MOUNT_F_EMPTY_PATH))
		goto out;
	errno = EPERM;
	const unsigned long want = ST_NOSUID | ST_NODEV | (rw ? ST_NOEXEC : ST_RDONLY);
	if (statvfs(o->dst, &v) || (v.f_flag & want) != want || (rw && (v.f_flag & ST_RDONLY)))
		goto out;
	ok = 1;
out:
	{
		const int e = errno;
		if (t >= 0)
			close(t);
		close(fd);
		errno = e;
	}
	return ok ? 0 : -1;
}

/* cfg->root, in the child's own mount namespace: run the parent's plan (build_root), then pivot_root into it.
   op -1 .. -5: the steps around the plan (private, tmpfs, chdir, pivot_root, detach + read-only root). Every step
   that fails ends the child here (child_fail: _exit before execve), so the device never runs with a partial root. */
static void child_root(const struct um_helper *h, int sp, struct child_report *r)
{
	r->op = -1;
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		child_fail(sp, r, 8);
	r->op = -2;
	if (mount("tmpfs", h->rbase, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=1m,nr_inodes=4096,mode=0755"))
		child_fail(sp, r, 8);
	for (int i = 0; i < h->nrops; i++) {
		const struct root_op *o = &h->rops[i];
		r->op = i;
		int fd;
		switch (o->kind) {
		case ROP_DIR:
			if (mkdir(o->dst, 0755) && errno != EEXIST)
				child_fail(sp, r, 8);
			break;
		case ROP_FILE:
			if ((fd = open(o->dst, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644)) < 0)
				child_fail(sp, r, 8);
			close(fd);
			break;
		case ROP_BIND: { /* read-only; the source mount's locked flags (o->flags) must be kept on the remount */
			/* the remount covers the top mount only; mount_setattr makes every mount below it read-only too (a
			   missing call, ENOSYS, fails like any other step) */
			struct um_mount_attr ma = { UM_MOUNT_ATTR_RDONLY | UM_MOUNT_ATTR_NOSUID | UM_MOUNT_ATTR_NODEV, 0, 0, 0 };
			if (mount(o->src, o->dst, NULL, MS_BIND | MS_REC, NULL) ||
			    mount(NULL, o->dst, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV | o->flags, NULL) ||
			    syscall(SYS_mount_setattr, AT_FDCWD, o->dst, AT_RECURSIVE, &ma, sizeof(ma)))
				child_fail(sp, r, 8);
			break;
		}
		case ROP_DEV: /* one character device, read-write, never a directory */
			if (mount(o->src, o->dst, NULL, MS_BIND, NULL) ||
			    mount(NULL, o->dst, NULL, MS_REMOUNT | MS_BIND | MS_NOSUID | MS_NOEXEC | o->flags, NULL))
				child_fail(sp, r, 8);
			break;
		case ROP_LINK:
			if (symlink(o->src, o->dst))
				child_fail(sp, r, 8);
			break;
		case ROP_RWDIR:
		case ROP_RODIR:
			if (child_dir(o))
				child_fail(sp, r, 8);
			break;
		}
	}
	r->op = -3;
	if (chdir(h->rbase))
		child_fail(sp, r, 8);
	r->op = -4;
	if (syscall(SYS_pivot_root, ".", "."))
		child_fail(sp, r, 8);
	r->op = -5;
	if (umount2(".", MNT_DETACH) || chdir("/") ||
	    mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
		child_fail(sp, r, 8);
	r->op = -1;
}

static void child_main(struct um_helper *h, pid_t parent)
{
	struct child_report r = { 0, 0, 0, -1 };
	int sp = h->status_pipe[1]; /* never write to *h here: it is the parent's memory (vfork) */
	/* 1. fixed fd layout: dup every source above the layout first (dup2 onto the same number would keep CLOEXEC) */
	int n = UM_HELPER_FD_FIRST + h->cfg.nfds;
	int src[UM_HELPER_FD_FIRST + UM_HELPER_MAX_FDS] = { h->devnull, 2, 2, h->ctl_child };
	for (int i = 0; i < h->cfg.nfds; i++)
		src[UM_HELPER_FD_FIRST + i] = h->cfg.fds[i];
	int tmp[UM_HELPER_FD_FIRST + UM_HELPER_MAX_FDS];
	for (int i = 0; i < n; i++)
		if ((tmp[i] = fcntl(src[i], F_DUPFD, 64)) < 0)
			child_fail(sp, &r, 1);
	if ((sp = fcntl(sp, F_DUPFD_CLOEXEC, 64)) < 0)
		child_fail(h->status_pipe[1], &r, 1);
	for (int i = 0; i < n; i++)
		if (dup2(tmp[i], i) != i)
			child_fail(sp, &r, 2);
	/* close everything else except the status pipe (CLOEXEC; closed by execve) */
	if ((sp > n && syscall(SYS_close_range, (unsigned)n, (unsigned)sp - 1, 0)) ||
	    syscall(SYS_close_range, (unsigned)sp + 1, ~0u, 0))
		child_fail(sp, &r, 3);
	/* 2. signals: default dispositions, empty mask (execve keeps ignored signals and the mask) */
	struct sigaction dfl;
	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	for (int s = 1; s < 65; s++)
		if (s != SIGKILL && s != SIGSTOP)
			sigaction(s, &dfl, NULL);
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	/* 3. die with the supervisor thread; the runtime may already be gone */
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
		child_fail(sp, &r, 4);
	/* 4. limits */
	struct rlimit rl;
	if (h->cfg.rlimit_data) {
		rl.rlim_cur = rl.rlim_max = h->cfg.rlimit_data;
		if (setrlimit(RLIMIT_DATA, &rl))
			child_fail(sp, &r, 5);
	}
	rl.rlim_cur = rl.rlim_max = h->cfg.rlimit_nofile ? h->cfg.rlimit_nofile : 64;
	if (setrlimit(RLIMIT_NOFILE, &rl))
		child_fail(sp, &r, 5);
	rl.rlim_cur = rl.rlim_max = 0;
	setrlimit(RLIMIT_CORE, &rl);
	/* RLIMIT_NICE 0: the helper can only ever lower its priority (raise nice; no RT). With the sandbox's
	   setpriority/sched_setscheduler rules (sandbox.c) the kernel refuses any nice below the current one. */
	if (setrlimit(RLIMIT_NICE, &rl))
		child_fail(sp, &r, 5);
	if (h->cfg.oom_score_adj > 0) {
		char b[8];
		int v = h->cfg.oom_score_adj > 1000 ? 1000 : h->cfg.oom_score_adj, n = 0;
		char d[8];
		do d[n++] = (char)('0' + v % 10); while ((v /= 10) && n < 7);
		for (int i = 0; i < n; i++)
			b[i] = d[n - 1 - i];
		b[n] = 0;
		child_write_file("/proc/self/oom_score_adj", b);
	}
	/* 5. namespaces: no network (unless keep_net: the NAT helper's sockets are the host's), no IPC with the host,
	   private mounts, identity-mapped uid/gid */
	if (unshare(CLONE_NEWUSER | (h->cfg.keep_net ? 0 : CLONE_NEWNET) | CLONE_NEWIPC | CLONE_NEWNS) == 0) {
		child_write_file("/proc/self/setgroups", "deny");
		r.ns_ok = !child_write_file_ok("/proc/self/uid_map", h->uidmap) &&
		          !child_write_file_ok("/proc/self/gid_map", h->gidmap);
		if (!r.ns_ok)
			child_fail(sp, &r, 6);
	} else if (h->cfg.require_ns || h->cfg.root) {
		child_fail(sp, &r, 6);
	}
	/* 6. the minimal root (cfg->root): only the planned files exist from here on */
	if (h->cfg.root)
		child_root(h, sp, &r);
	(void)!write(sp, &r, sizeof(r)); /* ns result; execve closes the pipe */
	execve(h->path, h->argv, h->envp);
	child_fail(sp, &r, 7);
}

/* ---------------- parent ---------------- */
static const char *stage_name(int s)
{
	static const char *const n[] = { "?", "fd dup", "fd layout", "close_range", "pdeathsig", "rlimit",
	                                 "namespaces (user+net+ipc+mount)", "execve", "minimal root" };
	return s > 0 && s < 9 ? n[s] : n[0];
}

static int env_key_in(const char *kv, const char *const *list)
{
	size_t k = strcspn(kv, "=");
	for (; list && *list; list++)
		if (!strncmp(*list, kv, k) && (*list)[k] == '=')
			return 1;
	return 0;
}

static int env_passed(const char *kv)
{
	static const char *const pre[] = { "VK_", "MESA_", "LP_", "GALLIUM_", "XNU_UM_", "LD_LIBRARY_PATH=",
	                                   "TZ=", NULL };
	for (int i = 0; pre[i]; i++)
		if (!strncmp(kv, pre[i], strlen(pre[i])))
			return 1;
	return 0;
}

static int build_exec(struct um_helper *h)
{
	const struct um_helper_cfg *c = &h->cfg;
	snprintf(h->name, sizeof(h->name), "%s", c->name ? c->name : "xnu-um-helper");
	/* path: cfg, $XNU_UM_<NAME>_PATH, or next to the running binary */
	char var[96], *v = var;
	v += snprintf(var, sizeof(var), "XNU_UM_");
	for (const char *p = h->name + (strncmp(h->name, "xnu-um-", 7) ? 0 : 7); *p && v < var + sizeof(var) - 6; p++)
		*v++ = *p == '-' ? '_' : (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
	snprintf(v, (size_t)(var + sizeof(var) - v), "_PATH");
	const char *e = getenv(var);
	if (c->path)
		snprintf(h->path, sizeof(h->path), "%s", c->path);
	else if (e && *e)
		snprintf(h->path, sizeof(h->path), "%s", e);
	else {
		char self[3901];
		ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
		if (n <= 0 || n >= (ssize_t)sizeof(self) - 1)
			return n <= 0 ? -ENOENT : -ENAMETOOLONG;
		self[n] = 0;
		char *sl = strrchr(self, '/');
		if (sl)
			*sl = 0;
		if ((size_t)snprintf(h->path, sizeof(h->path), "%.3900s/%s", self, h->name) >= sizeof(h->path))
			return -ENAMETOOLONG;
	}
	if (access(h->path, X_OK))
		return -errno;
	int a = 0;
	h->argv[a++] = h->name;
	for (const char *const *p = c->argv; p && *p && a < 33; p++)
		h->argv[a++] = (char *)*p;
	h->argv[a] = NULL;
	/* environment: cfg first (it wins), then defaults, then the allowlisted host variables */
	static const char *const defaults[] = { "HOME=/nonexistent", "MESA_SHADER_CACHE_DISABLE=1", NULL };
	size_t off = 0;
	int n = 0;
	const char *const *lists[3] = { c->env, defaults, (const char *const *)environ };
	for (int l = 0; l < (c->pass_host_env ? 3 : 2); l++)
		for (const char *const *p = lists[l]; p && *p && n < 128; p++) {
			if (l == 2 && !env_passed(*p))
				continue;
			if (l > 0 && env_key_in(*p, c->env))
				continue;
			if (l == 2 && env_key_in(*p, defaults))
				continue;
			size_t len = strlen(*p) + 1;
			if (off + len > sizeof(h->envbuf))
				return -E2BIG;
			memcpy(h->envbuf + off, *p, len);
			h->envp[n++] = h->envbuf + off;
			off += len;
		}
	h->envp[n] = NULL;
	snprintf(h->uidmap, sizeof(h->uidmap), "%u %u 1", (unsigned)getuid(), (unsigned)getuid());
	snprintf(h->gidmap, sizeof(h->gidmap), "%u %u 1", (unsigned)getgid(), (unsigned)getgid());
	return 0;
}

/* ---------------- cfg->root: the plan (parent side) ---------------- */
static const char *rstr(struct um_helper *h, const char *a, const char *b)
{
	const size_t la = strlen(a), lb = b ? strlen(b) : 0;
	if (h->roff + la + lb + 1 > sizeof(h->rbuf))
		return NULL;
	char *d = h->rbuf + h->roff;
	memcpy(d, a, la);
	if (lb)
		memcpy(d + la, b, lb);
	d[la + lb] = 0;
	h->roff += la + lb + 1;
	return d;
}

/* pass 1 keeps the path inside the new root in dst; build_root prefixes the base once it is chosen */
static int rop(struct um_helper *h, int kind, unsigned long flags, const char *src, const char *rel)
{
	for (int i = 0; i < h->nrops; i++) {
		const struct root_op *o = &h->rops[i];
		if (strcmp(o->dst, rel))
			continue;
		if (o->kind == kind && (kind == ROP_DIR || kind == ROP_FILE))
			return 0;                   /* the same directory or mount-point file again */
		if (o->kind == kind && (kind == ROP_BIND || kind == ROP_DEV) && !strcmp(o->src, src))
			return 0;                   /* two entries resolving to one path */
		if ((kind == ROP_BIND && (o->kind == ROP_DIR || o->kind == ROP_FILE)) || (kind == ROP_DEV && o->kind == ROP_FILE) ||
		    ((kind == ROP_RWDIR || kind == ROP_RODIR) && o->kind == ROP_DIR))
			continue;                   /* its own mount point */
		return -EEXIST;                 /* two different things at one path */
	}
	if (h->nrops >= ROOT_OPS_MAX)
		return -E2BIG;
	struct root_op *o = &h->rops[h->nrops++];
	o->kind = kind;
	o->flags = flags;
	o->src = src;
	o->dst = rel;
	return 0;
}

/* the directories leading to rel (not rel itself) */
static int rdirs(struct um_helper *h, const char *rel)
{
	char b[4096];
	snprintf(b, sizeof(b), "%s", rel);
	for (char *p = b + 1; (p = strchr(p, '/')); p++) {
		*p = 0;
		const char *d = rstr(h, b, NULL);
		int r = d ? rop(h, ROP_DIR, 0, NULL, d) : -E2BIG;
		*p = '/';
		if (r)
			return r;
	}
	return 0;
}

/* the source mount's flags a bind remount inside a user namespace must keep (they are locked) */
static unsigned long locked_flags(const char *path)
{
	struct statvfs v;
	if (statvfs(path, &v))
		return 0;
	unsigned long f = 0;
	if (v.f_flag & ST_RDONLY)
		f |= MS_RDONLY;
	if (v.f_flag & ST_NOSUID)
		f |= MS_NOSUID;
	if (v.f_flag & ST_NODEV)
		f |= MS_NODEV;
	if (v.f_flag & ST_NOEXEC)
		f |= MS_NOEXEC;
	return f;              /* no atime flag: a bind remount then keeps the source's atime flags (locked too) */
}

static void rmiss(struct um_helper *h, const char *path)
{
	size_t n = strlen(h->rmissing);
	snprintf(h->rmissing + n, sizeof(h->rmissing) - n, "%s%s", n ? ", " : "", path);
}

/* a read-only entry: a symlink as itself (at its directory's resolved path), else a directory or regular file bound at
   its resolved path. link_only: a symlink or nothing (never a bind). */
static int root_ro(struct um_helper *h, const char *e, int link_only)
{
	struct stat st;
	char real[4096];
	if (e[0] != '/' || !strcmp(e, "/"))
		return -EINVAL;
	if (lstat(e, &st)) {
		rmiss(h, e);
		return 0;
	}
	if (S_ISLNK(st.st_mode)) {
		char t[4096], dir[4096];
		ssize_t n = readlink(e, t, sizeof(t) - 1);
		const char *sl = strrchr(e, '/');
		if (n <= 0 || !sl[1])
			return -EINVAL;
		t[n] = 0;
		snprintf(dir, sizeof(dir), "%.*s", (int)(sl - e), e);
		if (!realpath(dir[0] ? dir : "/", real))
			return -EINVAL;
		const char *ts = rstr(h, t, NULL), *rel = rstr(h, strcmp(real, "/") ? real : "", sl);
		int r = ts && rel ? rdirs(h, rel) : -E2BIG;
		return r ? r : rop(h, ROP_LINK, 0, ts, rel);
	}
	if (link_only)
		return 0;
	if (!realpath(e, real) || !strcmp(real, "/") || stat(real, &st))
		return -EINVAL;
	if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
		rmiss(h, e);                    /* neither: left out, named */
		return 0;
	}
	const char *src = rstr(h, real, NULL);
	int r = src ? rdirs(h, src) : -E2BIG;
	if (!r)
		r = rop(h, S_ISDIR(st.st_mode) ? ROP_DIR : ROP_FILE, 0, NULL, src);
	if (!r)
		r = rop(h, ROP_BIND, locked_flags(real), src, src);
	if (!r)
		h->nbinds++;
	return r;
}

static int root_dev(struct um_helper *h, const char *e)
{
	struct stat st;
	char real[4096];
	if (e[0] != '/' || !realpath(e, real) || stat(real, &st))
		return -ENOENT;
	if (!S_ISCHR(st.st_mode))
		return -ENODEV;                 /* never a directory, a file or a block device */
	const char *src = rstr(h, real, NULL);
	int r = src ? rdirs(h, src) : -E2BIG;
	if (!r)
		r = rop(h, ROP_FILE, 0, NULL, src);
	if (!r)
		r = rop(h, ROP_DEV, locked_flags(real), src, src);
	return r;
}

/* a plain path for rw_dir / ro_dir / rw_at: absolute, not "/", no "." or ".." component, no "//", no slash at the end */
static int plain_path(const char *p)
{
	const size_t n = strlen(p);
	if (p[0] != '/' || n < 2 || n >= 4096 || p[n - 1] == '/' || strstr(p, "//"))
		return 0;
	for (const char *c = p; (c = strchr(c, '/')); c++)
		if ((c[1] == '.' && (c[2] == '/' || !c[2])) || (c[1] == '.' && c[2] == '.' && (c[3] == '/' || !c[3])))
			return 0;
	return 1;
}

/* rw_dir (rw 1) or ro_dir (rw 0): the parent's check (um_helper.h), once, on one descriptor; the op keeps its device
   and inode for the child's own check. at: where inside the root (rw_at, or the path itself). */
static int root_dir(struct um_helper *h, const char *path, const char *at, int rw, const char **why)
{
	struct um_open_how how = { O_PATH | O_DIRECTORY | O_CLOEXEC, 0, UM_RESOLVE_NO_SYMLINKS | UM_RESOLVE_NO_MAGICLINKS };
	struct stat st;
	struct statx sx;
	struct statvfs v;
	*why = rw ? "minimal root: the read-write directory is not a plain absolute path" :
	            "minimal root: the read-only directory is not a plain absolute path";
	if (!plain_path(path) || !plain_path(at))
		return -EINVAL;
	*why = rw ? "minimal root: the read-write directory is missing, or a symlink lies on its path" :
	            "minimal root: the read-only directory is missing, or a symlink lies on its path";
	int fd = (int)syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how)), r = -EPERM;
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISDIR(st.st_mode)) {
		*why = "minimal root: an optional directory is not a directory";
	} else if (rw && (st.st_uid != getuid() || (st.st_mode & 07777) != 0700)) {
		*why = "minimal root: the read-write directory is not ours with mode 0700";
	} else if (rw && (fstatvfs(fd, &v) || (v.f_flag & ST_RDONLY))) {
		*why = "minimal root: the read-write directory lies on a read-only mount";
	} else if (!rw && (st.st_mode & 022)) {
		*why = "minimal root: the read-only directory is writable by group or others";
	} else if (!rw && (statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx) ||
	                   !(sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) || (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT))) {
		*why = "minimal root: the read-only directory is the root of a mount (or that is not known)";
	} else {
		r = 0;
	}
	close(fd);
	if (r)
		return r;
	*why = "minimal root: plan too large, or an optional directory at a path the root already uses";
	const char *src = rstr(h, path, NULL), *dst = rstr(h, at, NULL);
	if (!src || !dst)
		return -E2BIG;
	if ((r = rdirs(h, dst)) || (r = rop(h, ROP_DIR, 0, NULL, dst)) ||
	    (r = rop(h, rw ? ROP_RWDIR : ROP_RODIR, 0, src, dst)))
		return r;
	h->rops[h->nrops - 1].dev = st.st_dev;
	h->rops[h->nrops - 1].ino = st.st_ino;
	*why = NULL;
	return 0;
}

/* the plan for cfg->root; h->path becomes the executable's resolved path (bound at the same path inside) */
static int build_root(struct um_helper *h, const char **why)
{
	const struct um_helper_root *rt = h->cfg.root;
	int nro = 0, ndev = 0, nl = 0, r;
	for (const char *const *p = rt->ro; p && *p; p++)
		nro++;
	for (const char *const *p = rt->links; p && *p; p++)
		nl++;
	for (const char *const *p = rt->dev; p && *p; p++)
		ndev++;
	*why = "minimal root: too many entries";
	if (nro > UM_HELPER_ROOT_MAX_RO || ndev > UM_HELPER_ROOT_MAX_DEV || nl > UM_HELPER_ROOT_MAX_RO)
		return -E2BIG;
	char real[4096];
	*why = "minimal root: executable path";
	if (!realpath(h->path, real))
		return -errno;
	snprintf(h->path, sizeof(h->path), "%s", real);
	const char *exe = rstr(h, real, NULL);
	if (!exe || (r = rdirs(h, exe)) || (r = rop(h, ROP_FILE, 0, NULL, exe)) ||
	    (r = rop(h, ROP_BIND, locked_flags(real), exe, exe)))
		return exe ? r : -E2BIG;
	*why = "minimal root: a read-only entry (relative, \"/\", or two kinds at one path)";
	for (const char *const *p = rt->ro; p && *p; p++)
		if ((r = root_ro(h, *p, 0)))
			return r;
	for (const char *const *p = rt->links; p && *p; p++)
		if ((r = root_ro(h, *p, 1)))
			return r;
	*why = "minimal root: a device entry is missing or not a character device";
	if ((r = root_dev(h, "/dev/null")))
		return r;
	for (const char *const *p = rt->dev; p && *p; p++, h->ndevs++)
		if ((r = root_dev(h, *p)))
			return r;
	/* the two optional directories; with neither the plan is the same as without them */
	*why = "minimal root: rw_dir and rw_at go together";
	if (!rt->rw_dir != !rt->rw_at)
		return -EINVAL;
	if (rt->rw_dir && (r = root_dir(h, rt->rw_dir, rt->rw_at, 1, why)))
		return r;
	if (rt->ro_dir && (r = root_dir(h, rt->ro_dir, rt->ro_dir, 0, why)))
		return r;
	/* the base: an existing directory of the host's tree, hidden only inside the child's own mount namespace, with
	   no source under it (the tmpfs would hide it) */
	static const char *const bases[] = { "/mnt", "/media", "/srv", "/opt", "/run", "/tmp", NULL };
	h->rbase = NULL;
	for (int b = 0; bases[b] && !h->rbase; b++) {
		struct stat st;
		if (lstat(bases[b], &st) || !S_ISDIR(st.st_mode))
			continue;
		const size_t l = strlen(bases[b]);
		int clash = 0;
		for (int i = 0; i < h->nrops; i++) {
			const char *s = h->rops[i].src;
			const int k = h->rops[i].kind;
			if ((k == ROP_BIND || k == ROP_DEV || k == ROP_RWDIR || k == ROP_RODIR) &&
			    !strncmp(s, bases[b], l) &&
			    (s[l] == '/' || !s[l]))
				clash = 1;
		}
		if (!clash)
			h->rbase = bases[b];
	}
	*why = "minimal root: no directory to mount it on";
	if (!h->rbase)
		return -ENOENT;
	*why = "minimal root: plan too large";
	for (int i = 0; i < h->nrops; i++)
		if (!(h->rops[i].dst = rstr(h, h->rbase, h->rops[i].dst)))
			return -E2BIG;
	*why = NULL;
	return 0;
}

static const char *rop_name(int k)
{
	static const char *const n[] = { "mkdir", "create", "bind read-only", "bind device", "symlink",
	                                 "bind the read-write directory at", "bind the read-only directory at" };
	return k >= 0 && k < 7 ? n[k] : "?";
}

static void spawn_done(struct um_helper *h, int err, const char *why)
{
	pthread_mutex_lock(&h->mu);
	h->spawned = 1;
	h->spawn_err = err;
	h->spawn_why = why;
	pthread_cond_signal(&h->cv);
	pthread_mutex_unlock(&h->mu);
}

static void drain_ctl(struct um_helper *h)
{
	char *buf = h->rxbuf;
	for (;;) {
		char cbuf[CMSG_SPACE(8 * sizeof(int))];
		struct iovec iov = { buf, UM_HELPER_MSG_MAX };
		struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		ssize_t n = recvmsg(h->ctl, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (n <= 0)
			return;
		int fds[8], nfds = 0;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
				int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
				for (int i = 0; i < k; i++) {
					int fd;
					memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
					if (nfds < 8)
						fds[nfds++] = fd;
					else
						close(fd);
				}
			}
		if (h->cfg.on_msg && !(m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
			h->cfg.on_msg(h->cfg.ctx, buf, (size_t)n, fds, nfds);
		for (int i = 0; i < nfds; i++)
			close(fds[i]);
	}
}

static void *sup_main(void *arg)
{
	struct um_helper *h = arg;
	sigset_t all;
	sigfillset(&all);
	/* never the synchronous fault signals. This thread runs the helper callbacks (on_msg/on_event/
	   on_dead); a fault in them with SIGSEGV blocked killed the VM with no crash report (core/hostthread.c) */
	sigdelset(&all, SIGSEGV);
	sigdelset(&all, SIGBUS);
	sigdelset(&all, SIGILL);
	sigdelset(&all, SIGFPE);
	sigdelset(&all, SIGTRAP);
	pthread_sigmask(SIG_BLOCK, &all, NULL); /* process-directed signals go to other threads; the child resets */
	pthread_setname_np(pthread_self(), "um-helper-sup");
	pid_t parent = getpid();
	pid_t pid = vfork();
	if (pid == 0)
		child_main(h, parent); /* does not return */
	close(h->status_pipe[1]);
	h->status_pipe[1] = -1;
	if (pid < 0) {
		close(h->status_pipe[0]);
		spawn_done(h, -errno, "vfork");
		return NULL;
	}
	struct child_report r[2];
	ssize_t n = read(h->status_pipe[0], r, sizeof(r));
	close(h->status_pipe[0]);
	if (n >= (ssize_t)sizeof(r[0]))
		h->isolated = r[0].ns_ok;
	if (n == (ssize_t)sizeof(r) || (n == (ssize_t)sizeof(r[0]) && r[0].stage)) {
		struct child_report *f = n == (ssize_t)sizeof(r) ? &r[1] : &r[0];
		if (f->stage == 8) {
			static const char *const step[] = { "", "make mounts private", "mount the tmpfs", "chdir",
			                                    "pivot_root", "detach the old root / read-only root" };
			if (f->op >= 0 && f->op < h->nrops)
				um_log("%s: minimal root: %s %s failed: errno %d", h->name, rop_name(h->rops[f->op].kind),
				       h->rops[f->op].dst + strlen(h->rbase), f->err);
			else
				um_log("%s: minimal root: %s failed: errno %d", h->name, step[f->op <= -1 && f->op >= -5 ? -f->op : 0],
				       f->err);
		}
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
		spawn_done(h, -(f->err ? f->err : EIO), stage_name(f->stage));
		return NULL;
	}
	h->pid = pid;
	h->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
	if (h->pidfd < 0) {
		kill(pid, SIGKILL);
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
		spawn_done(h, -errno, "pidfd_open");
		return NULL;
	}
	spawn_done(h, 0, NULL);
	struct pollfd p[3] = { { h->pidfd, POLLIN, 0 }, { h->cfg.watch_fd, POLLIN, 0 }, { h->ctl, POLLIN, 0 } };
	for (;;) {
		if (poll(p, 3, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents & POLLIN) {
			uint64_t v;
			if (read(h->cfg.watch_fd, &v, sizeof(v)) == sizeof(v)) {
				if (h->cfg.on_event)
					h->cfg.on_event(h->cfg.ctx, v);
			} else if (errno != EAGAIN && errno != EINTR) {
				p[1].fd = -1; /* not an eventfd, or broken: stop watching */
			}
		} else if (p[1].revents & (POLLERR | POLLNVAL)) {
			p[1].fd = -1;
		}
		if (p[2].revents & (POLLIN | POLLHUP | POLLERR)) {
			drain_ctl(h);
			if (p[2].revents & (POLLHUP | POLLERR))
				p[2].fd = -1; /* the helper closed its end; keep waiting for the exit */
		}
		if (p[0].revents & POLLIN)
			break;
	}
	siginfo_t si;
	memset(&si, 0, sizeof(si));
	while (waitid((idtype_t)P_PIDFD, (id_t)h->pidfd, &si, WEXITED) < 0 && errno == EINTR)
		;
	drain_ctl(h);
	int ws = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : (si.si_status & 0x7f);
	if (h->cfg.on_exit)
		h->cfg.on_exit(h->cfg.ctx, ws);
	return NULL;
}

/* live helper registry (memlog.c) */
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { const struct um_helper *h; pid_t pid; char name[64]; } g_live[UM_HELPER_LIVE_MAX];   /* = h->name */

static void live_set(const struct um_helper *h, int add)
{
	pthread_mutex_lock(&g_live_mu);
	for (int i = 0; i < UM_HELPER_LIVE_MAX; i++)
		if (add ? !g_live[i].h : g_live[i].h == h) {
			g_live[i].h = add ? h : NULL;
			g_live[i].pid = add ? h->pid : 0;
			snprintf(g_live[i].name, sizeof(g_live[i].name), "%s", add ? h->name : "");
			break;
		}
	pthread_mutex_unlock(&g_live_mu);
}

int um_helper_live(int i, pid_t *pid, char *name, size_t namesz)
{
	int r = 0;
	if (i < 0 || i >= UM_HELPER_LIVE_MAX)
		return 0;
	pthread_mutex_lock(&g_live_mu);
	if (g_live[i].h) {
		*pid = g_live[i].pid;
		snprintf(name, namesz, "%s", g_live[i].name);
		r = 1;
	}
	pthread_mutex_unlock(&g_live_mu);
	return r;
}

int um_helper_spawn(const struct um_helper_cfg *cfg, struct um_helper **out, const char **why)
{
	const char *dummy;
	if (!why)
		why = &dummy;
	*out = NULL;
	struct um_helper *h = calloc(1, sizeof(*h));
	if (!h) {
		*why = "out of memory";
		return -ENOMEM;
	}
	h->cfg = *cfg;
	if (!(h->rxbuf = malloc(UM_HELPER_MSG_MAX))) {
		free(h);
		*why = "out of memory";
		return -ENOMEM;
	}
	h->ctl = h->ctl_child = h->devnull = h->pidfd = -1;
	h->status_pipe[0] = h->status_pipe[1] = -1;
	pthread_mutex_init(&h->mu, NULL);
	pthread_cond_init(&h->cv, NULL);
	int sv[2] = { -1, -1 }, r;
	if (cfg->nfds < 0 || cfg->nfds > UM_HELPER_MAX_FDS || (cfg->nfds && !cfg->fds)) {
		r = -EINVAL;
		*why = "too many inherited fds";
		goto fail;
	}
	if ((r = build_exec(h)) < 0) {
		*why = r == -E2BIG ? "environment too large" : "helper executable not found (or not executable)";
		goto fail;
	}
	/* the uid map is the identity, so a uid 0 helper would keep its capabilities in its own user namespace
	   after execve, could remount the binds writable and, as real uid 0, write to the host's libraries */
	if (cfg->root && (getuid() == 0 || geteuid() == 0)) {
		r = -EPERM;
		*why = "minimal root: refused when the runtime runs as root";
		goto fail;
	}
	if (cfg->root && (r = build_root(h, why)) < 0)
		goto fail;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) ||
	    (h->devnull = open("/dev/null", O_RDWR | O_CLOEXEC)) < 0 || pipe2(h->status_pipe, O_CLOEXEC)) {
		r = -errno;
		*why = "socketpair/pipe";
		goto fail;
	}
	h->ctl = sv[0];
	h->ctl_child = sv[1];
	int bufsz = 4 * UM_HELPER_MSG_MAX;
	setsockopt(h->ctl, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
	if ((r = -pthread_create(&h->sup, NULL, sup_main, h)) < 0) {
		*why = "pthread_create";
		goto fail;
	}
	pthread_mutex_lock(&h->mu);
	while (!h->spawned)
		pthread_cond_wait(&h->cv, &h->mu);
	pthread_mutex_unlock(&h->mu);
	close(h->ctl_child);
	h->ctl_child = -1;
	h->cfg.root = NULL;     /* the caller's (often its stack); the child has run the plan, nothing reads it later */
	if (h->spawn_err) {
		r = h->spawn_err;
		*why = h->spawn_why;
		pthread_join(h->sup, NULL);
		goto fail;
	}
	um_log("%s: pid %d, %s, %s%s", h->name, (int)h->pid, h->path,
	       !h->isolated ? "NOT isolated (unshare refused)"
	       : cfg->keep_net ? "own user+ipc+mount namespaces, the host's network namespace"
	                       : "own user+net+ipc+mount namespaces",
	       cfg->rlimit_data ? "" : ", no RLIMIT_DATA");
	if (h->nrops)
		um_log("%s: minimal root: the executable, %d read-only entries, /dev/null and %d device(s), RLIMIT_NOFILE %u; "
		       "left out (not on this host): %s", h->name, h->nbinds, h->ndevs,
		       cfg->rlimit_nofile ? cfg->rlimit_nofile : 64, h->rmissing[0] ? h->rmissing : "none");
	if (cfg->root && cfg->root->rw_dir)
		um_log("%s: minimal root: %s read-write (nosuid, nodev, noexec) at %s", h->name, cfg->root->rw_dir,
		       cfg->root->rw_at);
	if (cfg->root && cfg->root->ro_dir)
		um_log("%s: minimal root: %s read-only (nosuid, nodev)", h->name, cfg->root->ro_dir);
	live_set(h, 1);
	*out = h;
	return 0;
fail:
	for (int *f = (int[]){ h->ctl, h->ctl_child, h->devnull, h->status_pipe[0], h->status_pipe[1], -2 }; *f != -2;
	     f++)
		if (*f >= 0)
			close(*f);
	pthread_mutex_destroy(&h->mu);
	pthread_cond_destroy(&h->cv);
	free(h->rxbuf);
	free(h);
	return r ? r : -EIO;
}

int um_helper_send(struct um_helper *h, const void *buf, size_t len, const int *fds, int nfds)
{
	if (!h || len > UM_HELPER_MSG_MAX || nfds < 0 || nfds > 8)
		return -EINVAL;
	char cbuf[CMSG_SPACE(8 * sizeof(int))];
	struct iovec iov = { (void *)(uintptr_t)buf, len };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (nfds) {
		memset(cbuf, 0, sizeof(cbuf));
		m.msg_control = cbuf;
		m.msg_controllen = CMSG_SPACE((size_t)nfds * sizeof(int));
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
		memcpy(CMSG_DATA(c), fds, (size_t)nfds * sizeof(int));
	}
	ssize_t n = sendmsg(h->ctl, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n < 0)
		return -errno;
	return n == (ssize_t)len ? 0 : -EIO;
}

pid_t um_helper_pid(const struct um_helper *h) { return h ? h->pid : -1; }

int um_helper_kill(struct um_helper *h)
{
	if (!h || h->pidfd < 0)
		return -EINVAL;
	return syscall(SYS_pidfd_send_signal, h->pidfd, SIGKILL, NULL, 0) ? -errno : 0;
}
int um_helper_isolated(const struct um_helper *h) { return h ? h->isolated : 0; }

void um_helper_stop(struct um_helper *h)
{
	if (!h)
		return;
	live_set(h, 0);
	syscall(SYS_pidfd_send_signal, h->pidfd, SIGKILL, NULL, 0); /* ESRCH if already gone: fine */
	pthread_join(h->sup, NULL);
	for (int *f = (int[]){ h->ctl, h->devnull, h->pidfd, -2 }; *f != -2; f++)
		if (*f >= 0)
			close(*f);
	pthread_mutex_destroy(&h->mu);
	pthread_cond_destroy(&h->cv);
	free(h->rxbuf);
	free(h);
}
