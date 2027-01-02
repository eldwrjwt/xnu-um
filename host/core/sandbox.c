/*
 * xnu-um helper-side sandbox (interface in um_helper.h). Linked into helper executables (only
 * the tests' test-helper-probe), not into xnu-um. The runtime has already set the fd layout, rlimits, PDEATHSIG and the
 * user+net+ipc+mount namespaces before execve (helper.c); this file adds what must happen inside the helper:
 *
 *   um_sandbox_early()  single-threaded, first in main(): fd 0-2 open and fd 3 the SEQPACKET control socket,
 *                       not dumpable, parent alive.
 *   um_sandbox_lock()   after the Vulkan device exists and one warm-up draw ran (lavapipe maps its one RWX exec heap
 *                       at the first draw), before any guest data is read:
 *     1. PR_SET_NO_NEW_PRIVS;
 *     2. Landlock (ABI 1-6, as available): every filesystem right handled with no rule, so no path can be opened,
 *        created, executed or listed; TCP bind/connect denied (ABI 4+); abstract unix sockets and signals scoped
 *        (ABI 6+). Landlock binds the calling thread and the threads it creates later (Linux 6.12 has no Landlock
 *        TSYNC), so the already running driver threads are held by seccomp alone;
 *     3. a seccomp allowlist installed on every thread (SECCOMP_FILTER_FLAG_TSYNC).
 *
 * Seccomp policy (x86_64 and aarch64):
 *   - open/openat/openat2/creat: EACCES; socket/socketpair: EACCES; execve/execveat: kill the process.
 *   - mmap/mprotect: PROT_WRITE together with PROT_EXEC refused (EPERM); PROT_EXEC alone only with allow_exec.
 *   - clone: only with CLONE_THREAD (threads); clone3: ENOSYS (glibc falls back to clone); fork/vfork refused.
 *   - memfd_create: MFD_EXEC refused (lavapipe backs each VkDeviceMemory with a memfd).
 *   - ioctl: only on cfg->drm_fd; prctl: only PR_SET_NAME, PR_GET_NAME, PR_SET_VMA; tgkill: only this process;
 *     prlimit64: read only; newfstatat/statx: only with AT_EMPTY_PATH (fstat of an open fd).
 *   - setpriority: only PRIO_PROCESS, who 0 (the calling thread), nice 0..19; sched_setscheduler: only pid 0 and
 *     SCHED_BATCH or SCHED_IDLE. helper.c sets RLIMIT_NICE 0, so priority can only go down. flock: allowed.
 *   - everything else not listed: EPERM (or SIGSYS with trap_unknown, for finding a missing syscall).
 * The net profile (cfg->net, the NAT helper xnu-um-net; it has no render node):
 *   - socket: AF_INET and AF_INET6 only; connect, get/setsockopt, getsockname, getpeername, sendmmsg, recvmmsg allowed;
 *     bind, listen, accept, accept4: EACCES (the NAT never listens or binds);
 *   - ioctl: FIONREAD and FIONBIO only, on any fd; getdents64 and readlinkat (the socket audit lists a /proc/self/fd
 *     it opened before the lock);
 *   - Landlock: TCP connect not handled (outbound connections), TCP bind still denied; files as above.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "um_helper.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__x86_64__)
#define UM_AUDIT_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define UM_AUDIT_ARCH AUDIT_ARCH_AARCH64
#else
#error "sandbox.c: unsupported architecture"
#endif
#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U
#endif
#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#endif
/* ABI 5 and 6, for <linux/landlock.h> of an older Linux */
#ifndef LANDLOCK_ACCESS_FS_IOCTL_DEV
#define LANDLOCK_ACCESS_FS_IOCTL_DEV (1ull << 15)
#endif
#ifndef LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET
#define LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET (1ull << 0)
#define LANDLOCK_SCOPE_SIGNAL (1ull << 1)
#endif
/* struct landlock_ruleset_attr as of ABI 6; the size given to the kernel says how much of it counts */
struct um_landlock_attr {
	uint64_t handled_access_fs;
	uint64_t handled_access_net;
	uint64_t scoped;
};

