/*
 * P-PT1 page-table trim, engine side (XNU_UM_SKAS_PTTRIM; set here to an hour so only the explicit trims run):
 *   - a task with RAM pages in 64 separate 2 MiB regions, a DAX run over two extents, slide-window pages, a GPU-window
 *     page and a PROT_NONE page, all touched (page tables filled): um_skas_pt_trim frees its page tables (VmPTE drops)
 *     and keeps the GPU run
 *   - the stub's mappings below the stub window are the same afterwards (ranges, permissions, offsets), every page
 *     reads what it read before (RAM, both DAX extents, slide window), and a kernel write shows
 *   - the task runs again without any event for the trimmed pages (code and stack pages refault on the host)
 *   - a page the kernel unmaps after a trim stays unmapped through the next trim
 *   - race: a thread trims the task in a loop while the task loops (load/store in two regions, syscall) 20000 times:
 *     trims both happen and back off (-EBUSY), the task never sees a fault, its counter is exact
 *   - P-PT2 eviction (XNU_UM_SKAS_PTEVICT set to two hours here): um_skas_pt_evict unmaps every run but the GPU one;
 *     a resume maps them all again first (same maps, the task's store lands), so does a kernel op (which then
 *     applies), and the same race with evictions instead of trims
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
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (256ull << 20)
#define SW_PA     0x1840000000ull
#define SW_SIZE   (16ull << 20)
#define SW_OFF    PHYS_SIZE
#define DX_PA     0x1000000000ull
#define DX_SIZE   (1ull << 30)
#define EXT_PA    (DX_PA + (2ull << 20))
#define EXT_PG    32                     /* two extents of 32 pages, contiguous in pa (one shadow run) */
#define GW_PA     0x1900000000ull
#define GW_SIZE   (2ull << 20)
#define PG        4096ull
#define NREG      64
#define TEXT_VA   0x100000000ull
#define RAM_VA    0x200000000ull         /* + i * 2 MiB: one page each */
#define DAX_VA    0x300000000ull
#define SL_VA     0x380000000ull
#define GPU_VA    0x3c0000000ull
#define NONE_VA   0x3e0000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures, g_fd;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
/* a race test's coverage (did the interleaving it is about happen at all?): reported apart from FAIL, not a failure */
static int notcovered;
#define COVER(c, ...) do { if (c) printf("PASS "); else { printf("NOTCOVERED "); notcovered++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
#define RACE_COVER_S 10.0   /* past the fixed loop count, a race test keeps going until covered, at most this long */

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}
static uint32_t cpu_self(void) { return 0; }

static int lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left)
{
	if (pa < EXT_PA || pa - EXT_PA >= 2 * EXT_PG * PG || !len)
		return -1;
	uint64_t x = (pa - EXT_PA) / (EXT_PG * PG);     /* extent 0 or 1 */
	uint64_t end = EXT_PA + (x + 1) * EXT_PG * PG;
	*fd = g_fd;
	*foff = pa - EXT_PA;
	*id = x + 1;
	*left = end - pa;
	return 0;
}

static long vm_pte_kb(pid_t pid)
{
	char p[64], line[256];
	snprintf(p, sizeof(p), "/proc/%d/status", pid);
	FILE *f = fopen(p, "r");
	long kb = -1;
	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, "VmPTE:", 6))
			kb = strtol(line + 6, NULL, 10);
	if (f)
		fclose(f);
	return kb;
}

