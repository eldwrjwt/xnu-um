/*
 * P-PERF3 microbenchmark of the user page-fault path, the engine alone (no XNU): a task writes one byte to each of
 * N fresh pages; every write faults (UM_UEV_FAULT), the host zero-fills a RAM page through its physmap (as XNU's
 * zero-fill does), as_map's that one page at the fault address and resumes. Then the task writes every page twice
 * more and reports the TSC time of pass 2 (first re-touch) and pass 3.
 * Prints per fault: total, uthread_run (event round trip), as_map (mailbox round trip); per page: pass 2 and 3.
 * Usage: fault_bench [ring] [spin=<ns>] [sspin=<ns>] [pages=<n>] [discard]
 *   discard: punch the RAM pages first and skip the zero fill (the page appears on the stub's first touch)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (80ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define BUF_VA    0x200000000ull
#define STACK_TOP 0x700000100000ull
#define BUF_PA    (PHYS_BASE + (16ull << 20))

static struct um_hostops ops;
static uint32_t cpu_self(void) { return 0; }

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	uint64_t npg = 8192;
	int discard = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "ring"))
			cfg.run_mode = UM_SKAS_RUN_RING;
		else if (!strncmp(argv[i], "spin=", 5))
			cfg.spin_ns = (uint32_t)atoi(argv[i] + 5);
		else if (!strncmp(argv[i], "sspin=", 6))
			cfg.stub_spin_ns = (uint32_t)atoi(argv[i] + 6);
		else if (!strncmp(argv[i], "pages=", 6))
			npg = strtoull(argv[i] + 6, NULL, 0);
		else if (!strcmp(argv[i], "discard"))
			discard = 1;
	}
	if (npg < 16 || npg > (64ull << 20) / PG) { fprintf(stderr, "pages: 16..16384\n"); return 2; }
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	FILE *bf = fopen(FAULTBLOB_PATH, "rb");
	if (!bf) { perror(FAULTBLOB_PATH); return 2; }
	size_t bl = fread(physmap, 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0 || bl < 32) { fprintf(stderr, "install\n"); return 2; }
	struct um_skas_info si;
	um_skas_get_info(&si);
	/* TSC rate */
	uint64_t n0 = now_ns(), c0 = __rdtsc();
	while (now_ns() - n0 < 50000000ull)
		;
	double tsc_per_ns = (double)(__rdtsc() - c0) / (double)(now_ns() - n0);

	um_as_t as;
	um_uthread_t t;
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.uthread_create(as, &t);
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	/* fresh pages: no host page behind them yet (as after freerep/phys_discard) */
	fallocate(mfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(BUF_PA - PHYS_BASE), (off_t)(npg * PG));
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202; regs.rdi = BUF_VA; regs.rsi = npg;
	struct um_uevent ev;
	uint64_t nf = 0, run_ns = 0, map_ns = 0, zf_ns = 0, bad = 0;
	uint64_t tstart = now_ns();
	for (;;) {
		uint64_t a = now_ns();
		memset(&ev, 0, sizeof(ev));
		if (ops.uthread_run(t, &regs, &ev) != 0) { bad++; break; }
		uint64_t b = now_ns();
		run_ns += b - a;
		if (ev.kind == UM_UEV_FAULT && ev.addr >= BUF_VA && ev.addr < BUF_VA + npg * PG) {
			uint64_t va = ev.addr & ~(PG - 1), pa = BUF_PA + (va - BUF_VA);
			if (!discard)
				memset(physmap + (pa - PHYS_BASE), 0, PG);   /* XNU's zero fill, through the physmap */
			uint64_t c = now_ns();
			if (ops.as_map(as, va, pa, PG, UM_PROT_READ | UM_PROT_WRITE)) { bad++; break; }
			uint64_t d = now_ns();
			zf_ns += c - b;
			map_ns += d - c;
			nf++;
			continue;
		}
		if (ev.kind == UM_UEV_SYSCALL)
			break;
		bad++;
		fprintf(stderr, "unexpected event kind %u at %#llx\n", ev.kind, (unsigned long long)ev.addr);
		break;
	}
	uint64_t total = now_ns() - tstart;
	double p2 = (double)regs.rdi / tsc_per_ns / (double)npg, p3 = (double)regs.rsi / tsc_per_ns / (double)npg;
	um_skas_get_info(&si);
	printf("fault_bench mode %s%s pages %llu %s: %llu faults (%llu bad); per fault %.2f us total, uthread_run %.2f us, "
	       "zero-fill %.2f us, as_map %.2f us; pass 2 %.0f ns/page, pass 3 %.0f ns/page\n",
	       si.run_mode == UM_SKAS_RUN_RING ? "ring" : "ptrace", si.defer ? "+queue" : "", (unsigned long long)npg, discard ? "discard" : "zero-fill",
	       (unsigned long long)nf, (unsigned long long)bad, nf ? (double)total / 1e3 / (double)nf : 0,
	       nf ? (double)run_ns / 1e3 / (double)(nf + 1) : 0, nf ? (double)zf_ns / 1e3 / (double)nf : 0,
	       nf ? (double)map_ns / 1e3 / (double)nf : 0, p2, p3);
	printf("  queued ops %llu, sent with a resume %llu, applied on their own %llu\n", (unsigned long long)si.defer_ops,
	       (unsigned long long)si.defer_chains, (unsigned long long)si.defer_flushes);
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	return bad || nf != npg ? 1 : 0;
}