static int g_landlock_abi;
int um_sandbox_landlock_abi(void) { return g_landlock_abi; }

int um_sandbox_early(void)
{
	struct stat st;
	for (int fd = 0; fd <= 2; fd++)
		if (fstat(fd, &st))
			return -EBADF;
	int type = 0;
	socklen_t tl = sizeof(type);
	if (getsockopt(UM_HELPER_FD_CTL, SOL_SOCKET, SO_TYPE, &type, &tl) || type != SOCK_SEQPACKET)
		return -ENOTSOCK;
	if (prctl(PR_SET_DUMPABLE, 0))
		return -errno;
	if (getppid() == 1) /* the runtime died before PDEATHSIG was armed */
		return -ESRCH;
	return 0;
}

/* ---------------- Landlock ---------------- */
static int landlock_apply(int net)
{
	long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 1) {
		g_landlock_abi = 0;
		return 0; /* no Landlock: seccomp still refuses every open */
	}
	g_landlock_abi = (int)abi;
	struct um_landlock_attr a;
	memset(&a, 0, sizeof(a));
	a.handled_access_fs = (1ull << 13) - 1; /* ABI 1: EXECUTE .. MAKE_SYM */
	if (abi >= 2)
		a.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
	if (abi >= 3)
		a.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
	if (abi >= 5)
		a.handled_access_fs |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
	size_t sz = offsetof(struct um_landlock_attr, handled_access_net);
	if (abi >= 4) {
		/* net profile: TCP connect stays open (the NAT's outbound connections), bind is still denied */
		a.handled_access_net = LANDLOCK_ACCESS_NET_BIND_TCP | (net ? 0 : LANDLOCK_ACCESS_NET_CONNECT_TCP);
		sz = offsetof(struct um_landlock_attr, scoped);
	}
	if (abi >= 6) {
		a.scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL;
		sz = sizeof(a);
	}
	int rs = (int)syscall(SYS_landlock_create_ruleset, &a, sz, 0);
	if (rs < 0)
		return -errno;
	int r = (int)syscall(SYS_landlock_restrict_self, rs, 0);
	int e = errno;
	close(rs);
	return r ? -e : 0;
}

/* ---------------- seccomp program builder ---------------- */
#define MAXP 512
struct prog { struct sock_filter f[MAXP]; unsigned n; int overflow; };

static void emit(struct prog *p, struct sock_filter s)
{
	if (p->n < MAXP)
		p->f[p->n++] = s;
	else
		p->overflow = 1;
}
#define STMT(c, k) ((struct sock_filter)BPF_STMT((c), (k)))
#define JUMP(c, k, t, f) ((struct sock_filter)BPF_JUMP((c), (k), (t), (f)))
#define ARG_LO(i) (offsetof(struct seccomp_data, args) + (i) * 8)
#define ARG_HI(i) (offsetof(struct seccomp_data, args) + (i) * 8 + 4)
#define RET_ERR(e) (SECCOMP_RET_ERRNO | ((e) & SECCOMP_RET_DATA))

static void load_nr(struct prog *p) { emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr))); }

static void allow(struct prog *p, long nr)
{
	if (nr < 0)
		return;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 1));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
}

static void ret_for(struct prog *p, long nr, uint32_t action)
{
	if (nr < 0)
		return;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 1));
	emit(p, STMT(BPF_RET | BPF_K, action));
}

/* nr: if ((arg & mask) == want) ALLOW else action. Reloads nr afterwards for the next test. */
static void allow_masked(struct prog *p, long nr, int arg, uint32_t mask, uint32_t want, uint32_t action)
{
	if (nr < 0)
		return;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 5));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(arg)));
	emit(p, STMT(BPF_ALU | BPF_AND | BPF_K, mask));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, want, 0, 1));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
	emit(p, STMT(BPF_RET | BPF_K, action));
	load_nr(p);
}

