/*
 * Probe helper for test-helper: started by the real core/helper.c (fd 3 control socket, fd 4 the
 * "guest RAM" memfd), it receives a CONFIG-like message carrying two eventfds {irq, doorbell}, locks itself with the
 * real core/sandbox.c and checks the policy from the inside. Every result goes back as one control message
 * "ok <name>" or "FAIL <name>: <detail>"; the last one is "done <failures>".
 *   test-helper-probe full <ram-bytes>   all checks
 *   test-helper-probe exec               lock, then execve: the sandbox must kill the process (SIGSYS)
 *   test-helper-probe root none|dirs ... inside a minimal root, no lock: what the root holds (root_mode)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "um_helper.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U
#endif

static int g_fail;
#define FD_RAM 4
static int g_irq = -1, g_door = -1;
extern char **environ;

static void say(const char *s)
{
	(void)!send(UM_HELPER_FD_CTL, s, strlen(s), MSG_NOSIGNAL);
}

static void rep(int ok, const char *name, const char *fmt, ...)
{
	char b[512];
	int n = snprintf(b, sizeof(b), "%s %s", ok ? "ok" : "FAIL", name);
	if (!ok) {
		g_fail++;
		if (fmt) {
			va_list ap;
			va_start(ap, fmt);
			n += snprintf(b + n, sizeof(b) - (size_t)n, ": ");
			vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
			va_end(ap);
		}
	}
	say(b);
}

/* expect a syscall result of -1 with errno e */
#define EXPECT_ERR(name, call, e)                                                                           \
	do {                                                                                                    \
		errno = 0;                                                                                          \
		long r_ = (long)(call);                                                                             \
		int e_ = errno;                                                                                     \
		rep(r_ == -1 && e_ == (e), name, "got %ld errno %d (%s), want errno %d", r_, e_, strerror(e_), (e)); \
	} while (0)

/* a thread that exists before the lock: TSYNC must cover it */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_go, g_thr_errno = -1;

static void *early_thread(void *a)
{
	(void)a;
	pthread_mutex_lock(&g_mu);
	while (!g_go)
		pthread_cond_wait(&g_cv, &g_mu);
	pthread_mutex_unlock(&g_mu);
	errno = 0;
	int fd = open("/etc/hostname", O_RDONLY);
	g_thr_errno = fd >= 0 ? 0 : errno;
	if (fd >= 0)
		close(fd);
	return NULL;
}

static void *noop_thread(void *a) { return a; }

/* priority rules (two-tier llvmpipe cache): only the calling thread, only downwards. Runs on its own thread so the
   probe's main thread keeps its priority. */
static void *prio_thread(void *a)
{
	struct sched_param sp0 = { 0 }, sp1 = { 1 };
	long tid = syscall(SYS_gettid);
	rep(setpriority(PRIO_PROCESS, 0, 10) == 0, "setpriority-self-lower-ok", "errno %d", errno);
	EXPECT_ERR("setpriority-raise-refused", setpriority(PRIO_PROCESS, 0, 5), EACCES);
	EXPECT_ERR("setpriority-negative-eperm", setpriority(PRIO_PROCESS, 0, -5), EPERM);
	EXPECT_ERR("setpriority-tid-eperm", setpriority(PRIO_PROCESS, (id_t)tid, 19), EPERM);
	EXPECT_ERR("setpriority-parent-eperm", setpriority(PRIO_PROCESS, (id_t)getppid(), 19), EPERM);
	EXPECT_ERR("setpriority-pgrp-eperm", setpriority(PRIO_PGRP, 0, 19), EPERM);
	EXPECT_ERR("setpriority-user-eperm", setpriority(PRIO_USER, 0, 19), EPERM);
	EXPECT_ERR("sched-fifo-eperm", sched_setscheduler(0, SCHED_FIFO, &sp1), EPERM);
	EXPECT_ERR("sched-parent-eperm", sched_setscheduler(getppid(), SCHED_IDLE, &sp0), EPERM);
	EXPECT_ERR("sched-tid-eperm", sched_setscheduler((pid_t)tid, SCHED_BATCH, &sp0), EPERM);
	rep(sched_setscheduler(0, SCHED_BATCH, &sp0) == 0, "sched-batch-self-ok", "errno %d", errno);
	rep(sched_setscheduler(0, SCHED_IDLE, &sp0) == 0, "sched-idle-self-ok", "errno %d", errno);
	EXPECT_ERR("sched-other-eperm", sched_setscheduler(0, SCHED_OTHER, &sp0), EPERM);
	return a;
}

