/*
 * Address-space / thread lifecycle cost of the SKAS engine (what a Darwin fork+exit+wait4 costs the host):
 *   as_create, as_map (text), uthread_create, first uthread_run (until Darwin exit), uthread_destroy, as_destroy.
 *
 *   lifecycle_bench [iterations] [host_anon_MiB] [precise|heuristic] [mailbox|ptrace] [zygote|fork] [pool=N] [pace=us]
 *
 * pace=us sleeps that long between iterations (lets the pool refill, like a real fork rate does).
 *
 * host_anon_MiB touches that much private anonymous memory in the host first (the real runtime has the kernel's
 * heap, page tables, etc.): a fork-based stub spawn has to copy those page tables.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define TEXT_VA   0x100000000ull
#define PG 4096ull

static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static int count_fds(void)
{
	int n = 0;
	DIR *d = opendir("/proc/self/fd");
	while (d && readdir(d)) n++;
	if (d) closedir(d);
	return n;
}
static void settle(void)
{
	struct um_skas_info si;
	for (int i = 0; i < 5000; i++) {
		um_skas_get_info(&si);
		if (si.pool_ready >= si.pool_want && !si.teardown_pending) return;
		usleep(1000);
	}
}
static int cmpu(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 300;
	long anon = argc > 2 ? atol(argv[2]) : 0;
	int pace = 0;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE };
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "heuristic")) cfg.fault_mode = UM_SKAS_FAULT_HEURISTIC;
		else if (!strcmp(argv[i], "ptrace")) cfg.mm_mode = UM_SKAS_MM_PTRACE;
		else if (!strcmp(argv[i], "fork")) cfg.spawn_mode = UM_SKAS_SPAWN_FORK;
		else if (!strncmp(argv[i], "pool=", 5)) cfg.pool = atoi(argv[i] + 5);
		else if (!strncmp(argv[i], "pace=", 5)) pace = atoi(argv[i] + 5);
	}
	int fd = memfd_create("physmem", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *phys = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	/* text page: mov $0x2000001,%eax; xor %edi,%edi; syscall; ud2 */
	static const uint8_t code[] = { 0xb8, 0x01, 0x00, 0x00, 0x02, 0x31, 0xff, 0x0f, 0x05, 0x0f, 0x0b };
	memcpy(phys, code, sizeof(code));
	struct um_hostops ops = { .version = UM_HOSTOPS_VERSION, .size = sizeof(ops) };
	if (um_skas_install(&ops, fd, &cfg)) { printf("install failed\n"); return 1; }
	if (anon) {
		uint8_t *p = mmap(NULL, (size_t)anon << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (long i = 0; i < anon << 20; i += 4096) p[i] = 1;
	}
	struct um_skas_info si;
	settle();
	um_skas_get_info(&si);
	int fds0 = count_fds();
	uint64_t *t[7];
	for (int k = 0; k < 7; k++) t[k] = calloc((size_t)n, sizeof(uint64_t));
	int bad = 0;
	for (int i = 0; i < n; i++) {
		um_as_t as; um_uthread_t th;
		static struct um_uregs u;
		struct um_uevent ev;
		uint64_t a = now();
		bad |= ops.as_create(&as) != 0;
		uint64_t b = now();
		bad |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC) != 0;
		uint64_t c = now();
		bad |= ops.uthread_create(as, &th) != 0;
		uint64_t d = now();
		memset(&u, 0, sizeof(u));
		u.rip = TEXT_VA; u.rflags = 0x202;
		bad |= ops.uthread_run(th, &u, &ev) != 0 || ev.kind != UM_UEV_SYSCALL || u.rax != 0x2000001;
		uint64_t e = now();
		bad |= ops.uthread_destroy(th) != 0;
		uint64_t f = now();
		bad |= ops.as_destroy(as) != 0;
		uint64_t g = now();
		t[0][i] = b - a; t[1][i] = c - b; t[2][i] = d - c; t[3][i] = e - d; t[4][i] = f - e; t[5][i] = g - f; t[6][i] = g - a;
		if (bad) { printf("iteration %d failed\n", i); return 1; }
		if (pace) usleep((useconds_t)pace);
	}
	const char *nm[] = { "as_create", "as_map(text)", "uthread_create", "first uthread_run", "uthread_destroy", "as_destroy", "TOTAL" };
	printf("lifecycle_bench: %d iterations, host anon %ld MiB touched, fault=%s mm=%s spawn=%s pool=%u pace=%d us\n", n, anon,
	       cfg.fault_mode ? "heuristic" : "precise", cfg.mm_mode ? "ptrace" : "mailbox", si.spawn_mode ? "fork" : "zygote",
	       si.pool_want, pace);
	for (int k = 0; k < 7; k++) {
		qsort(t[k], (size_t)n, sizeof(uint64_t), cmpu);
		uint64_t sum = 0;
		for (int i = 0; i < n; i++) sum += t[k][i];
		printf("  %-18s min %8.1f  median %8.1f  mean %8.1f us\n", nm[k], t[k][0] / 1e3, t[k][n / 2] / 1e3, sum / 1e3 / n);
	}
	settle();
	int fds1 = count_fds();
	printf("  host fds before %d, after %d (after teardown settled)\n", fds0, fds1);
	return fds1 == fds0 ? 0 : 1;
}
