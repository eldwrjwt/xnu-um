/*
 * scorebench: the scheme scorecard's micro workloads (coordinator 2026-12-26: one script every mode runs unchanged).
 * One source for the macOS 26 x86_64 guest (built by build.sh against the stub libSystem) and for native Linux (the
 * host reference, same code and compiler flags).
 *
 *   scorebench phase OP SECS [ARG|-] [LOAD [PRIO]]   run OP back to back for about SECS seconds, then print
 *       "@@PERF sc OP ns_per=X n=N secs=S unit=U load=L[ p50= p99= p999= max= nlat=][ cpu_user=.. cpu_sys=..
 *       cpu_idle=.. ncpu=..]"
 *       LOAD: that many busy-spinning threads run during the phase (more runnable threads than CPUs); "-" = default ARG.
 *       Tails (µs) are printed for the ops that record per-event latency: anontouch (per page), msgrpc (per round
 *       trip), wakethr / wakeproc (send to wake), timer (lateness past the requested sleep).
 *       (macOS: the host_statistics HOST_CPU_LOAD_INFO tick deltas over the phase, XNU's own view of user / system /
 *       idle time, in seconds summed over the vCPUs)
 *   scorebench time TAG PATH [ARGS...]   run PATH, print "@@PERF sc time TAG real= user= sys= rc=" (child tree)
 *   scorebench list
 *   scorebench probe SECS [EVERY_MS [REPORT_S]]   low-duty fixed-work speed probe (ALU and page-walk slices), see run_probe
 *   scorebench libwork CHUNKS WS_KB SYS [ROUNDS]   CF / malloc / objc library work timed per chunk (macOS), see run_libwork
 * Ops (unit):
 *   getppid    BSD null call (per call)
 *   stat       stat(ARG) [macOS /System/Library/CoreServices/SystemVersion.plist, Linux /etc/hostname] (per call)
 *   openclose  open(ARG, O_RDONLY) + close (per pair)
 *   anontouch  first write to fresh anonymous memory: mmap 64 MiB, write one byte per 4 KiB page, munmap (per page)
 *   cow        copy-on-write fault: 16 MiB touched by the parent, fork, the child writes one byte per page and
 *              reports its time through a pipe (per page; fork / exit cost not included)
 *   msgrpc     Mach RPC to a server thread of this task, server in SEND|RCV (macOS only; per round trip)
 *   spawn      posix_spawn(/usr/bin/true) + waitpid (per spawn)
 *   threads    ARG [4 x CPUs] threads in pairs ping-pong one byte over pipes: more runnable threads than CPUs
 *              (per round trip, all pairs together: throughput)
 *   wakethr    wake-up latency thread to thread: the sender writes its clock into a pipe, the blocked reader takes the
 *              difference on wake (per wake)
 *   wakeproc   the same across processes (fork; the child returns its latencies through a pipe)
 *   timer      usleep(ARG [1000] µs); lateness = elapsed - requested (per sleep)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef __APPLE__
#include "darwin.h"
void *dlsym(void *, const char *);
#define RTLD_DEFAULT ((void *)-2)
typedef int (*host_stat_fn)(mach_port_t, int, int *, unsigned int *);
typedef mach_port_t (*host_self_fn)(void);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int memcmp(const void *, const void *, size_t);
#define STAT_PATH "/System/Library/CoreServices/SystemVersion.plist"
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MAP_ANON MAP_ANONYMOUS
#define STAT_PATH "/etc/hostname"
extern char **environ;
#include <sys/resource.h>
#define drusage rusage
#endif
#ifdef __APPLE__
struct dtimeval { long tv_sec; int tv_usec; };
struct drusage {
	struct dtimeval ru_utime, ru_stime;
	long ru_rest[14];
};
int getrusage(int, struct drusage *);
#endif

static uint64_t now_ns(void);
/* scorebench time TAG PATH [ARGS...]: run PATH (no PATH search) and print wall / user / sys of the child tree
 * (getrusage RUSAGE_CHILDREN delta): "@@PERF sc time TAG real=S user=S sys=S rc=N" (there is no /usr/bin/time in
 * the Linux image, so both sides use this) */
static int run_time(const char *tag, char **av)
{
	struct drusage r0, r1;
	getrusage(-1, &r0);   /* RUSAGE_CHILDREN is -1 on both */
	uint64_t s = now_ns();
	pid_t p = fork();
	if (p == 0) {
		execve(av[0], av, environ);
		_exit(127);
	}
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) < 0)
		return 1;
	uint64_t e = now_ns();
	getrusage(-1, &r1);
	double u = (double)(r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + (double)(r1.ru_utime.tv_usec - r0.ru_utime.tv_usec) / 1e6;
	double y = (double)(r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) + (double)(r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) / 1e6;
	int rc = (st & 0x7f) ? 128 + (st & 0x7f) : (st >> 8) & 0xff;
	dprintf(1, "@@PERF sc time %s real=%.3f user=%.3f sys=%.3f rc=%d\n", tag, (double)(e - s) / 1e9, u, y, rc);
	return rc;
}

#define PAGE 4096UL
typedef struct { long v[64]; } statbuf_t;
static const char *g_arg;
static volatile uint64_t g_sink;

static uint64_t now_ns(void)
{
#ifdef __APPLE__
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000UL + (uint64_t)ts.tv_nsec;
#endif
}

/* PRIO (phase's 6th argument) for the thread that runs the op (the main thread; LOAD spinners keep the default):
 *   def  leave as is
 *   qos  macOS: pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE) (the UI / main-thread class);
 *        Linux: setpriority(-10) (needs privilege; rc reported)
 *   rt   macOS: THREAD_TIME_CONSTRAINT_POLICY (period 1 ms, computation 100 us, constraint 500 us, preemptible), as
 *        audio / display threads use; Linux: SCHED_FIFO 1 (needs privilege; rc reported)
 * Returns 0 on success, else the call's error (macOS: kern_return / errno; Linux: errno); -1 unknown PRIO. */