/* nr: if (arg (low 32) is one of vals[0..nv)) ALLOW else action */
static void allow_values(struct prog *p, long nr, int arg, const uint32_t *vals, int nv, uint32_t action)
{
	if (nr < 0)
		return;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, (uint8_t)(nv + 3)));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(arg)));
	for (int i = 0; i < nv; i++)
		emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, vals[i], (uint8_t)(nv - i), 0));
	emit(p, STMT(BPF_RET | BPF_K, action));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
	load_nr(p);
}

/* nr: if arg a0 (low 32) == v0 and arg a1 (low 32) == v1 and arg a2 (low 32, unsigned) <= max2 ALLOW else action.
   a1 < 0: no second test. Unsigned compare: a negative int argument is above any small max. */
static void allow_eq_eq_le(struct prog *p, long nr, int a0, uint32_t v0, int a1, uint32_t v1, int a2, uint32_t max2,
                           uint32_t action)
{
	if (nr < 0)
		return;
	const int two = a1 >= 0;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, (uint8_t)(two ? 8 : 6)));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(a0)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, v0, 0, (uint8_t)(two ? 4 : 2)));
	if (two) {
		emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(a1)));
		emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, v1, 0, 2));
	}
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(a2)));
	emit(p, JUMP(BPF_JMP | BPF_JGT | BPF_K, max2, 0, 1));
	emit(p, STMT(BPF_RET | BPF_K, action));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
	load_nr(p);
}

/* nr: if both 32-bit halves of arg are 0 ALLOW else action */
static void allow_null(struct prog *p, long nr, int arg, uint32_t action)
{
	if (nr < 0)
		return;
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 6));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(arg)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 2));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_HI(arg)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0));
	emit(p, STMT(BPF_RET | BPF_K, action));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
	load_nr(p);
}

#define NR(x) __NR_##x
#ifdef __NR_open
#define NR_OPT_open __NR_open
#else
#define NR_OPT_open -1
#endif
#ifdef __NR_creat
#define NR_OPT_creat __NR_creat
#else
#define NR_OPT_creat -1
#endif
#ifdef __NR_fork
#define NR_OPT_fork __NR_fork
#else
#define NR_OPT_fork -1
#endif
#ifdef __NR_vfork
#define NR_OPT_vfork __NR_vfork
#else
#define NR_OPT_vfork -1
#endif
#ifdef __NR_poll
#define NR_OPT_poll __NR_poll
#else
#define NR_OPT_poll -1
#endif
#ifdef __NR_select
#define NR_OPT_select __NR_select
#else
#define NR_OPT_select -1
#endif
#ifdef __NR_epoll_wait
#define NR_OPT_epoll_wait __NR_epoll_wait
#else
#define NR_OPT_epoll_wait -1
#endif
#ifdef __NR_time
#define NR_OPT_time __NR_time
#else
#define NR_OPT_time -1
#endif
#ifdef __NR_dup2
#define NR_OPT_dup2 __NR_dup2
#else
#define NR_OPT_dup2 -1
#endif
#ifdef __NR_arch_prctl
#define NR_OPT_arch_prctl __NR_arch_prctl
#else
#define NR_OPT_arch_prctl -1
#endif
#ifdef __NR_fstat
#define NR_OPT_fstat __NR_fstat
#else
#define NR_OPT_fstat -1
#endif
#ifdef __NR_getrlimit
#define NR_OPT_getrlimit __NR_getrlimit
#else
#define NR_OPT_getrlimit -1
#endif
#ifdef __NR_futex_waitv
#define NR_OPT_futex_waitv __NR_futex_waitv
#else
#define NR_OPT_futex_waitv -1
#endif

static int build(struct prog *p, const struct um_sandbox_cfg *c)
{
	const uint32_t eperm = RET_ERR(EPERM), eacces = RET_ERR(EACCES);
	/* architecture, then x32 (on x86_64 the x32 ABI sets bit 30 of nr) */
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, UM_AUDIT_ARCH, 1, 0));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
	load_nr(p);
