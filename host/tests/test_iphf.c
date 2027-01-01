/*
 * test_iphf.c - the heap file's ranges mapped again (user/fast/iphf.h). Two ranges of one file; range 0 is mapped and
 * in use: threads read a file into a buffer there, a Linux call that writes it. Range 1 is taken away and mapped again,
 * many times, with only what the process lacks: no read may fail. The old way (every range mapped anew, rights after)
 * must fail such a read with EFAULT, or the test cannot show the difference.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "iphf.h"

#define P    4096ull
#define RN   256ull                             /* pages of each range */
#define N    10000u                             /* rounds that must all pass */
#define OLDN 200000u                            /* rounds the old way may take to fail */
#define R0   0x200000000000ull
#define R1   0x210000000000ull
#define READERS 3
static int hf, src;
static const struct um_hf_rng r[2] = { { R0, RN * P, 0 }, { R1, RN * P, RN * P } };
static atomic_uint stop, efault, other, reads;

static void *reader(void *arg)
{
	char *const buf = (char *)(R0 + (uint64_t)(uintptr_t)arg * 7 * P);
	while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
		const ssize_t n = pread(src, buf, P, 0);
		if (n < 0 && errno == EFAULT)
			atomic_fetch_add(&efault, 1);
		else if (n != (ssize_t)P)
			atomic_fetch_add(&other, 1);
		atomic_fetch_add_explicit(&reads, 1, memory_order_relaxed);
	}
	return NULL;
}
static int rights(unsigned out)
{
	for (unsigned i = 0; i < 2; i++)
		if ((out >> i & 1) && mprotect((void *)r[i].va, r[i].size, PROT_READ | PROT_WRITE))
			return errno;
	return 0;
}
/* rounds of: range 1 away, then mapped again. old: all ranges. The rounds done; *bad: wrong masks, contents, errors */
static unsigned rounds(int old, unsigned max, unsigned *bad)
{
	pthread_t t[READERS];
	atomic_store(&stop, 0);
	atomic_store(&efault, 0);
	atomic_store(&other, 0);
	atomic_store(&reads, 0);
	for (uintptr_t i = 0; i < READERS; i++)
		if (pthread_create(&t[i], NULL, reader, (void *)i))
			return *bad = 1, 0;
	while (atomic_load(&reads) < 1000)              /* the readers run */
		;
	unsigned i;
	for (i = 0; i < max && !(old && atomic_load(&efault)); i++) {
		if (munmap((void *)R1, RN * P)) {
			++*bad;
			break;
		}
		const unsigned out = old ? 3 : um_hf_lacks(r, 3);
		if (out != (old ? 3u : 2u) || um_hf_mmap(r, out, hf) || rights(out)) {
			++*bad;
			break;
		}
		if (*(volatile uint64_t *)(R1 + i % RN * P) != RN + i % RN)
			++*bad;
	}
	atomic_store(&stop, 1);
	for (int j = 0; j < READERS; j++)
		pthread_join(t[j], NULL);
	return i;
}
int main(void)
{
	char page[P];
	hf = memfd_create("hf", MFD_CLOEXEC);
	src = memfd_create("src", MFD_CLOEXEC);
	if (hf < 0 || src < 0 || ftruncate(hf, (off_t)(2 * RN * P)))
		return 2;
	memset(page, 0x5a, sizeof(page));
	if (pwrite(src, page, P, 0) != (ssize_t)P)
		return 2;
	for (uint64_t i = 0; i < 2 * RN; i++)
		if (pwrite(hf, &i, 8, (off_t)(i * P)) != 8)
			return 2;
	if (um_hf_lacks(r, 3) != 3 || um_hf_mmap(r, um_hf_lacks(r, 3), hf) || rights(3) || um_hf_lacks(r, 3) != 0)
		return printf("test_iphf: the first mapping is wrong\n"), 1;
	unsigned bad = 0, oldbad = 0;
	const unsigned n = rounds(0, N, &bad), nf = atomic_load(&efault), no = atomic_load(&other);
	const unsigned on = rounds(1, OLDN, &oldbad), of = atomic_load(&efault);
	um_hf_munmap(r, 3);
	const int gone = um_hf_lacks(r, 3) == 3;
	printf("test_iphf: %u rounds, %u reads failed (%u EFAULT), %u wrong; the old way: EFAULT after %u rounds (%u), "
	       "%u wrong\n", n, nf + no, nf, bad, on, of, oldbad);
	return n != N || nf || no || bad || !of || oldbad || !gone;
}
