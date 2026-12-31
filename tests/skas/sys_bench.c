/*
 * Syscall transport microbenchmark, the engine alone (no XNU). A task runs `0: syscall; jmp 0b`; on every
 * UM_UEV_SYSCALL the host busy-waits WORK ns (the stand-in for XNU's handling of the call) and resumes it. The
 * per-call time minus WORK is the transport: stub entry/exit, ring handoff in both directions, and any futex sleeps
 * and wakeups. For each WORK value it prints the per-call time, the transport, and per call from /proc/.../sched:
 * the voluntary context switches (= futex sleeps) and CPU migrations of the vCPU (this) thread and of the stub thread.
 * user=<iters>: the task first runs a pause loop of that many iterations before each syscall (a user run that
 * outlasts the vCPU spin; P-PERF18 adaptive spin, XNU_UM_SKAS_ASPIN).
 * Usage: sys_bench [ring] [spin=<ns>] [sspin=<ns>] [n=<calls>] [work=<ns>,<ns>,...] [pin=<vcpu cpu>,<stub cpu>] [user=<iters>]
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (16ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static uint32_t cpu_self(void) { return 0; }

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

struct sch { uint64_t vol, inv, mig; double run_ms; };

static int rd_sched(pid_t pid, pid_t tid, struct sch *s)
{
	char p[96], l[256];
	snprintf(p, sizeof(p), "/proc/%d/task/%d/sched", (int)pid, (int)tid);
	FILE *f = fopen(p, "r");
	if (!f)
		return -1;
	memset(s, 0, sizeof(*s));
	while (fgets(l, sizeof(l), f)) {
		char *c = strchr(l, ':');
		if (!c)
			continue;
		if (!strncmp(l, "nr_voluntary_switches", 21))
			s->vol = strtoull(c + 1, NULL, 10);
		else if (!strncmp(l, "nr_involuntary_switches", 23))
			s->inv = strtoull(c + 1, NULL, 10);
		else if (!strncmp(l, "se.nr_migrations", 16))
			s->mig = strtoull(c + 1, NULL, 10);
		else if (!strncmp(l, "se.sum_exec_runtime", 19))
			s->run_ms = strtod(c + 1, NULL);
	}
	fclose(f);
	return 0;
}

static void pin(pid_t tid, int cpu)
{
	cpu_set_t m;
	CPU_ZERO(&m);
	CPU_SET(cpu, &m);
	if (sched_setaffinity(tid, sizeof(m), &m))
		perror("sched_setaffinity");
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	uint64_t n = 100000, work[16] = { 0, 1000, 3000, 5000, 8000, 15000, 30000 };
	int nw = 7, pv = -1, ps = -1;
	uint32_t uiters = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "ring"))
			cfg.run_mode = UM_SKAS_RUN_RING;
		else if (!strncmp(argv[i], "spin=", 5))
			cfg.spin_ns = (uint32_t)atoi(argv[i] + 5);
		else if (!strncmp(argv[i], "sspin=", 6))
			cfg.stub_spin_ns = (uint32_t)atoi(argv[i] + 6);
		else if (!strncmp(argv[i], "n=", 2))
			n = strtoull(argv[i] + 2, NULL, 0);
		else if (!strncmp(argv[i], "user=", 5))
			uiters = (uint32_t)strtoul(argv[i] + 5, NULL, 0);
		else if (!strncmp(argv[i], "pin=", 4))
			sscanf(argv[i] + 4, "%d,%d", &pv, &ps);
		else if (!strncmp(argv[i], "work=", 5)) {
			char *p = argv[i] + 5;
			for (nw = 0; nw < 16 && *p; nw++) {
				work[nw] = strtoull(p, &p, 0);
				if (*p == ',')
					p++;
			}
		} else {
			fprintf(stderr, "usage: sys_bench [ring] [spin=ns] [sspin=ns] [n=calls] [work=ns,...] [pin=a,b] [user=iters]\n");
			return 2;
		}
	}
	if (n < 100)
		n = 100;
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	static const uint8_t blob[] = { 0x0f, 0x05, 0xeb, 0xfc };   /* 0: syscall; jmp 0b */
	/* 0: mov $N, %ecx; 5: pause; dec %ecx; jnz 5b; syscall; jmp 0b */
	uint8_t ublob[] = { 0xb9, 0, 0, 0, 0, 0xf3, 0x90, 0xff, 0xc9, 0x75, 0xfa, 0x0f, 0x05, 0xeb, 0xf1 };
	if (uiters) {
		memcpy(ublob + 1, &uiters, 4);
		memcpy(physmap, ublob, sizeof(ublob));
	} else {
		memcpy(physmap, blob, sizeof(blob));
	}
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0) { fprintf(stderr, "install\n"); return 2; }
	struct um_skas_info si;
	um_skas_get_info(&si);
	um_as_t as;
	um_uthread_t t;
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.uthread_create(as, &t);
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	const pid_t spid = um_skas_as_pid(as), stid = um_skas_uthread_tid(t), me = (pid_t)syscall(SYS_gettid);
	if (pv >= 0)
		pin(me, pv);
	if (ps >= 0)
		pin(stid, ps);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	struct um_uevent ev;
	printf("sys_bench mode %s spin %u sspin %u, %llu calls per point%s, user loop %u iterations\n",
	       si.run_mode == UM_SKAS_RUN_RING ? "ring" : "ptrace", cfg.spin_ns, cfg.stub_spin_ns, (unsigned long long)n,
	       pv >= 0 ? " (pinned)" : "", uiters);
	printf("  work_us  call_us  transport_us | per call: vcpu vol  mig | stub vol  mig | cpu us: vcpu  stub\n");
	int bad = 0;
	for (int w = 0; w < nw && !bad; w++) {
		struct sch h0, h1, s0, s1;
		for (int warm = 0; warm < 200; warm++)
			if (ops.uthread_run(t, &regs, &ev) || ev.kind != UM_UEV_SYSCALL) { bad = 1; break; }
		rd_sched(getpid(), me, &h0);
		rd_sched(spid, stid, &s0);
		uint64_t a = now_ns();
		for (uint64_t i = 0; i < n; i++) {
			memset(&ev, 0, sizeof(ev));
			if (ops.uthread_run(t, &regs, &ev) || ev.kind != UM_UEV_SYSCALL) {
				fprintf(stderr, "unexpected event kind %u at %#llx\n", ev.kind, (unsigned long long)ev.addr);
				bad = 1;
				break;
			}
			if (work[w]) {
				uint64_t e = now_ns() + work[w];
				while (now_ns() < e)
					__builtin_ia32_pause();
			}
		}
		double per = (double)(now_ns() - a) / (double)n;
		rd_sched(getpid(), me, &h1);
		rd_sched(spid, stid, &s1);
		printf("  %7.1f  %7.2f  %12.2f | %14.3f %5.3f | %8.3f %5.3f | %12.2f %5.2f\n", work[w] / 1e3, per / 1e3,
		       (per - (double)work[w]) / 1e3, (double)(h1.vol - h0.vol) / (double)n, (double)(h1.mig - h0.mig) / (double)n,
		       (double)(s1.vol - s0.vol) / (double)n, (double)(s1.mig - s0.mig) / (double)n,
		       (h1.run_ms - h0.run_ms) * 1e3 / (double)n, (s1.run_ms - s0.run_ms) * 1e3 / (double)n);
	}
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	return bad;
}
