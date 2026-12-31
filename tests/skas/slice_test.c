/*
 * Stub slice test: um_skas_config.slice_ns (custom EEVDF slice, sched_attr.sched_runtime) reaches every thread of
 * every stub (spawner -> zygote -> stub -> ring threads and the mm thread). One task, two uthreads, each run once;
 * then every thread of every process descended from this one is read with sched_getattr.
 *   slice_test NS   NS > 0: every stub thread must run with max(NS, 100000) ns (the kernel's floor);
 *                   NS = 0: none may run with the test value (the control: the kernel default stays)
 * Exits 77 when the kernel refuses the slice (pre-6.12 kernels ignore sched_runtime for SCHED_OTHER: reads 0).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define BUF_VA    0x200000000ull
#define STACK_TOP 0x700000100000ull
#define BUF_PA    (PHYS_BASE + (16ull << 20))
#define TEST_NS   300000ull

static struct um_hostops ops;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
static int fails, checks;

struct sattr {
	uint32_t size, policy;
	uint64_t flags;
	int32_t nice;
	uint32_t prio;
	uint64_t runtime, deadline, period;
	uint32_t umin, umax;
};

static void check(int ok, const char *what)
{
	checks++;
	if (!ok) {
		fails++;
		printf("FAIL: %s\n", what);
	}
}

static uint64_t slice_of(pid_t tid)
{
	struct sattr a;
	memset(&a, 0, sizeof a);
	if (syscall(SYS_sched_getattr, tid, &a, sizeof a, 0))
		return UINT64_MAX;
	return a.runtime;
}

static pid_t ppid_of(pid_t pid)
{
	char p[64], b[512];
	snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
	FILE *f = fopen(p, "r");
	if (!f)
		return -1;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	b[n] = 0;
	const char *rp = strrchr(b, ')');
	int pp = -1;
	if (!rp || sscanf(rp + 1, " %*c %d", &pp) != 1)
		return -1;
	return (pid_t)pp;
}

static int descends_from_me(pid_t pid)
{
	const pid_t me = getpid();
	for (int depth = 0; depth < 6 && pid > 1; depth++) {
		pid = ppid_of(pid);
		if (pid == me)
			return 1;
	}
	return 0;
}

/* every thread of every descendant process: count those with slice == want and the others */
static void scan(uint64_t want, int *nproc, int *nthr, int *nwant, uint64_t *other)
{
	*nproc = *nthr = *nwant = 0;
	*other = 0;
	DIR *d = opendir("/proc");
	struct dirent *e;
	while (d && (e = readdir(d))) {
		const pid_t pid = (pid_t)atoi(e->d_name);
		if (pid <= 1 || pid == getpid() || !descends_from_me(pid))
			continue;
		(*nproc)++;
		char p[64];
		snprintf(p, sizeof p, "/proc/%d/task", (int)pid);
		DIR *t = opendir(p);
		struct dirent *te;
		while (t && (te = readdir(t))) {
			const pid_t tid = (pid_t)atoi(te->d_name);
			if (tid <= 0)
				continue;
			(*nthr)++;
			const uint64_t s = slice_of(tid);
			if (s == want)
				(*nwant)++;
			else
				*other = s;
		}
		if (t)
			closedir(t);
	}
	if (d)
		closedir(d);
}

static int run_one(um_uthread_t t, uint32_t cpu)
{
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64 - (uint64_t)cpu * 0x1000; regs.rflags = 0x202;
	regs.rdi = BUF_VA; regs.rsi = 1;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	my_cpu = cpu;
	if (ops.uthread_run(t, &regs, &ev) != 0)
		return -1;
	return (int)ev.kind;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const uint64_t ns = argc > 1 ? strtoull(argv[1], NULL, 0) : TEST_NS;
	const uint64_t want = ns ? (ns < 100000 ? 100000 : ns) : TEST_NS;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING, .spin_ns = 5000, .stub_spin_ns = 5000,
				      .slice_ns = (uint32_t)ns };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	FILE *bf = fopen(FAULTBLOB_PATH, "rb");
	if (!bf) { perror(FAULTBLOB_PATH); return 2; }
	size_t bl = fread(physmap, 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0 || bl < 32) { fprintf(stderr, "install\n"); return 2; }
	um_as_t as;
	um_uthread_t U[2];
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 16 * PG, PHYS_BASE + PG, 16 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, BUF_VA, BUF_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	for (uint32_t i = 0; i < 2; i++) {
		my_cpu = i;
		r |= ops.uthread_create(as, &U[i]);
	}
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	check(run_one(U[0], 0) == UM_UEV_SYSCALL, "U0: SYSCALL");
	check(run_one(U[1], 1) == UM_UEV_SYSCALL, "U1: SYSCALL");
	int np, nt, nw;
	uint64_t other;
	scan(want, &np, &nt, &nw, &other);
	if (ns && nw == 0 && other == 0) {
		printf("slice_test: the kernel reports no custom slices (pre-6.12?): skipped\n");
		return 77;
	}
	check(np >= 1 && nt >= 2, "found the stub processes and their threads");
	if (ns)
		check(nw == nt, "every stub thread runs with the requested slice");
	else
		check(nw == 0, "control: no stub thread runs with the test slice");
	printf("slice_test: slice %llu ns: %d stub processes, %d threads, %d with %llu ns (other: %llu); %d checks, "
	       "%d failures\n", (unsigned long long)ns, np, nt, nw, (unsigned long long)want,
	       (unsigned long long)(other == UINT64_MAX ? 0 : other), checks, fails);
	for (int i = 0; i < 2; i++)
		ops.uthread_destroy(U[i]);
	ops.as_destroy(as);
	return fails ? 1 : 0;
}