static int set_prio(const char *p)
{
	if (strcmp(p, "def") == 0)
		return 0;
#ifdef __APPLE__
	if (strcmp(p, "qos") == 0) {
		typedef int (*qos_fn)(unsigned int, int);
		qos_fn f = (qos_fn)dlsym(RTLD_DEFAULT, "pthread_set_qos_class_self_np");
		return f ? f(0x21 /* QOS_CLASS_USER_INTERACTIVE */, 0) : -2;
	}
	if (strcmp(p, "rt") == 0) {
		typedef mach_port_t (*self_fn)(void);
		typedef int (*pol_fn)(mach_port_t, int, int *, unsigned int);
		self_fn s = (self_fn)dlsym(RTLD_DEFAULT, "mach_thread_self");
		pol_fn f = (pol_fn)dlsym(RTLD_DEFAULT, "thread_policy_set");
		if (!s || !f)
			return -2;
		struct mach_timebase_info tb;
		mach_timebase_info(&tb);
		/* ns -> mach absolute time units */
#define ABS(ns) ((int)((uint64_t)(ns) * tb.denom / tb.numer))
		int pol[4] = { ABS(1000000), ABS(100000), ABS(500000), 1 };
#undef ABS
		return f(s(), 2 /* THREAD_TIME_CONSTRAINT_POLICY */, pol, 4);
	}
#else
	if (strcmp(p, "qos") == 0)
		return setpriority(PRIO_PROCESS, 0, -10) == 0 ? 0 : errno;
	if (strcmp(p, "rt") == 0) {
		struct sched_param sp = { .sched_priority = 1 };
		return sched_setscheduler(0, SCHED_FIFO, &sp) == 0 ? 0 : errno;
	}
#endif
	return -1;
}

static int ncpu(void)
{
#ifdef __APPLE__
	int n = 0;
	size_t z = sizeof n;
	if (sysctlbyname("hw.ncpu", &n, &z, NULL, 0) != 0 || n < 1)
		n = 1;
	return n;
#else
	/* the cpus this process may run on (a container's cpuset), not the host's online count */
	cpu_set_t s;
	if (sched_getaffinity(0, sizeof s, &s) == 0 && CPU_COUNT(&s) > 0)
		return CPU_COUNT(&s);
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n < 1 ? 1 : (int)n;
#endif
}

/* latency samples (ns, uint32, capped): the tails (p50 / p99 / max) of the ops that record per-unit times */
#define LAT_CAP (4u << 20)
static uint32_t *g_lat;
static volatile unsigned g_nlat;
static void lat_add(uint64_t ns)
{
	unsigned i = __atomic_fetch_add(&g_nlat, 1, __ATOMIC_RELAXED);
	if (g_lat && i < LAT_CAP)
		g_lat[i] = ns > 0xffffffffu ? 0xffffffffu : (uint32_t)ns;
}
/* LSD radix sort, 4 passes of 8 bits (no qsort in the stub libSystem) */
static void lat_sort(uint32_t *a, unsigned n)
{
	uint32_t *t = malloc((size_t)n * sizeof(uint32_t));
	if (!t)
		return;
	for (int sh = 0; sh < 32; sh += 8) {
		unsigned c[257];
		memset(c, 0, sizeof c);
		for (unsigned i = 0; i < n; i++)
			c[((a[i] >> sh) & 0xff) + 1]++;
		for (int k = 0; k < 256; k++)
			c[k + 1] += c[k];
		for (unsigned i = 0; i < n; i++)
			t[c[(a[i] >> sh) & 0xff]++] = a[i];
		memcpy(a, t, (size_t)n * sizeof(uint32_t));
	}
	free(t);
}
static void lat_fmt(char *b, size_t z)
{
	unsigned n = g_nlat < LAT_CAP ? g_nlat : LAT_CAP;
	b[0] = 0;
	if (!g_lat || n == 0)
		return;
	lat_sort(g_lat, n);
	snprintf(b, z, " p50=%.1f p99=%.1f p999=%.1f max=%.1f nlat=%u", g_lat[n / 2] / 1e3, g_lat[(unsigned)(n * 0.99)] / 1e3,
	    g_lat[(unsigned)(n * 0.999)] / 1e3, g_lat[n - 1] / 1e3, n);
}

/* LOAD: busy spinner threads for the whole phase (more runnable threads than CPUs) */
static volatile int g_spin_stop;
static void *spinner(void *v)
{
	(void)v;
	uint64_t x = 0;
	while (!g_spin_stop)
		x += 1;
	g_sink += x;
	return NULL;
}

/* each op runs n units and returns the units done (or -1) */
static long op_getppid(long n)
{
	for (long i = 0; i < n; i++)
		g_sink += (uint64_t)getppid();
	return n;
}

static long op_stat(long n)
{
	statbuf_t b;
	for (long i = 0; i < n; i++)
#ifdef __APPLE__
		if (stat(g_arg, &b) != 0)
#else
		if (stat(g_arg, (struct stat *)(void *)&b) != 0)
#endif
			return -1;
	return n;
}

static long op_openclose(long n)
{
	for (long i = 0; i < n; i++) {
		int fd = open(g_arg, O_RDONLY);
		if (fd < 0)
			return -1;
		close(fd);
	}
	return n;
}

/* small-file rows (coordinator 27 Dec 18:0x; xops, so the listed scorecard rows stay as they were): open, one 4 KiB
   read (or the file's size if smaller), close; and open (create), one 4 KiB write at offset 0 (no truncate: XFS flushes on truncate), close. fwr4k writes ARG
   (default below); the file is left in place. */
static long op_frd4k(long n)
{
	char b[4096];
	for (long i = 0; i < n; i++) {
		int fd = open(g_arg, O_RDONLY);
		if (fd < 0)
			return -1;
		if (read(fd, b, sizeof(b)) < 0) {
			close(fd);
			return -1;
		}
		close(fd);
	}
	return n;
}

#ifdef __APPLE__
#define FWR_PATH "/private/var/tmp/perfbench/sb-fwr4k"
#else
#define FWR_PATH "/tmp/sb-fwr4k"
#endif
static long op_fwr4k(long n)
{
	static char b[4096];
	const char *p = strcmp(g_arg, STAT_PATH) == 0 ? FWR_PATH : g_arg;
	memset(b, 'w', sizeof(b));
	for (long i = 0; i < n; i++) {
		int fd = open(p, O_WRONLY | O_CREAT, 0644);   /* the write starts at offset 0: an in-place 4 KiB rewrite */
		if (fd < 0)
			return -1;
		if (write(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) {
			close(fd);
			return -1;
		}
		close(fd);
	}
	return n;
}

static long op_anontouch(long n)
{
	(void)n;
	size_t len = 64UL << 20;
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED)
		return -1;
	uint64_t t = now_ns();
	for (size_t o = 0; o < len; o += PAGE) {
		p[o] = 1;
		uint64_t u = now_ns();
		lat_add(u - t);
		t = u;
	}
	munmap(p, len);
	return (long)(len / PAGE);
}

/* wake latency: a message carries its send time, the receiver records now - send time; two threads of this
   process (wakethr) or two processes (wakeproc), ping-pong over pipes */
