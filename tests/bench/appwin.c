/*
 * appwin: app-launch latency and desktop idle CPU in a logged-in xnu-um guest (macOS only; built by build.sh).
 * Run as root inside the user's session (`launchctl asuser 501 appwin ...`): root reads every process's task info,
 * the asuser bootstrap lets it ask WindowServer for the window list, and the launch itself runs as uid 501.
 *
 *   appwin launch NAME EXEC TIMEOUT_S [HOLD_S]
 *       t0, then fork + setgid(20) + setuid(501) + exec `/usr/bin/open -a NAME`. Every 20 ms: reap open, look for
 *       new processes (their exec start time from proc_bsdinfo, their CPU and faults while they live) and ask
 *       CGWindowListCopyWindowInfo(on screen) for the first layer-0 window at least 50x50 owned by EXEC or by any
 *       process started after t0. Then per-process CPU and fault deltas (old processes) and totals (new ones).
 *       With HOLD_S, sleeps until HOLD_S after t0 (keeps profiling windows aligned).
 *   appwin quit EXEC            SIGTERM every process named EXEC, wait up to 10 s, then SIGKILL
 *   appwin signal SIGNO NAME... send SIGNO to every process with one of these proc_names (full 32-char names)
 *   appwin wins EXEC SECS       on-screen windows of running EXEC processes (old or new) over SECS s
 *   appwin idle SECS            per-process CPU over SECS s: deltas for live processes, totals for the ones that
 *                               start during the window; per-name counts of new and exited pids (respawn loops)
 * Output: "@@PERF app ..." lines; times in ms relative to t0. The poller's own CPU is printed as self_cpu_ms.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

int proc_pidinfo(int, int, uint64_t, void *, int);
int proc_name(int, void *, uint32_t);
int proc_listallpids(void *, int);
int setuid(unsigned int);
int setgid(unsigned int);
struct timeval { long tv_sec; int tv_usec; };
int gettimeofday(struct timeval *, void *);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
/* launch markers for kdrec timelines: DBG_APPS (33), subclass 0xfe; no-ops unless kdebug tracing is on */
int kdebug_trace(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t);
#define KD_MARK(n) ((33u << 24) | (0xfeu << 16) | ((uint32_t)(n) << 2))

#define PROC_PIDTBSDINFO 3
#define PROC_PIDTASKINFO 4
#define SIGTERM 15

struct proc_taskinfo {
	uint64_t pti_virtual_size, pti_resident_size, pti_total_user, pti_total_system, pti_threads_user,
	    pti_threads_system;
	int pti_policy, pti_faults, pti_pageins, pti_cow_faults, pti_messages_sent, pti_messages_received,
	    pti_syscalls_mach, pti_syscalls_unix, pti_csw, pti_threadnum, pti_numrunning, pti_priority;
};
struct proc_bsdinfo {
	uint32_t pbi_flags, pbi_status, pbi_xstatus, pbi_pid, pbi_ppid, pbi_uid, pbi_gid, pbi_ruid, pbi_rgid, pbi_svuid,
	    pbi_svgid, rfu_1;
	char pbi_comm[16], pbi_name[32];
	uint32_t pbi_nfiles, pbi_pgid, pbi_pjobc, e_tdev, e_tpgid;
	int pbi_nice;
	uint64_t pbi_start_tvsec, pbi_start_tvusec;
};

/* CoreFoundation / CoreGraphics through dlsym (no SDK) */
typedef const void *CFTypeRef;
static void *(*CGWindowListCopyWindowInfo_)(uint32_t, uint32_t);
static long (*CFArrayGetCount_)(CFTypeRef);
static CFTypeRef (*CFArrayGetValueAtIndex_)(CFTypeRef, long);
static CFTypeRef (*CFDictionaryGetValue_)(CFTypeRef, CFTypeRef);
static unsigned char (*CFNumberGetValue_)(CFTypeRef, long, void *);
static void (*CFRelease_)(CFTypeRef);
static CFTypeRef (*CFStringCreateWithCString_)(CFTypeRef, const char *, uint32_t);
static CFTypeRef kPID, kLayer, kOnscreen, kBounds, kOwner, sWidth, sHeight;
static unsigned char (*CFStringGetCString_)(CFTypeRef, char *, long, uint32_t);
static unsigned char (*CFBooleanGetValue_)(CFTypeRef);

