/*
 * Swapped-out pages of a memory file, as the native window and um_shm have them: does mincore say "absent" for a page
 * that holds data, and does SEEK_DATA still find it? The file is the native window of the real mem.c, of 2 x MIB. Its
 * first quarter is written whole, the rest every other page, more in all than the memory limit of the test's cgroup, so
 * that Linux swaps by itself: the first half through this process's mapping (the one um_nat_mincore asks), the second
 * through a child's, as hosted processes do. Linux swaps out first what was used longest ago, so the child writes its
 * half right after the first quarter and before the rest of the first half: pages written through another mapping are
 * swapped out too, after the long extent of the first quarter. Then nothing is touched: mincore and SEEK_DATA are asked about each
 * page, then um_nat_mincore (timed: swapped-out pages inside a long extent of data must not cost a walk to its end),
 * mincore once more, and only then is the contents read. The counts of mincore and SEEK_DATA are reported;
 * um_nat_mincore must call every written page there, and the contents must be right.
 *   test-swapseek MIB     writes 1.25 x MIB; needs swap and a cgroup limit below that. Exit 77: nothing was
 *                         swapped, no answer; 1: um_nat_mincore called a written page absent or failed, or a page read
 *                         back wrong
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);

int um_verbose;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
void um_add_fault_hook(um_fault_hook_t hook)
{
	(void)hook;
}

#if defined(__aarch64__)
#define KPG 16384ull   /* the kernel page (mem.c NAT_KPAGE): um_nat_mincore answers per kernel page */
#else
#define KPG 4096ull
#endif

static uint64_t pat(uint64_t word) { return (word + 1) * 0x9e3779b97f4a7c15ull; }

/* a figure of the test's own cgroup (v2) in MiB, -1: not known or "max" */
static long cg_mib(const char *name)
{
	char line[4096], path[4300] = "";
	unsigned long long v = 0;
	FILE *f = fopen("/proc/self/cgroup", "r");
	while (f != NULL && fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, "0::", 3) == 0) {
			line[strcspn(line, "\n")] = '\0';
			snprintf(path, sizeof(path), "/sys/fs/cgroup%s/%s", line + 3, name);
		}
	if (f != NULL)
		fclose(f);
	if (path[0] == '\0' || (f = fopen(path, "r")) == NULL)
		return -1;
	const int n = fscanf(f, "%llu", &v);
	fclose(f);
	return n == 1 ? (long)(v >> 20) : -1;
}

static uint64_t g_full;   /* pages [0, g_full) are all written; after them only the even ones */

static int written(uint64_t i) { return i < g_full || !(i & 1); }

