/*
 * P-S4 DAX, engine side: as_map of a DAX window pa maps the host file itself in the stub.
 *   - 8 pages mapped one by one in shuffled order become ONE file-backed VMA (no per-page VMAs)
 *   - the stub reads the file bytes; a host-side write is visible at once (one cache, the host's)
 *   - UM_PROT_WRITE on a window pa is refused (-EACCES), a pa outside any extent too (-EINVAL)
 *   - truncation from another process: the stub touching a page past the new EOF gets SIGBUS, reported as an
 *     EXCEPTION event (host_signo SIGBUS, BUS_ADRERR, the address) for that task only; the stub and the engine
 *     keep working, pages before EOF still read the file
 *   - (TEST ONLY hook) a bad DAX open kills the task: as_map returns only after the stub ended (UM_BOOTEXT_STUB_GONE)
 *   - P-DX3: a map over one extent's end into the next maps each file (one mmap per extent, the op's protection), by
 *     per-part lookups and by the runtime's range callback, also over more extents than the engine resolves at once;
 *     a second mmap that fails in the stub kills the task (no half-mapped range in a running task)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"
#ifdef UM_SKAS_TEST_HOOKS
#include <pthread.h>
#include <stdatomic.h>
#include "../../host/skas/x86_64/stubgone.h"
#endif

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define WIN_PA    (PHYS_BASE + PHYS_SIZE)
#define WIN_SIZE  (1ull << 30)
#define EXT_PA    (WIN_PA + (2ull << 20))   /* the one extent: file offset 0 */
#define NPG       8
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DAX_VA    0x180000000ull
#define COAL_VA   0x190000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures, g_fd;
static uint64_t g_flen;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

/* P-DX3: extents B and C (other files) lie right after each other in pa, as the host's first-fit layout puts a file
   that ends on a 2 MiB boundary and the next one */
#define EXT_B     (WIN_PA + (64ull << 20))
#define NPB       4
#define EXT_C     (EXT_B + NPB * PG)
#define SPLIT_VA  0x1a0000000ull
/* extent E (a file) and right after it extent D, whose host fd is a directory: the stub opens it, but its mmap fails
   (ENODEV), so a map over E's end into D fails in the stub on its second mmap */
#define EXT_E     (WIN_PA + (96ull << 20))
#define EXT_D     (EXT_E + NPB * PG)
/* NF one-page extents back to back (page i: file B at page i % NPB, id 10 + i): a map over more than the engine's 16
   parts per lookup */
#define EXT_F     (WIN_PA + (128ull << 20))
#define NF        18
/* extent G (one page of file E) is replaced by another extent (new id) right after the engine's first look at it:
   what the engine sees when an extent goes back to the host while its file is being opened in the stub */
#define EXT_G     (WIN_PA + (160ull << 20))
static int g_fdb, g_fdc, g_fdd, g_fde;
static uint64_t g_range_calls, g_glooks;

static int lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left)
{
	if (pa >= EXT_G && pa - EXT_G < PG) {
		if (len > PG - (pa - EXT_G))
			return -1;
		*fd = g_fde;
		*foff = pa - EXT_G;
		*id = g_glooks++ ? 31 : 30;
		*left = PG - (pa - EXT_G);
		return 0;
	}
	if (pa >= EXT_F && pa - EXT_F < NF * PG) {
		const uint64_t i = (pa - EXT_F) / PG, o = (pa - EXT_F) % PG;
		if (len > PG - o)
			return -1;
		*fd = g_fdb;
		*foff = (i % NPB) * PG + o;
		*id = 10 + i;
		*left = PG - o;
		return 0;
	}
	struct { uint64_t pa, size; int fd; uint64_t id; } e[5] = {
		{ EXT_PA, NPG * PG, g_fd, 1 }, { EXT_B, NPB * PG, g_fdb, 2 }, { EXT_C, NPB * PG, g_fdc, 3 },
		{ EXT_E, NPB * PG, g_fde, 4 }, { EXT_D, NPB * PG, g_fdd, 5 } };
	for (int i = 0; i < 5; i++) {
		if (pa < e[i].pa || pa - e[i].pa >= e[i].size)
			continue;
		if (len > e[i].size - (pa - e[i].pa))
			return -1;
		*fd = e[i].fd;
		*foff = pa - e[i].pa;
		*id = e[i].id;
		*left = e[i].size - (pa - e[i].pa);
		return 0;
	}
	return -1;
}