static int cg_init(void)
{
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", 1);
	if (cf == NULL || cg == NULL)
		return -1;
	CGWindowListCopyWindowInfo_ = dlsym(cg, "CGWindowListCopyWindowInfo");
	CFArrayGetCount_ = dlsym(cf, "CFArrayGetCount");
	CFArrayGetValueAtIndex_ = dlsym(cf, "CFArrayGetValueAtIndex");
	CFDictionaryGetValue_ = dlsym(cf, "CFDictionaryGetValue");
	CFNumberGetValue_ = dlsym(cf, "CFNumberGetValue");
	CFRelease_ = dlsym(cf, "CFRelease");
	CFStringCreateWithCString_ = dlsym(cf, "CFStringCreateWithCString");
	CFStringGetCString_ = dlsym(cf, "CFStringGetCString");
	CFBooleanGetValue_ = dlsym(cf, "CFBooleanGetValue");
	CFTypeRef *p;
	if ((p = dlsym(cg, "kCGWindowOwnerPID")) == NULL) return -1;
	kPID = *p;
	if ((p = dlsym(cg, "kCGWindowLayer")) == NULL) return -1;
	kLayer = *p;
	if ((p = dlsym(cg, "kCGWindowIsOnscreen")) == NULL) return -1;
	kOnscreen = *p;
	if ((p = dlsym(cg, "kCGWindowBounds")) == NULL) return -1;
	kBounds = *p;
	if ((p = dlsym(cg, "kCGWindowOwnerName")) == NULL) return -1;
	kOwner = *p;
	if (!CGWindowListCopyWindowInfo_ || !CFArrayGetCount_ || !CFArrayGetValueAtIndex_ || !CFDictionaryGetValue_ ||
	    !CFNumberGetValue_ || !CFRelease_ || !CFStringCreateWithCString_ || !CFStringGetCString_)
		return -1;
	sWidth = CFStringCreateWithCString_(NULL, "Width", 0x08000100);
	sHeight = CFStringCreateWithCString_(NULL, "Height", 0x08000100);
	return 0;
}

static double now_ms(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}
static void cpy(char *d, const char *s, size_t n)
{
	size_t i = 0;
	for (; i + 1 < n && s[i]; i++)
		d[i] = s[i];
	d[i] = 0;
}

/* process table: pids alive at the start (old) and pids first seen later (new) */
#define NP 4096
static struct pe {
	int pid, old, alive;
	char name[33];
	uint64_t cpu0, cpu;      /* ns */
	int f0, f;
	double start_ms;         /* new: process start (fork) relative to t0, from proc_bsdinfo */
	double exec_ms;          /* new: first scan that saw its current name (launchd spawns through xpcproxy) */
} pt[NP];
static int npt;
static int pids[NP];
static struct timeval tv0;
static double t0;

