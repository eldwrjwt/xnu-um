/*
 * syscount: count the host syscalls each thread of one Linux process makes over SECS seconds (coordinator 2026-12-26
 * 07:0x: the 10 s syscall count of the XNU kernel process, for the unexplained part of the Linux kernel split; no
 * strace on this host and kernel tracepoints need root). Linux only; same uid as the target (ptrace_scope 0).
 *   syscount PID SECS   attaches every existing thread of PID with PTRACE_SEIZE (no new threads, no children),
 *                       counts syscall entries (PTRACE_GET_SYSCALL_INFO), passes every signal through, then
 *                       interrupts and detaches every thread. Prints per thread and total:
 *                       "@@PERF syscount TID COMM nr=N count=C" and "@@PERF syscount total nr=N count=C".
 * It slows the traced threads (two ptrace stops per syscall): use it only in a shares-only boot.
 * SYSCOUNT_LOG=FILE (coordinator 08:4x, callers of the unexplained calls) also writes to FILE:
 *   "fa T TID FD MODE OFF LEN" per fallocate entry (T = CLOCK_MONOTONIC s), and at the end
 *   "fd NR FD COUNT TARGET" per (syscall, first argument) for read / write / pread64 / ppoll / poll (poll: the first
 *   pollfd's fd, read with PTRACE_PEEKDATA), TARGET = readlink of /proc/PID/fd/FD (pipe:[..], anon_inode:[eventfd],
 *   /memfd:..., socket:[..]).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAXT 256
#define MAXNR 512
static pid_t g_tid[MAXT];
static char g_comm[MAXT][32];
static int g_live[MAXT], g_nt;
static unsigned long g_cnt[MAXT][MAXNR], g_other[MAXT];
static volatile sig_atomic_t g_done;
static FILE *g_log;
#define MAXFD 65536   /* the xnu-um process holds ~38k fds; stub done pipes sit above 4096 */
/* per-fd counts for the logged nrs: read 0, write 1, poll 7, pread64 17, ppoll 271 */
static const int g_fdnr[] = { 0, 1, 7, 17, 271 };
#define NFDNR (sizeof g_fdnr / sizeof g_fdnr[0])
static unsigned long g_fdc[NFDNR][MAXFD];

static void log_entry(pid_t t, const struct __ptrace_syscall_info *si, double now)
{
	unsigned long long nr = (unsigned long long)si->entry.nr;
	unsigned long long a[4];
	for (int k = 0; k < 4; k++)
		a[k] = (unsigned long long)si->entry.args[k];
	if (nr == 285) {   /* fallocate(fd, mode, offset, len) */
		fprintf(g_log, "fa %.6f %d %llu %llu %llu %llu\n", now, t, a[0], a[1], a[2], a[3]);
		return;
	}
	for (unsigned k = 0; k < NFDNR; k++) {
		if ((int)nr != g_fdnr[k])
			continue;
		long fd = (long)a[0];
		if (nr == 7 || nr == 271) {   /* first pollfd's fd */
			errno = 0;
			long w = ptrace(PTRACE_PEEKDATA, t, (void *)(uintptr_t)a[0], 0);
			fd = errno ? -1 : (long)(int)(w & 0xffffffff);
		}
		if (fd >= 0 && fd < MAXFD)
			g_fdc[k][fd]++;
	}
}