static void wake_side(int rfd, int wfd, int first, double secs, long *cnt)
{
	uint64_t end = now_ns() + (uint64_t)(secs * 1e9), m;
	if (first) {
		m = now_ns();
		if (write(wfd, &m, sizeof m) != (ssize_t)sizeof m)
			return;
	}
	for (;;) {
		if (read(rfd, &m, sizeof m) != (ssize_t)sizeof m || m == 0)
			break;
		uint64_t now = now_ns();
		lat_add(now - m);
		(*cnt)++;
		m = now >= end ? 0 : now_ns();
		if (write(wfd, &m, sizeof m) != (ssize_t)sizeof m || m == 0)
			break;
	}
}
struct wk { int r, w; double secs; long cnt; };
static void *wake_thr(void *v)
{
	struct wk *k = v;
	wake_side(k->r, k->w, 0, k->secs, &k->cnt);
	return NULL;
}
static long run_wake(double secs, int proc)
{
	int a[2], b[2];
	if (pipe(a) != 0 || pipe(b) != 0)
		return -1;
	long cnt = 0;
	if (proc) {
		int r[2];
		if (pipe(r) != 0)
			return -1;
		pid_t c = fork();
		if (c < 0)
			return -1;
		if (c == 0) {
			/* child: its latencies go back to the parent through r */
			long cc = 0;
			wake_side(a[0], b[1], 0, secs, &cc);
			unsigned n = g_nlat < LAT_CAP ? g_nlat : LAT_CAP;
			write(r[1], &cc, sizeof cc);
			write(r[1], &n, sizeof n);
			for (unsigned o = 0; o < n;) {
				ssize_t w = write(r[1], (char *)g_lat + (size_t)o * 4, (size_t)(n - o) * 4 > 65536 ? 65536 : (size_t)(n - o) * 4);
				if (w <= 0)
					break;
				o += (unsigned)(w / 4);
			}
			_exit(0);
		}
		close(r[1]);
		wake_side(b[0], a[1], 1, secs, &cnt);
		long cc = 0;
		unsigned n = 0;
		if (read(r[0], &cc, sizeof cc) == (ssize_t)sizeof cc && read(r[0], &n, sizeof n) == (ssize_t)sizeof n) {
			uint32_t v;
			for (unsigned i = 0; i < n; i++) {
				size_t got = 0;
				while (got < 4) {
					ssize_t x = read(r[0], (char *)&v + got, 4 - got);
					if (x <= 0)
						break;
					got += (size_t)x;
				}
				if (got < 4)
					break;
				lat_add(v);
			}
			cnt += cc;
		}
		int st;
		waitpid(c, &st, 0);
		close(r[0]);
	} else {
		struct wk k = { a[0], b[1], secs, 0 };
		pthread_t t;
		if (pthread_create(&t, NULL, wake_thr, &k) != 0)
			return -1;
		wake_side(b[0], a[1], 1, secs, &cnt);
		pthread_join(t, NULL);
		cnt += k.cnt;
	}
	close(a[0]); close(a[1]); close(b[0]); close(b[1]);
	return cnt;
}

#ifdef __APPLE__
int gettimeofday(struct dtimeval *, void *);
static double wall_s(void)
{
	struct dtimeval tv;
	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec + tv.tv_usec / 1e6;
}
#else
static double wall_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}
#endif

/* timer lateness: usleep(ARG us, default 1000) back to back, records actual - requested. ARG "US:SPIKE_US" also
 * prints every lateness above SPIKE_US as "@@PERF sc timer spike i=I late_us=L wall=EPOCH_S" (wall clock at the
 * wake, for lining up with host series; coordinator 21:4x) */
static long op_timer(long n)
{
	long us = 1000, spike = 0;
	if (g_arg && g_arg[0] >= '0' && g_arg[0] <= '9') {
		char *e;
		us = strtol(g_arg, &e, 10);
		if (*e == ':')
			spike = strtol(e + 1, NULL, 10);
	}
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
		usleep((unsigned int)us);
		uint64_t d = now_ns() - t, want = (uint64_t)us * 1000, late = d > want ? d - want : 0;
		lat_add(late);
		if (spike > 0 && late > (uint64_t)spike * 1000)
			dprintf(1, "@@PERF sc timer spike i=%ld late_us=%.1f wall=%.3f\n", i, late / 1e3, wall_s());
	}
	return n;
}

static uint64_t g_cow_child_ns;
static long op_cow(long n)
{
	(void)n;
	size_t len = 16UL << 20;
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	int fd[2];
	if (p == MAP_FAILED || pipe(fd) != 0)
		return -1;
	for (size_t o = 0; o < len; o += PAGE)
		p[o] = 1;
	pid_t c = fork();
	if (c < 0)
		return -1;
	if (c == 0) {
		uint64_t t0 = now_ns();
		for (size_t o = 0; o < len; o += PAGE)
			p[o] = 2;
		uint64_t d = now_ns() - t0;
		write(fd[1], &d, sizeof d);
		_exit(0);
	}
	uint64_t d = 0;
	int st;
	if (read(fd[0], &d, sizeof d) != (ssize_t)sizeof d)
		d = 0;
	waitpid(c, &st, 0);
	close(fd[0]);
	close(fd[1]);
	munmap(p, len);
	if (!d)
		return -1;
	g_cow_child_ns += d;
	return (long)(len / PAGE);
}

#ifdef __APPLE__
struct rpcm { mach_msg_header_t h; char pad[64]; };
static mach_port_t g_srv, g_reply;
static pthread_t g_srv_th;
static void *rpc_server(void *v)
{
	(void)v;
	struct rpcm m;
	m.h.msgh_size = 0;
	if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, g_srv, 0, 0) != 0)
		return NULL;
	for (;;) {
		mach_port_t to = m.h.msgh_remote_port;
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = to;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = 101;
		if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, g_srv, 0, 0) != 0)
			return NULL;
	}
}
static long op_msgrpc(long n)
{
	if (g_srv == MACH_PORT_NULL) {
		if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_srv) != 0 ||
		    mach_port_insert_right(mach_task_self(), g_srv, g_srv, MACH_MSG_TYPE_MAKE_SEND) != 0 ||
		    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_reply) != 0 ||
		    pthread_create(&g_srv_th, NULL, rpc_server, NULL) != 0)
			return -1;
	}
	struct rpcm m;
	uint64_t t = now_ns();
	for (long i = 0; i < n; i++) {
		if (i) {
			uint64_t u = now_ns();
			lat_add(u - t);
			t = u;
		}
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = g_srv;
		m.h.msgh_local_port = g_reply;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = 1;
		if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, g_reply, 0, 0) != 0)
			return -1;
	}
	return n;
}
#endif

