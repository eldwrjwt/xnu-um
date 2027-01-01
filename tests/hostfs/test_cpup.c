/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_cpup MERGED UPPER MIB: hostfs calls that copy a lower-layer file up, while another thread sends this thread a
 * signal (SA_RESTART) every 100 us, as the kicks of a virtual CPU do (host/core/um_sighold.h). MERGED is an overlay
 * mount (userxattr) whose lower layer holds c0 .. c5, MIB MiB each, without holes; UPPER is its upper dir (cpup.sh
 * makes both). Where the upper layer cannot clone (ext4, xfs without reflink) Linux restarts such a copy from the
 * start on every signal; where it clones (xfs with reflink, btrfs) every case passes at once, with or without the fix.
 *  0. plain setxattr of c0, no hold: INFO only (the time, or "never" when the storm had to stop for it)
 *  1. c1 owner (setattr uid: the meta xattr)     2. c2 mtime (utimensat)       3. c3 write (the O_RDWR open)
 *  4. c4 Darwin xattr (hostfs_setxattr)          5. c5 rename to c5r
 * Each case must end while the storm is still on (at most LIMIT_S), the file must be in UPPER at full size, and the
 * thread's signal mask must be as before. The storm stops by itself LIMIT_S after a case began, so a broken build
 * fails instead of hanging.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "hostfs.h"

#define LIMIT_S 20.0
static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static _Atomic int g_stop, g_tid;
static _Atomic double g_t0;        /* the start of the running case */
static _Atomic unsigned long g_sigs;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void on(int s) { (void)s; g_sigs++; }
static void *storm(void *a)
{
	(void)a;
	const struct timespec p = { 0, 100000 };
	while (!g_stop) {
		if (now() - g_t0 < LIMIT_S)
			syscall(SYS_tgkill, getpid(), g_tid, SIGUSR1);
		nanosleep(&p, NULL);
	}
	return NULL;
}

static off_t up_size(const char *upper, const char *name)
{
	char p[4096];
	struct stat st;
	snprintf(p, sizeof(p), "%s/%s", upper, name);
	return stat(p, &st) ? -1 : st.st_size;
}

static double begin(void) { const double t = now(); g_t0 = t; return t; }
static int in_time(const char *what, double t, unsigned long s0)
{
	const double d = now() - t;
	printf("INFO %s: %.3f s, %lu signals during the call\n", what, d, g_sigs - s0);
	return d < LIMIT_S;
}

int main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	struct um_hfs_attr a, ga;
	um_hfd_t root, h;
	sigset_t m0, m1;
	pthread_t th;
	char p[4096];
	if (argc < 4) {
		fprintf(stderr, "usage: test_cpup MERGED UPPER MIB\n");
		return 64;
	}
	const off_t size = (off_t)atol(argv[3]) << 20;
	struct sigaction sa = { .sa_handler = on, .sa_flags = SA_RESTART };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
	g_tid = (int)syscall(SYS_gettid);
	g_t0 = now() - 2 * LIMIT_S;        /* no signals before the first case */
	sigemptyset(&m0);
	sigemptyset(&m1);
	pthread_sigmask(SIG_SETMASK, NULL, &m0);
	pthread_create(&th, NULL, storm, NULL);

	/* 0: the plain call, to show what the host does (not judged) */
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		snprintf(p, sizeof(p), "%s/c0", argv[1]);
		int r = setxattr(p, "user.test-cpup", "x", 1, 0);
		double d = now() - t;
		printf("INFO plain setxattr c0: rc %d, %.3f s, %lu signals%s\n", r, d, g_sigs - s0,
		       d >= LIMIT_S ? " (ended only when the storm stopped: this host restarts a copy-up on a signal)" : "");
	}

	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(7, argv[1], &o), 0);
	CHECKEQ(hostfs_root(7, &root), 0);

	/* 1: owner */
	CHECKEQ(hostfs_lookup(root, "c1", 0, &h, &ga), 0);
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		memset(&a, 0, sizeof(a));
		a.uid = 501;
		CHECKEQ(hostfs_setattr(h, &a, UM_HFS_SET_UID), 0);
		CHECK(in_time("c1 setattr uid", t, s0));
	}
	CHECKEQ(hostfs_getattr(h, &ga), 0);
	CHECKEQ(ga.uid, 501);
	CHECKEQ(hostfs_close(h), 0);
	CHECKEQ(up_size(argv[2], "c1"), size);

	/* 2: mtime */
	CHECKEQ(hostfs_lookup(root, "c2", 0, &h, &ga), 0);
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		memset(&a, 0, sizeof(a));
		a.mtime_ns = 1000000000LL * 1700000000LL;
		CHECKEQ(hostfs_setattr(h, &a, UM_HFS_SET_MTIME), 0);
		CHECK(in_time("c2 setattr mtime", t, s0));
	}
	CHECKEQ(hostfs_close(h), 0);
	CHECKEQ(up_size(argv[2], "c2"), size);

	/* 3: the first write opens the file for writing */
	CHECKEQ(hostfs_lookup(root, "c3", 0, &h, &ga), 0);
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		CHECKEQ(hostfs_write(h, 0, "W", 1), 1);
		CHECK(in_time("c3 write", t, s0));
	}
	CHECKEQ(hostfs_close(h), 0);
	CHECKEQ(up_size(argv[2], "c3"), size);

	/* 4: a Darwin xattr */
	CHECKEQ(hostfs_lookup(root, "c4", 0, &h, &ga), 0);
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		CHECKEQ(hostfs_setxattr(h, "com.test.cpup", "v", 1, 0), 0);
		CHECK(in_time("c4 setxattr", t, s0));
	}
	CHECKEQ(hostfs_close(h), 0);
	CHECKEQ(up_size(argv[2], "c4"), size);

	/* 5: rename */
	{
		unsigned long s0 = g_sigs;
		double t = begin();
		CHECKEQ(hostfs_rename(root, "c5", root, "c5r", 0), 0);
		CHECK(in_time("c5 rename", t, s0));
	}
	CHECKEQ(up_size(argv[2], "c5r"), size);

	g_stop = 1;
	pthread_join(th, NULL);
	pthread_sigmask(SIG_SETMASK, NULL, &m1);
	/* signal by signal: glibc fills only the first 8 bytes of a sigset_t, the rest is whatever the stack held */
	{
		int same = 1;
		for (int i = 1; i < 65; i++)
			same &= sigismember(&m0, i) == sigismember(&m1, i);
		CHECK(same);
	}
	CHECK(!sigismember(&m1, SIGUSR1));
	CHECKEQ(hostfs_close(root), 0);
	CHECKEQ(hostfs_export_remove(7), 0);
	printf("test_cpup: %s: %lu signals, %d checks, %d failed\n", argv[1], (unsigned long)g_sigs, checks, fails);
	return fails != 0;
}