/* the mappings below hi as "start-end perms offset inode" lines, adjacent compatible VMAs merged */
static size_t maps_sig(pid_t pid, uint64_t hi, char *out, size_t cap)
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	FILE *f = fopen(p, "r");
	size_t n = 0;
	unsigned long ps = 0, pe = 0, po = 0, pin = 0;
	char pp[8] = "";
	int have = 0;
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long s, e, off, in;
		unsigned maj, mn;
		char perm[8];
		if (sscanf(line, "%lx-%lx %7s %lx %x:%x %lu", &s, &e, perm, &off, &maj, &mn, &in) != 7 || s >= hi)
			continue;
		if (have && s == pe && !strcmp(perm, pp) && in == pin && off == po + (pe - ps)) {
			pe = e;
			continue;
		}
		if (have)
			n += (size_t)snprintf(out + n, n < cap ? cap - n : 0, "%lx-%lx %s %lx %lu\n", ps, pe, pp, po, pin);
		ps = s; pe = e; po = off; pin = in;
		snprintf(pp, sizeof(pp), "%s", perm);
		have = 1;
	}
	if (have)
		n += (size_t)snprintf(out + n, n < cap ? cap - n : 0, "%lx-%lx %s %lx %lu\n", ps, pe, pp, po, pin);
	if (f)
		fclose(f);
	return n;
}

static int rd_stub(pid_t pid, uint64_t va, void *buf, size_t len)
{
	struct iovec l = { buf, len }, r = { (void *)(uintptr_t)va, len };
	return process_vm_readv(pid, &l, 1, &r, 1, 0) == (ssize_t)len ? 0 : -errno;
}

/* read the first 8 bytes of every page; 1 if all match the expected bytes */
static int check_all(pid_t pid, const uint8_t *physmap, const uint8_t *gpu)
{
	int ok = 1;
	uint8_t b[8];
	for (int i = 0; i < NREG; i++)
		ok &= rd_stub(pid, RAM_VA + i * (2ull << 20), b, 8) == 0 && !memcmp(b, physmap + (16 + i) * PG, 8);
	for (int i = 0; i < 2 * EXT_PG; i++)
		ok &= rd_stub(pid, DAX_VA + i * PG, b, 8) == 0 && b[0] == (uint8_t)(0xa0 + i) && b[7] == (uint8_t)(0xa0 + i);
	for (int i = 0; i < 16; i++)
		ok &= rd_stub(pid, SL_VA + i * PG, b, 8) == 0 && !memcmp(b, physmap + SW_OFF + i * PG, 8);
	ok &= rd_stub(pid, GPU_VA, b, 8) == 0 && !memcmp(b, gpu, 8);
	return ok;
}

static um_as_t g_as;
static _Atomic int g_stop, g_evict;
static _Atomic long g_done, g_busy;