static long op_spawn(long n)
{
	char *av[] = { "/usr/bin/true", NULL };
	for (long i = 0; i < n; i++) {
		pid_t c;
		int st;
		if (posix_spawn(&c, av[0], NULL, NULL, av, environ) != 0 || waitpid(c, &st, 0) != c)
			return -1;
	}
	return n;
}

/* profile-only ops (perf 2026-12-27 10:1x, fast-mode gap question), not in `scorebench list`, so not scorecard rows:
 *   orcstat   one small file: stat, open, read up to 4 KiB, close (unit "file"; latency per file)
 *   forkexec  fork, the child execs /usr/bin/true (ARG: another path), the parent waits (unit "proc") */
static long op_orcstat(long n)
{
	statbuf_t b;
	char buf[4096];
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
#ifdef __APPLE__
		if (stat(g_arg, &b) != 0)
#else
		if (stat(g_arg, (struct stat *)(void *)&b) != 0)
#endif
			return -1;
		int fd = open(g_arg, O_RDONLY);
		if (fd < 0)
			return -1;
		ssize_t r = read(fd, buf, sizeof buf);
		close(fd);
		if (r < 0)
			return -1;
		lat_add(now_ns() - t);
	}
	return n;
}

static long op_forkexec(long n)
{
	const char *path = g_arg;
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
		pid_t c = fork();
		if (c == 0) {
			char *av[] = { (char *)path, NULL };
			execve(path, av, environ);
			_exit(127);
		}
		int st;
		if (c < 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			return -1;
		lat_add(now_ns() - t);
	}
	return n;
}

/* process-start rows with the same program on both sides (coordinator 28 Dec 08:1x; xops, run by score.sh FILES=1):
 *   thrcj      pthread_create of a thread that returns at once + pthread_join (unit "thread")
 *   forkexit   fork, the child _exit(0)s at once, the parent waits (unit "proc"; no exec)
 *   spawnself  posix_spawn of this scorebench itself with "noop" (main returns 0 first thing) + waitpid (unit "spawn":
 *              exec and dynamic loading of our own program, built for each side; ARG: another path to spawn) */
static const char *g_self;
static void *thrcj_fn(void *v) { return v; }
static long op_thrcj(long n)
{
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
		pthread_t th;
		if (pthread_create(&th, NULL, thrcj_fn, NULL) != 0 || pthread_join(th, NULL) != 0)
			return -1;
		lat_add(now_ns() - t);
	}
	return n;
}

static long op_forkexit(long n)
{
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
		pid_t c = fork();
		if (c == 0)
			_exit(0);
		int st;
		if (c < 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			return -1;
		lat_add(now_ns() - t);
	}
	return n;
}

static long op_spawnself(long n)
{
	char *av[] = { (char *)g_arg, "noop", NULL };
	for (long i = 0; i < n; i++) {
		uint64_t t = now_ns();
		pid_t c;
		int st;
		if (posix_spawn(&c, g_arg, NULL, NULL, av, environ) != 0 || waitpid(c, &st, 0) != c || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0)
			return -1;
		lat_add(now_ns() - t);
	}
	return n;
}

/* threads: pairs ping-pong over pipes, each pair counts round trips until g_stop */
#define MAXT 256
static volatile int g_stop;
static int g_pp[MAXT / 2][4];
static volatile long g_trips[MAXT / 2];
static void *pp_a(void *v)
{
	long k = (long)v;
	char c = 'x';
	while (!g_stop) {
		if (write(g_pp[k][1], &c, 1) != 1 || read(g_pp[k][2], &c, 1) != 1)
			break;
		g_trips[k]++;
	}
	c = 'q';
	write(g_pp[k][1], &c, 1);
	return NULL;
}
static void *pp_b(void *v)
{
	long k = (long)v;
	char c;
	for (;;) {
		if (read(g_pp[k][0], &c, 1) != 1 || c == 'q')
			break;
		if (write(g_pp[k][3], &c, 1) != 1)
			break;
	}
	return NULL;
}
static long run_threads(double secs, int nthr)
{
	int pairs = nthr / 2;
	pthread_t th[MAXT];
	if (pairs < 1 || pairs > MAXT / 2)
		return -1;
	for (int k = 0; k < pairs; k++)
		if (pipe(&g_pp[k][0]) != 0 || pipe(&g_pp[k][2]) != 0)
			return -1;
	g_stop = 0;
	for (int k = 0; k < pairs; k++) {
		if (pthread_create(&th[2 * k], NULL, pp_b, (void *)(long)k) != 0 ||
		    pthread_create(&th[2 * k + 1], NULL, pp_a, (void *)(long)k) != 0)
			return -1;
	}
	for (double t = 0; t < secs; t += 0.5)
		usleep(500000);   /* under 1 s per call: POSIX lets usleep refuse longer */
	g_stop = 1;
	long tot = 0;
	for (int k = 0; k < 2 * pairs; k++)
		pthread_join(th[k], NULL);
	for (int k = 0; k < pairs; k++) {
		tot += g_trips[k];
		close(g_pp[k][0]); close(g_pp[k][1]); close(g_pp[k][2]); close(g_pp[k][3]);
	}
	return tot;
}

/*
 * Scenario jobs (coordinator 2026-12-27: the same source on both sides), not in `list`, timed from outside with
 * `scorebench time TAG scorebench scen ...` (score.sh SCEN=1). Each prints "@@PERF scen OP ..." with a checksum.
 *   scen compute ITERS [THREADS 1]   integer xorshift + floating-point chain, ITERS steps per thread
 *   scen compress LIST               compress every file named in LIST (one path per line, files up to 1 MiB) with a
 *                                    greedy LZ77 (4-byte hash, 64 KiB window); prints files, bytes in / out
 *   scen files DIR N                 mkdir DIR, then N files of 4 KiB in subdirectories of 100: create + write + close,
 *                                    then stat each, then open + read + close each (nothing removed)
 */
static long g_citers;
static volatile uint64_t g_csum[MAXT];
static void *compute_thr(void *v)
{
	long k = (long)v;
	uint64_t x = 88172645463325252ULL + (uint64_t)k;
	double d = 1.0;
	for (long i = 0; i < g_citers; i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		d = d * 1.0000001 + (double)(x & 1023) * 1e-9;
	}
	g_csum[k] = x ^ (uint64_t)(d * 1e6);
	return NULL;
}

