/*
 * Unit test for the DAX window indexes (mem/dax.c): reuse through the (dev, ino) hash, the slot table behind
 * um_dax_unmap / um_dax_lookup / um_dax_lookup_range, and first-fit allocation from the g_scan hint, over the real
 * mem.c window in this process. A random sequence of maps and unmaps is checked step by step against a plain model
 * (a slot bitmap searched from the bottom, a list of live extents). Files are sparse, in a fresh mkdtemp under
 * $TMPDIR or the directory given as argv[1] (left in place: sparse files, no data blocks). TEST_DAX_STANDALONE=1 (sanitizer
 * builds): a plain reservation instead of mem.c's windows.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int um_kwin_init(void);
int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);

/* runtime.c / crash.c stand-ins */
int um_verbose = 0;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
void um_add_fault_hook(um_fault_hook_t hook) { (void)hook; }

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (g_fail <= 40) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } } while (0)

#define SLOT (2ull << 20)
#define NFILE 48
#define NSLOT 512                       /* XNU_UM_DAX_GB=1 */
#define MAXE 4096

struct mext { uint64_t pa, size, alloc, foff; int file, refs; };
static struct mext g_m[MAXE];           /* model: live extents, unordered */
static int g_mn;
static uint8_t g_occ[NSLOT];
static uint64_t g_wpa, g_pg;
static int g_fd[NFILE];
static uint64_t g_fsz[NFILE];
static ino_t g_ino[NFILE];

static uint64_t rnd_state = 0x2545f4914f6cdd1dull;
static uint64_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state;
}

static int model_find(int file, uint64_t foff, uint64_t size)
{
	for (int i = 0; i < g_mn; i++)
		if (g_m[i].file == file && g_m[i].foff == foff && g_m[i].size == size)
			return i;
	return -1;
}

static int model_at(uint64_t pa)       /* the live extent whose [pa, pa + size) holds pa */
{
	for (int i = 0; i < g_mn; i++)
		if (pa >= g_m[i].pa && pa - g_m[i].pa < g_m[i].size)
			return i;
	return -1;
}

/* first fit over the slot bitmap: lowest run of n free slots, -1 if none */
static int64_t model_fit(uint64_t n)
{
	for (uint64_t s = 0; s + n <= NSLOT; s++) {
		uint64_t k = 0;
		while (k < n && !g_occ[s + k])
			k++;
		if (k == n)
			return (int64_t)s;
		s += k;
	}
	return -1;
}

static ino_t fd_ino(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? 0 : st.st_ino;
}

static void check_stats(const char *when)
{
	uint64_t ext, sb, refused, vmas, lim, msb = 0;
	um_dax_stats2(&ext, &sb, &refused, &vmas, &lim);
	for (int i = 0; i < g_mn; i++)
		msb += g_m[i].alloc;
	CHECK(ext == (uint64_t)g_mn && sb == msb, "%s: stats2 extents %llu slot_bytes %llu, model %d %llu", when,
	      (unsigned long long)ext, (unsigned long long)sb, g_mn, (unsigned long long)msb);
}

static void op_map(int file, uint64_t foff, uint64_t req)
{
	const uint64_t size = (req + g_pg - 1) & ~(g_pg - 1);
	uint64_t pa = 0;
	int64_t rc = um_dax_map_fd(g_fd[file], foff, req, &pa);
	int i = model_find(file, foff, size);
	if (i >= 0) {
		CHECK(rc == 0 && pa == g_m[i].pa, "reuse file %d foff %llu size %llu: rc %lld, pa %s", file,
		      (unsigned long long)foff, (unsigned long long)size, (long long)rc, pa == g_m[i].pa ? "same" : "differs");
		if (rc == 0)
			g_m[i].refs++;
		return;
	}
	const uint64_t alloc = (size + SLOT - 1) & ~(SLOT - 1);
	int64_t s = model_fit(alloc / SLOT);
	if (s < 0) {
		CHECK(rc == -UM_DARWIN_ENOMEM, "window full for %llu slots: rc %lld", (unsigned long long)(alloc / SLOT), (long long)rc);
		return;
	}
	CHECK(rc == 0 && pa == g_wpa + (uint64_t)s * SLOT, "new extent file %d size %llu: rc %lld, slot %lld, model slot %lld",
	      file, (unsigned long long)size, (long long)rc, rc == 0 ? (long long)((pa - g_wpa) / SLOT) : -1LL, (long long)s);
	if (rc != 0 || g_mn == MAXE)
		return;
	pa = g_wpa + (uint64_t)s * SLOT;    /* keep the model on its own answer */
	g_m[g_mn++] = (struct mext){ .pa = pa, .size = size, .alloc = alloc, .foff = foff, .file = file, .refs = 1 };
	memset(g_occ + s, 1, alloc / SLOT);
}

