/*
 * tgcount: count host syscalls per thread and thread group for every process of one container cgroup, children
 * included (perf 2026-12-27 10:4x, coordinator: the fast-mode forkexec / find-warm syscall counts, parent / child /
 * reaper split). Linux only; same uid as the target (ptrace_scope 0); no root, no host settings.
 *   tgcount CGROUP_DIR STOPFILE MAXSECS
 * Seizes every thread of every process in CGROUP_DIR/cgroup.procs (scanned twice, to catch threads started during
 * the first pass) with PTRACE_O_TRACESYSGOOD | TRACEFORK | TRACEVFORK | TRACECLONE | TRACEEXEC | TRACEEXIT |
 * TRACESECCOMP (so a SECCOMP_RET_TRACE filter keeps working: the event is continued unchanged). New threads and
 * processes of traced ones are traced from their first instruction. Counts syscall entries (PTRACE_GET_SYSCALL_INFO).
 * Passes every signal through. Stops when STOPFILE exists or after MAXSECS: interrupts and detaches every thread.
 * At each thread group leader's exit event it counts the lines of /proc/TID/maps (host mappings at teardown).
 * When STOPFILE.snap appears (checked once a second) it prints the counts so far as "@@TG snap TID TGID nr=N count=C"
 * and "@@TG snapdone secs=S", so a window's counts are the final ones minus the snapshot.
 * Output (stdout):
 *   "@@TG thr TID TGID FIRSTCOMM LASTCOMM new=0|1 nr=N count=C"   per thread and syscall
 *   "@@TG tg TGID new=0|1 threads=T execs=E exit_maps=M|-1 comm=LASTCOMM_OF_LEADER"   per thread group
 *   "@@TG seizefail TID errno"   and   "@@TG end secs=S threads=T groups=G still_attached=A"
 *   "@@TG clk id=I count=C"   clock_gettime / clock_getres calls by clock id (perf 11:0x)
 * Faults (perf 11:1x, coordinator: windowed page faults and kernel faults per spawn):
 *   "@@TG flt snap|end|exit TGID min=N maj=M"   /proc/TGID/stat minflt / majflt (whole process, exited threads
 *       included) at the snapshot, at detach (live groups), and at the leader's exit event (in "tg" too)
 *   "@@TG sig TGID TID SIG CODE ADDR w=0|1"   every SIGSEGV / SIGBUS delivery (PTRACE_GETSIGINFO si_addr);
 *       w=1 after the snapshot. The signal is passed on unchanged.
 *   "@@TG smaps TGID w=0|1 REGION NAME n=MAPPINGS rss_kb=R anon_kb=A shared_kb=S"   with TGCOUNT_SMAPS=1 in the
 *       environment (perf 11:3x): at each leader's exit event, /proc/TID/smaps summed by address region (inproc
 *       layout, inproc.h / hostops.h) and mapping name (path, [anon], memfd name; " (deleted)" cut)
 *   "@@TG csw snap|end|exit TID TGID vol=V nonvol=N"   /proc/TID/status context switches of every live thread at the
 *       snapshot and at detach, and of each thread at its exit event (perf 11:4x)
 * It slows every traced thread (two ptrace stops per syscall): counts only, never times.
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

#define MAXNR 512
#define HSZ 65536
struct thr {
	pid_t tid, tgid;
	int used, live, isnew;
	char c0[16], c1[16];
	unsigned long *cnt;   /* MAXNR, lazily */
};
static struct thr g_t[HSZ];
static int g_nt;
struct tg {
	pid_t tgid;
	int used, isnew, threads, execs, maps;
	long minflt, majflt;   /* at the leader's exit event, -1 before */
	char comm[16];
};
static struct tg g_g[HSZ];
static volatile sig_atomic_t g_done;
static int g_smaps;   /* TGCOUNT_SMAPS=1 */
static unsigned long g_clk[18];   /* clock ids 0..15, 16 = negative (CPU clock of another thread / process), 17 = other */

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void on_alarm(int s)
{
	(void)s;
	g_done = 1;
}
static struct thr *tget(pid_t t, int add)
{
	unsigned h = (unsigned)t % HSZ;
	for (unsigned k = 0; k < HSZ; k++, h = (h + 1) % HSZ) {
		if (g_t[h].used && g_t[h].tid == t)
			return &g_t[h];
		if (!g_t[h].used) {
			if (!add)
				return NULL;
			memset(&g_t[h], 0, sizeof g_t[h]);
			g_t[h].used = 1;
			g_t[h].tid = t;
			g_nt++;
			return &g_t[h];
		}
	}
	return NULL;
}
static struct tg *gget(pid_t g)
{
	unsigned h = (unsigned)g % HSZ;
	for (unsigned k = 0; k < HSZ; k++, h = (h + 1) % HSZ) {
		if (g_g[h].used && g_g[h].tgid == g)
			return &g_g[h];
		if (!g_g[h].used) {
			memset(&g_g[h], 0, sizeof g_g[h]);
			g_g[h].used = 1;
			g_g[h].tgid = g;
			g_g[h].maps = -1;
			g_g[h].minflt = g_g[h].majflt = -1;
			return &g_g[h];
		}
	}
	return NULL;
}
static void rd(const char *p, char *out, size_t z)
{
	FILE *f = fopen(p, "r");
	out[0] = 0;
	if (f) {
		if (fgets(out, (int)z, f))
			out[strcspn(out, "\n")] = 0;
		fclose(f);
	}
}
static pid_t tgid_of(pid_t t)
{
	char p[64], l[256];
	snprintf(p, sizeof p, "/proc/%d/status", t);
	FILE *f = fopen(p, "r");
	pid_t g = t;
	if (!f)
		return g;
	while (fgets(l, sizeof l, f))
		if (strncmp(l, "Tgid:", 5) == 0) {
			g = (pid_t)atoi(l + 5);
			break;
		}
	fclose(f);
	return g;
}
static void comm_of(pid_t t, char *out)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/comm", t);
	rd(p, out, 16);
}
static int maps_lines(pid_t t)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/maps", t);
	FILE *f = fopen(p, "r");
	if (!f)
		return -1;
	int n = 0, c, last = '\n';
	while ((c = fgetc(f)) != EOF) {
		if (c == '\n')
			n++;
		last = c;
	}
	if (last != '\n')
		n++;
	fclose(f);
	return n;
}
/* /proc/PID/stat fields 10 (minflt) and 12 (majflt), after the comm's closing ')' */
static int stat_flt(pid_t p, long *mn, long *mj)
{
	char path[64], b[1024];
	snprintf(path, sizeof path, "/proc/%d/stat", p);
	rd(path, b, sizeof b);
	const char *s = strrchr(b, ')');
	if (!s)
		return -1;
	/* 3 state, 4 ppid, 5 pgrp, 6 session, 7 tty_nr, 8 tpgid, 9 flags, 10 minflt, 11 cminflt, 12 majflt */
	return sscanf(s + 1, " %*c %*d %*d %*d %*d %*d %*u %ld %*u %ld", mn, mj) == 2 ? 0 : -1;
}
static void flt_live(const char *tag)
{
	for (unsigned h = 0; h < HSZ; h++) {
		if (!g_g[h].used)
			continue;
		struct thr *x = tget(g_g[h].tgid, 0);
		long mn, mj;
		if (x && x->live && stat_flt(g_g[h].tgid, &mn, &mj) == 0)
			printf("@@TG flt %s %d min=%ld maj=%ld\n", tag, g_g[h].tgid, mn, mj);
	}
}
/* "@@TG csw TAG TID TGID vol=V nonvol=N": /proc/TID/status context switches of one thread (perf 11:4x) */
static void csw_one(const char *tag, pid_t t, pid_t g)
{
	char p[64], l[256];
	snprintf(p, sizeof p, "/proc/%d/status", t);
	FILE *f = fopen(p, "r");
	long v = -1, nv = -1;
	if (!f)
		return;
	while (fgets(l, sizeof l, f)) {
		if (!strncmp(l, "voluntary_ctxt_switches:", 24))
			v = atol(l + 24);
		else if (!strncmp(l, "nonvoluntary_ctxt_switches:", 27))
			nv = atol(l + 27);
	}
	fclose(f);
	if (v >= 0)
		printf("@@TG csw %s %d %d vol=%ld nonvol=%ld\n", tag, t, g, v, nv);
}
static void csw_live(const char *tag)
{
	for (unsigned h = 0; h < HSZ; h++)
		if (g_t[h].used && g_t[h].live)
			csw_one(tag, g_t[h].tid, g_t[h].tgid);
}
static void note(struct thr *x, int isnew)
{
	x->tgid = tgid_of(x->tid);
	x->live = 1;
	x->isnew = isnew;
	comm_of(x->tid, x->c0);
	memcpy(x->c1, x->c0, sizeof x->c1);
	struct tg *g = gget(x->tgid);
	if (g) {
		if (!g->threads)
			g->isnew = isnew;
		g->threads++;
	}
}
static const long OPTS = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE |
    PTRACE_O_TRACEEXEC | PTRACE_O_TRACEEXIT | PTRACE_O_TRACESECCOMP;