/* the runtime's range callback, faked over the same table (one "look", counted) */
static int range(uint64_t pa, uint64_t len, struct um_skas_dax_part *p, uint32_t max)
{
	int n = 0;
	g_range_calls++;
	while (len) {
		int fd;
		uint64_t foff, id, left;
		if (lookup(pa, PG, &fd, &foff, &id, &left))
			return -1;
		if ((uint32_t)n == max)
			return -2;
		const uint64_t k = left < len ? left : len;
		p[n++] = (struct um_skas_dax_part){ .id = id, .foff = foff, .len = k, .fd = fd };
		pa += k;
		len -= k;
	}
	return n;
}

/* every VMA of pid overlapping [lo, hi) has permissions perm (e.g. "r-xs"); the number of them, or -1 */
static int vmas_perm(pid_t pid, uint64_t lo, uint64_t hi, const char *perm)
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	FILE *f = fopen(p, "r");
	int n = 0;
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long s, e;
		char pm[8];
		if (sscanf(line, "%lx-%lx %7s", &s, &e, pm) != 3 || e <= lo || s >= hi)
			continue;
		n = n < 0 ? n : strcmp(pm, perm) ? -1 : n + 1;
	}
	if (f)
		fclose(f);
	return n;
}

static int mkfile(int fill)
{
	char path[] = "dax_test_file_XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0)
		return -1;
	unlink(path);
	uint8_t pg[PG];
	for (int i = 0; i < NPB; i++) {
		memset(pg, fill + i, PG);
		if (pwrite(fd, pg, PG, (off_t)(i * PG)) != (ssize_t)PG)
			return -1;
	}
	return fd;
}

