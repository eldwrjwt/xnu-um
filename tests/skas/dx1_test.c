/*
 * P-DX1: a stub has at most SKAS_DAX_FDS (256) DAX file fds; a new file evicts one (close + open). Inside one
 * as_batch the ops are encoded first and sent at the end, so an eviction must never close an fd that an earlier,
 * still unsent op of the same batch names: the open would get the same fd number, and that op would map the wrong
 * file. Every case checks the bytes each mapping really shows in the stub (one page per file, a distinct tag each).
 *   1. table filled with 256 files (64-op batches, as XNU sends them), then a 32-op batch alternating a cached file
 *      in the slot the next eviction picks with a new file (the realistic case: XNU batches have at most 64 ops)
 *   2. one batch of 600 distinct files (crosses the table size twice in one batch)
 *   3. a task with a stopped uthread (ring mode: its batches are queued until the resume): a queued batch names
 *      cached files, the next batch evicts their slots; plus case 1's pattern inside a queued batch. Contents are
 *      checked after the uthread ran (the queue went to the stub before it)
 *   4. no fd leak: the stub's fd table stays within 256 DAX fds plus its own
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define WIN_PA    (PHYS_BASE + PHYS_SIZE)
#define WIN_SIZE  (1ull << 30)
#define EXT0      (WIN_PA + (2ull << 20))   /* file i: one page at EXT0 + i * PG */
#define NF        600
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define VA1       0x200000000ull            /* case regions, 2 pages per op (no two ops adjacent) */
#define VA2       0x210000000ull
#define VA3       0x220000000ull
#define VA4       0x230000000ull
#define VA5       0x240000000ull
#define STACK_TOP 0x700000100000ull
#define TAG(i)    (0xd1000000u | (uint32_t)(i))

static struct um_hostops ops;
static int failures, fds[NF];
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

static int lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left)
{
	if (pa < EXT0 || pa - EXT0 >= NF * PG)
		return -1;
	const uint64_t i = (pa - EXT0) / PG, off = (pa - EXT0) % PG;
	if (len > PG - off)
		return -1;
	*fd = fds[i];
	*foff = off;
	*id = i + 1;
	*left = PG - off;
	return 0;
}

/* one op: map file f at region va slot j */
static struct um_as_op mop(uint64_t va, uint32_t j, uint32_t f)
{
	return (struct um_as_op){ 1, UM_PROT_READ, va + (uint64_t)j * 2 * PG, EXT0 + (uint64_t)f * PG, PG };
}

/* ops[0..n) must show their file's tag in the stub; returns the number that do not (first few printed) */
static int verify(pid_t pid, const struct um_as_op *o, uint32_t n, const char *what)
{
	int bad = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t v = 0, want = TAG((o[i].pa - EXT0) / PG);
		struct iovec l = { &v, sizeof(v) }, r = { (void *)(uintptr_t)(o[i].va + 64), sizeof(v) };
		if (process_vm_readv(pid, &l, 1, &r, 1, 0) != (ssize_t)sizeof(v) || v != want) {
			if (bad++ < 4)
				printf("  %s: op %u (file %u) shows %#x, want %#x\n", what, i, want & 0xffffff, v, want);
		}
	}
	return bad;
}

static int count_fds(pid_t pid)
{
	char p[64];
	snprintf(p, sizeof(p), "/proc/%d/fd", pid);
	DIR *d = opendir(p);
	int n = 0;
	for (struct dirent *e; d && (e = readdir(d));)
		n += e->d_name[0] != '.';
	if (d)
		closedir(d);
	return d ? n : -1;
}