static int taskinfo(int pid, uint64_t *cpu, int *faults)
{
	struct proc_taskinfo ti;
	if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti))
		return -1;
	*cpu = ti.pti_total_user + ti.pti_total_system;
	*faults = ti.pti_faults;
	return 0;
}
static struct pe *find(int pid)
{
	for (int i = 0; i < npt; i++)
		if (pt[i].pid == pid)
			return &pt[i];
	return NULL;
}
/* scan: add unseen pids (old = at the start), refresh CPU of all live ones; returns the number of new pids */
static int scan(int initial, int refresh_old)
{
	int n = proc_listallpids(pids, (int)sizeof(pids)), added = 0;
	for (int i = 0; i < npt; i++)
		pt[i].alive = 0;
	for (int i = 0; i < n; i++) {
		struct pe *e = find(pids[i]);
		if (e == NULL) {
			if (npt == NP)
				continue;
			e = &pt[npt++];
			memset(e, 0, sizeof(*e));
			e->pid = pids[i];
			e->old = initial;
			if (proc_name(pids[i], e->name, sizeof(e->name)) <= 0)
				cpy(e->name, "?", 2);
			if (!initial) {
				struct proc_bsdinfo bi;
				if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) == (int)sizeof(bi))
					e->start_ms = ((double)((long)bi.pbi_start_tvsec - tv0.tv_sec) * 1e3 +
					    ((double)(long)bi.pbi_start_tvusec - tv0.tv_usec) / 1e3) + 0.0;
				added++;
			}
			if (taskinfo(e->pid, &e->cpu, &e->f) == 0 && initial) {
				e->cpu0 = e->cpu;
				e->f0 = e->f;
			}
		} else if (!e->old || refresh_old) {
			uint64_t c;
			int f;
			char nm[33];
			if (!e->old && proc_name(e->pid, nm, sizeof(nm)) > 0 && strcmp(nm, e->name) != 0) {
				cpy(e->name, nm, sizeof(e->name));
				e->exec_ms = now_ms() - t0;
			}
			if (taskinfo(e->pid, &c, &f) == 0) {
				e->cpu = c;
				e->f = f;
			}
		}
		e->alive = 1;
	}
	return added;
}

static int num(CFTypeRef d, CFTypeRef k, long type, void *out)
{
	CFTypeRef v = CFDictionaryGetValue_(d, k);
	return v != NULL && CFNumberGetValue_(v, type, out);
}
/* first on-screen layer-0 window >= 50x50 owned by a process started after t0 (or by pid want); 1 if found */
static int window_of(int want, char *owner, size_t on, int *opid, int *nwin)
{
	CFTypeRef a = CGWindowListCopyWindowInfo_(1 /* OnScreenOnly */, 0);
	if (a == NULL)
		return -1;
	long n = CFArrayGetCount_(a);
	int found = 0;
	*nwin = (int)n;
	for (long i = 0; i < n && !found; i++) {
		CFTypeRef w = CFArrayGetValueAtIndex_(a, i);
		int pid = 0, layer = -1;
		double wd = 0, ht = 0;
		if (!num(w, kPID, 3, &pid) || !num(w, kLayer, 3, &layer) || layer != 0)
			continue;
		CFTypeRef b = CFDictionaryGetValue_(w, kBounds);
		if (b == NULL || !num(b, sWidth, 13 /* kCFNumberDoubleType */, &wd) || !num(b, sHeight, 13, &ht) ||
		    wd < 50 || ht < 50)
			continue;
		struct pe *e = find(pid);
		if (pid != want && (e == NULL || e->old))
			continue;
		CFTypeRef o = CFDictionaryGetValue_(w, kOwner);
		if (o == NULL || !CFStringGetCString_(o, owner, (long)on, 0x08000100))
			cpy(owner, "?", 2);
		for (char *c = owner; *c; c++)
			if (*c == ' ')
				*c = '_';
		*opid = pid;
		found = 1;
	}
	CFRelease_(a);
	return found;
}

static uint64_t self_cpu(void)
{
	uint64_t c = 0;
	int f;
	taskinfo(getpid(), &c, &f);
	return c;
}