#if defined(__x86_64__)
	emit(p, JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
#endif
	/* never: new programs */
	ret_for(p, NR(execve), SECCOMP_RET_KILL_PROCESS);
	ret_for(p, NR(execveat), SECCOMP_RET_KILL_PROCESS);
	/* no new files or sockets (EACCES, which drivers handle as "not available") */
	ret_for(p, NR_OPT_open, eacces);
	ret_for(p, NR(openat), eacces);
	ret_for(p, NR(openat2), eacces);
	ret_for(p, NR_OPT_creat, eacces);
	if (c->net) {
		/* the NAT helper: IPv4 / IPv6 sockets (any type; the helper's connect/send guard checks each address),
		   never a listening one; FIONREAD / FIONBIO on any fd; the socket audit lists its pre-opened /proc/self/fd */
		static const uint32_t fam[] = { AF_INET, AF_INET6 };
		allow_values(p, NR(socket), 0, fam, 2, eacces);
		ret_for(p, NR(bind), eacces);
		ret_for(p, NR(listen), eacces);
		ret_for(p, NR(accept), eacces);
		ret_for(p, NR(accept4), eacces);
		static const uint32_t io_ok[] = { FIONREAD, FIONBIO };
		allow_values(p, NR(ioctl), 1, io_ok, 2, eperm);
		static const long net_plain[] = { NR(connect), NR(getsockopt), NR(setsockopt), NR(getsockname),
		                                  NR(getpeername), NR(sendmmsg), NR(recvmmsg), NR(getdents64),
		                                  NR(readlinkat) };
		for (unsigned i = 0; i < sizeof(net_plain) / sizeof(net_plain[0]); i++)
			allow(p, net_plain[i]);
	} else {
		ret_for(p, NR(socket), eacces);
	}
	ret_for(p, NR(socketpair), eacces);
	/* threads only */
	allow_masked(p, NR(clone), 0, CLONE_THREAD, CLONE_THREAD, eperm);
	ret_for(p, NR(clone3), RET_ERR(ENOSYS));
	ret_for(p, NR_OPT_fork, eperm);
	ret_for(p, NR_OPT_vfork, eperm);
	/* memfd without MFD_EXEC */
	allow_masked(p, NR(memfd_create), 1, MFD_EXEC, 0, eperm);
	/* ioctl only on the render node (the net profile's two were allowed above) */
	if (c->drm_fd >= 0) {
		uint32_t fd = (uint32_t)c->drm_fd;
		allow_values(p, NR(ioctl), 0, &fd, 1, eperm);
	} else {
		ret_for(p, NR(ioctl), eperm);
	}
	static const uint32_t pr_ok[] = { PR_SET_NAME, PR_GET_NAME, PR_SET_VMA };
	allow_values(p, NR(prctl), 0, pr_ok, 3, eperm);
	uint32_t self = (uint32_t)getpid();
	allow_values(p, NR(tgkill), 0, &self, 1, eperm);
	allow_null(p, NR(prlimit64), 2, eperm);
	/* Mesa's disk-cache queue threads lower their own priority (two-tier llvmpipe cache). Only the calling thread
	   (target 0: cBPF cannot compare against the caller's tid, so a tid-addressed call gets EPERM, which Mesa ignores),
	   and only downwards: nice 0..19 here, and helper.c sets RLIMIT_NICE 0, so the kernel refuses any nice below the
	   current one; sched_setscheduler only to SCHED_BATCH (3) or SCHED_IDLE (5). */
	allow_eq_eq_le(p, NR(setpriority), 0, 0 /* PRIO_PROCESS */, 1, 0, 2, 19, eperm);
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)NR(sched_setscheduler), 0, 7));
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(0)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3));   /* pid != 0 -> EPERM */
	emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(1)));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, SCHED_BATCH, 2, 0));
	emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, SCHED_IDLE, 1, 0));
	emit(p, STMT(BPF_RET | BPF_K, eperm));
	emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
	load_nr(p);
	allow_masked(p, NR(newfstatat), 3, AT_EMPTY_PATH, AT_EMPTY_PATH, eacces);
	allow_masked(p, NR(statx), 2, AT_EMPTY_PATH, AT_EMPTY_PATH, eacces);
	/* plain allowlist */
	static const long plain[] = {
		NR(read), NR(write), NR(readv), NR(writev), NR(pread64), NR(pwrite64), NR(preadv), NR(pwritev),
		NR(close), NR_OPT_fstat, NR(lseek), NR(munmap), NR(mremap), NR(madvise), NR(brk), NR(msync), NR(mincore),
		NR(futex), NR_OPT_futex_waitv, NR(set_robust_list), NR(get_robust_list), NR(rseq), NR(set_tid_address),
		NR(exit), NR(exit_group), NR(rt_sigaction), NR(rt_sigprocmask), NR(rt_sigreturn), NR(sigaltstack),
		NR(rt_sigtimedwait), NR(gettid), NR(getpid), NR(getppid), NR(getuid), NR(geteuid), NR(getgid),
		NR(getegid), NR(getresuid), NR(getresgid), NR(clock_gettime), NR(clock_getres), NR(clock_nanosleep),
		NR(nanosleep), NR(gettimeofday), NR_OPT_time, NR(sched_yield), NR(sched_getaffinity),
		NR(sched_setaffinity), NR(sched_getparam), NR(sched_getscheduler), NR(getcpu), NR(getrandom),
		NR(eventfd2), NR_OPT_poll, NR(ppoll), NR_OPT_select, NR(pselect6), NR(epoll_create1), NR(epoll_ctl),
		NR_OPT_epoll_wait, NR(epoll_pwait), NR(sendmsg), NR(recvmsg), NR(sendto), NR(recvfrom), NR(shutdown),
		NR(ftruncate), NR(fallocate), NR(dup), NR_OPT_dup2, NR(dup3), NR(fcntl), NR(uname), NR(sysinfo),
		NR(getrusage), NR(times), NR_OPT_getrlimit, NR(membarrier), NR(restart_syscall), NR(getcwd),
		NR_OPT_arch_prctl, NR(close_range), NR(pipe2), NR(fstatfs), NR(get_mempolicy),
		NR(flock),   /* Mesa's fossilize cache locks the cache files it has open (no new files: open is EACCES) */
	};
	for (unsigned i = 0; i < sizeof(plain) / sizeof(plain[0]); i++)
		allow(p, plain[i]);
	/* mmap / mprotect: refuse W+X; refuse X unless allow_exec */
	long memnr[2] = { NR(mmap), NR(mprotect) };
	for (int i = 0; i < 2; i++) {
		emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)memnr[i], 0, 6));
		emit(p, STMT(BPF_LD | BPF_W | BPF_ABS, ARG_LO(2)));
		emit(p, STMT(BPF_ALU | BPF_AND | BPF_K, c->allow_exec ? (uint32_t)(PROT_WRITE | PROT_EXEC) : (uint32_t)PROT_EXEC));
		emit(p, JUMP(BPF_JMP | BPF_JEQ | BPF_K, c->allow_exec ? (uint32_t)(PROT_WRITE | PROT_EXEC) : (uint32_t)PROT_EXEC, 1, 0));
		emit(p, STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
		emit(p, STMT(BPF_RET | BPF_K, eperm));
		load_nr(p);
	}
	emit(p, STMT(BPF_RET | BPF_K, c->trap_unknown ? SECCOMP_RET_TRAP : eperm));
	return p->overflow ? -E2BIG : 0;
}

int um_sandbox_lock(const struct um_sandbox_cfg *cfg, const char **what)
{
	const char *dummy;
	if (!what)
		what = &dummy;
	struct um_sandbox_cfg c = cfg ? *cfg : (struct um_sandbox_cfg){ .drm_fd = -1, .allow_exec = 1 };
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
		*what = "no_new_privs";
		return -errno;
	}
	int r = landlock_apply(c.net);
	if (r) {
		*what = "landlock";
		return r;
	}
	static struct prog p;
	memset(&p, 0, sizeof(p));
	if ((r = build(&p, &c))) {
		*what = "seccomp program too large";
		return r;
	}
	struct sock_fprog fp = { .len = (unsigned short)p.n, .filter = p.f };
	if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &fp)) {
		*what = "seccomp (TSYNC)";
		return -errno;
	}
	*what = NULL;
	return 0;
}
