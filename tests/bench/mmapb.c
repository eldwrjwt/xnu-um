/*
 * mmapb: offscreen-surface churn (perf agent; GPU found CoreAnimation's software renderer doing mmap(N MB) + memset +
 * munmap per render). One source for the macOS 26 guest (build.sh, stub libSystem) and the Linux host (native
 * reference). For each N in MB (default 0.25 1 4 8), ITER timed iterations (median, min, max, us):
 *   mmap        mmap(N) alone (the mapping is then unmapped, untimed)
 *   touch       mmap(N) + memset of every byte (munmap untimed)
 *   cycle       mmap(N) + memset + munmap
 *   munmap_t    munmap of a fully touched N mapping
 *   munmap_u    munmap of an untouched N mapping
 * Derived: fault_ns_per_page = (touch - mmap) / pages (4 KiB), munmap_us_per_mb = munmap_t / N.
 * Run single-threaded (st), then again with T [4] idle sibling threads (mt: blocked in read() on a pipe).
 *   mmapb [ITER [T [N_MB...]]]
 * Output: "@@PERF b mm_<N>_<op>_<st|mt> MEDIAN us n=ITER min= max=" and "@@PERF mm N=.. mode=.. fault_ns_per_page=..
 * munmap_us_per_mb=..".
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef __APPLE__
#include "darwin.h"
double strtod(const char *, char **);
#else
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#define MAP_ANON MAP_ANONYMOUS
#endif

static uint64_t now_ns(void)
{
#ifdef __APPLE__
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom;
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}

#define MAXI 200
static double v[5][MAXI];
static int g_pipe[2];

static void sortd(double *a, int n)
{
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && a[j] < a[j - 1]; j--) {
			double t = a[j];
			a[j] = a[j - 1];
			a[j - 1] = t;
		}
}

static void *idle_thread(void *a)
{
	char c;
	(void)a;
	(void)read(g_pipe[0], &c, 1);
	return NULL;
}

static void *map(size_t len)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) {
		dprintf(1, "@@PERF e mm mmap %lu failed\n", (unsigned long)len);
		_exit(1);
	}
	return p;
}

static void run(double mb, int iter, const char *mode)
{
	size_t len = (size_t)(mb * 1048576.0);
	static const char *names[5] = { "mmap", "touch", "cycle", "munmap_t", "munmap_u" };
	for (int i = -2; i < iter; i++) {
		uint64_t t0 = now_ns();
		char *p = map(len);
		uint64_t t1 = now_ns();
		munmap(p, len);
		uint64_t a0 = now_ns();
		p = map(len);
		memset(p, i & 0xff, len);
		uint64_t a1 = now_ns();
		uint64_t m0 = now_ns();
		munmap(p, len);
		uint64_t m1 = now_ns();
		uint64_t c0 = now_ns();
		p = map(len);
		memset(p, 1, len);
		munmap(p, len);
		uint64_t c1 = now_ns();
		p = map(len);
		uint64_t u0 = now_ns();
		munmap(p, len);
		uint64_t u1 = now_ns();
		if (i < 0)
			continue;
		v[0][i] = (double)(t1 - t0) / 1e3;
		v[1][i] = (double)(a1 - a0) / 1e3;
		v[2][i] = (double)(c1 - c0) / 1e3;
		v[3][i] = (double)(m1 - m0) / 1e3;
		v[4][i] = (double)(u1 - u0) / 1e3;
	}
	double med[5];
	for (int k = 0; k < 5; k++) {
		sortd(v[k], iter);
		med[k] = v[k][iter / 2];
		dprintf(1, "@@PERF b mm_%g_%s_%s %.1f us n=%d min=%.1f max=%.1f\n", mb, names[k], mode, med[k], iter, v[k][0],
		    v[k][iter - 1]);
	}
	double pages = (double)len / 4096.0;
	dprintf(1, "@@PERF mm N=%gMB mode=%s pages=%.0f mmap_us=%.1f touch_us=%.1f cycle_us=%.1f munmap_t_us=%.1f "
	    "munmap_u_us=%.1f fault_ns_per_page=%.0f munmap_us_per_mb=%.1f\n", mb, mode, pages, med[0], med[1], med[2],
	    med[3], med[4], (med[1] - med[0]) * 1e3 / pages, med[3] / mb);
}

int main(int argc, char **argv)
{
	int iter = argc > 1 ? (int)strtol(argv[1], NULL, 10) : 21;
	int nt = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 4;
	double sizes[16] = { 0.25, 1, 4, 8 };
	int ns = 4;
	if (iter < 1 || iter > MAXI)
		iter = 21;
	if (nt < 0 || nt > 64)
		nt = 4;
	if (argc > 3) {
		ns = 0;
		for (int i = 3; i < argc && ns < 16; i++)
			sizes[ns++] = strtod(argv[i], NULL);
	}
	for (int s = 0; s < ns; s++)
		run(sizes[s], iter, "st");
	if (nt == 0 || pipe(g_pipe) != 0)
		return 0;
	pthread_t th[64];
	for (int i = 0; i < nt; i++)
		if (pthread_create(&th[i], NULL, idle_thread, NULL) != 0) {
			dprintf(1, "@@PERF e mm pthread_create\n");
			return 1;
		}
	usleep(100000);
	for (int s = 0; s < ns; s++)
		run(sizes[s], iter, "mt");
	char c[64] = { 0 };
	(void)write(g_pipe[1], c, (size_t)nt);
	for (int i = 0; i < nt; i++)
		pthread_join(th[i], NULL);
	return 0;
}
