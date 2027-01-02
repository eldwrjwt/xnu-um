/*
 * xnu-um host: unit test of the per-memfd memory logger (mem/memlog.c). Runs the real mem.c with a
 * 128 MiB RAM memfd, a 64 MiB slide window (same memfd, past the RAM) and a 64 MiB GPU window, touches known amounts
 * of each plus one extra memfd of our own, and checks the logged ram / slide / gpu / own columns.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);

/* a second thread of this process, listed beside it as cgroup.threads lists it */
static int g_tpipe[2];
static volatile long g_tid;
static void *idle_thread(void *arg)
{
	char c;
	(void)arg;
	g_tid = syscall(SYS_gettid);
	return read(g_tpipe[0], &c, 1) < 0 ? NULL : NULL;
}

/* runtime.c / crash.c stand-ins (this test links memlog.c, mem.c, dax.c, errno.c and helper.c) */
int um_verbose;
static char g_line[1024];
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_line, sizeof(g_line), fmt, ap);
	va_end(ap);
	fprintf(stderr, "xnu-um: %s\n", g_line);
}
void um_add_fault_hook(um_fault_hook_t hook)
{
	(void)hook;
}
uint64_t um_now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static double col(const char *key)
{
	char k[40];
	snprintf(k, sizeof(k), " %s ", key);
	const char *p = strstr(g_line, k);
	return p ? strtod(p + strlen(k), NULL) : -1;
}

static int near(double v, double want) { return v >= want - 0.6 && v <= want + 0.6; }