static void *trimmer(void *arg)
{
	(void)arg;
	while (!atomic_load(&g_stop)) {
		int r = atomic_load(&g_evict) ? um_skas_pt_evict(g_as) : um_skas_pt_trim(g_as);
		if (r > 0)
			atomic_fetch_add(&g_done, 1);
		else if (r == -EBUSY)
			atomic_fetch_add(&g_busy, 1);
	}
	return NULL;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	setenv("XNU_UM_SKAS_PTTRIM", "3600", 1);
	setenv("XNU_UM_SKAS_PTEVICT", "7200", 1);
	g_fd = memfd_create("daxfile", MFD_CLOEXEC);   /* the "host file" of both extents */
	if (g_fd < 0) { perror("memfd_create"); return 2; }
	for (int i = 0; i < 2 * EXT_PG; i++) {
		uint8_t pg[PG];
		memset(pg, 0xa0 + i, PG);
		if (pwrite(g_fd, pg, PG, (off_t)(i * PG)) != (ssize_t)PG) { perror("pwrite"); return 2; }
	}
	int mfd = memfd_create("physmem", MFD_CLOEXEC), gfd = memfd_create("gpu", MFD_CLOEXEC);
	if (mfd < 0 || gfd < 0 || ftruncate(mfd, PHYS_SIZE + SW_SIZE) < 0 || ftruncate(gfd, GW_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE + SW_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	uint8_t *gpu = mmap(NULL, GW_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
	if (physmap == MAP_FAILED || gpu == MAP_FAILED) { perror("mmap"); return 2; }
	for (int i = 0; i < NREG + 16; i++)
		memset(physmap + i * PG, 0x10 + i, PG);
	for (int i = 0; i < 16; i++)
		memset(physmap + SW_OFF + i * PG, 0x50 + i, PG);
	memset(gpu, 0x77, PG);

	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	um_skas_set_gpu(GW_PA, GW_SIZE, gfd);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install with XNU_UM_SKAS_PTTRIM=3600");
	um_skas_set_dax(DX_PA, DX_SIZE, lookup);
	um_skas_set_slide(SW_PA, SW_SIZE, SW_OFF);
	struct um_skas_info si;
	um_skas_get_info(&si);
	CHECK(si.pt_on == 1 && si.pt_ev_on == 1, "page-table trim and VMA eviction on");
	um_as_t as;
	CHECK(ops.as_create(&as) == 0, "as_create");
	pid_t pid = um_skas_as_pid(as);

	/* code: mov %rax,(%rdi); ud2 at TEXT_VA (RAM page 0); stack RAM pages 1..4 */
	static const uint8_t code[] = { 0x48, 0x89, 0x07, 0x0f, 0x0b };
	memcpy(physmap, code, sizeof(code));
	int64_t r = ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	for (int i = 0; i < NREG; i++)
		r |= ops.as_map(as, RAM_VA + i * (2ull << 20), PHYS_BASE + (16 + i) * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	for (int i = 0; i < 2 * EXT_PG; i++)       /* shuffled: even pages first */
		r |= ops.as_map(as, DAX_VA + (uint64_t)((i * 2 + (i >= EXT_PG)) % (2 * EXT_PG)) * PG,
				EXT_PA + (uint64_t)((i * 2 + (i >= EXT_PG)) % (2 * EXT_PG)) * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, SL_VA, SW_PA, 16 * PG, UM_PROT_READ);
	r |= ops.as_map(as, GPU_VA, GW_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, NONE_VA, PHYS_BASE + 8 * PG, PG, UM_PROT_READ);
	r |= ops.as_protect(as, NONE_VA, PG, 0);
	CHECK(r == 0, "%d RAM regions, 2 DAX extents (%d pages), 16 slide pages, a GPU page, a PROT_NONE page mapped",
	      NREG, 2 * EXT_PG);
	CHECK(check_all(pid, physmap, gpu), "every page reads its bytes (page tables filled)");
	static char sig0[1 << 16], sig1[1 << 16];
	size_t l0 = maps_sig(pid, STACK_TOP, sig0, sizeof(sig0));
	long pte0 = vm_pte_kb(pid);

	um_skas_get_info(&si);
	uint64_t sk0 = si.pt_skipped;
	int n = um_skas_pt_trim(as);
	long pte1 = vm_pte_kb(pid);
	size_t l1 = maps_sig(pid, STACK_TOP, sig1, sizeof(sig1));
	um_skas_get_info(&si);
	CHECK(n > 0 && pte1 >= 0 && pte0 - pte1 >= NREG * 4 - 16,
	      "trim: %d runs remapped, VmPTE %ld -> %ld kB", n, pte0, pte1);
	CHECK(si.pt_skipped - sk0 == 1 && si.pt_trims >= 1, "the GPU run is kept (%lu kept), %lu trims",
	      (unsigned long)(si.pt_skipped - sk0), (unsigned long)si.pt_trims);
	CHECK(l0 == l1 && l0 > 0 && !memcmp(sig0, sig1, l0), "the stub's mappings are the same after the trim (%zu bytes of maps)", l0);
	if (l0 != l1 || memcmp(sig0, sig1, l0))
		printf("before:\n%s\nafter:\n%s\n", sig0, sig1);
	physmap[(16 + 5) * PG] = 0xee;
	CHECK(check_all(pid, physmap, gpu), "every page reads its bytes after the trim, a kernel write shows");

	/* the task runs: code and stack pages refault on the host, no event for them */
	um_uthread_t t;
	r = ops.uthread_create(as, &t);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = RAM_VA + 7 * (2ull << 20) + 64; regs.rax = 0x1122334455667788ull;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	n = um_skas_pt_trim(as);
	int64_t rr = ops.uthread_run(t, &regs, &ev);
	uint64_t got;
	memcpy(&got, physmap + (16 + 7) * PG + 64, 8);
	CHECK(r == 0 && n > 0 && rr == 0 && ev.kind == UM_UEV_EXCEPTION && regs.rip == TEXT_VA + 3 && got == 0x1122334455667788ull,
	      "after a trim the task runs to its ud2 (kind %u, rip %#lx), its store reached RAM", ev.kind, (unsigned long)regs.rip);

	/* race: trims in a loop on another thread while the task loops through a syscall */
	static const uint8_t loop[] = { 0x48, 0x8b, 0x07, 0x48, 0xff, 0xc0, 0x48, 0x89, 0x07,  /* mov (%rdi),%rax; inc; mov back */
					0x48, 0x8b, 0x1e, 0xb8, 0x14, 0x00, 0x00, 0x02,        /* mov (%rsi),%rbx; mov $0x2000014,%eax */
					0x0f, 0x05, 0xeb, 0xeb };                              /* syscall; jmp */
	memcpy(physmap + 64, loop, sizeof(loop));
	memset(physmap + (16 + 9) * PG + 128, 0, 8);
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA + 64; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = RAM_VA + 9 * (2ull << 20) + 128; regs.rsi = DAX_VA + 40 * PG;
	g_as = as;
	pthread_t tt;
	pthread_create(&tt, NULL, trimmer, NULL);
	int bad = 0, iters = 20000, loops = 0;
	double t0 = now_s();
	for (int i = 0; !bad && (i < iters || ((atomic_load(&g_done) == 0 || atomic_load(&g_busy) == 0) && now_s() - t0 < RACE_COVER_S));
	     i++) {
		loops = i + 1;
		memset(&ev, 0, sizeof(ev));
		rr = ops.uthread_run(t, &regs, &ev);
		uint64_t c;
		memcpy(&c, physmap + (16 + 9) * PG + 128, 8);
		if (rr || ev.kind != UM_UEV_SYSCALL || c != (uint64_t)i + 1 || regs.rbx != 0xc8c8c8c8c8c8c8c8ull) {
			printf("  iteration %d: rc %ld kind %u signo %d code %d esr %#lx counter %lu rbx %#lx addr %#lx\n", i, (long)rr, ev.kind, ev.host_signo, ev.host_code, (unsigned long)ev.esr,
			       (unsigned long)c, (unsigned long)regs.rbx, (unsigned long)ev.addr);
			bad = 1;
		}
	}
	atomic_store(&g_stop, 1);
	pthread_join(tt, NULL);
	CHECK(!bad, "race: %d task loops with trims in parallel: no fault, exact counter (%ld trims done, %ld backed off)",
	      loops, atomic_load(&g_done), atomic_load(&g_busy));
	COVER(atomic_load(&g_done) > 0 && atomic_load(&g_busy) > 0,
	      "race covered: at least one trim done and one backed off (%d loops, %.1f s)", loops, now_s() - t0);

	/* a kernel unmap after a trim survives the next trim */
	r = ops.as_unmap(as, RAM_VA + 3 * (2ull << 20), PG);
	n = um_skas_pt_trim(as);
	uint8_t b[8];
	CHECK(r == 0 && n > 0 && rd_stub(pid, RAM_VA + 3 * (2ull << 20), b, 8) == -EFAULT &&
	      rd_stub(pid, RAM_VA + 4 * (2ull << 20), b, 8) == 0 && b[0] == 0x10 + 16 + 4,
	      "a page unmapped after a trim stays unmapped through the next one, its neighbour maps");

	/* P-PT2: eviction */
	l0 = maps_sig(pid, STACK_TOP, sig0, sizeof(sig0));
	n = um_skas_pt_evict(as);
	l1 = maps_sig(pid, STACK_TOP, sig1, sizeof(sig1));
	long pte2 = vm_pte_kb(pid);
	CHECK(n > 0 && um_skas_pt_evicted(as) == 1 && rd_stub(pid, RAM_VA + 4 * (2ull << 20), b, 8) == -EFAULT &&
	      rd_stub(pid, DAX_VA, b, 8) == -EFAULT && rd_stub(pid, SL_VA, b, 8) == -EFAULT && rd_stub(pid, GPU_VA, b, 8) == 0,
	      "evict: %d runs unmapped, the GPU run stays (maps %zu -> %zu bytes, VmPTE %ld kB)", n, l0, l1, pte2);
	CHECK(um_skas_pt_evict(as) == 0 && um_skas_pt_trim(as) == 0, "evicting or trimming an evicted task does nothing");
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = RAM_VA + 10 * (2ull << 20) + 64; regs.rax = 0x5566778899aabbccull;
	memset(&ev, 0, sizeof(ev));
	rr = ops.uthread_run(t, &regs, &ev);
	memcpy(&got, physmap + (16 + 10) * PG + 64, 8);
	l1 = maps_sig(pid, STACK_TOP, sig1, sizeof(sig1));
	CHECK(rr == 0 && ev.kind == UM_UEV_EXCEPTION && regs.rip == TEXT_VA + 3 && got == 0x5566778899aabbccull &&
	      um_skas_pt_evicted(as) == 0 && l0 == l1 && !memcmp(sig0, sig1, l0),
	      "a resume restores the task first: same maps, it runs to its ud2, its store reached RAM");
	n = um_skas_pt_evict(as);
	r = ops.as_unmap(as, RAM_VA + 5 * (2ull << 20), PG);
	int ev1 = um_skas_pt_evicted(as);
	um_skas_pt_trim(as);   /* ring mode queues the op for the resume (P-PERF3): a trim applies the queue first */
	CHECK(n > 0 && r == 0 && ev1 == 0 && rd_stub(pid, RAM_VA + 5 * (2ull << 20), b, 8) == -EFAULT &&
	      rd_stub(pid, RAM_VA + 6 * (2ull << 20), b, 8) == 0 && b[0] == 0x10 + 16 + 6 &&
	      rd_stub(pid, DAX_VA + 3 * PG, b, 8) == 0 && b[0] == 0xa3,
	      "a kernel op on an evicted task restores it first, then applies (the page is unmapped, its neighbours map)");
	n = um_skas_pt_evict(as);
	r = ops.as_protect(as, NONE_VA, PG, UM_PROT_READ);
	ev1 = um_skas_pt_evicted(as);
	um_skas_pt_trim(as);
	CHECK(n > 0 && r == 0 && ev1 == 0 && rd_stub(pid, NONE_VA, b, 8) == 0 && b[0] == 0x10 + 8,
	      "an as_protect on an evicted task: restored, then the protect applies (PROT_NONE page readable)");
	memset(physmap + (16 + 9) * PG + 128, 0, 8);
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA + 64; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = RAM_VA + 9 * (2ull << 20) + 128; regs.rsi = DAX_VA + 40 * PG;
	atomic_store(&g_stop, 0);
	atomic_store(&g_done, 0);
	atomic_store(&g_busy, 0);
	atomic_store(&g_evict, 1);
	um_skas_get_info(&si);
	uint64_t rs0 = si.pt_restores;
	pthread_create(&tt, NULL, trimmer, NULL);
	bad = 0;
	t0 = now_s();
	uint64_t rs1 = rs0;   /* restores so far, read every 64 loops past the fixed count */
	for (int i = 0; !bad && (i < iters || ((atomic_load(&g_done) == 0 || atomic_load(&g_busy) == 0 || rs1 <= rs0) &&
	                                       now_s() - t0 < RACE_COVER_S));
	     i++) {
		loops = i + 1;
		if (i >= iters && ((i - iters) & 63) == 0) {
			um_skas_get_info(&si);
			rs1 = si.pt_restores;
		}
		memset(&ev, 0, sizeof(ev));
		rr = ops.uthread_run(t, &regs, &ev);
		uint64_t c;
		memcpy(&c, physmap + (16 + 9) * PG + 128, 8);
		if (rr || ev.kind != UM_UEV_SYSCALL || c != (uint64_t)i + 1 || regs.rbx != 0xc8c8c8c8c8c8c8c8ull) {
			printf("  iteration %d: rc %ld kind %u signo %d code %d counter %lu rbx %#lx addr %#lx\n", i, (long)rr, ev.kind,
			       ev.host_signo, ev.host_code, (unsigned long)c, (unsigned long)regs.rbx, (unsigned long)ev.addr);
			bad = 1;
		}
	}
	atomic_store(&g_stop, 1);
	pthread_join(tt, NULL);
	um_skas_get_info(&si);
	CHECK(!bad && !si.pt_restore_errors,
	      "race: %d task loops with evictions in parallel: no fault, exact counter, no failed restore (%ld evictions, %ld "
	      "backed off, %lu restores)",
	      loops, atomic_load(&g_done), atomic_load(&g_busy), (unsigned long)(si.pt_restores - rs0));
	COVER(atomic_load(&g_done) > 0 && atomic_load(&g_busy) > 0 && si.pt_restores > rs0,
	      "race covered: at least one eviction, one back-off and one restore (%d loops, %.1f s)", loops, now_s() - t0);
	/* a task whose eviction kept nothing: unmaps, protects and RAM maps only change the shadow, the next resume maps it */
	um_as_t as2;
	um_uthread_t t2;
	CHECK(ops.as_create(&as2) == 0, "second task");
	pid_t pid2 = um_skas_as_pid(as2);
	r = ops.as_map(as2, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as2, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	for (int i = 0; i < 8; i++)
		r |= ops.as_map(as2, RAM_VA + i * (2ull << 20), PHYS_BASE + (16 + i) * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as2, DAX_VA, EXT_PA, 4 * PG, UM_PROT_READ);
	r |= ops.uthread_create(as2, &t2);
	n = um_skas_pt_evict(as2);
	um_skas_get_info(&si);
	uint64_t so0 = si.pt_sh_only_ops;
	r |= ops.as_unmap(as2, RAM_VA + 2 * (2ull << 20), PG);
	r |= ops.as_protect(as2, RAM_VA + 3 * (2ull << 20), PG, 0);
	r |= ops.as_map(as2, RAM_VA + 9 * (2ull << 20), PHYS_BASE + (16 + 9) * PG, PG, UM_PROT_READ);
	um_skas_get_info(&si);
	CHECK(r == 0 && n > 0 && um_skas_pt_evicted(as2) == 1 && si.pt_sh_only_ops - so0 == 3 &&
	      rd_stub(pid2, RAM_VA + 9 * (2ull << 20), b, 8) == -EFAULT,
	      "evicted, nothing kept: an unmap, a protect and a RAM map change only the shadow (%lu ops), the task stays evicted",
	      (unsigned long)(si.pt_sh_only_ops - so0));
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = RAM_VA + 1 * (2ull << 20) + 64; regs.rax = 0x0102030405060708ull;
	memset(&ev, 0, sizeof(ev));
	rr = ops.uthread_run(t2, &regs, &ev);
	memcpy(&got, physmap + (16 + 1) * PG + 64, 8);
	uint8_t b2[8];
	CHECK(rr == 0 && ev.kind == UM_UEV_EXCEPTION && got == 0x0102030405060708ull && um_skas_pt_evicted(as2) == 0 &&
	      rd_stub(pid2, RAM_VA + 2 * (2ull << 20), b, 8) == -EFAULT && rd_stub(pid2, RAM_VA + 3 * (2ull << 20), b, 8) == -EFAULT &&
	      rd_stub(pid2, RAM_VA + 9 * (2ull << 20), b, 8) == 0 && b[0] == 0x10 + 16 + 9 &&
	      rd_stub(pid2, DAX_VA + PG, b2, 8) == 0 && b2[0] == 0xa1,
	      "the resume maps the shadow as it is now: the unmapped and PROT_NONE pages fail, the new page and DAX read");
	ops.uthread_destroy(t2);
	ops.as_destroy(as2);
	CHECK(um_skas_pt_trim(0) == -EINVAL && um_skas_pt_evict(0) == -EINVAL, "a bad handle: -EINVAL");
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	if (notcovered)
		printf("NOTCOVERED %d race test(s) never hit their interleaving within %.0f s (not a failure)\n", notcovered,
		       RACE_COVER_S);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