static void prelock_checks(uint64_t ram_bytes)
{
	struct stat st;
	int t = 0;
	socklen_t tl = sizeof(t);
	rep(getsockopt(UM_HELPER_FD_CTL, SOL_SOCKET, SO_TYPE, &t, &tl) == 0 && t == SOCK_SEQPACKET, "fd4-seqpacket",
	    "type %d", t);
	rep(fstat(FD_RAM, &st) == 0 && (uint64_t)st.st_size == ram_bytes, "fd4-ram-size", "size %lld",
	    (long long)st.st_size);
	rep(fstat(0, &st) == 0 && S_ISCHR(st.st_mode), "fd0-devnull", NULL);
	int leaked = -1;
	for (int fd = FD_RAM + 1; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) >= 0) {
			leaked = fd;
			break;
		}
	rep(leaked < 0, "no-fd-above-4", "fd %d is open", leaked);
	rep(fcntl(UM_HELPER_FD_CTL, F_GETFD) == 0 && fcntl(FD_RAM, F_GETFD) == 0, "fd3-4-no-cloexec", NULL);
	int ne = 0;
	for (char **e = environ; *e; e++)
		ne++;
	const char *home = getenv("HOME"), *c = getenv("PROBE_CFG"), *msc = getenv("MESA_SHADER_CACHE_DISABLE");
	rep(ne == 3 && c && !strcmp(c, "yes") && home && !strcmp(home, "/nonexistent") && msc && !strcmp(msc, "1"),
	    "env-only-cfg-and-defaults", "%d variables, PROBE_CFG=%s HOME=%s", ne, c ? c : "-", home ? home : "-");
	/* CONFIG: {irq eventfd, doorbell eventfd} over SCM_RIGHTS, before the lock */
	char buf[64] = "", cbuf[CMSG_SPACE(2 * sizeof(int))];
	struct iovec iov = { buf, sizeof(buf) - 1 };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	struct pollfd pf = { UM_HELPER_FD_CTL, POLLIN, 0 };
	ssize_t n0 = poll(&pf, 1, 5000) == 1 ? recvmsg(UM_HELPER_FD_CTL, &mh, MSG_CMSG_CLOEXEC) : -1;
	struct cmsghdr *cm = n0 > 0 ? CMSG_FIRSTHDR(&mh) : NULL;
	if (cm && cm->cmsg_type == SCM_RIGHTS && cm->cmsg_len == CMSG_LEN(2 * sizeof(int))) {
		memcpy(&g_irq, CMSG_DATA(cm), sizeof(int));
		memcpy(&g_door, CMSG_DATA(cm) + sizeof(int), sizeof(int));
	}
	rep(n0 == 6 && !memcmp(buf, "config", 6) && g_irq >= 0 && g_door >= 0, "config-fds-received", "n %zd fds %d %d",
	    n0, g_irq, g_door);
	char b[128] = "";
	int fd = open("/proc/self/uid_map", O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	unsigned a0 = 0, a1 = 0, a2 = 0;
	int k = sscanf(b, "%u %u %u", &a0, &a1, &a2);
	if (k == 3 && a0 == 0 && a1 == 0 && a2 == 4294967295u)
		say("info not in a user namespace (runtime reports isolation)"); /* unshare refused, require_ns=0 */
	else
		rep(k == 3 && a0 == getuid() && a1 == getuid() && a2 == 1, "uid-map-identity", "'%s'", b);
	struct rlimit rl;
	rep(getrlimit(RLIMIT_CORE, &rl) == 0 && rl.rlim_max == 0, "rlimit-core-0", NULL);
	rep(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_max == 64, "rlimit-nofile-64", "%llu",
	    (unsigned long long)rl.rlim_max);
	rep(prctl(PR_GET_DUMPABLE) == 0, "not-dumpable", NULL);
}

