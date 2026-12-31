/*
 * Fake-kernel driver for the SKAS engine (x86_64): physmem memfd, one address space, the Darwin-ABI
 * blob (darwin_blob_x86_64.S), demand paging, two Darwin threads on two "vCPU" host threads,
 * preemption, security probes, teardown checks, and round-trip benchmarks.
 *
 *   skas_test [precise|heuristic] [mailbox|ptrace] [zygote|fork] [pool=N] [spin_ns]
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"
#include "../../host/skas/x86_64/stubgone.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (512ull << 20)
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x100100000ull
#define TSD1_VA   0x200000000ull
#define TSD2_VA   0x200001000ull
#define HEAP_VA   0x300000000ull
#define BENCHW_VA 0x400000000ull
#define BENCHR_VA 0x500000000ull
#define STACK1_LO 0x7000000f0000ull
#define STACK1_TOP 0x700000100000ull - 0x8000ull
#define STACK2_TOP 0x700000100000ull
#define COMMPAGE  0x7fffffe00000ull
#define PG 4096ull

extern const unsigned char blob_start[], blob_end[];
__asm__(".section .rodata\n.globl blob_start\nblob_start:\n.incbin \"" BLOB_PATH "\"\n.globl blob_end\nblob_end:\n.previous\n");

static struct um_hostops ops;
static uint8_t *physmap;
static uint64_t next_pa = PHYS_BASE;
static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t va, pa, size; } maps[8192];
static int nmaps;
static um_as_t AS;
static int verbose = 1;
static int failures;
static uint64_t results[64];
static int have[64];
static __thread uint32_t my_cpu = UINT32_MAX;
static uint32_t cpu_self(void) { return my_cpu; }
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }

#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

struct busy_ctx { um_uthread_t t; struct um_uregs r; struct um_uevent ev; int64_t rc; _Atomic int started; };
static void *busy_run(void *a)
{
	struct busy_ctx *c = a;
	atomic_store(&c->started, 1);
	c->rc = ops.uthread_run(c->t, &c->r, &c->ev);
	return NULL;
}

static uint64_t alloc_pa(uint64_t size)
{
	uint64_t pa = next_pa;
	next_pa += (size + PG - 1) & ~(PG - 1);
	if (next_pa > PHYS_BASE + PHYS_SIZE) { fprintf(stderr, "out of physmem\n"); exit(2); }
	memset(physmap + (pa - PHYS_BASE), 0, size);
	return pa;
}

static int64_t dmap(uint64_t va, uint64_t size, uint32_t prot, uint64_t *pa_out)
{
	pthread_mutex_lock(&map_lock);
	uint64_t pa = alloc_pa(size);
	int64_t r = ops.as_map(AS, va, pa, size, prot);
	if (r == 0) {
		int i;
		for (i = 0; i < nmaps; i++)
			if (maps[i].va == va) break;
		if (i == nmaps) nmaps++;
		maps[i].va = va; maps[i].pa = pa; maps[i].size = size;
	}
	pthread_mutex_unlock(&map_lock);
	if (pa_out) *pa_out = pa;
	return r;
}

static void *g2h(uint64_t va)  /* guest VA -> host pointer through our own "page table" */
{
	void *p = NULL;
	pthread_mutex_lock(&map_lock);
	for (int i = 0; i < nmaps; i++)
		if (va >= maps[i].va && va < maps[i].va + maps[i].size) {
			p = physmap + (maps[i].pa - PHYS_BASE) + (va - maps[i].va);
			break;
		}
	pthread_mutex_unlock(&map_lock);
	return p;
}

/* wait until the background pool is full again (it holds fds and stub processes) */
static int pool_settle(void)
{
	for (int i = 0; i < 2000; i++) {
		struct um_skas_info si;
		um_skas_get_info(&si);
		if (si.pool_ready >= si.pool_want && !si.teardown_pending) return 1;
		usleep(1000);
	}
	return 0;
}

/* zygote-spawned stubs are auto-reaped by the zygote right after as_destroy saw them exit */
static int pid_gone(pid_t p)
{
	for (int i = 0; i < 2000; i++) {
		if (kill(p, 0) < 0 && errno == ESRCH) return 1;
		usleep(100);
	}
	return 0;
}