static void fill(uint64_t *p, uint64_t from, uint64_t to, uint64_t words)
{
	for (uint64_t i = from; i < to; i++)
		for (uint64_t k = 0; written(i) && k < words; k++)
			p[i * words + k] = pat(i * words + k);
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE), mib = argc > 1 ? strtoull(argv[1], NULL, 10) : 0;
	const uint64_t n = (mib << 20) / pg * 2, bytes = n * pg, words = pg / 8;
	unsigned char *v = calloc(2, n + 1), *w = v + n;
	struct utsname u;
	struct stat st;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (mib == 0 || v == NULL) {
		printf("usage: test-swapseek MIB\n");
		return 2;
	}
	uname(&u);
	printf("test-swapseek: Linux %s %s, MIB %lu, cgroup limit %ld MiB (-1: none)\n", u.release, u.machine,
	    (unsigned long)mib, cg_mib("memory.max"));
	char huge[200] = "not known\n";         /* a huge page is split before it is swapped out */
	FILE *f = fopen("/sys/kernel/mm/transparent_hugepage/shmem_enabled", "r");
	if (f != NULL) {
		if (fgets(huge, sizeof(huge), f) == NULL)
			huge[0] = '\0';
		fclose(f);
	}
	huge[strcspn(huge, "\n")] = '\0';
	printf("test-swapseek: page size %lu, shmem_enabled: %s\n", (unsigned long)pg, huge);
	char nat_mb[24];
	snprintf(nat_mb, sizeof(nat_mb), "%llu", (unsigned long long)((bytes + (4ull << 20) - 1) >> 20 & ~1ull));
	setenv("XNU_UM_DAX", "0", 1);
	setenv("XNU_UM_SLIDE", "0", 1);
	setenv("XNU_UM_GPU_MB", "0", 1);
	setenv("XNU_UM_WINDOW_CLAMP", "0", 1);  /* the window is sparse; only the written pages count */
	setenv("XNU_UM_NAT_MB", nat_mb, 1);
	uint64_t npa = 0, nsz = 0;
	int fd = -1;
	if (um_physmem_init(0x800000000ull, 64ull << 20, 0) != 0 || um_nat_window(&npa, &nsz, &fd) != 1 || nsz < bytes) {
		printf("test-swapseek: no native window of %s MiB\n", nat_mb);
		return 2;
	}
	uint64_t *p = um_phys_to_host(npa);    /* the window's mapping in this process */
	uint8_t *kv = calloc(1, bytes / KPG + 1);
	if (kv == NULL)
		return 2;
	const uint64_t half = n / 4 * 2;
	int cs = -1;
	g_full = n / 4;   /* one long extent of data: swapped-out pages inside it must not cost a walk to its end */
	fill(p, 0, g_full, words);
	const pid_t child = fork();
	if (child == 0) {
		fill(p, half, n, words);
		_exit(0);
	}
	if (child < 0 || waitpid(child, &cs, 0) != child || cs != 0) {
		printf("test-swapseek: the child that writes the second half: status 0x%x\n", (unsigned)cs);
		return 2;
	}
	fill(p, g_full, half, words);

	const long swapped = cg_mib("memory.swap.current");
	(void)fstat(fd, &st);
	if (mincore(p, bytes, v) != 0) {
		printf("test-swapseek: mincore: %s\n", strerror(errno));
		return 2;
	}
	unsigned long absent = 0, absent_child = 0, absent_data = 0, absent_lost = 0, present_lost = 0, hole_data = 0, hole_core = 0, moved = 0, wrong = 0;
	for (uint64_t i = 0; i < n; i++) {
		const int in = v[i] & 1, data = lseek(fd, (off_t)(i * pg), SEEK_DATA) == (off_t)(i * pg);
		if (!written(i)) {
			hole_data += data;
			hole_core += in;
			continue;
		}
		absent += !in;
		absent_child += !in && i >= half;
		absent_data += !in && data;
		absent_lost += !in && !data;
		present_lost += in && !data;
	}
	const uint64_t t0 = now_ns();
	const int64_t nrc = um_nat_mincore(npa, (bytes + KPG - 1) / KPG * KPG, kv);
	const uint64_t nat_ns = now_ns() - t0;
	unsigned long nat_lost = 0, nat_holes = 0;
	for (uint64_t i = 0; nrc == 0 && i < n; i++) {
		const int there = kv[i * pg / KPG] & 1;
		if (!written(i))
			nat_holes += there;
		else
			nat_lost += !there;
	}
	if (mincore(p, bytes, w) == 0)          /* no question may have brought pages in or out */
		for (uint64_t i = 0; i < n; i++)
			moved += (v[i] & 1) != (w[i] & 1);
	uint64_t nw = 0;
	for (uint64_t i = 0; i < n; i++) {
		if (!written(i))
			continue;
		nw++;
		unsigned bad = 0;
		for (uint64_t k = 0; k < words; k++)
			bad |= p[i * words + k] != pat(i * words + k);
		wrong += bad;
	}
	printf("test-swapseek: %lu pages written, file holds %llu, %ld MiB of the cgroup in swap\n", (unsigned long)nw,
	    (unsigned long long)st.st_blocks * 512 / pg, swapped);
	printf("test-swapseek: written pages that mincore calls absent: %lu (%lu written by the child); of these SEEK_DATA finds %lu, misses %lu\n",
	    absent, absent_child, absent_data, absent_lost);
	printf("test-swapseek: present pages that SEEK_DATA misses: %lu; holes called data: %lu, called present: %lu\n",
	    present_lost, hole_data, hole_core);
	printf("test-swapseek: pages whose mincore answer changed meanwhile: %lu; pages with wrong contents, read last: %lu\n",
	    moved, wrong);
	printf("test-swapseek: um_nat_mincore: %lld in %llu us; written pages it calls absent: %lu; holes it calls "
	    "there: %lu\n", (long long)nrc, (unsigned long long)(nat_ns / 1000), nat_lost, nat_holes);
	if (absent == 0 && swapped <= 0) {
		printf("test-swapseek: nothing was swapped out: no answer\n");
		return 77;
	}
	const int ok = nrc == 0 && nat_lost == 0 && wrong == 0;
	printf("test-swapseek: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