static void op_unmap(int i, int wrong_size)
{
	struct mext *e = &g_m[i];
	if (wrong_size) {
		CHECK(um_dax_unmap(e->pa, e->size + g_pg) == -UM_DARWIN_EINVAL, "unmap with the wrong size refused");
		return;
	}
	int64_t rc = um_dax_unmap(e->pa, (rnd() & 1) ? e->size : 0);
	CHECK(rc == 0, "unmap live extent: rc %lld", (long long)rc);
	if (--e->refs == 0) {
		memset(g_occ + (e->pa - g_wpa) / SLOT, 0, e->alloc / SLOT);
		g_m[i] = g_m[--g_mn];
	}
}

static void op_lookup(void)
{
	const uint64_t pa = g_wpa + (rnd() % (NSLOT * SLOT / g_pg)) * g_pg;
	struct um_dax_ref r;
	int rc = um_dax_lookup(pa, g_pg, &r), i = model_at(pa);
	if (i < 0) {
		CHECK(rc == -1, "lookup of a page in no extent: rc %d", rc);
		return;
	}
	const struct mext *e = &g_m[i];
	CHECK(rc == 0 && r.foff == e->foff + (pa - e->pa) && r.len == e->size - (pa - e->pa) && fd_ino(r.fd) == g_ino[e->file],
	      "lookup in an extent: rc %d", rc);
	/* a length past the extent's end is refused */
	CHECK(um_dax_lookup(pa, e->size - (pa - e->pa) + g_pg, &r) == -1, "lookup past the extent's end refused");
}

/* the range from a page of extent e into the next ones, as the model chains them (pa-adjacent live extents) */
static void op_range(int i)
{
	struct um_dax_ref r[4], er[4];
	const struct mext *e = &g_m[i];
	const uint64_t pa = e->pa + (rnd() % (e->size / g_pg)) * g_pg;
	uint64_t len = (1 + rnd() % (3 * SLOT / g_pg)) * g_pg;
	if (pa - g_wpa + len > NSLOT * SLOT)
		len = NSLOT * SLOT - (pa - g_wpa);
	int en = 0;
	uint64_t p = pa, l = len;
	while (l) {
		int k = model_at(p);
		if (k < 0 || (en && g_m[k].pa != p)) {
			en = -1;
			break;
		}
		if (en == 4) {
			en = -2;
			break;
		}
		const uint64_t off = p - g_m[k].pa, n = g_m[k].size - off < l ? g_m[k].size - off : l;
		er[en].foff = g_m[k].foff + off;
		er[en].len = n;
		er[en].fd = g_fd[g_m[k].file];
		en++;
		p += n;
		l -= n;
	}
	int n = um_dax_lookup_range(pa, len, r, 4);
	CHECK(n == en, "lookup_range parts %d, model %d", n, en);
	for (int k = 0; n == en && k < (n > 0 ? n : (n == -2 ? 4 : 0)); k++)
		CHECK(r[k].foff == er[k].foff && r[k].len == er[k].len && fd_ino(r[k].fd) == fd_ino(er[k].fd),
		      "lookup_range part %d", k);
}

/*
 * Threads: MT_THREADS threads map, look up and unmap the same files at once (so they share extents through the hash
 * and the refcount), each holding at most MT_HOLD extents. A thread checks only what its own references pin: lookups
 * of its held extents give its foff and the file's inode, and every unmap of its own reference succeeds.
 */
#define MT_THREADS 4
#define MT_HOLD 8
struct mt_arg { uint64_t seed; int iters, fails, checks; };
struct mt_hold { uint64_t pa, size, foff; int file; };

