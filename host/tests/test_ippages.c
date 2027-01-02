/*
 * user/fast/ippages.h against memory whose state is known: written, only read, never touched, given back, and a private
 * mapping of a file with a few written pages. Both ways to look are tested; the scan only where Linux has it.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../user/fast/ippages.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define N 1500u                 /* more than one read of 128 entries, and not a multiple of it */
#define P 4096ull
typedef int64_t (*look_fn)(int, uint64_t, uint64_t, int, uint64_t, uint64_t *);
static int g_bad;

static void check(const char *what, int ok)
{
	if (!ok) {
		g_bad++;
		printf("test-ippages: %s: FAIL\n", what);
	}
}

/* want: 1 must count, 0 must not, 2 either */
static void look(const char *what, look_fn fn, int fd, const char *m, int own, const unsigned char *want)
{
	static uint64_t bits[N / 64 + 1];
	const uint64_t a = (uint64_t)(uintptr_t)m;
	int wrong = 0, n = 0;

	memset(bits, 0, sizeof(bits));
	const int64_t r = fn(fd, a, a + N * P, own, a, bits);
	for (unsigned i = 0; i < N; i++) {
		const int in = bits[i / 64] >> (i % 64) & 1;
		n += in;
		wrong += want[i] != 2 && in != want[i];
	}
	check(what, r == (int64_t)(n * P) && wrong == 0);
	check(what, fn(fd, a, a + N * P, own, 0, NULL) == r);
}

int main(void)
{
	static unsigned char own[N], any[N], fown[N];
	const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC), f = memfd_create("t", MFD_CLOEXEC);
	char *m = mmap(NULL, N * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (fd < 0 || f < 0 || m == MAP_FAILED || ftruncate(f, (off_t)(N * P)))
		return 1;
	char *q = mmap(NULL, N * P, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
	if (q == MAP_FAILED || madvise(m, N * P, MADV_NOHUGEPAGE))
		return 1;
	for (unsigned i = 0; i < N; i++) {
		if (i % 7 == 0 || i == N - 1)
			m[i * P] = 1, own[i] = any[i] = 1;
		else if (i % 7 == 3)
			(void)*(volatile char *)(m + i * P), own[i] = any[i] = 2;       /* the zero page */
		if (i % 5 == 0)
			q[i * P] = 1, fown[i] = 1;
		else
			(void)*(volatile char *)(q + i * P);
	}
	if (madvise(m + 700 * P, P, MADV_DONTNEED))             /* 700 is a multiple of 7 */
		return 1;
	own[700] = any[700] = 0;

	struct pm_scan_arg s = { .size = sizeof(s), .start = (uintptr_t)m, .end = (uintptr_t)m + P,
	                         .return_mask = PAGE_IS_PRESENT };
	const int scan = ioctl(fd, PAGEMAP_SCAN, &s) >= 0;
	static const look_fn fn[2] = { um_pages_read, um_pages_in };
	for (int i = 0; i < 2; i++) {
		look(i ? "own" : "own, by reading", fn[i], fd, m, 1, own);
		look(i ? "present" : "present, by reading", fn[i], fd, m, 0, any);
		look(i ? "own pages of a file mapping" : "own pages of a file mapping, by reading", fn[i], fd, q, 1, fown);
	}
	if (scan) {             /* the scan knows the zero page */
		for (unsigned i = 0; i < N; i++)
			own[i] = own[i] == 1;
		look("own, without the zero page", um_pages_in, fd, m, 1, own);
	}
	check("no such file", um_pages_read(-1, 0, P, 1, 0, NULL) < 0 && um_pages_in(-1, 0, P, 1, 0, NULL) < 0);
	printf("test-ippages: %s, Linux %s\n", g_bad ? "FAIL" : "PASS",
	       scan ? "has the scan" : "does not have the scan: its part is skipped");
	return g_bad != 0;
}