static size_t lz_compress(const unsigned char *in, size_t n, unsigned char *out)
{
	static uint32_t tab[4096];
	size_t i = 0, o = 0, lit = 0;
	memset(tab, 0, sizeof(tab));
	while (i + 4 <= n) {
		uint32_t w = (uint32_t)in[i] | (uint32_t)in[i + 1] << 8 | (uint32_t)in[i + 2] << 16 | (uint32_t)in[i + 3] << 24;
		uint32_t h = (w * 2654435761u) >> 20;
		size_t c = tab[h];
		tab[h] = (uint32_t)i + 1;
		if (c != 0 && i - (c - 1) < 65536 && memcmp(in + c - 1, in + i, 4) == 0) {
			size_t m = 4, s = c - 1;
			while (i + m < n && m < 255 + 4 && in[s + m] == in[i + m])
				m++;
			if (lit) {
				out[o++] = (unsigned char)(lit - 1);
				o += lit;
				lit = 0;
			}
			out[o++] = 0x80;
			out[o++] = (unsigned char)(m - 4);
			out[o++] = (unsigned char)((i - s) & 0xff);
			out[o++] = (unsigned char)((i - s) >> 8);
			i += m;
			continue;
		}
		if (lit == 127) {
			out[o++] = (unsigned char)(lit - 1);
			o += lit;
			lit = 0;
		}
		out[o + 1 + lit] = in[i];
		lit++;
		i++;
	}
	while (i < n) {
		if (lit == 127) {
			out[o++] = (unsigned char)(lit - 1);
			o += lit;
			lit = 0;
		}
		out[o + 1 + lit] = in[i++];
		lit++;
	}
	if (lit) {
		out[o++] = (unsigned char)(lit - 1);
		o += lit;
	}
	return o;
}

static ssize_t read_all(const char *path, unsigned char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	size_t n = 0;
	while (n < cap) {
		ssize_t r = read(fd, buf + n, cap - n);
		if (r <= 0)
			break;
		n += (size_t)r;
	}
	close(fd);
	return (ssize_t)n;
}

/* libwork CHUNKS WS_KB SYS [ROUNDS 3]: fixed library work, timed only around the library part (coordinator 27 Dec: is
 * the fast-mode rise in ordinary library code a cache/TLB effect of the kernel running on the guest's CPU?). macOS only.
 * Setup: N CFStrings (N from WS_KB, ~128 bytes each with their dictionary entry) in a CFMutableDictionary (CF type
 * callbacks) and a CFMutableArray, plus a malloc slot table of WS_KB/2 bytes. One chunk: N dictionary lookups in a
 * fixed scattered order, N array reads, N objc_msgSend(key, hash), N/4 malloc/free replacements of random slots
 * (16-512 bytes), 64 CFString create/release and 64 [[NSObject alloc] init] / release. Between chunks, untimed:
 * SYS 0 nothing, 1 getppid (cheap syscall), 2 open+close of SystemVersion.plist and a fresh-page fault (mmap, touch,
 * munmap) (expensive kernel work). Per round: "@@PERF libwork ws_kb= sys= round= n=CHUNKS cpu_min= cpu_p50= cpu_p90=
 * wall_min= wall_p50= wall_p90=" (us per chunk; cpu = CLOCK_THREAD_CPUTIME_ID, wall = mach_absolute_time). */