static void postlock_checks(uint64_t ram_bytes)
{
	/* files, sockets */
	EXPECT_ERR("open-eacces", open("/etc/hostname", O_RDONLY), EACCES);
	EXPECT_ERR("openat-dev-eacces", openat(AT_FDCWD, "/dev/dri/renderD128", O_RDWR), EACCES);
	EXPECT_ERR("socket-inet-eacces", socket(AF_INET, SOCK_STREAM, 0), EACCES);
	EXPECT_ERR("socket-unix-eacces", socket(AF_UNIX, SOCK_STREAM, 0), EACCES);
	struct stat st;
	EXPECT_ERR("stat-path-eacces", stat("/etc/hostname", &st), EACCES);
	rep(fstat(FD_RAM, &st) == 0, "fstat-ok", "errno %d", errno);
	/* W^X */
	EXPECT_ERR("mmap-rwx-eperm",
	           (long)mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), EPERM);
	void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	rep(m != MAP_FAILED, "mmap-rw-ok", "errno %d", errno);
	if (m != MAP_FAILED) {
		((unsigned char *)m)[0] = 0xc3; /* ret (x86_64); never called */
		EXPECT_ERR("mprotect-rwx-eperm", mprotect(m, 4096, PROT_READ | PROT_WRITE | PROT_EXEC), EPERM);
		rep(mprotect(m, 4096, PROT_READ | PROT_EXEC) == 0, "mprotect-rx-ok", "errno %d", errno);
		EXPECT_ERR("pkey_mprotect-eperm", syscall(SYS_pkey_mprotect, m, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, -1),
		           EPERM);
		munmap(m, 4096);
	}
	/* memfd (lavapipe device memory) */
	int mfd = memfd_create("probe", MFD_CLOEXEC);
	rep(mfd >= 0 && ftruncate(mfd, 65536) == 0, "memfd-ok", "errno %d", errno);
	EXPECT_ERR("memfd-exec-eperm", memfd_create("probe-x", MFD_CLOEXEC | MFD_EXEC), EPERM);
	/* threads yes, processes no */
	pthread_t t;
	int pr = pthread_create(&t, NULL, noop_thread, NULL);
	rep(pr == 0 && pthread_join(t, NULL) == 0, "pthread-ok", "pthread_create %d", pr);
	pr = pthread_create(&t, NULL, prio_thread, NULL);
	rep(pr == 0 && pthread_join(t, NULL) == 0, "prio-thread-ok", "pthread_create %d", pr);
	rep(flock(FD_RAM, LOCK_SH) == 0 && flock(FD_RAM, LOCK_UN) == 0, "flock-ok", "errno %d", errno);
	EXPECT_ERR("fork-eperm", fork(), EPERM);
	EXPECT_ERR("clone-noflags-eperm", syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0), EPERM);
	EXPECT_ERR("clone3-enosys", syscall(SYS_clone3, NULL, 0), ENOSYS);
	EXPECT_ERR("ptrace-eperm", ptrace(PTRACE_TRACEME, 0, 0, 0), EPERM);
	EXPECT_ERR("kill-parent-eperm", kill(getppid(), 0), EPERM);
	EXPECT_ERR("tgkill-other-eperm", syscall(SYS_tgkill, getppid(), getppid(), 0), EPERM);
	rep(syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), 0) == 0, "tgkill-self-ok", "errno %d", errno);
	EXPECT_ERR("unshare-eperm", unshare(CLONE_NEWNS), EPERM);
	EXPECT_ERR("mount-eperm", mount("none", "/", NULL, MS_REMOUNT, NULL), EPERM);
	EXPECT_ERR("ioctl-eperm", ioctl(0, FIONREAD, &pr), EPERM);
	rep(prctl(PR_SET_NAME, "probe2") == 0, "prctl-set-name-ok", "errno %d", errno);
	EXPECT_ERR("prctl-dumpable-eperm", prctl(PR_SET_DUMPABLE, 1), EPERM);
	struct rlimit rl;
	rep(getrlimit(RLIMIT_DATA, &rl) == 0, "getrlimit-ok", "errno %d", errno);
	rl.rlim_cur = rl.rlim_max;
	EXPECT_ERR("setrlimit-eperm", setrlimit(RLIMIT_DATA, &rl), EPERM);
	EXPECT_ERR("bpf-eperm", syscall(SYS_bpf, 0, NULL, 0), EPERM);
	EXPECT_ERR("userfaultfd-eperm", syscall(SYS_userfaultfd, 0), EPERM);
	EXPECT_ERR("io_uring-eperm", syscall(SYS_io_uring_setup, 1, NULL), EPERM);
	/* RLIMIT_DATA (runner sets 64 MiB) */
	void *big = mmap(NULL, 256ull << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	rep(big == MAP_FAILED && errno == ENOMEM, "rlimit-data-enforced", "256 MiB private mapping %s",
	    big == MAP_FAILED ? strerror(errno) : "succeeded");
	if (big != MAP_FAILED)
		munmap(big, 256ull << 20);
	/* guest RAM: shared both ways, no copy */
	unsigned char *ram = mmap(NULL, ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, FD_RAM, 0);
	rep(ram != MAP_FAILED, "ram-mmap-ok", "errno %d", errno);
	if (ram != MAP_FAILED) {
		rep(!memcmp(ram, "RUNTIME!", 8), "ram-read-runtime-data", "%.8s", ram);
		memcpy(ram + 4096, "HELPER!!", 8);
		munmap(ram, ram_bytes);
	}
	/* a thread from before the lock */
	pthread_mutex_lock(&g_mu);
	g_go = 1;
	pthread_cond_broadcast(&g_cv);
	pthread_mutex_unlock(&g_mu);
	/* fd passing: send the memfd with a marker */
	if (mfd >= 0) {
		(void)!pwrite(mfd, "MEMFD-FROM-HELPER", 17, 0);
		char cbuf[CMSG_SPACE(sizeof(int))];
		memset(cbuf, 0, sizeof(cbuf));
		struct iovec iov = { "fd memfd", 8 };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &mfd, sizeof(int));
		rep(sendmsg(UM_HELPER_FD_CTL, &mh, MSG_NOSIGNAL) == 8, "sendmsg-fd-ok", "errno %d", errno);
		close(mfd);
	}
	/* doorbell ping-pong: ask for a kick, wait for it, answer on the event fd */
	say("kick-me");
	struct pollfd p = { g_door, POLLIN, 0 };
	int pn = poll(&p, 1, 5000);
	uint64_t v = 0;
	rep(pn == 1 && read(g_door, &v, 8) == 8 && v >= 1, "doorbell-received", "poll %d v %llu", pn,
	    (unsigned long long)v);
	v = 1;
	rep(write(g_irq, &v, 8) == 8, "irq-sent", "errno %d", errno);
	/* a control message from the runtime */
	char in[64] = "";
	p.fd = UM_HELPER_FD_CTL;
	ssize_t rn = poll(&p, 1, 5000) == 1 ? recv(UM_HELPER_FD_CTL, in, sizeof(in) - 1, 0) : -1;
	in[rn > 0 ? rn : 0] = 0;
	rep(!strcmp(in, "hello-helper"), "ctl-recv", "'%s'", in);
}