/* VMAs of pid overlapping [lo, hi); *ino of the first */
static int count_vmas(pid_t pid, uint64_t lo, uint64_t hi, unsigned long *ino, unsigned long *first_len)
{
	char p[64], line[512];
	snprintf(p, sizeof(p), "/proc/%d/maps", pid);
	FILE *f = fopen(p, "r");
	int n = 0;
	*ino = 0;
	*first_len = 0;
	while (f && fgets(line, sizeof(line), f)) {
		unsigned long s, e, off, in;
		unsigned maj, mn;
		char perm[8];
		if (sscanf(line, "%lx-%lx %7s %lx %x:%x %lu", &s, &e, perm, &off, &maj, &mn, &in) != 7)
			continue;
		if (e <= lo || s >= hi)
			continue;
		if (!n++) {
			*ino = in;
			*first_len = e - s;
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

#ifdef UM_SKAS_TEST_HOOKS
struct spin_ctx { um_uthread_t t; struct um_uregs r; struct um_uevent ev; int64_t rc; _Atomic int started; };
static void *spin_run(void *a)
{
	struct spin_ctx *c = a;
	atomic_store(&c->started, 1);
	c->rc = ops.uthread_run(c->t, &c->r, &c->ev);
	return NULL;
}
#endif

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	char path[] = "dax_test_file_XXXXXX";
	g_fd = mkstemp(path);
	if (g_fd < 0) { perror("mkstemp"); return 2; }
	unlink(path);
	uint8_t pg[PG];
	for (int i = 0; i < NPG; i++) {
		memset(pg, 0x40 + i, PG);
		if (pwrite(g_fd, pg, PG, (off_t)(i * PG)) != (ssize_t)PG) { perror("pwrite"); return 2; }
	}
	g_flen = NPG * PG;
	g_fdb = mkfile(0x60);
	g_fdc = mkfile(0x70);
	g_fde = mkfile(0x50);
	g_fdd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (g_fdb < 0 || g_fdc < 0 || g_fde < 0 || g_fdd < 0) { perror("mkfile"); return 2; }

	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install");
	um_skas_set_dax(WIN_PA, WIN_SIZE, lookup);
	um_as_t as;
	CHECK(ops.as_create(&as) == 0, "as_create (stub pid %d)", um_skas_as_pid(as));
	pid_t spid = um_skas_as_pid(as);

	/* 1. per-page maps in shuffled order merge into one file VMA */
	static const int order[NPG] = { 5, 0, 7, 2, 1, 6, 3, 4 };
	int64_t r = 0;
	for (int i = 0; i < NPG; i++)
		r |= ops.as_map(as, DAX_VA + order[i] * PG, EXT_PA + order[i] * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
	unsigned long ino, flen;
	struct stat st;
	fstat(g_fd, &st);
	int nv = count_vmas(spid, DAX_VA, DAX_VA + NPG * PG, &ino, &flen);
	CHECK(r == 0 && nv == 1 && ino == (unsigned long)st.st_ino && flen == NPG * PG,
	      "8 shuffled per-page DAX maps -> %d VMA(s), file-backed (inode %lu = %lu), %lu bytes", nv, ino,
	      (unsigned long)st.st_ino, flen);
	int ok = 1;
	for (int i = 0; i < NPG; i++) {
		uint8_t b[16];
		ok &= rd_stub(spid, DAX_VA + i * PG + 100, b, sizeof(b)) == 0 && b[0] == 0x40 + i && b[15] == 0x40 + i;
	}
	CHECK(ok, "stub reads the file bytes on every page");
	memset(pg, 0x99, 16);
	pwrite(g_fd, pg, 16, (off_t)(3 * PG));
	uint8_t b3[16] = { 0 };
	rd_stub(spid, DAX_VA + 3 * PG, b3, sizeof(b3));
	CHECK(b3[0] == 0x99 && b3[15] == 0x99, "a host write shows in the stub at once (shared host page cache)");

	/* 2. contract */
	CHECK(ops.as_map(as, DAX_VA, EXT_PA, PG, UM_PROT_READ | UM_PROT_WRITE) == -13, "writable DAX map refused (-EACCES)");
	CHECK(ops.as_map(as, DAX_VA, EXT_PA + NPG * PG, PG, UM_PROT_READ) == -22, "window pa outside every extent refused (-EINVAL)");
	CHECK(ops.as_map(as, DAX_VA, EXT_PA + 6 * PG, 4 * PG, UM_PROT_READ) == -22, "DAX map running past its extent refused");
	struct um_skas_info si;
	um_skas_get_info(&si);
	CHECK(si.dax_opens == 1 && si.dax_maps == NPG && si.dax_errors == 0, "one stub file open for the extent (opens %lu maps %lu errors %lu)",
	      (unsigned long)si.dax_opens, (unsigned long)si.dax_maps, (unsigned long)si.dax_errors);

	/* 2b. one batch of contiguous map ops becomes one mmap (and one VMA), for RAM and for DAX pages */
	struct um_as_op bops[4];
	for (int i = 0; i < 4; i++)
		bops[i] = (struct um_as_op){ 1, UM_PROT_READ, COAL_VA + i * PG, PHYS_BASE + 16 * PG + i * PG, PG };
	um_skas_get_info(&si);
	uint64_t c0 = si.as_coalesced;
	r = ops.as_batch(as, bops, 4);
	for (int i = 0; i < 4; i++)
		bops[i] = (struct um_as_op){ 1, UM_PROT_READ, COAL_VA + 8 * PG + i * PG, EXT_PA + i * PG, PG };
	r |= ops.as_batch(as, bops, 4);
	bops[0] = (struct um_as_op){ 1, UM_PROT_READ, COAL_VA + 16 * PG, PHYS_BASE + 32 * PG, PG };
	bops[1] = (struct um_as_op){ 1, UM_PROT_READ | UM_PROT_EXEC, COAL_VA + 17 * PG, PHYS_BASE + 33 * PG, PG };
	r |= ops.as_batch(as, bops, 2);
	um_skas_get_info(&si);
	int n1 = count_vmas(spid, COAL_VA, COAL_VA + 4 * PG, &ino, &flen);
	int n2 = count_vmas(spid, COAL_VA + 8 * PG, COAL_VA + 12 * PG, &ino, &flen);
	int n3 = count_vmas(spid, COAL_VA + 16 * PG, COAL_VA + 18 * PG, &ino, &flen);
	CHECK(r == 0 && si.as_coalesced - c0 == 6 && n1 == 1 && n2 == 1 && n3 == 2,
	      "contiguous batch ops coalesced: %lu merged, RAM %d VMA, DAX %d VMA, different prot %d VMAs (want 6, 1, 1, 2)",
	      (unsigned long)(si.as_coalesced - c0), n1, n2, n3);

	/* 2c. P-DX3 (perf mlr1, 28 Dec): one map op over the end of extent B into extent C (the kernel's queue merges
	   va- and pa-contiguous maps of two files) maps both files, one VMA each; one running past C into no extent is
	   still -EINVAL and maps nothing; a batch of 16 such ops (32 mmaps, more than the 16-op buffer) is sent in two; a
	   map over 18 one-page extents (more than the engine resolves at once) maps every page from its own extent. Both
	   parts keep the op's protection. Pass 0: the engine looks each part up; pass 1: the runtime's range callback. */
	for (int pass = 0; pass < 2; pass++) {
		um_skas_set_dax_range(pass ? range : NULL);
		const uint64_t sva = SPLIT_VA + (uint64_t)pass * 0x1000000;
		const char *how = pass ? "range callback" : "per-part lookups";
		const uint64_t rc0 = g_range_calls;
		struct um_skas_info s0, s1;
		um_skas_get_info(&s0);
		r = ops.as_map(as, sva, EXT_B + 2 * PG, 4 * PG, UM_PROT_READ | UM_PROT_EXEC);
		static const uint8_t want[4] = { 0x62, 0x63, 0x70, 0x71 };
		int okb = 1;
		for (int i = 0; i < 4; i++) {
			uint8_t b[16];
			okb &= rd_stub(spid, sva + i * PG + 200, b, sizeof(b)) == 0 && b[0] == want[i] && b[15] == want[i];
		}
		int nvs = count_vmas(spid, sva, sva + 4 * PG, &ino, &flen);
		const int nrx = vmas_perm(spid, sva, sva + 4 * PG, "r-xs");
		um_skas_get_info(&s1);
		CHECK(r == 0 && okb && nvs == 2 && nrx == 2 && s1.dax_dx3_splits == s0.dax_dx3_splits + 1 &&
		      (pass ? g_range_calls > rc0 : g_range_calls == rc0),
		      "%s: a map over extent B's end into extent C maps both files with the op's r-x (rc %ld, bytes ok %d, "
		      "%d VMAs, %d r-xs, splits +%lu, range calls +%lu)", how, (long)r, okb, nvs, nrx,
		      (unsigned long)(s1.dax_dx3_splits - s0.dax_dx3_splits), (unsigned long)(g_range_calls - rc0));
		r = ops.as_map(as, sva + 16 * PG, EXT_C + 2 * PG, 4 * PG, UM_PROT_READ);
		nvs = count_vmas(spid, sva + 16 * PG, sva + 20 * PG, &ino, &flen);
		CHECK(r == -22 && nvs == 0, "%s: a map running past C into no extent: -EINVAL (%ld) and nothing mapped (%d VMAs)",
		      how, (long)r, nvs);
		struct um_as_op sops[16];
		for (int i = 0; i < 16; i++)
			sops[i] = (struct um_as_op){ 1, UM_PROT_READ, sva + 32 * PG + (uint64_t)i * 4 * PG, EXT_B + 3 * PG, 2 * PG };
		um_skas_get_info(&s0);
		r = ops.as_batch(as, sops, 16);
		okb = 1;
		for (int i = 0; i < 16; i++) {
			uint8_t b0[8], b1[8];
			const uint64_t va = sva + 32 * PG + (uint64_t)i * 4 * PG;
			okb &= rd_stub(spid, va, b0, sizeof(b0)) == 0 && b0[0] == 0x63 && rd_stub(spid, va + PG, b1, sizeof(b1)) == 0 &&
			       b1[0] == 0x70;
		}
		um_skas_get_info(&s1);
		CHECK(r == 0 && okb && s1.dax_dx3_splits == s0.dax_dx3_splits + 16 && s1.dax_dx3_sends > s0.dax_dx3_sends,
		      "%s: 16 split ops in one batch: rc %ld, every page the right file %d, splits +%lu, early sends +%lu", how,
		      (long)r, okb, (unsigned long)(s1.dax_dx3_splits - s0.dax_dx3_splits),
		      (unsigned long)(s1.dax_dx3_sends - s0.dax_dx3_sends));
		const uint64_t fva = sva + 128 * PG;
		um_skas_get_info(&s0);
		r = ops.as_map(as, fva, EXT_F, NF * PG, UM_PROT_READ);
		okb = 1;
		for (int i = 0; i < NF; i++) {
			uint8_t b[8];
			okb &= rd_stub(spid, fva + (uint64_t)i * PG + 64, b, sizeof(b)) == 0 && b[0] == 0x60 + i % NPB;
		}
		um_skas_get_info(&s1);
		CHECK(r == 0 && okb && s1.dax_dx3_splits == s0.dax_dx3_splits + 1 && s1.dax_maps == s0.dax_maps + NF,
		      "%s: a map over %d one-page extents: rc %ld, every page its own extent's bytes %d, splits +%lu, mmaps +%lu",
		      how, NF, (long)r, okb, (unsigned long)(s1.dax_dx3_splits - s0.dax_dx3_splits),
		      (unsigned long)(s1.dax_maps - s0.dax_maps));
	}
	/* 2d. P-DX3: the extent behind a part changed while its file was opened in the stub (fresh open, then a second
	   look finds another id): nothing mapped, -EINVAL; the next map of that pa opens the new extent and maps it */
	{
		um_skas_set_dax_range(NULL);
		struct um_skas_info s0, s1;
		um_skas_get_info(&s0);
		g_glooks = 0;
		const uint64_t gva = SPLIT_VA + 0x3000000;
		r = ops.as_map(as, gva, EXT_G, PG, UM_PROT_READ);
		int nvg = count_vmas(spid, gva, gva + PG, &ino, &flen);
		um_skas_get_info(&s1);
		CHECK(r == -22 && nvg == 0 && s1.dax_dx3_stale == s0.dax_dx3_stale + 1 && s1.dax_opens == s0.dax_opens + 1,
		      "extent replaced during the stub open: -EINVAL (%ld), %d VMAs, stale +%lu, opens +%lu", (long)r, nvg,
		      (unsigned long)(s1.dax_dx3_stale - s0.dax_dx3_stale), (unsigned long)(s1.dax_opens - s0.dax_opens));
		r = ops.as_map(as, gva, EXT_G, PG, UM_PROT_READ);
		uint8_t b[8];
		const int okg = rd_stub(spid, gva + 8, b, sizeof(b)) == 0 && b[0] == 0x50;
		um_skas_get_info(&s0);
		CHECK(r == 0 && okg && s0.dax_dx3_stale == s1.dax_dx3_stale && s0.dax_opens == s1.dax_opens + 1,
		      "the next map of that pa opens the new extent and maps it (rc %ld, bytes ok %d, opens +%lu)", (long)r, okg,
		      (unsigned long)(s0.dax_opens - s1.dax_opens));
	}
	/* 2e. P-DX3 + P-PT2: the split runs (one shadow run over two extents) are evicted like any run and mapped again
	   per extent, each page from its own file */
	{
		const int ne = um_skas_pt_evict(as);
		uint8_t b[8];
		const int gone2 = rd_stub(spid, SPLIT_VA, b, sizeof(b)) == -EFAULT && rd_stub(spid, SPLIT_VA + 2 * PG, b, sizeof(b)) == -EFAULT;
		r = ops.as_map(as, DAX_VA + 3 * PG, EXT_PA + 3 * PG, PG, UM_PROT_READ | UM_PROT_EXEC);   /* restores first */
		static const uint8_t want[4] = { 0x62, 0x63, 0x70, 0x71 };
		int okr = 1;
		for (int pass = 0; pass < 2; pass++)
			for (int i = 0; i < 4; i++)
				okr &= rd_stub(spid, SPLIT_VA + (uint64_t)pass * 0x1000000 + i * PG + 300, b, sizeof(b)) == 0 && b[0] == want[i];
		for (int i = 0; i < NF; i++)
			okr &= rd_stub(spid, SPLIT_VA + 128 * PG + (uint64_t)i * PG, b, sizeof(b)) == 0 && b[0] == 0x60 + i % NPB;
		CHECK(ne > 0 && gone2 && r == 0 && okr && um_skas_pt_evicted(as) == 0,
		      "evicted (%d runs; split pages unmapped %d) and restored by the next DAX op: every split page its own file %d",
		      ne, gone2, okr);
	}

	/* 3. truncate from another process, then the task touches the mapping past EOF */
	pid_t c = fork();
	if (c == 0) {
		_exit(ftruncate(g_fd, (off_t)(2 * PG)) ? 1 : 0);
	}
	int ws;
	waitpid(c, &ws, 0);
	uint8_t b[8];
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0 && rd_stub(spid, DAX_VA + 5 * PG, b, sizeof(b)) == -EFAULT &&
	      rd_stub(spid, DAX_VA + PG, b, sizeof(b)) == 0 && b[0] == 0x41,
	      "after another process truncated the file to 2 pages: page 5 unreadable, page 1 still the file");
	/* code: mov (%rdi),%rax ; ud2 */
	static const uint8_t code[] = { 0x48, 0x8b, 0x07, 0x0f, 0x0b };
	memcpy(physmap, code, sizeof(code));
	r = ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	um_uthread_t t;
	r |= ops.uthread_create(as, &t);
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202; regs.rdi = DAX_VA + 5 * PG + 8;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	int64_t rr = ops.uthread_run(t, &regs, &ev);
	CHECK(r == 0 && rr == 0 && ev.kind == UM_UEV_EXCEPTION && ev.host_signo == SIGBUS && ev.host_code == BUS_ADRERR &&
	      ev.esr == DAX_VA + 5 * PG + 8,
	      "load past the new EOF -> EXCEPTION SIGBUS/BUS_ADRERR at %#lx (kind %u signo %d code %d)",
	      (unsigned long)ev.esr, ev.kind, ev.host_signo, ev.host_code);
	regs.rip = TEXT_VA; regs.rdi = DAX_VA + PG;
	memset(&ev, 0, sizeof(ev));
	rr = ops.uthread_run(t, &regs, &ev);
	CHECK(rr == 0 && ev.kind == UM_UEV_EXCEPTION && ev.host_signo == SIGILL && regs.rax == 0x4141414141414141ull,
	      "the same task then loads page 1 fine (rax %#lx) and reaches the ud2", (unsigned long)regs.rax);
	CHECK(ops.as_map(as, DAX_VA + 0x100000, PHYS_BASE + 8 * PG, PG, UM_PROT_READ) == 0, "engine still maps RAM after it");
	ops.uthread_destroy(t);
	ops.as_destroy(as);
#ifdef UM_SKAS_TEST_HOOKS
	/* 4. UM_BOOTEXT_STUB_GONE: a bad DAX open kills the task and the op is dropped, so as_map tells the caller
	   nothing; it must still return only once no thread of the stub can run user code. A thread of the task spins
	   in user code meanwhile (another vCPU). TEST ONLY hook: libumskas-test.a */
	{
		static const uint8_t spin[] = { 0xeb, 0xfe };  /* jmp . */
		memcpy(physmap + 40 * PG, spin, sizeof(spin));   /* a page no other part uses */
		um_as_t a2;
		um_uthread_t t2;
		r = ops.as_create(&a2);
		const pid_t p2 = r ? -1 : um_skas_as_pid(a2);
		r |= ops.as_map(a2, TEXT_VA, PHYS_BASE + 40 * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
		r |= ops.uthread_create(a2, &t2);
		struct spin_ctx sc = { .t = t2 };
		memset(&sc.r, 0, sizeof(sc.r));
		sc.r.rip = TEXT_VA; sc.r.rsp = STACK_TOP - 64; sc.r.rflags = 0x202;
		pthread_t th;
		const int started = !r && pthread_create(&th, NULL, spin_run, &sc) == 0;
		while (started && !atomic_load(&sc.started))
			usleep(1000);
		usleep(20000);
		struct um_skas_info s0, s1;
		um_skas_get_info(&s0);
		um_skas_test_dax_fail(1);
		const int64_t mr = ops.as_map(a2, DAX_VA, EXT_PA, PG, UM_PROT_READ);
		const int gone = p2 > 0 && um_stub_threads_gone(p2);
		um_skas_get_info(&s1);
		um_skas_test_dax_fail(0);
		/* the wait for the end is done once, by the op or by the spinning vCPU's run path (it sees dead too),
		   whichever gets there first; the other finds the stub gone and does not count. gone is what matters. */
		CHECK(started && mr == 0 && gone && s1.dax_errors == s0.dax_errors + 1 &&
		      (s1.gone_waits[1] == s0.gone_waits[1] + 1 || s1.gone_waits[0] == s0.gone_waits[0] + 1),
		      "bad DAX open while a thread spins in user code: as_map returns %ld only after the stub ended (gone %d, "
		      "DAX errors +%lu, op waits +%lu, run-path waits +%lu)", (long)mr, gone,
		      (unsigned long)(s1.dax_errors - s0.dax_errors), (unsigned long)(s1.gone_waits[1] - s0.gone_waits[1]),
		      (unsigned long)(s1.gone_waits[0] - s0.gone_waits[0]));
		if (started)
			pthread_join(th, NULL);
		CHECK(started && sc.rc == 0 && sc.ev.kind == UM_UEV_DEAD, "the spinning thread's run ends with UM_UEV_DEAD (rc %ld kind %u)",
		      (long)sc.rc, sc.ev.kind);
		ops.uthread_destroy(t2);
		ops.as_destroy(a2);
	}
	/* 5. P-DX3: a split map whose SECOND mmap fails in the stub (extent D's file is a directory: ENODEV) must not
	   leave the first part mapped in a task that keeps running while XNU believes the range unmapped: the stub op
	   error kills the task before it runs user code again. The engine may queue the ops for the task's next resume
	   (ring mode), so the task's thread is run after the map: it must end UM_UEV_DEAD, with the stub gone (a task
	   that survived would reach its ud2: EXCEPTION SIGILL) */
	{
		static const uint8_t ud2[] = { 0x0f, 0x0b };
		memcpy(physmap + 41 * PG, ud2, sizeof(ud2));     /* a page no other part uses */
		um_as_t a3;
		um_uthread_t t3;
		r = ops.as_create(&a3);
		const pid_t p3 = r ? -1 : um_skas_as_pid(a3);
		r |= ops.as_map(a3, TEXT_VA, PHYS_BASE + 41 * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
		r |= ops.uthread_create(a3, &t3);
		struct um_skas_info s0, s1;
		um_skas_get_info(&s0);
		const int64_t mr = r ? -1 : ops.as_map(a3, DAX_VA, EXT_E + (NPB - 1) * PG, 2 * PG, UM_PROT_READ);
		struct um_uregs r3;
		memset(&r3, 0, sizeof(r3));
		r3.rip = TEXT_VA; r3.rsp = STACK_TOP - 64; r3.rflags = 0x202;
		struct um_uevent e3;
		memset(&e3, 0, sizeof(e3));
		const int64_t rr3 = r ? -1 : ops.uthread_run(t3, &r3, &e3);
		const int gone = p3 > 0 && um_stub_threads_gone(p3);
		um_skas_get_info(&s1);
		CHECK(!r && rr3 == 0 && e3.kind == UM_UEV_DEAD && gone && s1.stub_op_kills == s0.stub_op_kills + 1 &&
		      s1.dax_dx3_splits == s0.dax_dx3_splits + 1,
		      "second mmap of a split fails in the stub: the task is killed before it runs again (map %ld, run %ld kind %u, "
		      "gone %d, stub op kills +%lu, splits +%lu)", (long)mr, (long)rr3, e3.kind, gone,
		      (unsigned long)(s1.stub_op_kills - s0.stub_op_kills), (unsigned long)(s1.dax_dx3_splits - s0.dax_dx3_splits));
		if (!r) {
			ops.uthread_destroy(t3);
			ops.as_destroy(a3);
		}
	}
#endif
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
