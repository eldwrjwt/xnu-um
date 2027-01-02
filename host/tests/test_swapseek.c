/*
 * Swapped-out pages of a memory file, as the native window and um_shm have them: does mincore say "absent" for a page
 * that holds data, and does SEEK_DATA still find it? Every other page of a memfd is written, more in all than the
 * memory limit of the test's cgroup, so that Linux swaps by itself: the first half through this process's
 * shared mapping, the second through a child's, as hosted processes do. Then nothing is touched: both are asked about
 * each page, mincore (through this process's mapping) once more, and only then is the contents read. Reports counts; the
 * numbers are not judged yet.
 *   test-swapseek MIB     MIB to write; needs swap and a cgroup limit below MIB. Exit 77: nothing was swapped, no answer
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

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

static void fill(uint64_t *p, uint64_t from, uint64_t to, uint64_t words)
{
	for (uint64_t i = from; i < to; i += 2)         /* the odd pages stay holes */
		for (uint64_t k = 0; k < words; k++)
			p[i * words + k] = pat(i * words + k);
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
	printf("test-swapseek: Linux %s %s, %lu MiB to write, cgroup limit %ld MiB (-1: none)\n", u.release, u.machine,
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
	const int fd = memfd_create("test-swapseek", 0);
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) {
		printf("test-swapseek: memfd: %s\n", strerror(errno));
		return 2;
	}
	uint64_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
	if (p == MAP_FAILED) {
		printf("test-swapseek: mmap: %s\n", strerror(errno));
		return 2;
	}
	const uint64_t half = n / 4 * 2;
	int cs = -1;
	fill(p, 0, half, words);
	const pid_t child = fork();
	if (child == 0) {
		fill(p, half, n, words);
		_exit(0);
	}
	if (child < 0 || waitpid(child, &cs, 0) != child || cs != 0) {
		printf("test-swapseek: the child that writes the second half: status 0x%x\n", (unsigned)cs);
		return 2;
	}

	const long swapped = cg_mib("memory.swap.current");
	(void)fstat(fd, &st);
	if (mincore(p, bytes, v) != 0) {
		printf("test-swapseek: mincore: %s\n", strerror(errno));
		return 2;
	}
	unsigned long absent = 0, absent_child = 0, absent_data = 0, absent_lost = 0, present_lost = 0, hole_data = 0, hole_core = 0, moved = 0, wrong = 0;
	for (uint64_t i = 0; i < n; i++) {
		const int in = v[i] & 1, data = lseek(fd, (off_t)(i * pg), SEEK_DATA) == (off_t)(i * pg);
		if (i & 1) {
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
	if (mincore(p, bytes, w) == 0)          /* neither question may have brought pages in or out */
		for (uint64_t i = 0; i < n; i++)
			moved += (v[i] & 1) != (w[i] & 1);
	for (uint64_t i = 0; i < n; i += 2) {
		unsigned bad = 0;
		for (uint64_t k = 0; k < words; k++)
			bad |= p[i * words + k] != pat(i * words + k);
		wrong += bad;
	}
	printf("test-swapseek: %lu pages written, file holds %llu, %ld MiB of the cgroup in swap\n", (unsigned long)(n / 2),
	    (unsigned long long)st.st_blocks * 512 / pg, swapped);
	printf("test-swapseek: written pages that mincore calls absent: %lu (%lu written by the child); of these SEEK_DATA finds %lu, misses %lu\n",
	    absent, absent_child, absent_data, absent_lost);
	printf("test-swapseek: present pages that SEEK_DATA misses: %lu; holes called data: %lu, called present: %lu\n",
	    present_lost, hole_data, hole_core);
	printf("test-swapseek: pages whose mincore answer changed meanwhile: %lu; pages with wrong contents, read last: %lu\n",
	    moved, wrong);
	if (absent == 0 && swapped <= 0) {
		printf("test-swapseek: nothing was swapped out: no answer\n");
		return 77;
	}
	return 0;
}
