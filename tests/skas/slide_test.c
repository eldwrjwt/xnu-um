/*
 * P-S9 slide window, engine side: guest-physical window pages backed by the RAM memfd past guest RAM.
 *   - 8 per-page maps of a window run, in shuffled order (separate as_map calls), become ONE memfd VMA; a batch of
 *     contiguous window ops is one mmap
 *   - the stub sees the bytes the host (the kernel's physmap) wrote at the window's memfd offset, and later writes
 *   - the same window pages mapped in two tasks are one copy (a host write shows in both)
 *   - UM_PROT_WRITE on a window pa: -EACCES; a map running past the window end: -EINVAL; a task touching the
 *     read-only mapping with a store gets a fault event, and the page is unchanged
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
#include <sys/uio.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define WIN_PA    0x1840000000ull     /* after a DAX window, as the runtime would place it */
#define WIN_SIZE  (16ull << 20)
#define WIN_OFF   PHYS_SIZE           /* memfd offset of the window: right after RAM */
#define NPG       8
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define SL_VA     0x180000000ull
#define B_VA      0x190000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

static int count_vmas(pid_t pid, uint64_t lo, uint64_t hi, unsigned long *off0)
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	FILE *f = fopen(p, "r");
	int n = 0;
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long s, e, off;
		char perm[8];
		if (sscanf(line, "%lx-%lx %7s %lx", &s, &e, perm, &off) != 4 || e <= lo || s >= hi)
			continue;
		if (!n++)
			*off0 = off;
	}
	if (f)
		fclose(f);
	return n;
}

static int rd_stub(pid_t pid, uint64_t va, void *buf, size_t len)
{
	struct iovec l = { buf, len }, r = { (void *)(uintptr_t)va, len };
	return process_vm_readv(pid, &l, 1, &r, 1, 0) == (ssize_t)len ? 0 : -errno;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE + WIN_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE + WIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	uint8_t *win = physmap + WIN_OFF;     /* the kernel's view of the window (physmap) */
	for (int i = 0; i < NPG; i++)
		memset(win + i * PG, 0x60 + i, PG);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install");
	um_skas_set_slide(WIN_PA, WIN_SIZE, WIN_OFF);
	um_as_t as, as2;
	CHECK(ops.as_create(&as) == 0 && ops.as_create(&as2) == 0, "two address spaces");
	pid_t spid = um_skas_as_pid(as), spid2 = um_skas_as_pid(as2);

	static const int order[NPG] = { 3, 6, 0, 7, 1, 4, 2, 5 };
	int64_t r = 0;
	for (int i = 0; i < NPG; i++)
		r |= ops.as_map(as, SL_VA + order[i] * PG, WIN_PA + order[i] * PG, PG, UM_PROT_READ);
	unsigned long off0 = 0;
	int nv = count_vmas(spid, SL_VA, SL_VA + NPG * PG, &off0);
	CHECK(r == 0 && nv == 1 && off0 == WIN_OFF, "8 shuffled per-page window maps -> %d VMA at memfd offset %#lx", nv, off0);
	int ok = 1;
	for (int i = 0; i < NPG; i++) {
		uint8_t b[8];
		ok &= rd_stub(spid, SL_VA + i * PG + 40, b, sizeof(b)) == 0 && b[0] == 0x60 + i && b[7] == 0x60 + i;
	}
	CHECK(ok, "the stub sees the bytes the kernel wrote into the window");

	struct um_as_op bops[4];
	for (int i = 0; i < 4; i++)
		bops[i] = (struct um_as_op){ 1, UM_PROT_READ, B_VA + i * PG, WIN_PA + i * PG, PG };
	struct um_skas_info s0, s1;
	um_skas_get_info(&s0);
	r = ops.as_batch(as2, bops, 4);
	um_skas_get_info(&s1);
	nv = count_vmas(spid2, B_VA, B_VA + 4 * PG, &off0);
	CHECK(r == 0 && nv == 1 && s1.as_coalesced - s0.as_coalesced == 3 && s1.slide_maps - s0.slide_maps == 4,
	      "a batch of 4 contiguous window ops in a second task -> 1 mmap, %d VMA", nv);
	memset(win + 2 * PG, 0x7e, 16);
	uint8_t a[16] = { 0 }, b[16] = { 0 };
	rd_stub(spid, SL_VA + 2 * PG, a, sizeof(a));
	rd_stub(spid2, B_VA + 2 * PG, b, sizeof(b));
	CHECK(a[0] == 0x7e && a[15] == 0x7e && b[0] == 0x7e && b[15] == 0x7e,
	      "one copy: a kernel write to a window page shows in both tasks at once");

	CHECK(ops.as_map(as, SL_VA, WIN_PA, PG, UM_PROT_READ | UM_PROT_WRITE) == -13, "writable window map refused (-EACCES)");
	CHECK(ops.as_map(as, SL_VA, WIN_PA + WIN_SIZE - PG, 2 * PG, UM_PROT_READ) == -22, "window map running past the window refused (-EINVAL)");
	CHECK(ops.as_map(as, SL_VA, WIN_PA + 1, PG, UM_PROT_READ) == -22, "unaligned window pa refused");

	/* a store to the read-only window mapping: fault event, page unchanged */
	static const uint8_t code[] = { 0x48, 0x89, 0x07, 0x0f, 0x0b };  /* mov %rax,(%rdi); ud2 */
	memcpy(physmap, code, sizeof(code));
	r = ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	um_uthread_t t;
	r |= ops.uthread_create(as, &t);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202; regs.rdi = SL_VA + 5 * PG; regs.rax = 0x1111;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	int64_t rr = ops.uthread_run(t, &regs, &ev);
	CHECK(r == 0 && rr == 0 && ev.kind == UM_UEV_FAULT && ev.addr == SL_VA + 5 * PG && ev.access == UM_PROT_WRITE &&
	      !ev.not_present && win[5 * PG] == 0x65,
	      "a store to a window page -> FAULT W/present at %#lx, page unchanged (kind %u)", (unsigned long)ev.addr, ev.kind);
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	ops.as_destroy(as2);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
