/*
 * P-G1 native window, engine side: guest-physical native-window pages backed by their own memfd (not the RAM memfd).
 *   - um_skas_set_native() (together with um_skas_set_gpu, so both stub fds coexist) before um_skas_install
 *   - shuffled per-page maps of a window run become ONE VMA of the native memfd at offset pa - win_pa
 *   - any prot: a task runs code from a native page (r-x) and stores into another (rw-); the host sees the store
 *     at once, the RAM memfd never holds it, and a second task mapping the same pa sees it too
 *   - punching the memfd (what nat_free / phys_discard do) makes every stub mapping read zero
 *   - a map past the window end and an unaligned pa are refused (-EINVAL); GPU-window maps still work next to it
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
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define GWIN_PA   0x1900000000ull     /* GPU window */
#define GWIN_SIZE (16ull << 20)
#define NWIN_PA   0x1a00000000ull     /* native window after it, as the runtime places it */
#define NWIN_SIZE (64ull << 20)
#define NPG       8
#define PG        4096ull
#define NAT_VA    0x180000000ull
#define B_VA      0x190000000ull
#define G_VA      0x1a0000000ull
#define CODE_VA   0x100000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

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
	int gfd = memfd_create("xnu-um-gpu", MFD_ALLOW_SEALING);
	int nfd = memfd_create("xnu-um-nat", 0);   /* not CLOEXEC, as the runtime's */
	if (mfd < 0 || gfd < 0 || nfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0 || ftruncate(gfd, GWIN_SIZE) < 0 ||
	    ftruncate(nfd, NWIN_SIZE) < 0) {
		perror("memfd");
		return 2;
	}
	struct stat nst, gst;
	fstat(nfd, &nst);
	fstat(gfd, &gst);
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	uint8_t *nwin = mmap(NULL, NWIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0);   /* the kernel's view */
	uint8_t *gwin = mmap(NULL, GWIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
	for (int i = 0; i < NPG; i++)
		memset(nwin + (5 + i) * PG, 0x60 + i, PG);
	memset(gwin + 2 * PG, 0x77, PG);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	um_skas_set_gpu(GWIN_PA, GWIN_SIZE, gfd);
	um_skas_set_native(NWIN_PA, NWIN_SIZE, nfd);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install after um_skas_set_gpu + um_skas_set_native");
	um_as_t as, as2;
	CHECK(ops.as_create(&as) == 0 && ops.as_create(&as2) == 0, "two address spaces");
	pid_t spid = um_skas_as_pid(as), spid2 = um_skas_as_pid(as2);

	static const int order[NPG] = { 3, 6, 0, 7, 1, 4, 2, 5 };
	int64_t r = 0;
	for (int i = 0; i < NPG; i++)
		r |= ops.as_map(as, NAT_VA + order[i] * PG, NWIN_PA + (5 + order[i]) * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	unsigned long off0 = 0, ino0 = 0;
	char perm0[8] = "";
	int nv = count_vmas(spid, NAT_VA, NAT_VA + NPG * PG, &off0, &ino0, perm0);
	CHECK(r == 0 && nv == 1 && off0 == 5 * PG && ino0 == (unsigned long)nst.st_ino && !strncmp(perm0, "rw-s", 4),
	      "8 shuffled per-page native maps -> %d VMA of the native memfd (%s) at offset %#lx", nv, perm0, off0);
	int ok = 1;
	for (int i = 0; i < NPG; i++) {
		uint8_t b[8];
		ok &= rd_stub(spid, NAT_VA + i * PG + 40, b, sizeof(b)) == 0 && b[0] == 0x60 + i && b[7] == 0x60 + i;
	}
	CHECK(ok, "the stub sees the bytes the host wrote into the native memfd");

	/* the GPU fd is still there next to the native one */
	r = ops.as_map(as, G_VA, GWIN_PA + 2 * PG, PG, UM_PROT_READ);
	uint8_t gb[4] = { 0 };
	nv = count_vmas(spid, G_VA, G_VA + PG, &off0, &ino0, perm0);
	CHECK(r == 0 && rd_stub(spid, G_VA + 16, gb, 4) == 0 && gb[0] == 0x77 && ino0 == (unsigned long)gst.st_ino,
	      "a GPU-window map in the same stub still maps the GPU memfd (%#x)", gb[0]);

	CHECK(ops.as_map(as, B_VA, NWIN_PA + NWIN_SIZE - PG, 2 * PG, UM_PROT_READ) == -22,
	      "native map running past the window refused (-EINVAL)");
	CHECK(ops.as_map(as, B_VA, NWIN_PA + 1, PG, UM_PROT_READ) == -22, "unaligned native pa refused");

	/* any prot: code in a native page (r-x), a store into another native page (rw-), stack in RAM */
	static const uint8_t code[] = { 0x48, 0x89, 0x07, 0x0f, 0x0b };  /* mov %rax,(%rdi); ud2 */
	memcpy(nwin + 20 * PG, code, sizeof(code));
	r = ops.as_map(as, CODE_VA, NWIN_PA + 20 * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as2, B_VA, NWIN_PA + 6 * PG, PG, UM_PROT_READ);
	nv = count_vmas(spid, CODE_VA, CODE_VA + PG, &off0, &ino0, perm0);
	CHECK(r == 0 && nv == 1 && !strncmp(perm0, "r-xs", 4), "an executable native map is allowed (%s)", perm0);
	um_uthread_t t;
	r = ops.uthread_create(as, &t);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = CODE_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202; regs.rdi = NAT_VA + 1 * PG + 8;
	regs.rax = 0x0123456789abcdefull;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	int64_t rr = ops.uthread_run(t, &regs, &ev);
	uint64_t hv;
	memcpy(&hv, nwin + 6 * PG + 8, 8);
	uint8_t b2[8] = { 0 };
	rd_stub(spid2, B_VA + 8, b2, sizeof(b2));
	uint64_t v2;
	memcpy(&v2, b2, 8);
	CHECK(r == 0 && rr == 0 && ev.kind == UM_UEV_EXCEPTION && hv == 0x0123456789abcdefull && v2 == hv,
	      "a task runs native-page code and its store lands in the native memfd (host reads %#llx), seen by the other "
	      "task (kind %u)", (unsigned long long)hv, ev.kind);
	int hits = 0;
	for (uint64_t o = 0; o + 8 <= PHYS_SIZE; o += 8)
		hits += !memcmp(physmap + o, &hv, 8);
	CHECK(hv && hits == 0, "the stored value is nowhere in the RAM memfd (%d hits)", hits);

	/* nat_free / phys_discard: punch the run; every stub mapping reads zero (the VMA stays) */
	CHECK(fallocate(nfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 5 * PG, NPG * PG) == 0, "punch the native run");
	ok = 1;
	for (int i = 0; i < NPG; i++) {
		uint8_t b[8] = { 1 };
		ok &= rd_stub(spid, NAT_VA + i * PG + 40, b, sizeof(b)) == 0 && b[0] == 0 && b[7] == 0;
	}
	uint8_t b3[8] = { 1 };
	ok &= rd_stub(spid2, B_VA + 8, b3, sizeof(b3)) == 0 && b3[0] == 0;
	CHECK(ok, "after the punch both tasks read zero from the native pages");
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	ops.as_destroy(as2);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
