/*
 * P-G8 GPU memory window, engine side: guest-physical GPU-window pages backed by their own memfd (not the RAM memfd).
 *   - um_skas_set_gpu() before um_skas_install: every stub holds the GPU memfd; 8 shuffled per-page maps of a window
 *     run become ONE VMA of that memfd at offset pa - win_pa, and the stub sees the bytes the host wrote there
 *   - read/write: a task's store to a window page lands in the GPU memfd (the host/helper sees it at once)
 *   - the same window pages mapped in two tasks are one copy; a batch of contiguous window ops is one mmap
 *   - an executable window map, a map past the window end and an unaligned pa are refused (-EINVAL); the RAM memfd
 *     is untouched by window maps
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
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define WIN_PA    0x1900000000ull     /* after RAM, DAX and slide windows, as the runtime would place it */
#define WIN_SIZE  (16ull << 20)
#define NPG       8
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define GW_VA     0x180000000ull
#define B_VA      0x190000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

/* VMAs of [lo,hi) in pid: count, offset of the first, and whether the first is the memfd with inode ino */
static int count_vmas(pid_t pid, uint64_t lo, uint64_t hi, unsigned long *off0, unsigned long *ino0, char perm0[8])
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	FILE *f = fopen(p, "r");
	int n = 0;
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long s, e, off, ino;
		char perm[8], dev[16];
		if (sscanf(line, "%lx-%lx %7s %lx %15s %lu", &s, &e, perm, &off, dev, &ino) != 6 || e <= lo || s >= hi)
			continue;
		if (!n++) {
			*off0 = off;
			*ino0 = ino;
			memcpy(perm0, perm, 8);
		}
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
	int gfd = memfd_create("xnu-um-gpu", MFD_ALLOW_SEALING);   /* not CLOEXEC, as the runtime's */
	if (mfd < 0 || gfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0 || ftruncate(gfd, WIN_SIZE) < 0) { perror("memfd"); return 2; }
	struct stat gst;
	fstat(gfd, &gst);
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	uint8_t *win = mmap(NULL, WIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);  /* the kernel's view */
	for (int i = 0; i < NPG; i++)
		memset(win + (3 + i) * PG, 0x40 + i, PG);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	um_skas_set_gpu(WIN_PA, WIN_SIZE, gfd);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install after um_skas_set_gpu");
	um_as_t as, as2;
	CHECK(ops.as_create(&as) == 0 && ops.as_create(&as2) == 0, "two address spaces");
	pid_t spid = um_skas_as_pid(as), spid2 = um_skas_as_pid(as2);

	struct um_skas_info s0, s1;
	um_skas_get_info(&s0);
	static const int order[NPG] = { 3, 6, 0, 7, 1, 4, 2, 5 };
	int64_t r = 0;
	for (int i = 0; i < NPG; i++)
		r |= ops.as_map(as, GW_VA + order[i] * PG, WIN_PA + (3 + order[i]) * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	um_skas_get_info(&s1);
	unsigned long off0 = 0, ino0 = 0;
	char perm0[8] = "";
	int nv = count_vmas(spid, GW_VA, GW_VA + NPG * PG, &off0, &ino0, perm0);
	CHECK(r == 0 && nv == 1 && off0 == 3 * PG && ino0 == (unsigned long)gst.st_ino && !strncmp(perm0, "rw-s", 4) &&
	      s1.gpu_maps - s0.gpu_maps == NPG,
	      "8 shuffled per-page window maps -> %d VMA of the GPU memfd (%s) at offset %#lx, %lu gpu maps", nv, perm0,
	      off0, (unsigned long)(s1.gpu_maps - s0.gpu_maps));
	int ok = 1;
	for (int i = 0; i < NPG; i++) {
		uint8_t b[8];
		ok &= rd_stub(spid, GW_VA + i * PG + 40, b, sizeof(b)) == 0 && b[0] == 0x40 + i && b[7] == 0x40 + i;
	}
	CHECK(ok, "the stub sees the bytes the host wrote into the GPU memfd");

	struct um_as_op bops[4];
	for (int i = 0; i < 4; i++)
		bops[i] = (struct um_as_op){ 1, UM_PROT_READ, B_VA + i * PG, WIN_PA + (3 + i) * PG, PG };
	um_skas_get_info(&s0);
	r = ops.as_batch(as2, bops, 4);
	um_skas_get_info(&s1);
	nv = count_vmas(spid2, B_VA, B_VA + 4 * PG, &off0, &ino0, perm0);
	CHECK(r == 0 && nv == 1 && s1.as_coalesced - s0.as_coalesced == 3 && s1.gpu_maps - s0.gpu_maps == 4,
	      "a batch of 4 contiguous window ops in a second task -> 1 mmap, %d VMA", nv);

	CHECK(ops.as_map(as, GW_VA, WIN_PA, PG, UM_PROT_READ | UM_PROT_EXEC) == -22, "executable window map refused (-EINVAL)");
	CHECK(ops.as_map(as, GW_VA, WIN_PA + WIN_SIZE - PG, 2 * PG, UM_PROT_READ) == -22, "window map running past the window refused (-EINVAL)");
	CHECK(ops.as_map(as, GW_VA, WIN_PA + 1, PG, UM_PROT_READ) == -22, "unaligned window pa refused");

	/* a task store into the RW window mapping lands in the GPU memfd; the second task (read-only map) sees it */
	static const uint8_t code[] = { 0x48, 0x89, 0x07, 0x0f, 0x0b };  /* mov %rax,(%rdi); ud2 */
	memcpy(physmap, code, sizeof(code));
	r = ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	um_uthread_t t;
	r |= ops.uthread_create(as, &t);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202; regs.rdi = GW_VA + 2 * PG + 8;
	regs.rax = 0x1122334455667788ull;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	int64_t rr = ops.uthread_run(t, &regs, &ev);
	uint64_t hv;
	memcpy(&hv, win + 5 * PG + 8, 8);
	uint8_t b2[8] = { 0 };
	rd_stub(spid2, B_VA + 2 * PG + 8, b2, sizeof(b2));
	uint64_t v2;
	memcpy(&v2, b2, 8);
	CHECK(r == 0 && rr == 0 && ev.kind == UM_UEV_EXCEPTION && hv == 0x1122334455667788ull && v2 == hv,
	      "a task store to a window page lands in the GPU memfd (host reads %#llx) and shows in the other task (kind %u)",
	      (unsigned long long)hv, ev.kind);
	int hits = 0;
	for (uint64_t o = 0; o + 8 <= PHYS_SIZE; o += 8)
		hits += !memcmp(physmap + o, &hv, 8);
	CHECK(hv && hits == 0, "the stored value is nowhere in the RAM memfd (%d hits)", hits);
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	ops.as_destroy(as2);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