static uint64_t mt_rnd(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

#define MT_CHECK(c) do { a->checks++; if (!(c)) a->fails++; } while (0)

static void *mt_main(void *p)
{
	struct mt_arg *a = p;
	struct mt_hold h[MT_HOLD];
	int nh = 0;
	for (int t = 0; t < a->iters; t++) {
		const uint64_t k = mt_rnd(&a->seed) % 100;
		if (nh < MT_HOLD && (k < 40 || nh == 0)) {
			const int f = (int)(mt_rnd(&a->seed) % NFILE);
			uint64_t foff = 0, req = g_fsz[f], pa = 0;
			if (k & 1)
				req = (g_fsz[f] + SLOT - 1) & ~(SLOT - 1);
			else if ((k & 2) && g_fsz[f] > g_pg) {
				foff = (mt_rnd(&a->seed) % (g_fsz[f] / g_pg)) * g_pg;
				req = g_fsz[f] - foff;
			}
			const int64_t rc = um_dax_map_fd(g_fd[f], foff, req, &pa);
			MT_CHECK(rc == 0);
			if (rc == 0)
				h[nh++] = (struct mt_hold){ pa, (req + g_pg - 1) & ~(g_pg - 1), foff, f };
		} else if (k < 75) {
			const int i = (int)(mt_rnd(&a->seed) % (uint64_t)nh);
			MT_CHECK(um_dax_unmap(h[i].pa, h[i].size) == 0);
			h[i] = h[--nh];
		} else if (k < 92) {
			const int i = (int)(mt_rnd(&a->seed) % (uint64_t)nh);
			const uint64_t off = (mt_rnd(&a->seed) % (h[i].size / g_pg)) * g_pg;
			struct um_dax_ref r;
			MT_CHECK(um_dax_lookup(h[i].pa + off, g_pg, &r) == 0 && r.foff == h[i].foff + off &&
				 r.len == h[i].size - off && fd_ino(r.fd) == g_ino[h[i].file]);
		} else {
			const int i = (int)(mt_rnd(&a->seed) % (uint64_t)nh);
			struct um_dax_ref r[2];
			const int n = um_dax_lookup_range(h[i].pa, h[i].size, r, 2);
			MT_CHECK(n == 1 && r[0].foff == h[i].foff && r[0].len == h[i].size && fd_ino(r[0].fd) == g_ino[h[i].file]);
		}
	}
	while (nh) {
		nh--;
		MT_CHECK(um_dax_unmap(h[nh].pa, 0) == 0);
	}
	return NULL;
}

static void mt_case(int iters)
{
	pthread_t th[MT_THREADS];
	struct mt_arg a[MT_THREADS];
	for (int i = 0; i < MT_THREADS; i++) {
		a[i] = (struct mt_arg){ .seed = 0x9e3779b97f4a7c15ull * (uint64_t)(i + 1), .iters = iters };
		CHECK(pthread_create(&th[i], NULL, mt_main, &a[i]) == 0, "pthread_create %d", i);
	}
	int fails = 0, checks = 0;
	for (int i = 0; i < MT_THREADS; i++) {
		pthread_join(th[i], NULL);
		fails += a[i].fails;
		checks += a[i].checks;
	}
	CHECK(fails == 0, "threads: %d of %d checks failed", fails, checks);
	printf("test-dax: threads: %d threads, %d checks, %d failed\n", MT_THREADS, checks, fails);
}

/* dax_resident: a file whose pages were dropped from the page cache, some of them read back; then a file of another owner */
static void resident_case(const char *dir)
{
	char p[700], page[4096];
	uint64_t pa, bits = ~0ull;
	const uint32_t n = 64;
	snprintf(p, sizeof(p), "%s/resident", dir);
	const int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	memset(page, 0x5a, sizeof(page));
	for (uint32_t i = 0; i < n; i++)
		CHECK(pwrite(fd, page, sizeof(page), (off_t)i * 4096) == 4096, "write");
	CHECK(um_dax_map_fd(fd, 0, n * 4096, &pa) == 0, "map");
	CHECK(um_dax_resident(pa, n, &bits) == 0 && bits == ~0ull, "just written: all there, got %llx", (unsigned long long)bits);
	CHECK(um_dax_resident(pa + 4096, n, &bits) == -UM_DARWIN_EINVAL && bits == 0, "past the extent: refused");
	CHECK(um_dax_resident(pa, 65, &bits) == -UM_DARWIN_EINVAL && um_dax_resident(pa, 0, &bits) == -UM_DARWIN_EINVAL &&
	      um_dax_resident(pa + 1, 1, &bits) == -UM_DARWIN_EINVAL, "bad arguments");
	CHECK(fsync(fd) == 0 && posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0, "drop");
	CHECK(um_dax_resident(pa, n, &bits) == 0, "look");
	if (bits == ~0ull) {
		printf("test-dax: this file system keeps its pages: the absent case is not tested\n");
	} else {
		CHECK(bits == 0, "dropped: %llx", (unsigned long long)bits);
		CHECK(um_dax_resident(pa, n, &bits) == 0 && bits == 0, "the look read nothing in");
		CHECK(posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM) == 0 && pread(fd, page, 4096, 5 * 4096) == 4096 &&
		      pread(fd, page, 4096, 63 * 4096) == 4096, "read two pages");
		CHECK(um_dax_resident(pa, n, &bits) == 0 && bits == (1ull << 5 | 1ull << 63), "two pages: %llx", (unsigned long long)bits);
		CHECK(um_dax_resident(pa + 5 * 4096, 2, &bits) == 0 && bits == 1, "from the middle: %llx", (unsigned long long)bits);
	}
	CHECK(um_dax_unmap(pa, 0) == 0 && um_dax_resident(pa, 1, &bits) == -UM_DARWIN_EINVAL, "unmapped: refused");
	close(fd);
	const int sys = geteuid() ? open("/etc/passwd", O_RDONLY | O_CLOEXEC) : -1;
	if (sys >= 0) {
		CHECK(um_dax_map_fd(sys, 0, 1, &pa) == 0 && um_dax_resident(pa, 1, &bits) == -UM_DARWIN_EPERM && bits == 0 &&
		      um_dax_unmap(pa, 0) == 0, "another owner's file: no answer");
		close(sys);
	}
}