static int count_fds(void);
/* the fd count back to `want` within 1 s; on failure list every open fd and its target */
static int fds_back(int want)
{
	for (int i = 0; i < 100; i++) {
		if (count_fds() == want)
			return 1;
		struct timespec ts = { 0, 10 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	DIR *d = opendir("/proc/self/fd");
	struct dirent *e;
	printf("DIAG fd count %d, want %d after 1 s; open fds:\n", count_fds(), want);
	while (d && (e = readdir(d))) {
		char p[300], l[300];
		snprintf(p, sizeof(p), "/proc/self/fd/%.200s", e->d_name);
		ssize_t k = readlink(p, l, sizeof(l) - 1);
		l[k > 0 ? k : 0] = 0;
		printf("DIAG   fd %s -> %s\n", e->d_name, l);
	}
	if (d)
		closedir(d);
	return 0;
}
static int count_fds(void)
{
	int n = 0;
	DIR *d = opendir("/proc/self/fd");
	while (d && readdir(d)) n++;
	if (d) closedir(d);
	return n;
}

/* ---- shared state between the two vCPU threads ---- */
static um_uthread_t T1, T2;
static pthread_t vcpu1;
static _Atomic int spin_mode;
static _Atomic uint64_t kick_sent_ns;
static uint64_t bench_t0[8];
static uint64_t t_run, t_handle;  /* time split during benchmarks (thread 1 only) */
static int nfault_log;
static uint64_t interrupt_lat_ns[2];

static void *kicker(void *arg)
{
	int mode = (int)(intptr_t)arg;
	usleep(30000);
	atomic_store(&kick_sent_ns, now());
	if (mode == 1)
		ops.uthread_kick(T1);
	else
		um_skas_kick_cpu(0);
	return NULL;
}

struct vctx { um_uthread_t t; struct um_uregs r; int cpu; int id; };
static void *vcpu_thread(void *arg);

static void dump_maps(void)
{
	char p[64], line[512];
	snprintf(p, sizeof p, "/proc/%d/maps", um_skas_as_pid(AS));
	FILE *f = fopen(p, "r");
	printf("---- %s (stub process) ----\n", p);
	while (f && fgets(line, sizeof line, f)) fputs(line, stdout);
	if (f) fclose(f);
	printf("----\n");
}

/* returns 1 when the thread is finished */
static int handle(struct vctx *c, struct um_uevent *ev)
{
	struct um_uregs *r = &c->r;
	struct um_skas_info si;
	um_skas_get_info(&si);
	switch (ev->kind) {
	case UM_UEV_SYSCALL: {
		uint64_t n = r->rax;
		r->rflags &= ~1ull;
		if (r->rip >= si.stub_base && r->rip < si.stub_end) {
			printf("  [t%d] SYSCALL from stub gadget rip=%#lx rax=%lu -> trapped, emulating return\n", c->id, (unsigned long)r->rip, (unsigned long)n);
			uint64_t *sp = g2h(r->rsp);
			r->rip = *sp; r->rsp += 8; r->rax = 0xbad; r->rflags |= 1;
			return 0;
		}
		if (ev->imm16 == 0x80) {  /* int $0x80 from 64-bit code: legacy gate, imm16 = 0x80, rip after it */
			printf("  [t%d] SYSCALL via int $0x80 (imm16=%#x) eax=%#lx rip=%#lx\n", c->id, ev->imm16, (unsigned long)n, (unsigned long)r->rip);
			results[55] = ev->imm16;
			r->rax = 0xbad; r->rflags |= 1;
			return 0;
		}
		switch (n) {
		case 0x2000004: {  /* write */
			void *buf = g2h(r->rsi);
			if (buf) { fwrite("  [darwin] ", 1, 11, stdout); fwrite(buf, 1, r->rdx, stdout); fflush(stdout); }
			r->rax = r->rdx;
			results[58] = r->cs;
			break;
		}
		case 0x2000001:
			printf("  [t%d] exit(%lu)\n", c->id, (unsigned long)r->rdi);
			return 1;
		case 0x100001a:
			r->rax = 0x103;
			break;
		case 0x2000500:
			if (r->rdi < 64) { results[r->rdi] = r->rsi; have[r->rdi] = 1; }
			if (verbose) printf("  [t%d] report %lu = %#lx\n", c->id, (unsigned long)r->rdi, (unsigned long)r->rsi);
			break;
		case 0x2000501:
			r->rax = ops.as_unmap(AS, r->rdi, PG);
			printf("  [t%d] as_unmap(%#lx) = %ld\n", c->id, (unsigned long)r->rdi, (long)r->rax);
			break;
		case 0x2000502:
			r->rax = ops.as_protect(AS, r->rdi, PG, (uint32_t)r->rsi);
			printf("  [t%d] as_protect(%#lx, %lu) = %ld\n", c->id, (unsigned long)r->rdi, (unsigned long)r->rsi, (long)r->rax);
			break;
		case 0x2000503: {  /* thread create */
			int64_t rc = ops.uthread_create(AS, &T2);
			printf("  [t%d] uthread_create = %ld tid=%d\n", c->id, (long)rc, um_skas_uthread_tid(T2));
			struct vctx *c2 = calloc(1, sizeof(*c2));
			c2->t = T2; c2->cpu = 1; c2->id = 2;
			c2->r.rip = r->rdi; c2->r.rdi = r->rsi; c2->r.rsp = r->rdx - 8; c2->r.r14 = DATA_VA;
			c2->r.gs_base = TSD2_VA; c2->r.rflags = 0x202;
			pthread_create(&vcpu1, NULL, vcpu_thread, c2);
			r->rax = 0;
			break;
		}
		case 0x2000504:
			printf("  [t%d] thread exit\n", c->id);
			return 1;
		case 0x2000505:
			r->rax = 0;
			break;
		case 0x2000506: {
			atomic_store(&spin_mode, (int)r->rdi);
			pthread_t k;
			pthread_create(&k, NULL, kicker, (void *)(intptr_t)r->rdi);
			pthread_detach(k);
			break;
		}
		case 0x2000507:
			bench_t0[r->rdi & 7] = now();
			t_run = t_handle = 0;
			verbose = 0;
			break;
		case 0x2000508: {
			uint64_t dt = now() - bench_t0[r->rdi & 7];
			const char *nm[] = { "", "syscall round trip (NOP)", "write fault + as_map 1 page", "read fault + as_map 1 page" };
			printf("BENCH %-30s %8.2f us/iter  (%lu iters; in uthread_run %.2f, in fake kernel %.2f)\n", nm[r->rdi & 3],
			       dt / 1000.0 / r->rsi, (unsigned long)r->rsi, t_run / 1000.0 / r->rsi, t_handle / 1000.0 / r->rsi);
			verbose = 1;
			break;
		}
		case 0x2000509:
			dump_maps();
			break;
		default:
			printf("  [t%d] SYSCALL rax=%#lx (not a Darwin syscall we implement) -> CF=1 ENOSYS\n", c->id, (unsigned long)n);
			r->rax = 78;
			r->rflags |= 1;
			if (n == 39 || n == 231)
				r->rax = 0xbad;
		}
		return 0;
	}
	case UM_UEV_FAULT: {
		uint64_t a = ev->addr & ~(PG - 1);
		if (verbose && nfault_log++ < 20)
			printf("  [t%d] FAULT addr=%#lx access=%s%s%s not_present=%u esr=%#lx rip=%#lx\n", c->id, (unsigned long)ev->addr,
			       ev->access & 1 ? "R" : "", ev->access & 2 ? "W" : "", ev->access & 4 ? "X" : "", ev->not_present,
			       (unsigned long)ev->esr, (unsigned long)r->rip);
		if (a >= HEAP_VA && a < HEAP_VA + 0x10000) {
			if (ev->not_present) {
				dmap(a, PG, UM_PROT_READ | UM_PROT_WRITE, NULL);
			} else {
				uint32_t p = ev->access == UM_PROT_EXEC ? UM_PROT_READ | UM_PROT_EXEC : UM_PROT_READ | UM_PROT_WRITE;
				ops.as_protect(AS, a, PG, p);
			}
			if (a == HEAP_VA && results[40]++ < 8) {
				results[41 + (results[40] - 1)] = ((uint64_t)ev->access << 8) | ev->not_present;
			}
			if (a == HEAP_VA + 0x1000) results[50] = ((uint64_t)ev->access << 8) | ev->not_present;
			if (a == HEAP_VA + 0x2000 && ev->access == UM_PROT_EXEC) results[51] = ((uint64_t)ev->access << 8) | ev->not_present;
			if (a == HEAP_VA + 0x2000 && ev->access != UM_PROT_EXEC) results[52] = ((uint64_t)ev->access << 8) | ev->not_present;
			return 0;
		}
		if ((a >= BENCHW_VA && a < BENCHW_VA + 0x1000000) || (a >= BENCHR_VA && a < BENCHR_VA + 0x1000000)) {
			dmap(a, PG, UM_PROT_READ | UM_PROT_WRITE, NULL);
			if (a >= BENCHW_VA && a < BENCHW_VA + 0x1000000 && ev->access != UM_PROT_WRITE) results[53]++;
			if (a >= BENCHR_VA && ev->access != UM_PROT_READ) results[54]++;
			return 0;
		}
		printf("  [t%d] unexpected fault -> abort thread\n", c->id);
		failures++;
		return 1;
	}
	case UM_UEV_EXCEPTION:
		printf("  [t%d] EXCEPTION signo=%d code=%d addr=%#lx imm=%#x aux=%#lx\n", c->id, ev->host_signo, ev->host_code,
		       (unsigned long)ev->addr, ev->imm16, (unsigned long)ev->esr);
		if (ev->host_signo == SIGSEGV) {  /* int $0x80/$0x81: skip the 2-byte insn */
			uint8_t *ip = g2h(r->rip);
			if (ip && ip[0] == 0xcd) { r->rip += 2; r->rax = 0xbad; results[55 + (ip[1] & 1)] = ev->host_code; return 0; }
		}
		if (ev->host_signo == SIGSYS) { r->rax = 0xbad; results[57] = 1; return 0; }
		failures++;
		return 1;
	case UM_UEV_INTERRUPT: {
		int m = atomic_exchange(&spin_mode, 0);
		uint64_t lat = now() - atomic_load(&kick_sent_ns);
		printf("  [t%d] INTERRUPT rip=%#lx (spin mode %d, kick->return %.1f us)\n", c->id, (unsigned long)r->rip, m, lat / 1000.0);
		if (m) { r->r9 = 1; interrupt_lat_ns[m - 1] = lat; }
		return 0;
	}
	default:
		printf("  [t%d] DEAD\n", c->id);
		failures++;
		return 1;
	}
}

static void run_loop(struct vctx *c)
{
	my_cpu = (uint32_t)c->cpu;
	struct um_uevent ev;
	for (;;) {
		uint64_t a = now();
		int64_t rc = ops.uthread_run(c->t, &c->r, &ev);
		uint64_t b = now();
		if (rc) { printf("uthread_run rc=%ld\n", (long)rc); failures++; return; }
		int done = handle(c, &ev);
		if (c->id == 1) { t_run += b - a; t_handle += now() - b; }
		if (done) return;
	}
}

static void *vcpu_thread(void *arg)
{
	run_loop(arg);
	return NULL;
}

static void bench_asmap(void)
{
	const int N = 5000;
	uint64_t pa = alloc_pa(PG);
	uint64_t t0 = now();
	for (int i = 0; i < N; i++) {
		ops.as_map(AS, 0x600000000ull, pa, PG, UM_PROT_READ);
		ops.as_unmap(AS, 0x600000000ull, PG);
	}
	uint64_t dt = now() - t0;
	printf("BENCH %-30s %8.2f us/op   (%d map+unmap pairs)\n", "as_map/as_unmap (1 page)", dt / 1000.0 / (2 * N), N);
	struct um_as_op b[64];
	for (int i = 0; i < 64; i++) b[i] = (struct um_as_op){ 1, UM_PROT_READ, 0x600000000ull + i * PG, pa, PG };
	t0 = now();
	for (int i = 0; i < 200; i++) ops.as_batch(AS, b, 64);
	dt = now() - t0;
	printf("BENCH %-30s %8.2f us/op   (200 batches of 64 maps)\n", "as_batch map (per op)", dt / 1000.0 / (200 * 64));
}

/* XNU_UM_TEST_XB_TRIMLOOP: trims one task back to back until told to stop (extra-byte check demonstration) */
static _Atomic int xb_trim_stop;
static _Atomic unsigned long xb_trims;
static void *xb_trim_loop(void *a)
{
	um_as_t h = *(um_as_t *)a;
	while (!atomic_load(&xb_trim_stop))
		if (um_skas_pt_trim(h) > 0)
			atomic_fetch_add(&xb_trims, 1);
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "heuristic")) cfg.fault_mode = UM_SKAS_FAULT_HEURISTIC;
		else if (!strcmp(argv[i], "precise")) cfg.fault_mode = UM_SKAS_FAULT_PRECISE;
		else if (!strcmp(argv[i], "ptrace")) cfg.mm_mode = UM_SKAS_MM_PTRACE;
		else if (!strcmp(argv[i], "mailbox")) cfg.mm_mode = UM_SKAS_MM_MAILBOX;
		else if (!strcmp(argv[i], "fork")) cfg.spawn_mode = UM_SKAS_SPAWN_FORK;
		else if (!strcmp(argv[i], "zygote")) cfg.spawn_mode = UM_SKAS_SPAWN_ZYGOTE;
		else if (!strncmp(argv[i], "pool=", 5)) cfg.pool = atoi(argv[i] + 5);
		else if (!strcmp(argv[i], "ring")) cfg.run_mode = UM_SKAS_RUN_RING;
		else if (!strncmp(argv[i], "sspin=", 6)) cfg.stub_spin_ns = (uint32_t)atoi(argv[i] + 6);
		else cfg.spin_ns = (uint32_t)atoi(argv[i]);
	}
	printf("skas_test: uid=%d fault=%s mm=%s spawn=%s pool=%d spin_ns=%u\n", getuid(), cfg.fault_mode ? "heuristic" : "precise",
	       cfg.mm_mode ? "ptrace" : "mailbox", cfg.spawn_mode ? "fork" : "zygote", cfg.pool, cfg.spin_ns);
	int fd = memfd_create("physmem", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	int rc = um_skas_install(&ops, fd, &cfg);
	CHECK(rc == 0, "um_skas_install = %d", rc);
	{
		struct um_skas_info si0;
		um_skas_get_info(&si0);
		CHECK(si0.spawn_mode == cfg.spawn_mode && (cfg.spawn_mode != UM_SKAS_SPAWN_ZYGOTE || si0.zygote_pid > 0),
		      "spawn mode %s in effect (zygote pid %d), pool target %u", si0.spawn_mode ? "fork" : "zygote", si0.zygote_pid,
		      si0.pool_want);
		CHECK(pool_settle(), "pool filled (%u ready)", si0.pool_want);
		const char *rmv = getenv("XNU_UM_SKAS_RUN");
		uint32_t want = rmv && !strcmp(rmv, "ring") ? UM_SKAS_RUN_RING : rmv && !strcmp(rmv, "ptrace") ? UM_SKAS_RUN_PTRACE
			: cfg.run_mode;
		CHECK(si0.run_mode == want, "run mode %s in effect (stub spin %u iterations)",
		      si0.run_mode ? "ring" : "ptrace", si0.stub_spin_iters);
	}
	{
		/* free-page reporting (P-S5): phys_discard punches a hole, the pages read zero, neighbours keep their data */
		int64_t (*pd)(uint64_t, uint64_t) = ops.phys_discard;
		uint64_t tpa = PHYS_BASE + PHYS_SIZE - 4 * PG;
		uint8_t *t = physmap + (tpa - PHYS_BASE);
		memset(t, 0xa5, 4 * PG);
		struct stat st0, st1;
		fstat(fd, &st0);
		int64_t r1 = pd ? pd(tpa + PG, 2 * PG) : -1;
		fstat(fd, &st1);
		int ok = r1 == 0 && t[0] == 0xa5 && t[PG - 1] == 0xa5 && t[3 * PG] == 0xa5;
		for (uint64_t i = PG; i < 3 * PG; i++)
			ok &= t[i] == 0;
		CHECK(pd && ok && st1.st_blocks <= st0.st_blocks - 2 * (int64_t)PG / 512,
		      "phys_discard(2 pages) = %ld: pages read zero, neighbours intact, st_blocks %ld -> %ld", (long)r1,
		      (long)st0.st_blocks, (long)st1.st_blocks);
		int64_t e1 = pd ? pd(tpa + 1, PG) : 0, e2 = pd ? pd(PHYS_BASE + PHYS_SIZE, PG) : 0,
			e3 = pd ? pd(PHYS_BASE - PG, PG) : 0, e4 = pd ? pd(tpa, 8 * PG) : 0;
		CHECK(e1 == -22 && e2 == -22 && e3 == -22 && e4 == -22, "phys_discard refuses unaligned / outside physmem (%ld %ld %ld %ld)",
		      (long)e1, (long)e2, (long)e3, (long)e4);
		t[PG] = 0x5a;
		struct um_skas_info si1;
		um_skas_get_info(&si1);
		CHECK(t[PG] == 0x5a && si1.phys_discard_calls == 1 && si1.phys_discard_bytes == 2 * PG && si1.phys_discard_errors == 4,
		      "discarded page writable again; counters calls=%lu bytes=%lu errors=%lu", (unsigned long)si1.phys_discard_calls,
		      (unsigned long)si1.phys_discard_bytes, (unsigned long)si1.phys_discard_errors);
		memset(t, 0, 4 * PG);
	}
	int fds0 = count_fds();

	int64_t r = ops.as_create(&AS);
	CHECK(r == 0, "as_create = %ld, stub pid %d", (long)r, um_skas_as_pid(AS));
	pid_t spid = um_skas_as_pid(AS);

	/* contract checks */
	CHECK(ops.as_map(AS, 0x7fffffe02000ull, PHYS_BASE, PG, 1) == -22, "as_map into the stub window refused (-EINVAL)");
	CHECK(ops.as_map(AS, TEXT_VA, PHYS_BASE + PHYS_SIZE, PG, 1) == -22, "as_map beyond physmem refused");
	CHECK(ops.as_map(AS, TEXT_VA + 1, PHYS_BASE, PG, 1) == -22, "unaligned as_map refused");

	/* load the blob */
	size_t bl = (size_t)(blob_end - blob_start);
	uint64_t tpa;
	r = dmap(TEXT_VA, (bl + PG - 1) & ~(PG - 1), UM_PROT_READ | UM_PROT_EXEC, &tpa);
	memcpy(physmap + (tpa - PHYS_BASE), blob_start, bl);
	r |= dmap(DATA_VA, PG, UM_PROT_READ | UM_PROT_WRITE, NULL);
	uint64_t tsdpa;
	r |= dmap(TSD1_VA, 2 * PG, UM_PROT_READ | UM_PROT_WRITE, &tsdpa);
	((uint64_t *)(physmap + (tsdpa - PHYS_BASE)))[0] = 0x5453443154534431ull;      /* TSD1 */
	((uint64_t *)(physmap + (tsdpa - PHYS_BASE)))[1] = 0x1111;
	((uint64_t *)(physmap + (tsdpa - PHYS_BASE) + PG))[0] = 0x5453443254534432ull; /* TSD2 */
	r |= dmap(STACK1_LO, STACK2_TOP - STACK1_LO, UM_PROT_READ | UM_PROT_WRITE, NULL);
	uint64_t cpa;
	r |= dmap(COMMPAGE, 2 * PG, UM_PROT_READ, &cpa);
	*(uint64_t *)(physmap + (cpa - PHYS_BASE)) = 0x00000000434f4d4dull;  /* "COMM" */
	CHECK(r == 0, "text/data/tsd/stack/commpage mapped (blob %zu bytes)", bl);

	r = ops.uthread_create(AS, &T1);
	CHECK(r == 0, "uthread_create = %ld tid=%d", (long)r, um_skas_uthread_tid(T1));
	struct um_skas_info si;
	um_skas_get_info(&si);
	printf("stub window [%#lx, %#lx), xsave %u bytes, kick signal %u\n", (unsigned long)si.stub_base,
	       (unsigned long)si.stub_end, si.xsave_size, si.kick_signo);

	struct vctx c1 = { .t = T1, .cpu = 0, .id = 1 };
	c1.r.rip = TEXT_VA; c1.r.rsp = STACK1_TOP; c1.r.gs_base = TSD1_VA; c1.r.rflags = 0x202;
	c1.r.r15 = si.gadget_exit; c1.r.r14 = DATA_VA;
	run_loop(&c1);
	pthread_join(vcpu1, NULL);

	CHECK(results[1] == 35, "Darwin write() returned length (%lu)", (unsigned long)results[1]);
	CHECK(results[58] == 0x2b, "cs reported as Darwin USER64_CS (%#lx)", (unsigned long)results[58]);
	CHECK(results[2] == 0x5453443154534431ull && results[3] == 0x1111, "%%gs:0/%%gs:8 read Darwin TSD via gs_base");
	CHECK(results[4] == 1 && results[5] == 78, "error return: CF=%lu rax=%lu (ENOSYS)", (unsigned long)results[4], (unsigned long)results[5]);
	CHECK(results[6] == 0x103, "Mach trap class 1 dispatched");
	CHECK(results[7] == 0x1122, "demand-faulted page holds written value");
	CHECK(results[8] == 0x55, "write after as_protect(R) faulted and completed");
	CHECK(results[9] == 1, "exec fault on RW page resolved by as_protect(RX)");
	CHECK(results[10] == 0, "after as_unmap the page faulted again (fresh zero page)");
	CHECK(results[22] == 0x1234567890abcdefull, "xmm1 preserved across fault round trips");
	CHECK(results[21] == 0x0badc0de, "xmm0 preserved across syscall");
	CHECK(results[11] == 0xbad, "raw Linux getpid via syscall trapped (rax=%#lx, real stub pid %d)", (unsigned long)results[11], spid);
	CHECK(results[12] == 0xbad && have[13], "raw Linux exit_group(42) trapped; task kept running");
	CHECK(results[13] == 0xbad && results[55] == 0x80, "int $0x80 -> SYSCALL imm16=0x80 (did not reach Linux)");
	CHECK(results[14] == 0xbad && results[56] == SI_KERNEL, "int $0x81 -> EXCEPTION SIGSEGV(SI_KERNEL)");
	CHECK(results[15] == 0xbad && results[57] == 1, "vsyscall-page call -> EXCEPTION SIGSYS (seccomp), not executed");
	CHECK(results[16] == 0xbad, "jump into stub exit gadget stayed a trapped syscall");
	CHECK(results[17] == 0x434f4d4d, "commpage at 0x7fffffe00000 readable");
	CHECK(results[18] == 200000, "two Darwin threads incremented shared counter to %lu", (unsigned long)results[18]);
	CHECK(results[30] == 0x77 && results[31] == 0x5453443254534432ull, "thread 2 got its arg and its own TSD");
	CHECK(have[19] && results[19] > 0, "uthread_kick preempted spin loop after %lu iterations", (unsigned long)results[19]);
	CHECK(have[20] && results[20] > 0, "um_skas_kick_cpu preempted spin loop after %lu iterations", (unsigned long)results[20]);
	if (cfg.fault_mode == UM_SKAS_FAULT_PRECISE) {
		CHECK(results[41] == ((UM_PROT_WRITE << 8) | 1), "first heap fault classified W/not-present (%#lx)", (unsigned long)results[41]);
		CHECK(results[50] == ((UM_PROT_READ << 8) | 1), "second page fault classified R/not-present (%#lx)", (unsigned long)results[50]);
		CHECK(results[42] == ((UM_PROT_WRITE << 8) | 0), "fault after protect(R) classified W/present (%#lx)", (unsigned long)results[42]);
		CHECK(results[53] == 0 && results[54] == 0, "bench faults all classified exactly (W=%lu R=%lu mismatches)", (unsigned long)results[53], (unsigned long)results[54]);
	} else {
		CHECK(results[42] == ((UM_PROT_WRITE << 8) | 0) || results[43] == ((UM_PROT_WRITE << 8) | 0), "heuristic: write to RO page classified W/present");
		printf("INFO heuristic: bench write faults reported as non-write: %lu of 2000\n", (unsigned long)results[53]);
	}
	CHECK(results[51] == ((UM_PROT_EXEC << 8) | 0), "exec fault classified X/present (%#lx)", (unsigned long)results[51]);
	printf("INFO interrupt latency kick->uthread_run return: uthread_kick %.1f us, kick_cpu %.1f us\n",
	       interrupt_lat_ns[0] / 1000.0, interrupt_lat_ns[1] / 1000.0);

	bench_asmap();

	CHECK(ops.uthread_destroy(T2) == 0, "uthread_destroy(t2)");
	CHECK(ops.uthread_destroy(T1) == 0, "uthread_destroy(t1)");
	CHECK(ops.as_destroy(AS) == 0, "as_destroy");
	CHECK(pid_gone(spid), "stub pid %d is gone (reaped)", spid);
	pool_settle();
	CHECK(fds_back(fds0), "host fd count back to baseline (%d)", fds0);

	/* destroy order variant: as_destroy while a uthread is still parked/stopped */
	r = ops.as_create(&AS);
	um_uthread_t t;
	r |= ops.uthread_create(AS, &t);
	spid = um_skas_as_pid(AS);
	struct um_uregs rr = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 };
	struct um_uevent ev;
	r |= ops.uthread_run(t, &rr, &ev);  /* text not mapped in this AS: instruction fetch fault */
	CHECK(r == 0 && ev.kind == UM_UEV_FAULT && ev.access == UM_PROT_EXEC && ev.not_present, "fresh AS: fetch fault at %#lx (X, not present)", (unsigned long)ev.addr);
	CHECK(ops.as_destroy(AS) == 0, "as_destroy with live uthread");
	r = ops.uthread_run(t, &rr, &ev);
	CHECK(r == 0 && ev.kind == UM_UEV_DEAD, "uthread_run after as_destroy -> DEAD");
	CHECK(ops.uthread_destroy(t) == 0, "uthread_destroy after as_destroy");
	CHECK(pid_gone(spid), "stub pid %d gone", spid);
	pool_settle();
	CHECK(fds_back(fds0), "host fd count back to baseline");

	/* UM_BOOTEXT_STUB_GONE (TEST ONLY hooks): XNU frees a task's pages once it hears of the death or as_destroy
	   returns, so by then no thread of the stub may run user code (um_stub_threads_gone: every thread a zombie or
	   gone). An ordinary destroy (all uthreads stopped) does not wait; the abnormal ones do. */
	{
		uint64_t spa = alloc_pa(PG);
		static const uint8_t spin[] = { 0xeb, 0xfe };  /* jmp . */
		memcpy(physmap + (spa - PHYS_BASE), spin, sizeof(spin));
		struct um_skas_info g0, g1;
		/* a. a death seen without a wait (fault_error_code's failed wait): the run reports DEAD only after the end */
		r = ops.as_create(&AS);
		r |= ops.uthread_create(AS, &t);
		spid = um_skas_as_pid(AS);
		r |= ops.as_map(AS, TEXT_VA, spa, PG, UM_PROT_READ | UM_PROT_EXEC);
		struct um_uregs gr = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 };
		r |= um_skas_test_ut_mark_dead(t);
		um_skas_get_info(&g0);
		int64_t rd = ops.uthread_run(t, &gr, &ev);
		int gone = um_stub_threads_gone(spid);
		um_skas_get_info(&g1);
		CHECK(r == 0 && rd == 0 && ev.kind == UM_UEV_DEAD && gone && g1.gone_waits[0] == g0.gone_waits[0] + 1,
		      "uthread marked dead: DEAD only after the stub ended (gone %d, run-path waits +%lu)", gone,
		      (unsigned long)(g1.gone_waits[0] - g0.gone_waits[0]));
		CHECK(ops.uthread_destroy(t) == 0 && ops.as_destroy(AS) == 0, "destroy that AS");
		CHECK(um_stub_threads_gone(spid), "no thread of stub %d can run user code after the destroy", spid);
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
		/* b. as_destroy while a uthread spins in user code (another vCPU): waits for the stub's end */
		r = ops.as_create(&AS);
		r |= ops.uthread_create(AS, &t);
		spid = um_skas_as_pid(AS);
		r |= ops.as_map(AS, TEXT_VA, spa, PG, UM_PROT_READ | UM_PROT_EXEC);
		struct busy_ctx gb = { .t = t, .r = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 } };
		pthread_t gt;
		const int st = !r && pthread_create(&gt, NULL, busy_run, &gb) == 0;
		while (st && !atomic_load(&gb.started))
			usleep(1000);
		/* started is set before uthread_run: wait until the run is really in user mode (run_n, up to 5 s) */
		int rn = 0;
		for (int i = 0; st && i < 5000 && (rn = um_skas_test_as_run_n(AS)) < 1; i++)
			usleep(1000);
		CHECK(rn >= 1, "the spinning uthread is in user mode before the destroy (run_n %d)", rn);
		usleep(20000);
		um_skas_get_info(&g0);
		rd = ops.as_destroy(AS);
		gone = um_stub_threads_gone(spid);
		um_skas_get_info(&g1);
		/* the wait for the end is done once, by whichever of as_destroy and the spinning vCPU's run path (which also
		   saw dead) gets there first; the other finds the stub gone and does not count. gone is what matters. */
		CHECK(st && rd == 0 && gone && g1.destroy_running == g0.destroy_running + 1 &&
		      (g1.gone_waits[2] == g0.gone_waits[2] + 1 || g1.gone_waits[0] == g0.gone_waits[0] + 1),
		      "as_destroy with a uthread in user mode returns after the stub ended (gone %d, counted +%lu, waits +%lu, "
		      "run-path waits +%lu)", gone, (unsigned long)(g1.destroy_running - g0.destroy_running),
		      (unsigned long)(g1.gone_waits[2] - g0.gone_waits[2]), (unsigned long)(g1.gone_waits[0] - g0.gone_waits[0]));
		if (st)
			pthread_join(gt, NULL);
		CHECK(st && gb.rc == 0 && gb.ev.kind == UM_UEV_DEAD, "its run ends with DEAD (rc %ld kind %u)", (long)gb.rc, gb.ev.kind);
		CHECK(ops.uthread_destroy(t) == 0, "uthread_destroy after it");
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
		/* b2. the same with the order fixed (TEST ONLY hold, ring mode): the vCPU whose wait ended on the destroy's
		   dead is held where it leaves user mode, and as_destroy reads run_n only after that. The uthread must still
		   be counted then: its stub thread may run user code until the kill lands. */
		um_skas_get_info(&g0);
		if (g0.run_mode == UM_SKAS_RUN_RING) {
			r = ops.as_create(&AS);
			r |= ops.uthread_create(AS, &t);
			spid = um_skas_as_pid(AS);
			r |= ops.as_map(AS, TEXT_VA, spa, PG, UM_PROT_READ | UM_PROT_EXEC);
			struct busy_ctx gh = { .t = t, .r = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 } };
			pthread_t ht;
			const int sh = !r && pthread_create(&ht, NULL, busy_run, &gh) == 0;
			while (sh && !atomic_load(&gh.started))
				usleep(1000);
			rn = 0;
			for (int i = 0; sh && i < 5000 && (rn = um_skas_test_as_run_n(AS)) < 1; i++)
				usleep(1000);
			CHECK(rn >= 1, "held order: the spinning uthread is in user mode before the destroy (run_n %d)", rn);
			usleep(20000);
			const int f0 = um_skas_test_dead_exit_fired();
			um_skas_test_dead_exit_hold(100);
			um_skas_get_info(&g0);
			rd = ops.as_destroy(AS);
			gone = um_stub_threads_gone(spid);
			um_skas_get_info(&g1);
			const int held = um_skas_test_dead_exit_fired() - f0;
			um_skas_test_dead_exit_hold(0);
			CHECK(sh && rd == 0 && held == 1 && gone && g1.destroy_running == g0.destroy_running + 1 &&
			      g1.gone_waits[2] == g0.gone_waits[2] + 1,
			      "held order: a vCPU that saw the destroy's dead stays counted, as_destroy returns after the stub ended "
			      "(held %d, gone %d, counted +%lu, waits +%lu)", held, gone,
			      (unsigned long)(g1.destroy_running - g0.destroy_running), (unsigned long)(g1.gone_waits[2] - g0.gone_waits[2]));
			if (sh)
				pthread_join(ht, NULL);
			CHECK(sh && gh.rc == 0 && gh.ev.kind == UM_UEV_DEAD, "held order: its run ends with DEAD (rc %ld kind %u)",
			      (long)gh.rc, gh.ev.kind);
			CHECK(ops.uthread_destroy(t) == 0, "uthread_destroy after it");
			CHECK(pid_gone(spid), "stub pid %d gone", spid);
			pool_settle();
		} else {
			printf("SKIP held order case: ring run mode only\n");
		}
		/* c. as_destroy of a task killed by a path that did not wait (the write tracker): waits too */
		r = ops.as_create(&AS);
		r |= ops.uthread_create(AS, &t);
		spid = um_skas_as_pid(AS);
		r |= um_skas_test_as_mark_dead(AS);
		um_skas_get_info(&g0);
		rd = ops.as_destroy(AS);
		gone = um_stub_threads_gone(spid);
		um_skas_get_info(&g1);
		CHECK(r == 0 && rd == 0 && gone && g1.destroy_dead == g0.destroy_dead + 1 && g1.gone_waits[2] == g0.gone_waits[2] + 1,
		      "as_destroy of a dead task whose stub was not gone returns after its end (gone %d, counted +%lu)", gone,
		      (unsigned long)(g1.destroy_dead - g0.destroy_dead));
		CHECK(ops.uthread_destroy(t) == 0, "uthread_destroy after it");
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
		/* d. an ordinary destroy (the uthread stopped in the kernel) does not wait */
		r = ops.as_create(&AS);
		r |= ops.uthread_create(AS, &t);
		spid = um_skas_as_pid(AS);
		r |= ops.uthread_run(t, &gr, &ev);   /* text not mapped: a fetch fault, then the uthread is stopped */
		um_skas_get_info(&g0);
		rd = ops.as_destroy(AS);
		um_skas_get_info(&g1);
		CHECK(r == 0 && rd == 0 && g1.destroy_running == g0.destroy_running && g1.destroy_dead == g0.destroy_dead &&
		      g1.gone_waits[2] == g0.gone_waits[2], "ordinary as_destroy: no wait, nothing counted");
		CHECK(ops.uthread_destroy(t) == 0, "uthread_destroy after it");
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
		CHECK(fds_back(fds0), "host fd count back to baseline");
	}

	/* stale handles: a destroyed handle must never reach the next address space or thread, even when
	   malloc hands the freed memory to the new objects */
	{
		um_as_t old_as = AS;
		um_uthread_t old_t = t;
		struct um_skas_info s0, s1;
		um_skas_get_info(&s0);
		r = ops.as_create(&AS);
		r |= ops.uthread_create(AS, &t);
		CHECK(r == 0 && AS != old_as && t != old_t, "new handles differ from the destroyed ones (%#lx/%#lx)",
		      (unsigned long)AS, (unsigned long)t);
		CHECK(ops.as_map(old_as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC) == -22, "as_map on a destroyed AS handle -> EINVAL");
		CHECK(ops.as_destroy(old_as) == -22, "as_destroy twice -> EINVAL");
		CHECK(ops.uthread_destroy(old_t) == -22, "uthread_destroy twice -> EINVAL");
		r = ops.uthread_run(old_t, &rr, &ev);
		CHECK(r == -22, "uthread_run on a destroyed uthread handle -> EINVAL");
		um_skas_get_info(&s1);
		CHECK(s1.stale_handles - s0.stale_handles == 4, "4 stale-handle calls counted (%lu)", (unsigned long)(s1.stale_handles - s0.stale_handles));
		rr = (struct um_uregs){ .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 };
		r = ops.uthread_run(t, &rr, &ev);
		CHECK(r == 0 && ev.kind == UM_UEV_FAULT && ev.addr == TEXT_VA && ev.not_present,
		      "new AS untouched by the stale as_map: fetch fault at %#lx", (unsigned long)ev.addr);
		/* handle slots come back only after HT_QUAR (4096) later frees, with the next generation: once a new
		   uthread holds the destroyed handle's slot, the old handle still fails */
		{
			um_uthread_t u = 0;
			int n = 0, same = 0;
			while (n < 2 * 4096 + 64) {
				if (ops.uthread_create(AS, &u))
					break;
				n++;
				if ((uint32_t)u == (uint32_t)old_t) {
					same = 1;
					break;
				}
				ops.uthread_destroy(u);
			}
			CHECK(same && u != old_t && n > 3000, "the destroyed uthread's slot came back after %d creates", n);
			if (same) {
				CHECK(ops.uthread_destroy(old_t) == -22, "the old handle on the reused slot -> EINVAL");
				ops.uthread_destroy(u);
			}
		}
		/* the free FIFO threaded through the slots (prom13): FIFO order, the quarantine length to the create, and
		   no slot handed out twice over more frees than there are slots (the old ring's wrap-around point) */
		{
			enum { QUAR = 4096, NS = 65536, K = 8, W = 64 };
			struct um_skas_info hi;
			um_uthread_t u = 0, k8[K], win[W];
			uint32_t ks[K];
			int ok = 1, n = 0, at[K], seen = 0, order = 0;
			uint32_t ahead = 0;
			/* the skas-pool thread also takes uthread slots (each pooled address space has its first uthread):
			   one refill between the 'ahead' read and the creates below shifts the count. So start with the pool
			   full (no refill in flight), and redo the case once if the pool still moved during it. */
			for (int attempt = 0; attempt < 2; attempt++) {
				ok = 1;
				n = 0;
				seen = 0;
				pool_settle();
				um_skas_get_info(&hi);
				const uint32_t ready0 = hi.pool_ready, want0 = hi.pool_want;
				/* fill the quarantine: below QUAR waiting, a create takes a fresh slot and the free adds one */
				while (hi.ht_ut_free < QUAR && n++ < 2 * QUAR && ops.uthread_create(AS, &u) == 0) {
					ops.uthread_destroy(u);
					um_skas_get_info(&hi);
				}
				for (int i = 0; i < K && ok; i++) {
					ok = ops.uthread_create(AS, &k8[i]) == 0;
					ks[i] = (uint32_t)k8[i];
				}
				um_skas_get_info(&hi);
				ahead = hi.ht_ut_free;   /* waiting in front of k8[0] once the K frees below are queued */
				for (int i = 0; i < K && ok; i++)
					ops.uthread_destroy(k8[i]);
				/* every create now pops (QUAR or more waiting) and every free queues behind: k8[0] comes back
				   at create ahead + 1, then k8[1..] at the creates right after it */
				for (n = 1; ok && seen < K && n <= (int)ahead + 2 * K; n++) {
					if (ops.uthread_create(AS, &u)) {
						ok = 0;
						break;
					}
					if (seen < K && (uint32_t)u == ks[seen])
						at[seen++] = n;
					ops.uthread_destroy(u);
				}
				order = seen == K;
				for (int i = 1; i < K && order; i++)
					order = at[i] == at[i - 1] + 1;
				um_skas_get_info(&hi);
				const int moved = hi.pool_ready != ready0 || hi.pool_want != want0;
				if (!moved || (ok && order && at[0] == (int)ahead + 1))
					break;
				printf("  quarantine case: the pool moved during it (ready %u -> %u), redone once\n", ready0,
				       hi.pool_ready);
			}
			CHECK(ok && order, "freed slots come back in FIFO order (%d of %d, consecutive creates)", seen, K);
			CHECK(ok && seen && ahead >= QUAR - K && at[0] == (int)ahead + 1,
			      "quarantine: the first freed slot came back at create %d with %u waiting in front (>= %d)",
			      seen ? at[0] : -1, ahead, QUAR - K);
			/* W live at a time, oldest freed first, for more frees than there are slots: no slot twice among the
			   live ones, and the touched part (fresh) stays at about live + QUAR */
			um_skas_get_info(&hi);
			const uint32_t f0 = hi.ht_ut_fresh;
			int dup = 0, made = 0;
			for (int i = 0; i < W && ok; i++, made++)
				ok = ops.uthread_create(AS, &win[i]) == 0;
			for (int i = 0; ok && !dup && i < NS + 4 * QUAR; i++) {
				const int o = i % W;
				ops.uthread_destroy(win[o]);
				if (ops.uthread_create(AS, &win[o])) {
					ok = 0;
					break;
				}
				made++;
				for (int j = 0; j < W; j++)
					if (j != o && (uint32_t)win[j] == (uint32_t)win[o])
						dup = 1;
			}
			um_skas_get_info(&hi);
			CHECK(ok && !dup && hi.ht_ut_fresh <= f0 + W + 1,
			      "%d creates with %d live, over %d frees: no slot handed out twice, slots touched %u -> %u",
			      made, W, made - W, f0, hi.ht_ut_fresh);
			for (int i = 0; i < W; i++)
				ops.uthread_destroy(win[i]);
		}
		/* two uthread_run calls on one uthread at once: the second is refused (it would share the tracer's
		   regs/event buffers with the first, so one caller would see the other's registers) */
		uint64_t lpa = alloc_pa(PG);
		static const uint8_t loop[] = { 0xeb, 0xfe };  /* jmp . */
		memcpy(physmap + (lpa - PHYS_BASE), loop, sizeof(loop));
		CHECK(ops.as_map(AS, TEXT_VA, lpa, PG, UM_PROT_READ | UM_PROT_EXEC) == 0, "map a spin loop in the new AS");
		struct busy_ctx bc = { .t = t, .r = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 } };
		pthread_t bt;
		pthread_create(&bt, NULL, busy_run, &bc);
		while (!atomic_load(&bc.started))
			usleep(1000);
		usleep(20000);
		struct um_uregs r2 = { .rip = TEXT_VA, .rsp = STACK1_TOP, .rflags = 0x202 };
		r = ops.uthread_run(t, &r2, &ev);
		um_skas_get_info(&s1);
		CHECK(r == -16 && s1.busy_runs == 1, "concurrent uthread_run on one uthread refused with EBUSY (r=%ld)", (long)r);
		ops.uthread_kick(t);
		pthread_join(bt, NULL);
		CHECK(bc.rc == 0 && bc.ev.kind == UM_UEV_INTERRUPT && bc.r.rip == TEXT_VA, "first run still ends normally (interrupt at the loop)");
		spid = um_skas_as_pid(AS);
		CHECK(ops.uthread_destroy(t) == 0 && ops.as_destroy(AS) == 0, "destroy the new AS");
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
	}

	/* mailbox completion sequence (prom13): a batch is complete only when its own completion arrives. An extra
	   completion byte (as an earlier batch could have left one) must not let as_map / as_protect / as_unmap return
	   before the stub has applied them: else the stub keeps a mapping the kernel believes is gone or read-only,
	   and the page's next owner (another task) shares it. One extra byte is injected before the first op and
	   after each op; each op's check of the stub's view (process_vm_readv / writev) follows its injection. */
	{
		struct um_skas_info q0, q1;
		um_skas_get_info(&q0);
		CHECK(q0.mb_seq_skips == 0 && q0.mb_seq_fails == 0,
		      "no completion byte ignored and no sequence violation in all the tests above (%lu, %lu)",
		      (unsigned long)q0.mb_seq_skips, (unsigned long)q0.mb_seq_fails);
		r = ops.as_create(&AS);
		spid = um_skas_as_pid(AS);
		int xr = r ? (int)r : um_skas_test_extra_byte(AS);
		if (cfg.mm_mode == UM_SKAS_MM_PTRACE) {
			CHECK(xr == -ENOTSUP, "extra completion byte: not applicable in ptrace mm mode (%d)", xr);
		} else {
			enum { ROUNDS = 300 };
			const uint64_t va = 0x600000000ull, pa = alloc_pa(PG);
			uint8_t *pg = physmap + (pa - PHYS_BASE);
			int inj = xr == 0, bad_map = 0, bad_prot = 0, bad_unmap = 0, leak = 0, errs = 0, ev_rounds = 0;
			/* the map check reads the stub's view under the task's lock: a background trim or eviction is then
			   either not started or done (with evicted set), never half done. XNU_UM_TEST_XB_NOLOCK=1: the old
			   unlocked check; XNU_UM_TEST_TRIM_HOLD_US: hold every trim / eviction (widens that window) */
			const char *nle = getenv("XNU_UM_TEST_XB_NOLOCK"), *the = getenv("XNU_UM_TEST_TRIM_HOLD_US");
			const int xb_lock = !(nle && atoi(nle) > 0);
			const char *tle = getenv("XNU_UM_TEST_XB_TRIMLOOP");
			pthread_t xb_th;
			const int xb_tl = tle && atoi(tle) > 0 && pthread_create(&xb_th, NULL, xb_trim_loop, &AS) == 0;
			um_skas_test_trim_hold(the ? (uint32_t)atoi(the) : 0);
			for (int i = 0; i < ROUNDS && inj; i++) {
				uint64_t v = 0x1111111111111111ull * (uint64_t)(i % 15 + 1), got = 0;
				memcpy(pg, &v, 8);
				struct iovec l = { &got, 8 }, rv = { (void *)(uintptr_t)va, 8 };
				/* Each op meets the byte left by the injection before it. In ring mode the op is queued for the
				   pool uthread's resume (P-PERF3); the next injection's batch applies the queue first (as any
				   resume would), so each check follows one injection. */
				/* map: readable through the stub */
				errs += ops.as_map(AS, va, pa, PG, UM_PROT_READ | UM_PROT_WRITE) != 0;
				inj &= um_skas_test_extra_byte(AS) == 0;
				/* P-PT2 (XNU_UM_SKAS_PTEVICT): an idle task's maps go to the shadow only until it runs again */
				if (xb_lock)
					um_skas_test_as_lock(AS, 1);
				if (process_vm_readv(spid, &l, 1, &rv, 1, 0) != 8 || got != v)
					*(um_skas_pt_evicted(AS) == 1 ? &ev_rounds : &bad_map) += 1;
				if (xb_lock)
					um_skas_test_as_lock(AS, 0);
				/* protect to read-only: no write through the stub */
				errs += ops.as_protect(AS, va, PG, UM_PROT_READ) != 0;
				inj &= um_skas_test_extra_byte(AS) == 0;
				uint64_t w = ~v;
				struct iovec wl = { &w, 8 };
				if (process_vm_writev(spid, &wl, 1, &rv, 1, 0) >= 0 || errno != EFAULT)
					bad_prot++;
				/* unmap, then the page gets a new owner: the old address must not reach it */
				errs += ops.as_unmap(AS, va, PG) != 0;
				inj &= um_skas_test_extra_byte(AS) == 0;
				const uint64_t secret = 0x5ec2e75ec2e75ec2ull ^ (uint64_t)i;
				memcpy(pg, &secret, 8);
				got = 0;
				ssize_t k = process_vm_readv(spid, &l, 1, &rv, 1, 0);
				if (k >= 0 || errno != EFAULT)
					bad_unmap++;
				if (k == 8 && got == secret)
					leak++;
			}
			if (xb_tl) {
				atomic_store(&xb_trim_stop, 1);
				pthread_join(xb_th, NULL);
				printf("extra-byte check: %lu trims ran alongside (XNU_UM_TEST_XB_TRIMLOOP)\n", atomic_load(&xb_trims));
			}
			um_skas_test_trim_hold(0);
			memset(pg, 0, PG);
			um_skas_get_info(&q1);
			const uint64_t sk = q1.mb_seq_skips - q0.mb_seq_skips;
			CHECK(inj && !errs, "extra completion bytes injected before %d maps, protects and unmaps (%d op errors)",
			      ROUNDS, errs);
			CHECK(!bad_map, "as_map with an extra byte: the stub has the page when it returns (%d of %d missing; "
			      "%d rounds evicted, shadow only; check %s)", bad_map, ROUNDS, ev_rounds, xb_lock ? "locked" : "unlocked");
			CHECK(!bad_prot, "as_protect(R) with an extra byte: the stub cannot write it when it returns (%d of %d writable)",
			      bad_prot, ROUNDS);
			CHECK(!bad_unmap && !leak, "as_unmap with an extra byte: the old address reaches nothing when it returns, "
			      "the page's next contents stay unseen (%d of %d still mapped, %d leaked)", bad_unmap, ROUNDS, leak);
			CHECK(sk <= 3 * ROUNDS + 1 && q1.mb_seq_fails == q0.mb_seq_fails && q1.stub_op_kills == q0.stub_op_kills &&
			      um_skas_as_pid(AS) == spid && !kill(spid, 0),
			      "no violation, no task kill, the task lives (%lu bytes skipped while its stub was busy)", (unsigned long)sk);
		}
		CHECK(ops.as_destroy(AS) == 0, "destroy the AS");
		CHECK(pid_gone(spid), "stub pid %d gone", spid);
		pool_settle();
		um_skas_get_info(&q1);
		const uint64_t want = cfg.mm_mode == UM_SKAS_MM_PTRACE ? 0 : 3 * 300 + 1;
		CHECK(q0.mb_extra_bytes == 0 && q1.mb_extra_bytes - q0.mb_extra_bytes == want,
		      "extra completion bytes counted exactly at teardown: %lu (want %lu; %lu before this test)",
		      (unsigned long)(q1.mb_extra_bytes - q0.mb_extra_bytes), (unsigned long)want, (unsigned long)q0.mb_extra_bytes);
		CHECK(fds_back(fds0), "host fd count back to baseline (%d)", fds0);
	}

	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