#ifdef __APPLE__
void *dlopen(const char *, int);
typedef const void *cfr;
typedef long cfidx;
struct lw_fns {
	cfr (*str)(cfr, const char *, unsigned);
	cfr (*dict)(cfr, cfidx, const void *, const void *);
	void (*dset)(cfr, const void *, const void *);
	const void *(*dget)(cfr, const void *);
	cfr (*arr)(cfr, cfidx, const void *);
	void (*aadd)(cfr, const void *);
	const void *(*aget)(cfr, cfidx);
	void (*rel)(cfr);
	void *(*cls)(const char *);
	void *(*sel)(const char *);
	void *msg;
	unsigned long long (*tcpu)(int);
	const void *kcb, *vcb, *acb;
};
static int lw_load(struct lw_fns *f)
{
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
	void *oc = dlopen("/usr/lib/libobjc.A.dylib", 1);
	if (!cf || !oc)
		return -1;
	*(void **)&f->str = dlsym(cf, "CFStringCreateWithCString");
	*(void **)&f->dict = dlsym(cf, "CFDictionaryCreateMutable");
	*(void **)&f->dset = dlsym(cf, "CFDictionarySetValue");
	*(void **)&f->dget = dlsym(cf, "CFDictionaryGetValue");
	*(void **)&f->arr = dlsym(cf, "CFArrayCreateMutable");
	*(void **)&f->aadd = dlsym(cf, "CFArrayAppendValue");
	*(void **)&f->aget = dlsym(cf, "CFArrayGetValueAtIndex");
	*(void **)&f->rel = dlsym(cf, "CFRelease");
	f->kcb = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
	f->vcb = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
	f->acb = dlsym(cf, "kCFTypeArrayCallBacks");
	*(void **)&f->cls = dlsym(oc, "objc_getClass");
	*(void **)&f->sel = dlsym(oc, "sel_registerName");
	f->msg = dlsym(oc, "objc_msgSend");
	*(void **)&f->tcpu = dlsym(RTLD_DEFAULT, "clock_gettime_nsec_np");
	return f->str && f->dict && f->dset && f->dget && f->arr && f->aadd && f->aget && f->rel && f->kcb && f->vcb &&
	    f->acb && f->cls && f->sel && f->msg && f->tcpu ? 0 : -1;
}
static void lw_between(int sys)
{
	if (sys == 1)
		g_sink += (uint64_t)getppid();
	else if (sys == 2) {
		int fd = open(STAT_PATH, O_RDONLY);
		if (fd >= 0)
			close(fd);
		char *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p != MAP_FAILED) {
			p[0] = 1;
			munmap(p, PAGE);
		}
	}
}
static int run_libwork(int argc, char **argv)
{
	long chunks = argc > 2 ? strtol(argv[2], NULL, 10) : 400, wskb = argc > 3 ? strtol(argv[3], NULL, 10) : 256;
	int sys = argc > 4 ? (int)strtol(argv[4], NULL, 10) : 0, rounds = argc > 5 ? (int)strtol(argv[5], NULL, 10) : 3;
	struct lw_fns f;
	if (chunks < 10 || chunks > 100000 || wskb < 16 || wskb > 65536 || lw_load(&f) != 0) {
		dprintf(1, "@@PERF e libwork setup failed (args or dlopen/dlsym)\n");
		return 1;
	}
	typedef void *(*msg0)(void *, void *);
	typedef unsigned long (*msgh)(const void *, void *);
	msg0 m0 = (msg0)f.msg;
	msgh mh = (msgh)f.msg;
	void *nso = f.cls("NSObject"), *s_alloc = f.sel("alloc"), *s_init = f.sel("init"), *s_rel = f.sel("release"),
	     *s_hash = f.sel("hash");
	long n = wskb * 1024 / 128, nm = wskb * 1024 / 2 / 128;
	const void **keys = malloc((size_t)n * sizeof(void *));
	void **slot = malloc((size_t)nm * sizeof(void *));
	uint32_t *tc = malloc((size_t)chunks * sizeof(uint32_t)), *tw = malloc((size_t)chunks * sizeof(uint32_t));
	if (!keys || !slot || !tc || !tw || !nso)
		return 1;
	cfr d = f.dict(NULL, 0, f.kcb, f.vcb), a = f.arr(NULL, 0, f.acb);
	char b[48];
	for (long i = 0; i < n; i++) {
		snprintf(b, sizeof b, "xnu-um-libwork-key-%08ld", i);
		keys[i] = f.str(NULL, b, 0x08000100u);
		f.dset(d, keys[i], keys[i]);
		f.aadd(a, keys[i]);
	}
	uint64_t r = 0x2545F4914F6CDD1DULL;
	for (long i = 0; i < nm; i++) {
		r = r * 6364136223846793005ULL + 1442695040888963407ULL;
		slot[i] = malloc(16 + (size_t)((r >> 40) % 497));
	}
	for (int rd = 0; rd <= rounds; rd++) {   /* round 0 = warm-up, not printed */
		for (long c = 0; c < chunks; c++) {
			uint64_t c0 = f.tcpu(16), w0 = now_ns(), s = 0;
			for (long i = 0; i < n; i++) {
				const void *k = keys[(size_t)(i * 7919) % (size_t)n];
				s += (uint64_t)(unsigned long)f.dget(d, k);
				s += (uint64_t)(unsigned long)f.aget(a, (i * 104729) % n);
				s += mh(k, s_hash);
			}
			for (long i = 0; i < n / 4; i++) {
				r = r * 6364136223846793005ULL + 1442695040888963407ULL;
				long j = (long)((r >> 33) % (uint64_t)nm);
				free(slot[j]);
				slot[j] = malloc(16 + (size_t)((r >> 40) % 497));
				((char *)slot[j])[0] = (char)i;
			}
			for (int i = 0; i < 64; i++) {
				snprintf(b, sizeof b, "xnu-um-libwork-tmp-%ld-%d", c, i);
				cfr t = f.str(NULL, b, 0x08000100u);
				s += (uint64_t)(unsigned long)t;
				f.rel(t);
				void *o = m0(m0(nso, s_alloc), s_init);
				m0(o, s_rel);
			}
			uint64_t c1 = f.tcpu(16), w1 = now_ns();
			g_sink += s;
			tc[c] = (uint32_t)((c1 - c0) > 0xffffffffu ? 0xffffffffu : c1 - c0);
			tw[c] = (uint32_t)((w1 - w0) > 0xffffffffu ? 0xffffffffu : w1 - w0);
			lw_between(sys);
		}
		if (rd == 0)
			continue;
		lat_sort(tc, (unsigned)chunks);
		lat_sort(tw, (unsigned)chunks);
		dprintf(1, "@@PERF libwork ws_kb=%ld sys=%d round=%d n=%ld cpu_min=%.1f cpu_p50=%.1f cpu_p90=%.1f wall_min=%.1f wall_p50=%.1f wall_p90=%.1f\n",
		    wskb, sys, rd, chunks, tc[0] / 1e3, tc[chunks / 2] / 1e3, tc[chunks * 9 / 10] / 1e3, tw[0] / 1e3, tw[chunks / 2] / 1e3,
		    tw[chunks * 9 / 10] / 1e3);
	}
	return 0;
}
#else
static int run_libwork(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	dprintf(1, "@@PERF e libwork macOS only\n");
	return 2;
}
#endif

/* probe SECS [EVERY_MS 100] [REPORT_S 5]: a fixed-work speed probe at low duty (perf, coordinator 27 Dec: separate lane
 * load / SMT and TLB / cache effects from more guest work). Every EVERY_MS ms one ALU slice (a dependent multiply-add
 * chain of PROBE_ALU steps: core speed, SMT sibling, frequency) and one walk slice (one load per page over a pre-touched
 * 32 MiB buffer in a fixed shuffled order: TLB and cache refill cost), each timed; then sleep. Every REPORT_S s:
 * "@@PERF probe wall=EPOCH_S n=N alu_min= alu_p50= alu_p90= walk_min= walk_p50= walk_p90=" (us per slice). The min is
 * the undisturbed speed, the p50 / p90 add preemption. Under 1 ms of work per slice pair on the host's CPUs. */