/* print CPU (ms) and faults: deltas for old processes, totals for new ones; top N by CPU, plus the totals */
static void report(const char *tag, int top)
{
	uint64_t tot_old = 0, tot_new = 0;
	int nnew = 0;
	for (int i = 0; i < npt; i++) {
		struct pe *e = &pt[i];
		if (e->pid == getpid())
			continue;
		uint64_t d = e->old ? (e->cpu > e->cpu0 ? e->cpu - e->cpu0 : 0) : e->cpu;
		if (e->old)
			tot_old += d;
		else {
			tot_new += d;
			nnew++;
		}
	}
	dprintf(1, "@@PERF app %s cpu_total_ms=%.1f old_ms=%.1f new_ms=%.1f new_procs=%d\n", tag,
	    (double)(tot_old + tot_new) / 1e6, (double)tot_old / 1e6, (double)tot_new / 1e6, nnew);
	static int used[NP];
	memset(used, 0, sizeof(used));
	for (int k = 0; k < top; k++) {
		int best = -1;
		uint64_t bd = 0;
		for (int i = 0; i < npt; i++) {
			struct pe *e = &pt[i];
			if (used[i] || e->pid == getpid())
				continue;
			uint64_t d = e->old ? (e->cpu > e->cpu0 ? e->cpu - e->cpu0 : 0) : e->cpu;
			if (d > bd) {
				bd = d;
				best = i;
			}
		}
		if (best < 0 || bd < 1000000)   /* < 1 ms */
			break;
		used[best] = 1;
		struct pe *e = &pt[best];
		dprintf(1, "@@PERF app %s proc %s pid=%d %s cpu_ms=%.1f faults=%d%s\n", tag, e->name, e->pid,
		    e->old ? "old" : "new", (double)bd / 1e6, e->old ? e->f - e->f0 : e->f, e->alive ? "" : " exited");
	}
}