static void on_alarm(int s)
{
	(void)s;
	g_done = 1;
}
static int slot(pid_t t)
{
	for (int i = 0; i < g_nt; i++)
		if (g_tid[i] == t)
			return i;
	return -1;
}
static void comm_of(pid_t pid, pid_t t, char *out)
{
	char p[96];
	snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, t);
	FILE *f = fopen(p, "r");
	out[0] = 0;
	if (f) {
		if (fgets(out, 32, f))
			out[strcspn(out, "\n")] = 0;
		fclose(f);
	}
}
static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: syscount PID SECS\n");
		return 2;
	}
	pid_t pid = (pid_t)atoi(argv[1]);
	double secs = atof(argv[2]);
	const char *lg = getenv("SYSCOUNT_LOG");
	if (lg && *lg && !(g_log = fopen(lg, "w")))
		perror("SYSCOUNT_LOG");
	char td[64];
	snprintf(td, sizeof td, "/proc/%d/task", pid);
	DIR *d = opendir(td);
	if (!d) {
		perror("opendir");
		return 1;
	}
	struct dirent *e;
	while ((e = readdir(d)) && g_nt < MAXT) {
		pid_t t = (pid_t)atoi(e->d_name);
		if (t <= 0)
			continue;
		if (ptrace(PTRACE_SEIZE, t, 0, (void *)(uintptr_t)PTRACE_O_TRACESYSGOOD) != 0) {
			fprintf(stderr, "seize %d: %s\n", t, strerror(errno));
			continue;
		}
		g_tid[g_nt] = t;
		comm_of(pid, t, g_comm[g_nt]);
		g_live[g_nt] = 1;
		g_nt++;
		ptrace(PTRACE_INTERRUPT, t, 0, 0);
	}
	closedir(d);
	if (!g_nt)
		return 1;
	struct sigaction sa = { 0 };
	sa.sa_handler = on_alarm;   /* no SA_RESTART: waitpid returns EINTR at the deadline */
	sigaction(SIGALRM, &sa, NULL);
	double t0 = now_s();
	alarm((unsigned)(secs + 0.999));
	int live = g_nt, detaching = 0;
	double dl = 0;
	for (;;) {
		if (g_done && !detaching) {
			detaching = 1;
			dl = now_s() + 3;
			for (int i = 0; i < g_nt; i++)
				if (g_live[i])
					ptrace(PTRACE_INTERRUPT, g_tid[i], 0, 0);
			alarm(4);
		}
		if (!live || (detaching && now_s() > dl))
			break;
		int st;
		pid_t t = waitpid(-1, &st, __WALL);
		if (t < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		int i = slot(t);
		if (i < 0)
			continue;
		if (WIFEXITED(st) || WIFSIGNALED(st)) {
			g_live[i] = 0;
			live--;
			continue;
		}
		if (!WIFSTOPPED(st))
			continue;
		int sig = WSTOPSIG(st), ev = st >> 16, pass = 0;
		if (sig == (SIGTRAP | 0x80)) {
			struct __ptrace_syscall_info si;
			if (ptrace(PTRACE_GET_SYSCALL_INFO, t, (void *)sizeof si, &si) > 0 && si.op == PTRACE_SYSCALL_INFO_ENTRY) {
				if (si.entry.nr < MAXNR)
					g_cnt[i][si.entry.nr]++;
				else
					g_other[i]++;
				if (g_log)
					log_entry(t, &si, now_s());
			}
		} else if (ev == PTRACE_EVENT_STOP) {
			if (sig != SIGTRAP && !detaching) {   /* group stop: stay stopped until SIGCONT */
				ptrace(PTRACE_LISTEN, t, 0, 0);
				continue;
			}
		} else {
			pass = sig;   /* signal-delivery stop: deliver it */
		}
		if (detaching) {
			ptrace(PTRACE_DETACH, t, 0, (void *)(uintptr_t)pass);
			g_live[i] = 0;
			live--;
			continue;
		}
		ptrace(PTRACE_SYSCALL, t, 0, (void *)(uintptr_t)pass);
	}
	double el = now_s() - t0;
	unsigned long tot[MAXNR] = { 0 };
	for (int i = 0; i < g_nt; i++)
		for (int n = 0; n < MAXNR; n++)
			if (g_cnt[i][n]) {
				printf("@@PERF syscount %d %s nr=%d count=%lu\n", g_tid[i], g_comm[i], n, g_cnt[i][n]);
				tot[n] += g_cnt[i][n];
			}
	for (int n = 0; n < MAXNR; n++)
		if (tot[n])
			printf("@@PERF syscount total nr=%d count=%lu\n", n, tot[n]);
	if (g_log) {
		for (unsigned k = 0; k < NFDNR; k++)
			for (int fd = 0; fd < MAXFD; fd++) {
				if (!g_fdc[k][fd])
					continue;
				char lp[64], tg[256];
				snprintf(lp, sizeof lp, "/proc/%d/fd/%d", pid, fd);
				ssize_t z = readlink(lp, tg, sizeof tg - 1);
				tg[z > 0 ? z : 0] = 0;
				fprintf(g_log, "fd %d %d %lu %s\n", g_fdnr[k], fd, g_fdc[k][fd], z > 0 ? tg : "?");
			}
		fclose(g_log);
	}
	printf("@@PERF syscount end pid=%d threads=%d secs=%.2f still_attached=%d\n", pid, g_nt, el, live);
	return 0;
}
