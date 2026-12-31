/*
 * P-PERF17 microbenchmark: the user page-fault path on several vCPUs at once, the engine alone (no XNU).
 * K vCPU threads each run one uthread that writes one byte to each of N fresh pages of its own region; every write
 * faults (UM_UEV_FAULT), the vCPU thread zero-fills the RAM page through its physmap and as_map's it, then resumes.
 *   shared: all K uthreads are threads of ONE task (one stub: its as->lock, mm thread and mmap_lock are shared;
 *           with more than one uthread no op is queued for a resume, each as_map is a mailbox round trip)
 *   tasks:  K tasks of one uthread each (nothing shared but the host)
 * Prints per fault: total, uthread_run (event round trip), as_map; with XNU_UM_SKAS_STATS=1 the engine's as_batch
 * profile (as->lock wait, mailbox trip, stub syscall time) goes to stderr at exit.
 * Usage: mt_fault_bench [ring] [spin=<ns>] [sspin=<ns>] [pages=<n per thread>] [threads=<K>] [shared|tasks]
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (272ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define BUF_VA    0x200000000ull
#define STACK_TOP 0x700000100000ull
#define BUF_PA    (PHYS_BASE + (16ull << 20))
#define MAXT      8

static struct um_hostops ops;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
static uint8_t *physmap;
static uint64_t npg = 4096;
static int K = 2, shared = 1;
static um_as_t AS[MAXT];
static pthread_barrier_t bar;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

struct w { int id; um_uthread_t t; uint64_t nf, bad, run_ns, map_ns, total_ns; };

static void *worker(void *a)
{
	struct w *w = a;
	my_cpu = (uint32_t)w->id;
	um_as_t as = AS[shared ? 0 : w->id];
	const uint64_t va0 = BUF_VA + (uint64_t)w->id * npg * PG, pa0 = BUF_PA + (uint64_t)w->id * npg * PG;
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64 - (uint64_t)w->id * 0x1000; regs.rflags = 0x202;
	regs.rdi = va0; regs.rsi = npg;
	struct um_uevent ev;
	pthread_barrier_wait(&bar);
	const uint64_t t0 = now_ns();
	for (;;) {
		uint64_t a0 = now_ns();
		memset(&ev, 0, sizeof(ev));
		if (ops.uthread_run(w->t, &regs, &ev) != 0) { w->bad++; break; }
		uint64_t b = now_ns();
		w->run_ns += b - a0;
		if (ev.kind == UM_UEV_FAULT && ev.addr >= va0 && ev.addr < va0 + npg * PG) {
			uint64_t va = ev.addr & ~(PG - 1), pa = pa0 + (va - va0);
			memset(physmap + (pa - PHYS_BASE), 0, PG);
			uint64_t c = now_ns();
			if (ops.as_map(as, va, pa, PG, UM_PROT_READ | UM_PROT_WRITE)) { w->bad++; break; }
			w->map_ns += now_ns() - c;
			w->nf++;
			continue;
		}
		if (ev.kind == UM_UEV_SYSCALL)
			break;
		w->bad++;
		fprintf(stderr, "thread %d: unexpected event kind %u at %#llx\n", w->id, ev.kind, (unsigned long long)ev.addr);
		break;
	}
	w->total_ns = now_ns() - t0;
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "ring"))
			cfg.run_mode = UM_SKAS_RUN_RING;
		else if (!strncmp(argv[i], "spin=", 5))
			cfg.spin_ns = (uint32_t)atoi(argv[i] + 5);
		else if (!strncmp(argv[i], "sspin=", 6))
			cfg.stub_spin_ns = (uint32_t)atoi(argv[i] + 6);
		else if (!strncmp(argv[i], "pages=", 6))
			npg = strtoull(argv[i] + 6, NULL, 0);
		else if (!strncmp(argv[i], "threads=", 8))
			K = atoi(argv[i] + 8);
		else if (!strcmp(argv[i], "shared"))
			shared = 1;
		else if (!strcmp(argv[i], "tasks"))
			shared = 0;
	}
	if (K < 1 || K > MAXT || npg < 16 || npg * PG * (uint64_t)K > (256ull << 20)) {
		fprintf(stderr, "threads 1..%d, pages 16.., threads * pages * 4 KiB <= 256 MiB\n", MAXT);
		return 2;
	}
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	FILE *bf = fopen(FAULTBLOB_PATH, "rb");
	if (!bf) { perror(FAULTBLOB_PATH); return 2; }
	size_t bl = fread(physmap, 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0 || bl < 32) { fprintf(stderr, "install\n"); return 2; }
	struct um_skas_info si;
	um_skas_get_info(&si);
	struct w W[MAXT];
	memset(W, 0, sizeof(W));
	int64_t r = 0;
	for (int i = 0; i < (shared ? 1 : K); i++) {
		r |= ops.as_create(&AS[i]);
		r |= ops.as_map(AS[i], TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
		r |= ops.as_map(AS[i], STACK_TOP - 16 * PG, PHYS_BASE + PG, 16 * PG, UM_PROT_READ | UM_PROT_WRITE);
	}
	for (int i = 0; i < K; i++) {
		W[i].id = i;
		my_cpu = (uint32_t)i;
		r |= ops.uthread_create(AS[shared ? 0 : i], &W[i].t);
	}
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	fallocate(mfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(BUF_PA - PHYS_BASE), (off_t)(npg * PG * (uint64_t)K));
	pthread_barrier_init(&bar, NULL, (unsigned)K);
	pthread_t th[MAXT];
	for (int i = 0; i < K; i++)
		pthread_create(&th[i], NULL, worker, &W[i]);
	uint64_t nf = 0, bad = 0, run = 0, map = 0, tmax = 0;
	for (int i = 0; i < K; i++) {
		pthread_join(th[i], NULL);
		nf += W[i].nf; bad += W[i].bad; run += W[i].run_ns; map += W[i].map_ns;
		if (W[i].total_ns > tmax)
			tmax = W[i].total_ns;
	}
	um_skas_get_info(&si);
	printf("mt_fault_bench mode %s, %d threads, %s, %llu pages each: %llu faults (%llu bad); per fault %.2f us "
	       "(per thread), uthread_run %.2f us, as_map %.2f us; %.0f faults/s in all\n",
	       si.run_mode == UM_SKAS_RUN_RING ? "ring" : "ptrace", K, shared ? "one task" : "one task each",
	       (unsigned long long)npg, (unsigned long long)nf, (unsigned long long)bad,
	       nf ? (double)tmax / 1e3 / ((double)nf / K) : 0, nf ? (double)run / 1e3 / (double)(nf + (uint64_t)K) : 0,
	       nf ? (double)map / 1e3 / (double)nf : 0, tmax ? (double)nf * 1e9 / (double)tmax : 0);
	for (int i = 0; i < K; i++)
		ops.uthread_destroy(W[i].t);
	for (int i = 0; i < (shared ? 1 : K); i++)
		ops.as_destroy(AS[i]);
	return bad || nf != npg * (uint64_t)K ? 1 : 0;
}