int main(void)
{
	setenv("XNU_UM_DAX", "0", 1);
	setenv("XNU_UM_WINDOW_CLAMP", "0", 1); /* the windows are sparse and this test uses little: also in a small container */
	setenv("XNU_UM_SLIDE_MB", "64", 1);
	setenv("XNU_UM_GPU_MB", "64", 1);
	setenv("XNU_UM_GPU_HOST_MB", "4", 1);
	const uint64_t base = 0x800000000ull, ram = 128ull << 20, M = 1ull << 20;
	CHECK(um_physmem_init(base, ram, 16 * M) == 0, "um_physmem_init");
	uint64_t spa = 0, ssz = 0, soff = 0, gpa = 0, gsz = 0;
	int gfd = -1;
	CHECK(um_slide_window(&spa, &ssz, &soff) && ssz == 64 * M, "slide window 64 MiB");
	CHECK(um_gpu_window(&gpa, &gsz, &gfd) && gsz >= 64 * M, "gpu window");
	um_memlog_sample("t0");
	CHECK(strstr(g_line, "memlog ") && strstr(g_line, " t0:"), "line format: %s", g_line);
	CHECK(near(col("ram"), 0) && near(col("slide"), 0) && near(col("gpu"), 0), "empty at start: %s", g_line);

	memset(um_phys_to_host(base + 8 * M), 1, 10 * M);
	memset((uint8_t *)um_physmem_map() + (spa - base), 2, 6 * M);
	memset((uint8_t *)um_physmem_map() + (gpa - base), 3, 3 * M);
	int xf = memfd_create("test-memlog-extra", MFD_CLOEXEC);
	CHECK(xf >= 0 && !ftruncate(xf, 2 * M), "extra memfd");
	uint8_t *x = mmap(NULL, 2 * M, PROT_READ | PROT_WRITE, MAP_SHARED, xf, 0);
	CHECK(x != MAP_FAILED, "map extra");
	if (x != MAP_FAILED)
		memset(x, 4, 2 * M);
	um_memlog_sample("t1");
	CHECK(near(col("ram"), 10) && near(col("slide"), 6) && near(col("gpu"), 3), "ram 10 slide 6 gpu 3: %s", g_line);
	CHECK(col("own") >= 2 - 0.1 && col("own") < 3, "own >= 2 MiB: %s", g_line);
	CHECK(strstr(g_line, "| cg shmem ") && strstr(g_line, "| rest "), "cgroup and rest columns present");

	/* own use for memroom.c: our memfds (ram 10 + slide 6 + gpu 3 + extra 2 MiB) and private memory; a full sum at most
	   every 100 ms, in between the last one and what MemAvailable lost since, never less */
	{
		const int64_t G1 = 1ll << 30;
		um_mem_room_own_procs("/nonexistent/cgroup.threads");
		CHECK(um_mem_room_own(G1) == -1, "a list that cannot be read: own use unknown");
		/* only this process counts, not the others of the cgroup it runs in; its second thread does not count again */
		pthread_t th;
		CHECK(pipe(g_tpipe) == 0 && pthread_create(&th, NULL, idle_thread, NULL) == 0, "second thread");
		while (!g_tid)
			usleep(1000);
		const int pf = memfd_create("test-memlog-procs", MFD_CLOEXEC);
		char pl[64];
		const int pn = snprintf(pl, sizeof(pl), "%ld\n%d\n", g_tid, (int)getpid());
		CHECK(pf >= 0 && write(pf, pl, (size_t)pn) == pn, "list of our threads");
		snprintf(pl, sizeof(pl), "/proc/self/fd/%d", pf);
		um_mem_room_own_procs(pl);
		const int64_t o1 = um_mem_room_own(G1);
		CHECK(o1 >= (int64_t)(21 * M), "own use counts our memfds: %lld MiB", (long long)(o1 >> 20));
		const int64_t o2 = um_mem_room_own(G1 - 100 * (int64_t)M), o3 = um_mem_room_own(G1 + 500 * (int64_t)M);
		CHECK(o2 == o1 + 100 * (int64_t)M, "between sums: what MemAvailable lost counts (%lld, %lld MiB)",
		      (long long)(o1 >> 20), (long long)(o2 >> 20));
		CHECK(o3 == o1, "between sums: what MemAvailable gained does not (%lld MiB)", (long long)(o3 >> 20));
		uint8_t *a = mmap(NULL, 64 * M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(a != MAP_FAILED, "private memory");
		if (a != MAP_FAILED)
			memset(a, 5, 64 * M);
		usleep(110000);
		const int64_t o4 = um_mem_room_own(G1);
		CHECK(o4 - o1 >= (int64_t)(60 * M) && o4 - o1 < (int64_t)(80 * M),
		      "the next sum counts 64 MiB of private memory once (%lld MiB more)", (long long)((o4 - o1) >> 20));
		if (x != MAP_FAILED)
			memset(x, 6, 2 * M);    /* a memfd mapped here: counted once, by its blocks, not as private memory */
		usleep(110000);
		const int64_t o5 = um_mem_room_own(G1);
		CHECK(o5 - o4 < (int64_t)(1 * M), "a mapped memfd is not counted again (%lld KiB more)",
		      (long long)((o5 - o4) >> 10));
		/* a big memfd (the native window here; the heap file in fast mode) counts at the next full sum, though the
		   memory log has not walked since, and once only after it has */
		int nfd = -1;
		uint64_t npa = 0, nsz = 0;
		if (um_nat_window(&npa, &nsz, &nfd) && nsz >= 8 * M) {
			static char buf[1 << 20];
			memset(buf, 7, sizeof(buf));
			for (int i = 0; i < 8; i++)
				CHECK(pwrite(nfd, buf, sizeof(buf), (off_t)i << 20) == (ssize_t)sizeof(buf), "native window write");
			usleep(110000);
			const int64_t o6 = um_mem_room_own(G1);
			CHECK(o6 - o5 >= (int64_t)(8 * M), "8 MiB more in the native window count at once (%lld KiB more)",
			      (long long)((o6 - o5) >> 10));
			um_memlog_sample("t-own");
			usleep(110000);
			const int64_t o7 = um_mem_room_own(G1);
			CHECK(o7 - o6 < (int64_t)(1 * M) && o6 - o7 < (int64_t)(1 * M),
			      "after the memory log's walk, not twice (%lld KiB apart)", (long long)((o7 - o6) >> 10));
		} else
			CHECK(0, "no native window in this test");
		if (a != MAP_FAILED)
			munmap(a, 64 * M);
		CHECK(write(g_tpipe[1], "x", 1) == 1 && pthread_join(th, NULL) == 0, "second thread ends");
	}

	/* discard of slide pages shows up as a smaller slide column, RAM unchanged */
	CHECK(um_slide_discard(spa, 4 * M) == 0, "slide discard");
	um_memlog_sample("t2");
	CHECK(near(col("slide"), 2) && near(col("ram"), 10), "after discard: slide 2 ram 10: %s", g_line);

	/* window clamp (pure): RAM + slide + GPU must fit memory.max - 512 MiB */
	{
		const uint64_t G = 1ull << 30;
		uint64_t s = 512 * M, k = 1024 * M, h = 32 * M;
		CHECK(um_windows_clamp(1 * G, 6 * G, &s, &k, &h) == 0 && s == 512 * M && k == 1024 * M && h == 32 * M,
		      "fits: unchanged");
		s = 512 * M, k = 1024 * M, h = 32 * M;
		CHECK(um_windows_clamp(1 * G, 2560 * M, &s, &k, &h) == 1, "2560 MiB cap, 1 GiB RAM: clamped");
		CHECK(1 * G + s + k + h <= 2560 * M - 512 * M && h == 32 * M && !(s & (2 * M - 1)) && !(k & (2 * M - 1)) &&
		      s >= 64 * M && k >= 64 * M && s < 512 * M && k < 1024 * M,
		      "clamped in budget, proportional (slide %llu gpu %llu MiB)", (unsigned long long)(s >> 20),
		      (unsigned long long)(k >> 20));
		s = 512 * M, k = 1024 * M, h = 32 * M;
		CHECK(um_windows_clamp(1 * G, 1536 * M + 100 * M, &s, &k, &h) == 1 && s == 0 && k == 0 && h == 0,
		      "almost no budget: both windows off (slide %llu gpu %llu)", (unsigned long long)(s >> 20),
		      (unsigned long long)(k >> 20));
		/* native window: zero-sum against RAM, only a cap above RAM is charged */
		const uint64_t R2 = 2 * G, used = R2 + 512 * M + 512 * M + 32 * M + 512 * M;   /* RAM, slide, gpu, reserve */
		CHECK(um_native_clamp(R2, 3 * G, used, R2, R2 / 4) == R2,
		      "memory.max 3072, RAM 2048: native keeps its 2 GiB VA (not clamped to 0)");
		CHECK(um_native_clamp(R2, 0, used, R2, R2 / 4) == R2, "no memory.max: unchanged");
		CHECK(um_native_clamp(R2, 3 * G, used, 0, R2 / 4) == 0, "no native window requested: stays off");
		CHECK(um_native_clamp(R2, 8 * G, used, R2, 3 * G) == R2, "cap 1 GiB over RAM, fits: unchanged");
		CHECK(um_native_clamp(R2, 3 * G, used, R2, 3 * G) == 0, "cap 1 GiB over RAM, no room: off");
	}

	printf("test-memlog: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
