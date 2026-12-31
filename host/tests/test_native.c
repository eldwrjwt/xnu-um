/*
 * xnu-um host: unit test of the P-G1 native window (runtime/mem.c: um_nat_window, um_nat_alloc/free/discard/mincore).
 * Runs the real mem.c with a 64 MiB guest RAM memfd and a 32 MiB native window in this process; a forked child maps
 * the native memfd as a stub would and touches pages, so residency seen by nat_mincore covers other processes.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);
void um_mem_fill_ops(struct um_hostops *ops);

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

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#if defined(__aarch64__)
#define PG 16384ull   /* the kernel page (mem.c NAT_KPAGE): nat_alloc sizes are kernel pages */
#else
#define PG 4096ull
#endif
#define M (1ull << 20)

int main(void)
{
	setenv("XNU_UM_DAX", "0", 1);
	setenv("XNU_UM_SLIDE", "0", 1);
	setenv("XNU_UM_GPU_MB", "0", 1);
	setenv("XNU_UM_NAT_MB", "32", 1);
	const uint64_t base = 0x800000000ull, ram = 64 * M;
	CHECK(um_nat_resident() == 0, "nat_resident is 0 before there is a window");
	CHECK(um_physmem_init(base, ram, 0) == 0, "um_physmem_init");
	uint64_t npa = 0, nsz = 0;
	int nfd = -1;
	CHECK(um_nat_window(&npa, &nsz, &nfd) == 1 && npa >= base + ram && nsz == 32 * M && nfd >= 0,
	      "native window %#llx+%#llx fd %d", (unsigned long long)npa, (unsigned long long)nsz, nfd);
	uint8_t *va = um_phys_to_host(npa);   /* linear physmap */
	struct um_hostops ops;
	memset(&ops, 0, sizeof(ops));
	um_mem_fill_ops(&ops);
#ifdef UM_HOSTOPS_NATIVE
	CHECK(ops.nat_alloc == um_nat_alloc && ops.nat_free == um_nat_free && ops.nat_mincore == um_nat_mincore,
	      "nat_* ops filled with a window");
#endif
#ifdef UM_HOSTOPS_NAT_RESIDENT
	CHECK(ops.nat_resident == um_nat_resident, "nat_resident op filled with a window");
#endif
	const int64_t hps = sysconf(_SC_PAGESIZE);   /* st_blocks counts host pages */

	/* argument checks */
	uint64_t a = 0, b = 0, c = 0;
	CHECK(um_nat_alloc(0, &a) == -UM_DARWIN_EINVAL, "alloc 0 refused");
	CHECK(um_nat_alloc(PG + 1, &a) == -UM_DARWIN_EINVAL, "unaligned size refused");
	CHECK(um_nat_alloc(64 * M, &a) == -UM_DARWIN_ENOMEM, "larger than the window: ENOMEM");

	CHECK(um_nat_alloc(3 * PG, &a) == 0 && a == npa, "first alloc at the window start (%#llx)", (unsigned long long)a);
	CHECK(um_nat_alloc(5 * PG, &b) == 0 && b == a + 3 * PG, "second alloc follows (%#llx)", (unsigned long long)b);
	CHECK(um_nat_alloc(2 * PG, &c) == 0 && c == b + 5 * PG, "third alloc follows");
	int z = 1;
	for (uint64_t i = 0; i < 3 * PG; i++)
		z &= va[a - npa + i] == 0;
	CHECK(z, "new range reads zero");

	/* a "stub" (child process) maps the memfd and writes b's pages; nat_mincore sees them resident */
	const int64_t r0 = um_nat_resident();
	CHECK(r0 >= 0 && r0 % hps == 0, "nat_resident before the child: %lld bytes", (long long)r0);
	pid_t pid = fork();
	if (pid == 0) {
		uint8_t *m = mmap(NULL, 5 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, (off_t)(b - npa));
		if (m == MAP_FAILED)
			_exit(2);
		m[0] = 0x11;
		m[2 * PG + 7] = 0x22;
		_exit(0);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child mapped and wrote the native pages");
	CHECK(va[b - npa] == 0x11 && va[b - npa + 2 * PG + 7] == 0x22, "the kernel's physmap view sees the child's stores");
	uint8_t vec[8];
	memset(vec, 0xff, sizeof(vec));
	CHECK(um_nat_mincore(b, 5 * PG, vec) == 0 && vec[0] == 1 && vec[1] == 0 && vec[2] == 1 && vec[3] == 0 &&
	      vec[4] == 0, "nat_mincore: pages 0 and 2 resident only (%u %u %u %u %u)", vec[0], vec[1], vec[2], vec[3], vec[4]);
	CHECK(um_nat_mincore(b + 1, PG, vec) == -UM_DARWIN_EINVAL && um_nat_mincore(npa + nsz - PG, 2 * PG, vec) == -UM_DARWIN_EINVAL,
	      "nat_mincore refuses unaligned and out-of-window ranges");
	const int64_t r1 = um_nat_resident();
	CHECK(r1 == r0 + 2 * hps, "nat_resident counts the child's two first-touched host pages (%lld -> %lld)",
	      (long long)r0, (long long)r1);

	/* discard punches (reads zero, not resident); the range stays allocated */
	/* residency first: reading a punched shmem page back allocates it again */
	CHECK(um_nat_discard(b + 2 * PG, PG) == 0 && um_nat_mincore(b, 5 * PG, vec) == 0 && vec[2] == 0 && vec[0] == 1,
	      "discarded page no longer resident, page 0 still is");
	CHECK(um_nat_resident() == r1 - hps, "nat_resident drops the punched host page (%lld)", (long long)um_nat_resident());
	CHECK(va[b - npa + 2 * PG + 7] == 0 && va[b - npa] == 0x11, "discard of one page punches only that page");

	/* free: punched, double free refused, coalescing gives the whole window back */
	CHECK(um_nat_free(b, 5 * PG) == 0 && va[b - npa] == 0, "free punches the range");
	CHECK(um_nat_free(b, 5 * PG) == -UM_DARWIN_EINVAL, "double free refused");
	CHECK(um_nat_free(b + PG, PG) == -UM_DARWIN_EINVAL, "free inside a free extent refused");
	uint64_t d = 0;
	CHECK(um_nat_alloc(4 * PG, &d) == 0 && d == b, "freed space reused first-fit (%#llx)", (unsigned long long)d);
	CHECK(um_nat_free(d, 4 * PG) == 0, "free it again");
	CHECK(um_nat_free(a, 3 * PG) == 0 && um_nat_free(c, 2 * PG) == 0, "free the neighbours");
	uint64_t all = 0;
	CHECK(um_nat_alloc(nsz, &all) == 0 && all == npa, "after coalescing the whole window is one extent");
	CHECK(um_nat_free(npa + PG, PG) == 0 && um_nat_free(npa + 3 * PG, PG) == 0 && um_nat_free(npa + 2 * PG, PG) == 0,
	      "sub-range frees of one allocation, out of order");
	uint64_t e = 0;
	CHECK(um_nat_alloc(3 * PG, &e) == 0 && e == npa + PG, "the three joined into one 3-page hole");

	uint64_t allocs, frees, live, discards, bytes;
	um_nat_stats(&allocs, &frees, &live, &discards, &bytes);
	CHECK(allocs == 6 && discards == 1, "stats: %llu allocs, %llu frees, %llu live, %llu discards, %llu bytes on host",
	      (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)live,
	      (unsigned long long)discards, (unsigned long long)bytes);
	printf("test-native: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