int main(int argc, char **argv)
{
	setenv("XNU_UM_DAX_GB", "1", 1);
	setenv("XNU_UM_SLIDE_MB", "64", 1);
	setenv("XNU_UM_GPU_MB", "64", 1);
	setenv("XNU_UM_GPU_HOST_MB", "4", 1);
	g_pg = (uint64_t)sysconf(_SC_PAGESIZE);
	if (getenv("TEST_DAX_STANDALONE")) {
		/* sanitizer builds: mem.c's fixed kernel window collides with the shadow map, so give dax.c a plain reservation */
		void *va = mmap(NULL, NSLOT * SLOT, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		CHECK(va != MAP_FAILED, "standalone window reservation");
		if (va != MAP_FAILED)
			um_dax_window_init(va, 0x840000000ull, NSLOT * SLOT);
	} else {
		CHECK(um_kwin_init() == 0, "um_kwin_init");
		CHECK(um_physmem_init(0x800000000ull, 64ull << 20, 0) == 0, "um_physmem_init");
	}
	uint64_t wsz;
	CHECK(um_dax_window(&g_wpa, &wsz) == 1 && wsz == NSLOT * SLOT, "DAX window 1 GiB");
	if (g_fail)
		return 1;

	char dir[512];
	if (argc > 1) {
		snprintf(dir, sizeof(dir), "%s", argv[1]);
	} else {
		const char *t = getenv("TMPDIR");
		snprintf(dir, sizeof(dir), "%s/umdax-test.XXXXXX", t && *t ? t : "/tmp");
		CHECK(mkdtemp(dir) != NULL, "mkdtemp %s", dir);
	}
	for (int f = 0; f < NFILE; f++) {
		char p[700];
		snprintf(p, sizeof(p), "%s/f%02d", dir, f);
		g_fd[f] = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		/* 1 page .. 5 MiB: extents of 1-3 slots */
		g_fsz[f] = f < 4 ? g_pg : (1 + rnd() % (5 * SLOT / 2 / g_pg)) * g_pg;
		CHECK(g_fd[f] >= 0 && ftruncate(g_fd[f], (off_t)g_fsz[f]) == 0, "file %s", p);
		g_ino[f] = fd_ino(g_fd[f]);
	}
	if (g_fail)
		return 1;

	/* fixed cases: reuse, a second size of the same file, refusals */
	uint64_t a, b, c;
	CHECK(um_dax_map_fd(g_fd[0], 0, g_pg, &a) == 0 && a == g_wpa, "first extent at the window's base");
	CHECK(um_dax_map_fd(g_fd[0], 0, g_pg, &b) == 0 && b == a, "same (inode, off, size): same pa");
	CHECK(um_dax_map_fd(g_fd[0], 0, SLOT, &c) == 0 && c == a + SLOT, "same file, slot size: a new extent in the next slot");
	CHECK(um_dax_unmap(a + g_pg, 0) == -UM_DARWIN_EINVAL, "unmap of a pa inside an extent refused");
	CHECK(um_dax_unmap(g_wpa - SLOT, 0) == -UM_DARWIN_EINVAL, "unmap below the window refused");
	CHECK(um_dax_unmap(a, 0) == 0 && um_dax_unmap(a, 0) == 0 && um_dax_unmap(a, 0) == -UM_DARWIN_EINVAL,
	      "two refs, two unmaps, then none");
	CHECK(um_dax_map_fd(g_fd[1], 0, g_pg, &a) == 0 && a == g_wpa, "the freed base slot is used again (scan hint moved back)");
	/* ctime ticks with the kernel's coarse clock: wait a few ticks so the change shows */
	struct stat s0, s1;
	const struct timespec nap = { 0, 50 * 1000 * 1000 };
	CHECK(fstat(g_fd[1], &s0) == 0 && nanosleep(&nap, NULL) == 0 && fchmod(g_fd[1], 0640) == 0 && fstat(g_fd[1], &s1) == 0 &&
	      (s0.st_ctim.tv_sec != s1.st_ctim.tv_sec || s0.st_ctim.tv_nsec != s1.st_ctim.tv_nsec), "fchmod moved ctime");
	CHECK(um_dax_map_fd(g_fd[1], 0, g_pg, &b) == 0 && b != a, "a ctime change gives a new extent, not the old one");
	CHECK(um_dax_unmap(a, 0) == 0 && um_dax_unmap(b, 0) == 0 && um_dax_unmap(c, 0) == 0, "fixed-case extents unmapped");
	check_stats("after the fixed cases");
	g_ino[1] = fd_ino(g_fd[1]);

	/* random sequence against the model; the window (512 slots) fills now and then, so ENOMEM is covered */
	const int steps = argc > 2 ? atoi(argv[2]) : 200000;
	for (int t = 0; t < steps; t++) {
		const uint64_t k = rnd() % 100;
		if (k < 45 || g_mn == 0) {
			const int f = (int)(rnd() % NFILE);
			const uint64_t m = rnd() % 4;
			/* the kernel's sizes: the file's size, its slot-rounded size, a later window of it */
			uint64_t foff = 0, req = g_fsz[f];
			if (m == 1)
				req = (g_fsz[f] + SLOT - 1) & ~(SLOT - 1);
			else if (m == 2 && g_fsz[f] > g_pg) {
				foff = (rnd() % (g_fsz[f] / g_pg)) * g_pg;
				req = g_fsz[f] - foff;
			}
			op_map(f, foff, req);
		} else if (k < 85) {
			op_unmap((int)(rnd() % (uint64_t)g_mn), k < 47);
		} else if (k < 95) {
			op_lookup();
		} else {
			op_range((int)(rnd() % (uint64_t)g_mn));
		}
		if (!(t & 1023))
			check_stats("random step");
		if (g_fail > 40)
			break;
	}
	check_stats("after the random steps");
	while (g_mn)
		op_unmap(0, 0);
	check_stats("all unmapped");
	CHECK(um_dax_map_fd(g_fd[2], 0, g_pg, &a) == 0 && a == g_wpa && um_dax_unmap(a, 0) == 0, "empty window: base slot again");

	resident_case(dir);
	mt_case(argc > 3 ? atoi(argv[3]) : 50000);
	check_stats("after the threads");

	uint64_t maps, unmaps, bytes, sigbus;
	um_dax_stats(&maps, &unmaps, &bytes, &sigbus);
	CHECK(maps == unmaps && bytes == 0, "stats: maps %llu unmaps %llu bytes %llu", (unsigned long long)maps,
	      (unsigned long long)unmaps, (unsigned long long)bytes);
	printf("test-dax: %d checks, %d failed (%d random steps, %llu extents made)\n", g_checks, g_fail, steps,
	       (unsigned long long)maps);
	return g_fail ? 1 : 0;
}