static int cmd_launch(const char *app, const char *exe, int tmo_s, int hold_s)
{
	if (cg_init() != 0) {
		dprintf(1, "@@PERF app error no CoreGraphics\n");
		return 1;
	}
	scan(1, 0);
	uint64_t sc0 = self_cpu();
	gettimeofday(&tv0, NULL);
	t0 = now_ms();
	kdebug_trace(KD_MARK(1), (uint64_t)getpid(), 0, 0, 0);   /* t0 */
	pid_t op = fork();
	if (op == 0) {
		char *av[] = { "/usr/bin/open", "-a", (char *)app, NULL };
		char *ev[] = { "HOME=/Users/user", "USER=user", "LOGNAME=user", "PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL };
		if (setgid(20) != 0 || setuid(501) != 0)
			_exit(126);
		execve(av[0], av, ev);
		_exit(127);
	}
	double t_open = -1, t_seen = -1, t_win = -1, t_exec = -1, t_fork = -1;
	int apid = 0, opid = 0, nwin = 0, polls = 0, st = 0, orc = -1;
	char owner[64] = "-";
	while (now_ms() - t0 < tmo_s * 1000.0) {
		if (t_open < 0 && op > 0 && waitpid(op, &st, WNOHANG) == op) {
			t_open = now_ms() - t0;
			orc = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
			kdebug_trace(KD_MARK(3), (uint64_t)op, (uint64_t)orc, 0, 0);   /* open(1) reaped */
		}
		scan(0, 0);
		if (apid == 0)
			for (int i = 0; i < npt; i++)
				if (!pt[i].old && strcmp(pt[i].name, exe) == 0) {
					apid = pt[i].pid;
					t_seen = now_ms() - t0;
					t_exec = pt[i].exec_ms > 0 ? pt[i].exec_ms : pt[i].start_ms;
					t_fork = pt[i].start_ms;
					kdebug_trace(KD_MARK(2), (uint64_t)apid, 0, 0, 0);   /* app process first seen */
					break;
				}
		polls++;
		int r = window_of(apid, owner, sizeof(owner), &opid, &nwin);
		if (r < 0) {
			dprintf(1, "@@PERF app error CGWindowListCopyWindowInfo returned NULL\n");
			break;
		}
		if (r == 1) {
			t_win = now_ms() - t0;
			kdebug_trace(KD_MARK(4), (uint64_t)apid, (uint64_t)opid, (uint64_t)(t_win * 1000.0), 0);   /* window */
			break;
		}
		usleep(20000);
	}
	if (t_open < 0 && op > 0 && waitpid(op, &st, 0) == op) {
		t_open = now_ms() - t0;
		orc = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
	}
	scan(0, 1);
	double sc = (double)(self_cpu() - sc0) / 1e6;
	struct pe *ae = apid ? find(apid) : NULL;
	dprintf(1, "@@PERF app launch %s open_rc=%d open_ms=%.1f fork_ms=%.1f exec_ms=%.1f window_ms=%.1f owner=%s "
	    "owner_pid=%d app_pid=%d app_cpu_ms=%.1f app_faults=%d polls=%d windows=%d self_cpu_ms=%.1f\n", app, orc, t_open,
	    t_fork, t_exec, t_win, owner, opid, apid, ae ? (double)ae->cpu / 1e6 : -1.0, ae ? ae->f : -1, polls, nwin, sc);
	(void)t_seen;
	char tag[64];
	snprintf(tag, sizeof(tag), "launch-%s", app);
	report(tag, 25);
	/* every process that started during the launch, in start order */
	for (int i = 0; i < npt; i++)
		if (!pt[i].old)
			dprintf(1, "@@PERF app %s new %s pid=%d start_ms=%.1f exec_ms=%.1f cpu_ms=%.1f%s\n", tag, pt[i].name,
			    pt[i].pid, pt[i].start_ms, pt[i].exec_ms, (double)pt[i].cpu / 1e6, pt[i].alive ? "" : " exited");
	while (hold_s > 0 && now_ms() - t0 < hold_s * 1000.0)
		usleep(100000);
	return t_win < 0;
}

static int cmd_quit(const char *exe)
{
	int n = proc_listallpids(pids, (int)sizeof(pids)), k = 0;
	char nm[33];
	for (int i = 0; i < n; i++)
		if (proc_name(pids[i], nm, sizeof(nm)) > 0 && strcmp(nm, exe) == 0 && kill(pids[i], SIGTERM) == 0)
			k++;
	double t = now_ms();
	int left = k;
	while (left > 0 && now_ms() - t < 10000) {
		usleep(100000);
		left = 0;
		n = proc_listallpids(pids, (int)sizeof(pids));
		for (int i = 0; i < n; i++)
			if (proc_name(pids[i], nm, sizeof(nm)) > 0 && strcmp(nm, exe) == 0)
				left++;
	}
	if (left > 0) {
		n = proc_listallpids(pids, (int)sizeof(pids));
		for (int i = 0; i < n; i++)
			if (proc_name(pids[i], nm, sizeof(nm)) > 0 && strcmp(nm, exe) == 0)
				kill(pids[i], SIGKILL);
	}
	dprintf(1, "@@PERF app quit %s term=%d left_after_10s=%d ms=%.0f\n", exe, k, left, now_ms() - t);
	return 0;
}

/* signal every process whose proc_name (32 chars, unlike ps's 16-char ucomm) is one of names[] */
static int cmd_signal(int sig, int nn, char **names)
{
	int n = proc_listallpids(pids, (int)sizeof(pids)), k = 0;
	char nm[33];
	for (int i = 0; i < n; i++) {
		if (proc_name(pids[i], nm, sizeof(nm)) <= 0)
			continue;
		for (int j = 0; j < nn; j++)
			if (strcmp(nm, names[j]) == 0) {
				int r = kill(pids[i], sig);
				dprintf(1, "@@PERF app signal %d %s pid=%d rc=%d\n", sig, nm, pids[i], r);
				k++;
			}
	}
	dprintf(1, "@@PERF app signal %d count=%d\n", sig, k);
	return 0;
}

static int cmd_idle(int secs)
{
	scan(1, 0);
	gettimeofday(&tv0, NULL);
	t0 = now_ms();
	uint64_t sc0 = self_cpu();
	while (now_ms() - t0 < secs * 1000.0) {
		usleep(2000000);
		scan(0, 0);
	}
	scan(0, 1);
	double el = now_ms() - t0, sc = (double)(self_cpu() - sc0) / 1e6;
	dprintf(1, "@@PERF app idle secs=%.1f self_cpu_ms=%.1f\n", el / 1e3, sc);
	report("idle", 40);
	/* per-name counts of pids that started (respawns) and of old ones that exited */
	static int done[NP];
	memset(done, 0, sizeof(done));
	for (int i = 0; i < npt; i++) {
		if (done[i] || (pt[i].old && pt[i].alive))
			continue;
		int started = 0, exited = 0;
		uint64_t cpu = 0;
		for (int j = i; j < npt; j++) {
			if (done[j] || strcmp(pt[j].name, pt[i].name) != 0 || (pt[j].old && pt[j].alive))
				continue;
			done[j] = 1;
			if (!pt[j].old) {
				started++;
				cpu += pt[j].cpu;
			}
			if (!pt[j].alive)
				exited++;
		}
		dprintf(1, "@@PERF app idle churn %s started=%d exited=%d new_cpu_ms=%.1f\n", pt[i].name, started, exited,
		    (double)cpu / 1e6);
	}
	return 0;
}

/* on-screen windows of an already-running app (login relaunch: launch only counts new processes' windows):
 * every TICK_MS for SECS s, the number of layer-0 windows >= 50x50 owned by a process whose proc_name is EXEC, and
 * whether any EXEC process is alive. One line at the end: first time a window was seen, last count, alive. */
static int cmd_wins(const char *exe, int secs)
{
	if (cg_init() != 0) {
		dprintf(1, "@@PERF app error no CoreGraphics\n");
		return 1;
	}
	gettimeofday(&tv0, NULL);
	t0 = now_ms();
	double first = -1;
	int last = 0, alive = 0, maxw = 0, polls = 0;
	char nm[33];
	do {
		alive = 0;
		int n = proc_listallpids(pids, (int)sizeof(pids));
		for (int i = 0; i < n; i++)
			if (proc_name(pids[i], nm, sizeof(nm)) > 0 && strcmp(nm, exe) == 0)
				alive++;
		CFTypeRef a = CGWindowListCopyWindowInfo_(1 /* OnScreenOnly */, 0);
		if (a == NULL) {
			dprintf(1, "@@PERF app error CGWindowListCopyWindowInfo returned NULL\n");
			return 1;
		}
		long nw = CFArrayGetCount_(a);
		last = 0;
		for (long i = 0; i < nw; i++) {
			CFTypeRef w = CFArrayGetValueAtIndex_(a, i);
			int pid = 0, layer = -1;
			double wd = 0, ht = 0;
			if (!num(w, kPID, 3, &pid) || !num(w, kLayer, 3, &layer) || layer != 0)
				continue;
			CFTypeRef b = CFDictionaryGetValue_(w, kBounds);
			if (b == NULL || !num(b, sWidth, 13, &wd) || !num(b, sHeight, 13, &ht) || wd < 50 || ht < 50)
				continue;
			if (proc_name(pid, nm, sizeof(nm)) > 0 && strcmp(nm, exe) == 0)
				last++;
		}
		CFRelease_(a);
		polls++;
		if (last > 0 && first < 0)
			first = now_ms() - t0;
		if (last > maxw)
			maxw = last;
		if (secs > 0)
			usleep(250000);
	} while (now_ms() - t0 < secs * 1000.0);
	dprintf(1, "@@PERF app wins %s first_ms=%.0f last=%d max=%d alive=%d polls=%d\n", exe, first, last, maxw, alive,
	    polls);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 3 && strcmp(argv[1], "wins") == 0)
		return cmd_wins(argv[2], (int)strtol(argv[3], NULL, 10));
	if (argc > 4 && strcmp(argv[1], "launch") == 0)
		return cmd_launch(argv[2], argv[3], (int)strtol(argv[4], NULL, 10),
		    argc > 5 ? (int)strtol(argv[5], NULL, 10) : 0);
	if (argc > 2 && strcmp(argv[1], "quit") == 0)
		return cmd_quit(argv[2]);
	if (argc > 3 && strcmp(argv[1], "signal") == 0)
		return cmd_signal((int)strtol(argv[2], NULL, 10), argc - 3, argv + 3);
	if (argc > 2 && strcmp(argv[1], "idle") == 0)
		return cmd_idle((int)strtol(argv[2], NULL, 10));
	dprintf(2, "usage: appwin launch NAME EXEC TIMEOUT_S [HOLD_S] | quit EXEC | idle SECS | signal SIGNO NAME... | wins EXEC SECS\n");
	return 2;
}