/* fill a fresh task's fd table with files 0..255, 64-op batches */
static int64_t fill(um_as_t as, uint64_t va, struct um_as_op *o)
{
	int64_t r = 0;
	for (uint32_t i = 0; i < 256; i++)
		o[i] = mop(va, i, i);
	for (uint32_t b = 0; b < 256; b += 64)
		r |= ops.as_batch(as, o + b, 64);
	return r;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096) {
		rl.rlim_cur = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
		setrlimit(RLIMIT_NOFILE, &rl);
	}
	uint32_t pg[PG / 4];
	for (int i = 0; i < NF; i++) {
		char path[] = "dx1_test_file_XXXXXX";
		fds[i] = mkstemp(path);
		if (fds[i] < 0) { perror("mkstemp"); return 2; }
		unlink(path);
		for (size_t k = 0; k < PG / 4; k++)
			pg[k] = TAG(i);
		if (pwrite(fds[i], pg, PG, 0) != (ssize_t)PG) { perror("pwrite"); return 2; }
	}
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install");
	um_skas_set_dax(WIN_PA, WIN_SIZE, lookup);
	static struct um_as_op o[NF];
	struct um_skas_info s0, s1;

	/* 1 */
	um_as_t as;
	CHECK(ops.as_create(&as) == 0, "as_create");
	const pid_t spid = um_skas_as_pid(as);
	int64_t r = fill(as, VA1, o);
	int bad = verify(spid, o, 256, "fill");
	CHECK(r == 0 && bad == 0, "256 files in 64-op batches: rc %ld, %d of 256 wrong", (long)r, bad);
	um_skas_get_info(&s0);
	for (uint32_t j = 0; j < 16; j++) {
		o[2 * j] = mop(VA2, 2 * j, j);                  /* cached: slot j, the next eviction's pick */
		o[2 * j + 1] = mop(VA2, 2 * j + 1, 256 + j);    /* new: evicts a slot */
	}
	r = ops.as_batch(as, o, 32);
	um_skas_get_info(&s1);
	bad = verify(spid, o, 32, "case 1");
	CHECK(r == 0 && bad == 0, "32-op batch, cached file in the slot to evict then a new file, 16 times: rc %ld, %d of 32 "
	      "wrong (evictions %lu)", (long)r, bad, (unsigned long)(s1.dax_evicts - s0.dax_evicts));

	/* 2 */
	for (uint32_t j = 0; j < NF; j++)
		o[j] = mop(VA3, j, (j * 7) % NF);               /* 600 distinct files, in a different order */
	um_skas_get_info(&s0);
	r = ops.as_batch(as, o, NF);
	um_skas_get_info(&s1);
	bad = verify(spid, o, NF, "case 2");
	CHECK(r == 0 && bad == 0, "one batch of %d distinct files: rc %ld, %d wrong (evictions %lu)", NF, (long)r, bad,
	      (unsigned long)(s1.dax_evicts - s0.dax_evicts));
	const int nfd = count_fds(spid);
	CHECK(nfd > 256 && nfd <= 256 + 16, "stub fds after case 2: %d (256 DAX fds + its own)", nfd);
	/* the first ops still name their file after everything (no later batch remapped them) */
	for (uint32_t j = 0; j < 32; j++)
		o[j] = mop(VA2, j, (j & 1) ? 256 + j / 2 : j / 2);
	bad = verify(spid, o, 32, "case 1 again");
	CHECK(bad == 0, "case 1 mappings unchanged after case 2: %d wrong", bad);
	ops.as_destroy(as);

	/* 3 */
	um_as_t a3;
	um_uthread_t t;
	CHECK(ops.as_create(&a3) == 0, "as_create (task with a stopped uthread)");
	const pid_t p3 = um_skas_as_pid(a3);
	static const uint8_t ud2[] = { 0x0f, 0x0b };
	memcpy(physmap, ud2, sizeof(ud2));
	r = ops.as_map(a3, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(a3, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= fill(a3, VA1, o);
	r |= ops.uthread_create(a3, &t);
	um_skas_get_info(&s0);
	static struct um_as_op q1[20], q2[20], q3[32];
	for (uint32_t j = 0; j < 20; j++)
		q1[j] = mop(VA4, j, j);                         /* cached files 0..19 (slots 0..19) */
	for (uint32_t j = 0; j < 20; j++)
		q2[j] = mop(VA4, 20 + j, 256 + j);              /* new files: evict slots 0..19 */
	for (uint32_t j = 0; j < 16; j++) {
		q3[2 * j] = mop(VA5, 2 * j, 20 + j);            /* cached: slot 20 + j */
		q3[2 * j + 1] = mop(VA5, 2 * j + 1, 300 + j);   /* new */
	}
	r |= ops.as_batch(a3, q1, 20);
	r |= ops.as_batch(a3, q2, 20);
	r |= ops.as_batch(a3, q3, 32);
	um_skas_get_info(&s1);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	const int64_t rr = ops.uthread_run(t, &regs, &ev);
	bad = verify(p3, q1, 20, "case 3 q1") + verify(p3, q2, 20, "case 3 q2") + verify(p3, q3, 32, "case 3 q3");
	CHECK(r == 0 && rr == 0 && ev.kind == UM_UEV_EXCEPTION && bad == 0,
	      "stopped uthread: queued batch of cached files, a batch evicting their slots, case 1's pattern: rc %ld, run %ld "
	      "kind %u, %d of 72 wrong (ops queued %lu, defer %u)", (long)r, (long)rr, ev.kind, bad,
	      (unsigned long)(s1.defer_ops - s0.defer_ops), s1.defer);
	ops.uthread_destroy(t);
	ops.as_destroy(a3);
#ifdef UM_SKAS_INFO_DX1
	um_skas_get_info(&s1);
	CHECK(s1.dax_dx1_skips >= 32 && s1.dax_dx1_sends >= 2 && s1.dax_errors == 0,
	      "P-DX1 counters: %lu evictions moved off a slot this batch still uses, %lu early sends (batch named every fd), "
	      "%lu stubs filled their table, at most %lu file opens in one stub",
	      (unsigned long)s1.dax_dx1_skips, (unsigned long)s1.dax_dx1_sends, (unsigned long)s1.dax_full_stubs,
	      (unsigned long)s1.dax_max_opens);
#endif
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