static void seize_all(const char *cg)
{
	char p[512], l[64];
	snprintf(p, sizeof p, "%s/cgroup.procs", cg);
	FILE *f = fopen(p, "r");
	if (!f) {
		perror("cgroup.procs");
		return;
	}
	while (fgets(l, sizeof l, f)) {
		pid_t pid = (pid_t)atoi(l);
		char td[64];
		snprintf(td, sizeof td, "/proc/%d/task", pid);
		DIR *d = opendir(td);
		if (!d)
			continue;
		struct dirent *e;
		while ((e = readdir(d))) {
			pid_t t = (pid_t)atoi(e->d_name);
			if (t <= 0 || tget(t, 0))
				continue;
			if (ptrace(PTRACE_SEIZE, t, 0, (void *)OPTS) != 0) {
				printf("@@TG seizefail %d %d\n", t, errno);
				continue;
			}
			struct thr *x = tget(t, 1);
			if (x)
				note(x, 0);
			ptrace(PTRACE_INTERRUPT, t, 0, 0);
		}
		closedir(d);
	}
	fclose(f);
}

static const char *region_of(unsigned long a)
{
	static const struct { unsigned long lo, hi; const char *n; } r[] = {
		{ 0x00ff80000000ul, 0x010000000000ul, "kext-basement" }, { 0x010000000000ul, 0x018000000000ul, "kernel-window" },
		{ 0x18000000000ul, 0x1a000000000ul, "physmap" }, { 0x1a000000000ul, 0x1a03f000000ul, "host-program" },
		{ 0x1a03f000000ul, 0x1a040000000ul, "vdso" }, { 0x1a040000000ul, 0x1a140000000ul, "host-heap" },
		{ 0x1a200000000ul, 0x1a280000000ul, "kernel-table" }, { 0x1a280000000ul, 0x1a380000000ul, "host-shm" },
		{ 0x1a400000000ul, 0x1b800000000ul, "server-mailboxes" }, { 0x1b800000000ul, 0x1c000000000ul, "user-pages" },
		{ 0x100000000ul, 0x200000000ul, "guest-main-image" }, { 0x7ff800000000ul, 0x7fffffe00000ul, "guest-shared-region" },
		{ 0x7ff000000000ul, 0x7ff800000000ul, "guest-stacks" }, { 0x600000000000ul, 0x610000000000ul, "guest-nano-malloc" },
	};
	for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++)
		if (a >= r[i].lo && a < r[i].hi)
			return r[i].n;
	return a >= 0x7f0000000000ul ? "high-host-libs-or-stack" : "guest-other";
}
#define NSM 256
static void smaps_sum(pid_t t, pid_t tgid, int w)
{
	char p[64], l[512];
	snprintf(p, sizeof p, "/proc/%d/smaps", t);
	FILE *f = fopen(p, "r");
	if (!f)
		return;
	static struct { const char *reg; char name[64]; long n, rss, anon, shr; } a[NSM];
	int na = 0, cur = -1;
	while (fgets(l, sizeof l, f)) {
		unsigned long lo, hi;
		char perm[8], name[256] = "";
		long v;
		if (sscanf(l, "%lx-%lx %7s %*s %*s %*s %255[^\n]", &lo, &hi, perm, name) >= 3) {
			char *d = strstr(name, " (deleted)");
			if (d)
				*d = 0;
			const char *nm = name[0] ? name : "[anon]";
			const char *reg = region_of(lo);
			cur = -1;
			for (int i = 0; i < na; i++)
				if (a[i].reg == reg && !strncmp(a[i].name, nm, sizeof a[i].name - 1)) {
					cur = i;
					break;
				}
			if (cur < 0 && na < NSM) {
				cur = na++;
				a[cur].reg = reg;
				snprintf(a[cur].name, sizeof a[cur].name, "%s", nm);
				a[cur].n = a[cur].rss = a[cur].anon = a[cur].shr = 0;
			}
			if (cur >= 0)
				a[cur].n++;
		} else if (cur >= 0 && sscanf(l, "Rss: %ld", &v) == 1) {
			a[cur].rss += v;
		} else if (cur >= 0 && sscanf(l, "Anonymous: %ld", &v) == 1) {
			a[cur].anon += v;
		} else if (cur >= 0 && (sscanf(l, "Shared_Clean: %ld", &v) == 1 || sscanf(l, "Shared_Dirty: %ld", &v) == 1)) {
			a[cur].shr += v;
		}
	}
	fclose(f);
	for (int i = 0; i < na; i++) {
		for (char *c = a[i].name; *c; c++)
			if (*c == ' ')
				*c = '_';
		printf("@@TG smaps %d w=%d %s %s n=%ld rss_kb=%ld anon_kb=%ld shared_kb=%ld\n", tgid, w, a[i].reg, a[i].name, a[i].n,
		    a[i].rss, a[i].anon, a[i].shr);
	}
}
int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: tgcount CGROUP_DIR STOPFILE MAXSECS\n");
		return 2;
	}
	const char *cg = argv[1], *stop = argv[2];
	double maxs = atof(argv[3]);
	setvbuf(stdout, NULL, _IOLBF, 0);
	g_smaps = getenv("TGCOUNT_SMAPS") && *getenv("TGCOUNT_SMAPS") == '1';
	seize_all(cg);
	seize_all(cg);
	if (!g_nt)
		return 1;
	struct sigaction sa = { 0 };
	sa.sa_handler = on_alarm;   /* no SA_RESTART: waitpid returns EINTR */
	sigaction(SIGALRM, &sa, NULL);
	double t0 = now_s(), dl = 0, lastchk = 0;
	alarm(1);
	int detaching = 0, snapped = 0;
	char snap[512];
	snprintf(snap, sizeof snap, "%s.snap", stop);
	for (;;) {
		if (g_done) {
			g_done = 0;
			double n = now_s();
			if (!snapped && access(snap, F_OK) == 0) {   /* STOPFILE.snap: counts so far (window start) */
				snapped = 1;
				for (unsigned h = 0; h < HSZ; h++)
					for (int k = 0; k < MAXNR && g_t[h].used && g_t[h].cnt; k++)
						if (g_t[h].cnt[k])
							printf("@@TG snap %d %d nr=%d count=%lu\n", g_t[h].tid, g_t[h].tgid, k, g_t[h].cnt[k]);
				flt_live("snap");
				csw_live("snap");
				printf("@@TG snapdone secs=%.2f\n", n - t0);
			}
			if (!detaching && (n - t0 >= maxs || access(stop, F_OK) == 0)) {
				detaching = 1;
				dl = n + 5;
				flt_live("end");
				csw_live("end");
				for (unsigned h = 0; h < HSZ; h++)
					if (g_t[h].used && g_t[h].live)
						ptrace(PTRACE_INTERRUPT, g_t[h].tid, 0, 0);
			}
			lastchk = n;
			alarm(1);
		}
		int live = 0;
		if (detaching) {
			for (unsigned h = 0; h < HSZ; h++)
				live += g_t[h].used && g_t[h].live;
			if (!live || now_s() > dl)
				break;
		}
		int st;
		pid_t t = waitpid(-1, &st, __WALL);
		if (t < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ECHILD && !detaching) {
				usleep(100000);
				g_done = 1;
				continue;
			}
			break;
		}
		struct thr *x = tget(t, 0);
		if (!x) {   /* a new thread / process reported before its parent's event */
			x = tget(t, 1);
			if (!x)
				continue;
			note(x, 1);
		}
		if (WIFEXITED(st) || WIFSIGNALED(st)) {
			x->live = 0;
			continue;
		}
		if (!WIFSTOPPED(st))
			continue;
		int sig = WSTOPSIG(st), ev = st >> 16, pass = 0;
		if (sig == (SIGTRAP | 0x80)) {
			struct __ptrace_syscall_info si;
			if (ptrace(PTRACE_GET_SYSCALL_INFO, t, (void *)sizeof si, &si) > 0 && si.op == PTRACE_SYSCALL_INFO_ENTRY) {
				if (!x->cnt)
					x->cnt = calloc(MAXNR, sizeof(unsigned long));
				if (x->cnt && si.entry.nr < MAXNR)
					x->cnt[si.entry.nr]++;
				if (si.entry.nr == 228 || si.entry.nr == 229) {   /* clock_gettime / clock_getres: by clock id */
					long id = (long)(int)si.entry.args[0];
					int b = id >= 0 && id < 16 ? (int)id : id < 0 ? 16 : 17;   /* 16: dynamic (per-thread/process) */
					g_clk[b]++;
				}
			}
		} else if (ev == PTRACE_EVENT_FORK || ev == PTRACE_EVENT_VFORK || ev == PTRACE_EVENT_CLONE) {
			unsigned long nt = 0;
			if (ptrace(PTRACE_GETEVENTMSG, t, 0, &nt) == 0 && nt && !tget((pid_t)nt, 0)) {
				struct thr *y = tget((pid_t)nt, 1);
				if (y)
					note(y, 1);
			}
		} else if (ev == PTRACE_EVENT_EXEC) {
			struct tg *g = gget(x->tgid);
			if (g)
				g->execs++;
			comm_of(t, x->c1);
		} else if (ev == PTRACE_EVENT_EXIT) {
			comm_of(t, x->c1);
			csw_one("exit", t, x->tgid);
			if (t == x->tgid) {
				struct tg *g = gget(x->tgid);
				if (g) {
					g->maps = maps_lines(t);
					if (g_smaps)
						smaps_sum(t, x->tgid, snapped);
					if (stat_flt(t, &g->minflt, &g->majflt))
						g->minflt = g->majflt = -1;
					memcpy(g->comm, x->c1, sizeof g->comm);
				}
			}
		} else if (ev == PTRACE_EVENT_SECCOMP) {
			/* continue unchanged */
		} else if (ev == PTRACE_EVENT_STOP) {
			/* SIGTRAP: PTRACE_INTERRUPT or the first stop of an auto-attached child (seize mode); else a group stop */
			if (sig != SIGTRAP && !detaching) {   /* group stop: stay until SIGCONT */
				ptrace(PTRACE_LISTEN, t, 0, 0);
				continue;
			}
		} else if (ev == 0) {
			pass = sig;   /* signal-delivery stop */
			siginfo_t si;
			if ((sig == SIGSEGV || sig == SIGBUS) && ptrace(PTRACE_GETSIGINFO, t, 0, &si) == 0)
				printf("@@TG sig %d %d %d %d %#lx w=%d\n", x->tgid, t, sig, si.si_code, (unsigned long)(uintptr_t)si.si_addr,
				    snapped);
		}
		if (detaching) {
			ptrace(PTRACE_DETACH, t, 0, (void *)(uintptr_t)pass);
			x->live = 0;
			continue;
		}
		ptrace(PTRACE_SYSCALL, t, 0, (void *)(uintptr_t)pass);
	}
	(void)lastchk;
	int still = 0, ng = 0;
	for (unsigned h = 0; h < HSZ; h++) {
		struct thr *x = &g_t[h];
		if (!x->used)
			continue;
		still += x->live;
		if (x->live) {
			char p[64];
			snprintf(p, sizeof p, "/proc/%d/comm", x->tid);
			rd(p, x->c1, 16);
		}
		for (int n = 0; n < MAXNR && x->cnt; n++)
			if (x->cnt[n])
				printf("@@TG thr %d %d %s %s new=%d nr=%d count=%lu\n", x->tid, x->tgid, x->c0[0] ? x->c0 : "?",
				    x->c1[0] ? x->c1 : "?", x->isnew, n, x->cnt[n]);
	}
	for (unsigned h = 0; h < HSZ; h++) {
		struct tg *g = &g_g[h];
		if (!g->used)
			continue;
		ng++;
		if (!g->comm[0]) {
			struct thr *x = tget(g->tgid, 0);
			if (x)
				memcpy(g->comm, x->c1, sizeof g->comm);
		}
		printf("@@TG tg %d new=%d threads=%d execs=%d exit_maps=%d comm=%s exit_min=%ld exit_maj=%ld\n", g->tgid, g->isnew,
		    g->threads, g->execs, g->maps, g->comm[0] ? g->comm : "?", g->minflt, g->majflt);
	}
	for (int b = 0; b < 18; b++)
		if (g_clk[b])
			printf("@@TG clk id=%d count=%lu (16 = negative: another thread's or process's CPU clock)\n", b, g_clk[b]);
	printf("@@TG end secs=%.2f threads=%d groups=%d still_attached=%d\n", now_s() - t0, g_nt, ng, still);
	return 0;
}
