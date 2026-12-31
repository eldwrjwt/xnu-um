/*
 * Host kernel memory per stub: creates N address spaces with T uthreads each (every uthread runs once to its ud2,
 * so its stub thread exists) and R separate one-page RAM mappings per AS (separate VMAs), then prints the growth of
 * this process's memory cgroup (memory.stat: slab_unreclaimable, slab_reclaimable, kernel_stack, pagetables,
 * percpu, vmalloc, kernel) per AS, plus the stub's thread and VMA counts. Run inside a container with its own
 * cgroup (docker), one size per process:
 *   kobj_bench N T R          e.g. 100 1 0, 100 4 0, 100 1 200
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (256ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define RAM_VA    0x200000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static uint32_t cpu_self(void) { return 0; }

static const char *keys[] = { "slab_unreclaimable", "slab_reclaimable", "kernel_stack", "pagetables", "percpu",
			      "vmalloc", "kernel", "sock" };
#define NK (sizeof(keys) / sizeof(keys[0]))

static void sample(long long v[NK])
{
	char line[256], k[64];
	long long x;
	FILE *f = fopen("/sys/fs/cgroup/memory.stat", "r");
	memset(v, 0, NK * sizeof(v[0]));
	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "%63s %lld", k, &x) == 2)
			for (unsigned i = 0; i < NK; i++)
				if (!strcmp(k, keys[i]))
					v[i] = x;
	if (f)
		fclose(f);
}

static void counts(pid_t pid, long *thr, long *vmas)
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/status", pid);
	FILE *f = fopen(p, "r");
	*thr = *vmas = 0;
	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, "Threads:", 8))
			*thr = strtol(line + 8, NULL, 10);
	if (f)
		fclose(f);
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	f = fopen(p, "r");
	while (f && fgets(line, sizeof(line), f))
		++*vmas;
	if (f)
		fclose(f);
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 50, t = argc > 2 ? atoi(argv[2]) : 1, nr = argc > 3 ? atoi(argv[3]) : 0;
	if (n < 1 || t < 1 || nr < 0 || nr > 4000) {
		fprintf(stderr, "usage: kobj_bench N T R\n");
		return 2;
	}
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	static const uint8_t code[] = { 0x0f, 0x0b };     /* ud2 */
	memcpy(physmap, code, sizeof(code));

	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0) { fprintf(stderr, "um_skas_install failed\n"); return 2; }

	um_as_t *as = calloc((size_t)n, sizeof(*as));
	um_uthread_t *th = calloc((size_t)n * (size_t)t, sizeof(*th));
	long long v0[NK], v1[NK];
	sleep(1);                                         /* the pool filler's first blank ASes */
	sample(v0);
	long thr = 0, vmas = 0, bad = 0;
	for (int i = 0; i < n; i++) {
		if (ops.as_create(&as[i]) != 0) { fprintf(stderr, "as_create %d failed\n", i); return 1; }
		int64_t r = ops.as_map(as[i], TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
		r |= ops.as_map(as[i], STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
		for (int j = 0; j < nr; j++)           /* separate VMAs: one page every 64 KiB */
			r |= ops.as_map(as[i], RAM_VA + (uint64_t)j * 0x10000, PHYS_BASE + (16 + (uint64_t)(j % 1024)) * PG, PG,
					UM_PROT_READ | UM_PROT_WRITE);
		if (r) { fprintf(stderr, "as_map failed\n"); return 1; }
		for (int k = 0; k < t; k++) {
			um_uthread_t *u = &th[(size_t)i * (size_t)t + (size_t)k];
			struct um_uregs regs;
			struct um_uevent ev;
			memset(&regs, 0, sizeof(regs));
			memset(&ev, 0, sizeof(ev));
			regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64 - 256 * (uint64_t)k; regs.rflags = 0x202;
			if (ops.uthread_create(as[i], u) != 0 || ops.uthread_run(*u, &regs, &ev) != 0 || ev.kind != UM_UEV_EXCEPTION)
				bad++;
		}
	}
	sleep(2);
	sample(v1);
	counts(um_skas_as_pid(as[n - 1]), &thr, &vmas);
	printf("kobj N=%d T=%d R=%d: stub threads %ld, VMAs %ld (last AS), %ld bad runs\n", n, t, nr, thr, vmas, bad);
	for (unsigned i = 0; i < NK; i++)
		printf("  %-18s %+9.1f MiB  %8.1f KiB per AS\n", keys[i], (double)(v1[i] - v0[i]) / 1048576,
		       (double)(v1[i] - v0[i]) / 1024 / n);
	fflush(stdout);
	for (int i = 0; i < n * t; i++)
		ops.uthread_destroy(th[i]);
	for (int i = 0; i < n; i++)
		ops.as_destroy(as[i]);
	return bad ? 1 : 0;
}
