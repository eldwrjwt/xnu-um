/*
 * xnu-um host runtime: spawn and supervise sandboxed helper processes (P-MTL2; interface in um_helper.h).
 *
 * The spawn runs on the helper's own supervisor thread: vfork, then in the child (raw syscalls only, the memory is
 * the runtime's) the fixed fd layout (0 /dev/null, 1-2 stderr, 3 control socket, 4.. cfg->fds), default signal dispositions, PR_SET_PDEATHSIG(SIGKILL) tied to the supervisor
 * thread, rlimits (DATA, NOFILE, CORE 0), oom_score_adj, a new user+net+ipc+mount namespace with an identity uid/gid
 * map, then execve with a filtered environment. A CLOEXEC status pipe reports the namespace result and any failure
 * before exec. The supervisor then polls the pidfd, cfg->watch_fd and the control socket.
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
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef P_PIDFD
#define P_PIDFD 3
#endif

extern char **environ;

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
};

/* ---------------- child (after vfork: no libc state changes, only syscalls) ---------------- */
struct child_report { int ns_ok; int stage; int err; };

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

static void child_main(struct um_helper *h, pid_t parent)
{
	struct child_report r = { 0, 0, 0 };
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
	/* 5. namespaces: no network, no IPC with the host, private mounts, identity-mapped uid/gid */
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWNS) == 0) {
		child_write_file("/proc/self/setgroups", "deny");
		r.ns_ok = !child_write_file_ok("/proc/self/uid_map", h->uidmap) &&
		          !child_write_file_ok("/proc/self/gid_map", h->gidmap);
		if (!r.ns_ok)
			child_fail(sp, &r, 6);
	} else if (h->cfg.require_ns) {
		child_fail(sp, &r, 6);
	}
	(void)!write(sp, &r, sizeof(r)); /* ns result; execve closes the pipe */
	execve(h->path, h->argv, h->envp);
	child_fail(sp, &r, 7);
}

/* ---------------- parent ---------------- */
static const char *stage_name(int s)
{
	static const char *const n[] = { "?", "fd dup", "fd layout", "close_range", "pdeathsig", "rlimit",
	                                 "namespaces (user+net+ipc+mount)", "execve" };
	return s > 0 && s < 8 ? n[s] : n[0];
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
	/* P-CR1: never the synchronous fault signals. This thread runs the helper callbacks (metal's on_msg/on_event/
	   on_dead); a fault in them with SIGSEGV blocked killed the VM with no crash report (runtime/hostthread.c) */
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

/* P-ML1 live helper registry (memlog.c) */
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
	if (h->spawn_err) {
		r = h->spawn_err;
		*why = h->spawn_why;
		pthread_join(h->sup, NULL);
		goto fail;
	}
	um_log("%s: pid %d, %s, %s%s", h->name, (int)h->pid, h->path,
	       h->isolated ? "own user+net+ipc+mount namespaces" : "NOT isolated (unshare refused)",
	       cfg->rlimit_data ? "" : ", no RLIMIT_DATA");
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