#define PROBE_ALU 50000L
#define PROBE_MB 32UL
#define PROBE_CAP 256
static uint64_t probe_alu(void)
{
	uint64_t x = g_sink | 1, t = now_ns();
	for (long i = 0; i < PROBE_ALU; i++)
		x = (x * 6364136223846793005ULL) ^ (x >> 29);   /* nonlinear: not foldable */
	g_sink = x;
	return now_ns() - t;
}
static uint64_t probe_walk(const char *buf, const uint32_t *ord, unsigned np)
{
	uint64_t s = 0, t = now_ns();
	for (unsigned i = 0; i < np; i++)
		s += (unsigned char)buf[(size_t)ord[i] * PAGE];
	g_sink += s;
	return now_ns() - t;
}
static void probe_fmt(char *b, size_t z, const char *nm, uint32_t *a, unsigned n)
{
	lat_sort(a, n);
	snprintf(b, z, " %s_min=%.1f %s_p50=%.1f %s_p90=%.1f", nm, a[0] / 1e3, nm, a[n / 2] / 1e3, nm, a[(unsigned)(n * 0.9)] / 1e3);
}
static int run_probe(int argc, char **argv)
{
	double secs = argc > 2 ? (double)strtol(argv[2], NULL, 10) : 60;
	long every = argc > 3 ? strtol(argv[3], NULL, 10) : 100, rep = argc > 4 ? strtol(argv[4], NULL, 10) : 5;
	if (every < 1)
		every = 100;
	if (rep < 1)
		rep = 5;
	unsigned np = (unsigned)((PROBE_MB << 20) / PAGE);
	char *buf = mmap(NULL, PROBE_MB << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint32_t *ord = malloc((size_t)np * sizeof(uint32_t));
	uint32_t *ta = malloc(PROBE_CAP * sizeof(uint32_t)), *tw = malloc(PROBE_CAP * sizeof(uint32_t));
	if (buf == MAP_FAILED || !ord || !ta || !tw) {
		dprintf(1, "@@PERF e probe alloc failed errno=%d\n", errno);
		return 1;
	}
	uint64_t r = 0x9e3779b97f4a7c15ULL;
	for (unsigned i = 0; i < np; i++) {
		buf[(size_t)i * PAGE] = (char)i;
		ord[i] = i;
	}
	for (unsigned i = np - 1; i > 0; i--) {   /* Fisher-Yates with a fixed seed: the same order every run */
		r = r * 6364136223846793005ULL + 1442695040888963407ULL;
		unsigned j = (unsigned)((r >> 33) % (i + 1)), v = ord[i];
		ord[i] = ord[j];
		ord[j] = v;
	}
	uint64_t end = now_ns() + (uint64_t)(secs * 1e9), next = now_ns() + (uint64_t)rep * 1000000000UL;
	unsigned n = 0;
	char a[96], w[96];
	for (;;) {
		uint64_t ns = probe_alu(), ws = probe_walk(buf, ord, np);
		if (n < PROBE_CAP) {
			ta[n] = ns > 0xffffffffu ? 0xffffffffu : (uint32_t)ns;
			tw[n] = ws > 0xffffffffu ? 0xffffffffu : (uint32_t)ws;
			n++;
		}
		uint64_t t = now_ns();
		if ((t >= next || t >= end) && n > 0) {
			probe_fmt(a, sizeof a, "alu", ta, n);
			probe_fmt(w, sizeof w, "walk", tw, n);
			dprintf(1, "@@PERF probe wall=%.3f n=%u%s%s\n", wall_s(), n, a, w);
			n = 0;
			next = t + (uint64_t)rep * 1000000000UL;
		}
		if (t >= end)
			break;
		usleep((unsigned)(every * 1000));
	}
	munmap(buf, PROBE_MB << 20);
	return 0;
}

static int run_scen(int argc, char **argv)
{
	const char *op = argc > 2 ? argv[2] : "";
	if (strcmp(op, "compute") == 0 && argc >= 4) {
		long t = argc > 4 ? strtol(argv[4], NULL, 10) : 1;
		pthread_t th[MAXT];
		if (t < 1 || t > MAXT)
			t = 1;
		g_citers = strtol(argv[3], NULL, 10);
		for (long k = 0; k < t; k++)
			if (pthread_create(&th[k], NULL, compute_thr, (void *)k) != 0)
				return 1;
		uint64_t s = 0;
		for (long k = 0; k < t; k++) {
			pthread_join(th[k], NULL);
			s ^= g_csum[k];
		}
		dprintf(1, "@@PERF scen compute iters=%ld threads=%ld sum=%lx\n", g_citers, t, (unsigned long)s);
		return 0;
	}
	if (strcmp(op, "compress") == 0 && argc >= 4) {
		const size_t cap = 1 << 20;
		unsigned char *list = malloc(cap + 1), *in = malloc(cap), *out = malloc(cap + cap / 64 + 1024);
		if (!list || !in || !out)
			return 1;
		ssize_t ln = read_all(argv[3], list, cap);
		if (ln < 0)
			return 1;
		list[ln] = 0;
		long files = 0, skipped = 0;
		uint64_t bin = 0, bout = 0, sum = 0;
		char *p = (char *)list;
		while (*p) {
			char *e = p;
			while (*e && *e != '\n')
				e++;
			int last = *e == 0;
			*e = 0;
			if (*p) {
				ssize_t n = read_all(p, in, cap);
				if (n < 0 || (size_t)n == cap) {
					skipped++;
				} else {
					size_t o = lz_compress(in, (size_t)n, out);
					files++;
					bin += (uint64_t)n;
					bout += o;
					for (size_t i = 0; i < o; i += 61)
						sum = sum * 31 + out[i];
				}
			}
			if (last)
				break;
			p = e + 1;
		}
		dprintf(1, "@@PERF scen compress files=%ld skipped=%ld in=%lu out=%lu sum=%lx\n", files, skipped,
			(unsigned long)bin, (unsigned long)bout, (unsigned long)sum);
		return 0;
	}
	if (strcmp(op, "files") == 0 && argc >= 5) {
		long n = strtol(argv[4], NULL, 10), bad = 0;
		char path[512];
		static unsigned char blk[4096];
		statbuf_t b;
		uint64_t sum = 0;
		for (int i = 0; i < 4096; i++)
			blk[i] = (unsigned char)(i * 7);
		if (mkdir(argv[3], 0755) != 0)
			return 1;
		for (long i = 0; i < n; i++) {
			if (i % 100 == 0) {
				snprintf(path, sizeof(path), "%s/d%ld", argv[3], i / 100);
				if (mkdir(path, 0755) != 0)
					return 1;
			}
			snprintf(path, sizeof(path), "%s/d%ld/f%ld", argv[3], i / 100, i);
			int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
			if (fd < 0 || write(fd, blk, sizeof(blk)) != (ssize_t)sizeof(blk))
				bad++;
			if (fd >= 0)
				close(fd);
		}
		for (long i = 0; i < n; i++) {
			snprintf(path, sizeof(path), "%s/d%ld/f%ld", argv[3], i / 100, i);
#ifdef __APPLE__
			if (stat(path, &b) != 0)
#else
			if (stat(path, (struct stat *)(void *)&b) != 0)
#endif
				bad++;
		}
		for (long i = 0; i < n; i++) {
			snprintf(path, sizeof(path), "%s/d%ld/f%ld", argv[3], i / 100, i);
			ssize_t r = read_all(path, blk, sizeof(blk));
			if (r != (ssize_t)sizeof(blk))
				bad++;
			else
				sum += blk[(size_t)i % sizeof(blk)];
		}
		dprintf(1, "@@PERF scen files n=%ld bad=%ld sum=%lu\n", n, bad, (unsigned long)sum);
		return bad != 0;
	}
	dprintf(2, "usage: scorebench scen compute ITERS [THREADS] | compress LIST | files DIR N\n");
	return 2;
}

struct op { const char *name; long (*fn)(long); long n; const char *unit; };
static const struct op ops[] = {
	{ "getppid", op_getppid, 20000, "call" },      { "stat", op_stat, 5000, "call" },
	{ "openclose", op_openclose, 2000, "pair" },   { "anontouch", op_anontouch, 1, "page" },
	{ "cow", op_cow, 1, "page" },
#ifdef __APPLE__
	{ "msgrpc", op_msgrpc, 2000, "rtt" },
#endif
	{ "spawn", op_spawn, 5, "spawn" },             { "threads", NULL, 0, "rtt" },
	{ "wakethr", NULL, 0, "wake" },                { "wakeproc", NULL, 0, "wake" },
	{ "timer", op_timer, 20, "sleep" },
};
#define NOPS (sizeof(ops) / sizeof(ops[0]))
/* found by `phase`, never printed by `list` (score.sh loops over the list: the scorecard rows stay as they were) */
static const struct op xops[] = {
	{ "orcstat", op_orcstat, 200, "file" },        { "forkexec", op_forkexec, 5, "proc" },
	{ "frd4k", op_frd4k, 1000, "file" },           { "fwr4k", op_fwr4k, 1000, "file" },
	{ "thrcj", op_thrcj, 50, "thread" },           { "forkexit", op_forkexit, 5, "proc" },
	{ "spawnself", op_spawnself, 5, "spawn" },
};
#define NXOPS (sizeof(xops) / sizeof(xops[0]))

#ifdef __APPLE__
/* XNU's own per-CPU tick counters (HOST_CPU_LOAD_INFO: user, system, idle, nice), summed over the CPUs */
static int cpu_ticks(unsigned long t[4])
{
	static host_stat_fn hs;
	static host_self_fn self;
	if (!hs) {
		hs = (host_stat_fn)dlsym(RTLD_DEFAULT, "host_statistics");
		self = (host_self_fn)dlsym(RTLD_DEFAULT, "mach_host_self");
	}
	if (!hs || !self)
		return -1;
	unsigned int v[4], cnt = 4;
	if (hs(self(), 3 /* HOST_CPU_LOAD_INFO */, (int *)v, &cnt) != 0)
		return -1;
	for (int i = 0; i < 4; i++)
		t[i] = v[i];
	return 0;
}
#endif

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "list";
	if (strcmp(mode, "noop") == 0)          /* spawnself's child */
		return 0;
	g_self = argv[0];
	if (strcmp(mode, "list") == 0) {
		for (unsigned i = 0; i < NOPS; i++)
			dprintf(1, "%s\n", ops[i].name);
		return 0;
	}
	if (strcmp(mode, "scen") == 0)
		return run_scen(argc, argv);
	if (strcmp(mode, "probe") == 0)
		return run_probe(argc, argv);
	if (strcmp(mode, "libwork") == 0)
		return run_libwork(argc, argv);
	if (strcmp(mode, "time") == 0 && argc >= 4)
		return run_time(argv[2], argv + 3);
	if (strcmp(mode, "phase") != 0 || argc < 4) {
		dprintf(2, "usage: scorebench phase OP SECS [ARG|- [LOAD [def|qos|rt]]] | time TAG PATH [ARGS...] | list\n");
		return 2;
	}
	const struct op *o = NULL;
	for (unsigned i = 0; i < NOPS; i++)
		if (strcmp(ops[i].name, argv[2]) == 0)
			o = &ops[i];
	for (unsigned i = 0; i < NXOPS; i++)
		if (strcmp(xops[i].name, argv[2]) == 0)
			o = &xops[i];
	if (!o) {
		dprintf(1, "@@PERF e sc %s unknown op\n", argv[2]);
		return 2;
	}
	double secs = (double)strtol(argv[3], NULL, 10);
	int hasarg = argc > 4 && strcmp(argv[4], "-") != 0;
	g_arg = hasarg ? argv[4] : strcmp(o->name, "timer") == 0 ? "1000" : strcmp(o->name, "forkexec") == 0 ? "/usr/bin/true" :
	    strcmp(o->name, "spawnself") == 0 ? g_self : STAT_PATH;
	int load = argc > 5 ? (int)strtol(argv[5], NULL, 10) : 0;
	pthread_t sp[MAXT];
	if (load < 0 || load > MAXT)
		load = 0;
	for (int i = 0; i < load; i++)
		if (pthread_create(&sp[i], NULL, spinner, NULL) != 0)
			load = i;
	const char *prio = argc > 6 ? argv[6] : "def";
	int prio_rc = set_prio(prio);
	g_lat = malloc((size_t)LAT_CAP * sizeof(uint32_t));
#ifdef __APPLE__
	unsigned long t0[4] = { 0 }, t1[4] = { 0 };
	int ticks = cpu_ticks(t0) == 0;
#endif
	uint64_t s = now_ns(), e;
	long done = 0;
	if (o->fn == NULL) {
		int nt = hasarg ? (int)strtol(argv[4], NULL, 10) : 4 * ncpu();
		done = strcmp(o->name, "threads") == 0 ? run_threads(secs, nt) : run_wake(secs, strcmp(o->name, "wakeproc") == 0);
		e = now_ns();
		if (done < 0) {
			dprintf(1, "@@PERF e sc %s failed errno=%d\n", o->name, errno);
			return 1;
		}
	} else {
		for (;;) {
			long r = o->fn(o->n);
			if (r < 0) {
				dprintf(1, "@@PERF e sc %s failed errno=%d (%s)\n", o->name, errno, strerror(errno));
				return 1;
			}
			done += r;
			e = now_ns();
			if ((double)(e - s) >= secs * 1e9)
				break;
		}
	}
	g_spin_stop = 1;
	for (int i = 0; i < load; i++)
		pthread_join(sp[i], NULL);
	double el = (double)(e - s);
	double per = strcmp(o->name, "cow") == 0 ? (double)g_cow_child_ns / (double)done : el / (double)done;
	char extra[200] = "", lat[160];
	lat_fmt(lat, sizeof lat);
#ifdef __APPLE__
	if (ticks && cpu_ticks(t1) == 0) {
		/* CLK_TCK is 100 on macOS */
		snprintf(extra, sizeof extra, " cpu_user=%.2f cpu_sys=%.2f cpu_idle=%.2f ncpu=%d", (double)(t1[0] - t0[0] + t1[3] - t0[3]) / 100.0,
		    (double)(t1[1] - t0[1]) / 100.0, (double)(t1[2] - t0[2]) / 100.0, ncpu());
	}
#endif
	char pr[64] = "";
	if (strcmp(prio, "def") != 0)
		snprintf(pr, sizeof pr, " prio=%s prio_rc=%d", prio, prio_rc);
	dprintf(1, "@@PERF sc %s ns_per=%.1f n=%ld secs=%.2f unit=%s load=%d%s%s%s\n", o->name, per, done, el / 1e9, o->unit, load,
	    lat, extra, pr);
	return 0;
}