/* "root" mode: started inside a minimal root (no lock). argv: root none ALLOWED... | root dirs DRVDIR.
 *   none: "/" holds only names among ALLOWED, and no /cache;
 *   dirs: /cache is writable, nosuid, nodev, noexec (a program in it neither runs nor maps executable); DRVDIR is
 *         read-only, nosuid, nodev and shows the test's file; "/" itself is read-only. */
static int root_mode(int argc, char **argv)
{
	struct stat st;
	struct statvfs v;
	char b[256];
	if (argc > 2 && !strcmp(argv[2], "ran-from-cache")) {
		rep(0, "cache-exec", "a program in /cache ran");
		say("done 1");
		return 1;
	}
	if (argc > 2 && !strcmp(argv[2], "none")) {
		DIR *d = opendir("/");
		struct dirent *e;
		int bad = 0;
		rep(d != NULL, "root-opendir", "errno %d", errno);
		while (d && (e = readdir(d))) {
			int ok = !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..");
			for (int i = 3; i < argc && !ok; i++)
				ok = !strcmp(e->d_name, argv[i]);
			if (!ok) {
				bad++;
				rep(0, "root-entry", "unexpected /%s", e->d_name);
			}
		}
		if (d)
			closedir(d);
		rep(bad == 0, "root-entries", "%d unexpected", bad);
		EXPECT_ERR("no-cache", stat("/cache", &st), ENOENT);
	} else if (argc > 3 && !strcmp(argv[2], "dirs")) {
		const char *drv = argv[3];
		int fd = open("/cache/t", O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
		rep(fd >= 0 && write(fd, "cache-ok", 8) == 8, "cache-write", "errno %d", errno);
		if (fd >= 0)
			close(fd);
		rep(statvfs("/cache", &v) == 0 && (v.f_flag & (ST_NOSUID | ST_NODEV | ST_NOEXEC)) == (ST_NOSUID | ST_NODEV | ST_NOEXEC) &&
		    !(v.f_flag & ST_RDONLY), "cache-flags", "flags %#lx", (unsigned long)v.f_flag);
		fd = open("/cache/prog", O_RDONLY | O_CLOEXEC);
		void *m = fd >= 0 ? mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) : MAP_FAILED;
		rep(fd >= 0 && m == MAP_FAILED && errno == EPERM, "cache-no-exec-map", "fd %d errno %d", fd, errno);
		if (m != MAP_FAILED)
			munmap(m, 4096);
		if (fd >= 0)
			close(fd);
		char *av[] = { "prog", "root", "ran-from-cache", NULL };
		EXPECT_ERR("cache-no-exec", execve("/cache/prog", av, av + 3), EACCES);
		snprintf(b, sizeof(b), "%s/new", drv);
		EXPECT_ERR("drv-no-write", open(b, O_CREAT | O_WRONLY | O_CLOEXEC, 0600), EROFS);
		rep(statvfs(drv, &v) == 0 && (v.f_flag & (ST_RDONLY | ST_NOSUID | ST_NODEV)) == (ST_RDONLY | ST_NOSUID | ST_NODEV),
		    "drv-flags", "flags %#lx", (unsigned long)v.f_flag);
		snprintf(b, sizeof(b), "%s/f", drv);
		char c[8] = "";
		fd = open(b, O_RDONLY | O_CLOEXEC);
		rep(fd >= 0 && read(fd, c, 3) == 3 && !memcmp(c, "DRV", 3), "drv-read", "errno %d", errno);
		if (fd >= 0)
			close(fd);
		EXPECT_ERR("root-no-write", open("/x", O_CREAT | O_WRONLY | O_CLOEXEC, 0600), EROFS);
	} else {
		rep(0, "root-args", "usage: root none ALLOWED... | root dirs DRVDIR");
	}
	snprintf(b, sizeof(b), "done %d", g_fail);
	say(b);
	return g_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "full";
	uint64_t ram_bytes = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
	int r = um_sandbox_early();
	if (r) {
		char b[64];
		snprintf(b, sizeof(b), "FAIL early: %d", r);
		say(b);
		say("done 1");
		return 1;
	}
	if (!strcmp(mode, "root"))
		return root_mode(argc, argv);
	if (!strcmp(mode, "exec")) {
		const char *what;
		struct um_sandbox_cfg cfg = { .drm_fd = -1 };
		if (um_sandbox_lock(&cfg, &what)) {
			say("FAIL lock");
			return 1;
		}
		say("ok locked; execve next");
		char *av[] = { "true", NULL };
		execve("/bin/true", av, av + 1);
		say("FAIL execve returned");
		return 1;
	}
	pthread_t early;
	pthread_create(&early, NULL, early_thread, NULL);
	prelock_checks(ram_bytes);
	struct um_sandbox_cfg cfg = { .drm_fd = -1, .allow_exec = 1, .trap_unknown = 0 };
	const char *what = NULL;
	r = um_sandbox_lock(&cfg, &what);
	rep(r == 0, "lock", "%s: %d", what ? what : "?", r);
	char b[64];
	snprintf(b, sizeof(b), "info landlock-abi %d", um_sandbox_landlock_abi());
	say(b);
	if (r == 0)
		postlock_checks(ram_bytes);
	pthread_join(early, NULL);
	rep(g_thr_errno == EACCES, "pre-lock-thread-locked", "errno %d", g_thr_errno);
	snprintf(b, sizeof(b), "done %d", g_fail);
	say(b);
	return g_fail ? 1 : 0;
}
