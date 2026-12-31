/*
 * um-slidegen: P-PERF5 (b) strict variant. Computes the slid runs of the dyld shared cache on the host, so no guest
 * kernel ever writes pages that other guests map.
 *
 *   um-slidegen --seed N --out BASE CACHEFILE...
 *
 * N: the um_slide_fixed seed of this host boot (run-macos's per-host-boot random seed file), nonzero 32-bit.
 * BASE: an owner-only (0700) directory outside anything a container mounts writable (run-macos: ~/.cache/xnu-um/slide
 * on disk). CACHEFILE: the cache and its subcaches from the read-only root export (untrusted input, see slidegen.h).
 *
 * Output: BASE/<id>/ (mode 0500, id = sha256 over seed, slide and the files' uuids and runs) holding one file per run,
 * slide-<key hex> (0444, the run's slid bytes, key as in slidegen.h), and MANIFEST (0444: "sha256 name file uuid
 * mapping file_off size slide" per run, "# refused ..." for runs that failed a check). Built in BASE/.tmp-XXXXXX by
 * --jobs worker threads (default: the CPUs this process may run on, at most 16), one run each at a time, written
 * through a shared mapping of the output file and not fsync'd, then renamed into place, under flock(BASE/.lock).
 * An existing BASE/<id> is reused: the first use in a host boot compares every file with MANIFEST's sha256 (then
 * BASE/<id>.verified records the boot), later uses check names and sizes; one that fails is moved aside
 * (BASE/.bad-<id>-<pid>, "bad: PATH") and rebuilt. Older generations are listed ("old: PATH"); nothing is removed.
 * Prints "dir: BASE/<id>" on success. Exit 0 ok, 1 usage / input / I/O error, 2 a bad dir could not be moved aside.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "slidegen.h"
#include "sha256.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXF 32
#define SG_MAX_JOBS 16

struct file {
	const char *path, *base;
	int fd;
	struct sg_cache c;
};

static void hex(const uint8_t *p, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		snprintf(out + 2 * i, 3, "%02x", p[i]);
}

static long long host_btime(void)
{
	FILE *f = fopen("/proc/stat", "re");
	char line[256];
	long long bt = -1;
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "btime ", 6)) {
			bt = strtoll(line + 6, NULL, 10);
			break;
		}
	fclose(f);
	return bt;
}

/* BASE must be a real directory owned by us with no group/other access; created 0700 if missing */
static int base_ok(const char *base)
{
	struct stat st;
	if (lstat(base, &st) && errno == ENOENT && mkdir(base, 0700) == 0 && lstat(base, &st) == 0)
		;
	else if (lstat(base, &st))
		return fprintf(stderr, "um-slidegen: %s: %s\n", base, strerror(errno)), -1;
	if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077))
		return fprintf(stderr, "um-slidegen: %s must be a directory owned by uid %u with mode 0700 (is %o uid %u)\n",
			       base, (unsigned)getuid(), (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid), -1;
	return 0;
}

/* id of this generation: seed, slide, and every file's uuid and runs, in uuid order */
static int cmp_uuid(const void *a, const void *b)
{
	return memcmp(((const struct file *)a)->c.uuid, ((const struct file *)b)->c.uuid, 16);
}

static void gen_id(struct file *f, int n, uint32_t seed, uint32_t slide, char out[65])
{
	struct sg_sha256 c;
	uint8_t d[32];
	sg_sha256_init(&c);
	sg_sha256_add(&c, "xnu-um slidegen v1", 18);
	sg_sha256_add(&c, &seed, 4);
	sg_sha256_add(&c, &slide, 4);
	qsort(f, (size_t)n, sizeof(*f), cmp_uuid);
	for (int i = 0; i < n; i++) {
		sg_sha256_add(&c, f[i].c.uuid, 16);
		for (uint32_t j = 0; j < f[i].c.nruns; j++) {
			sg_sha256_add(&c, &f[i].c.runs[j].file_off, 8);
			sg_sha256_add(&c, &f[i].c.runs[j].size, 8);
		}
	}
	sg_sha256_done(&c, d);
	hex(d, 32, out);
}

static int sha_file(int dfd, const char *name, uint64_t *size, uint8_t out[32])
{
	int fd = openat(dfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	*size = (uint64_t)st.st_size;
	if (out) {
		struct sg_sha256 c;
		static uint8_t buf[1 << 20];
		ssize_t r;
		sg_sha256_init(&c);
		while ((r = read(fd, buf, sizeof(buf))) > 0)
			sg_sha256_add(&c, buf, (size_t)r);
		sg_sha256_done(&c, out);
		if (r < 0) {
			close(fd);
			return -1;
		}
	}
	close(fd);
	return 0;
}

/* check an existing generation against its MANIFEST: full = compare sha256, else names and sizes */
static int verify(const char *dir, int full, int *nruns)
{
	char line[512];
	int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW), bad = 0;
	*nruns = 0;
	if (dfd < 0)
		return -1;
	int mfd = openat(dfd, "MANIFEST", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	FILE *m = mfd < 0 ? NULL : fdopen(mfd, "r");
	if (!m) {
		if (mfd >= 0)
			close(mfd);
		close(dfd);
		return -1;
	}
	while (fgets(line, sizeof(line), m)) {
		char sha[65], name[80], file[256], uuid[33], mi[16];
		unsigned long long foff, size, slide;
		if (line[0] == '#')
			continue;
		if (sscanf(line, "%64s %79s %255s %32s %15s %llx %llx %llx", sha, name, file, uuid, mi, &foff, &size, &slide) != 8 ||
		    strncmp(name, "slide-", 6) || strchr(name, '/')) {
			bad++;
			continue;
		}
		uint64_t got = 0;
		uint8_t d[32];
		char dh[65];
		if (sha_file(dfd, name, &got, full ? d : NULL) || got != size) {
			fprintf(stderr, "um-slidegen: %s/%s: missing or size %llu != %llu\n", dir, name, (unsigned long long)got, size);
			bad++;
			continue;
		}
		if (full) {
			hex(d, 32, dh);
			if (strcmp(dh, sha)) {
				fprintf(stderr, "um-slidegen: %s/%s: sha256 %s != MANIFEST %s\n", dir, name, dh, sha);
				bad++;
				continue;
			}
		}
		(*nruns)++;
	}
	fclose(m);
	close(dfd);
	return bad ? -1 : 0;
}

static void write_marker(const char *base, const char *id, long long bt)
{
	char p[PATH_MAX], t[PATH_MAX];
	snprintf(p, sizeof(p), "%s/%s.verified", base, id);
	snprintf(t, sizeof(t), "%s/.%s.verified.tmp", base, id);
	FILE *f = fopen(t, "we");
	if (!f)
		return;
	fprintf(f, "%lld\n", bt);
	if (fclose(f) == 0)
		rename(t, p);
}

static int marker_is(const char *base, const char *id, long long bt)
{
	char p[PATH_MAX];
	long long v = -2;
	snprintf(p, sizeof(p), "%s/%s.verified", base, id);
	FILE *f = fopen(p, "re");
	if (!f)
		return 0;
	if (fscanf(f, "%lld", &v) != 1)
		v = -2;
	fclose(f);
	return v == bt && bt >= 0;
}

static void list_old(const char *base, const char *id)
{
	DIR *d = opendir(base);
	struct dirent *e;
	if (!d)
		return;
	while ((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		/* (called under the lock after our own temp dir was renamed: any .tmp- left is a killed build's) */
		if (!strncmp(e->d_name, ".tmp-", 5) || !strncmp(e->d_name, ".bad-", 5))
			printf("old: %s/%s\n", base, e->d_name);
		if (n != 64 || !strcmp(e->d_name, id) || strspn(e->d_name, "0123456789abcdef") != 64)
			continue;
		printf("old: %s/%s\n", base, e->d_name);
	}
	closedir(d);
}

/* One run of a generation, done by a worker: the slid bytes go straight into the mapped output file (no second
   buffer), then their sha256. state: 0 ok, 1 refused (failed a check; the file is truncated to 0 and renamed
   refused-<n>, never published as a run), -1 an I/O error (the whole build fails). */
struct task {
	struct file *f;
	const struct sg_run *r;
	int dfd, state, n;
	uint32_t slide;
	char name[80], sha[65], err[256];
};

static void run_task(struct task *t)
{
	uint8_t key[32], d[32];
	char tn[32];
	sg_key(t->f->c.uuid, t->r->file_off, t->r->size, t->slide, key);
	memcpy(t->name, "slide-", 6);
	hex(key, 32, t->name + 6);
	snprintf(tn, sizeof(tn), "part-%d", t->n);
	int fd = openat(t->dfd, tn, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	void *p = MAP_FAILED;
	if (fd < 0 || ftruncate(fd, (off_t)t->r->size) ||
	    (p = mmap(NULL, t->r->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
		snprintf(t->err, sizeof(t->err), "%s: %s", tn, strerror(errno));
		t->state = -1;
		if (fd >= 0)
			close(fd);
		return;
	}
	if (sg_slide_run(t->f->fd, &t->f->c, t->r, t->slide, p, t->err, sizeof(t->err))) {
		munmap(p, t->r->size);
		char rn[32];
		snprintf(rn, sizeof(rn), "refused-%d", t->n);
		t->state = ftruncate(fd, 0) || renameat(t->dfd, tn, t->dfd, rn) ? -1 : 1;
		close(fd);
		return;
	}
	sg_sha256(p, t->r->size, d);
	hex(d, 32, t->sha);
	/* no fsync: a generation is only used in the host boot that made it (the seed is per host boot), and a reuse
	   after a host restart compares every file with MANIFEST's sha256 first (the .verified marker holds btime) */
	if (munmap(p, t->r->size) || fchmod(fd, 0444) || close(fd) || renameat(t->dfd, tn, t->dfd, t->name)) {
		snprintf(t->err, sizeof(t->err), "%s: %s", t->name, strerror(errno));
		t->state = -1;
		return;
	}
	t->state = 0;
}

struct pool {
	struct task *t;
	int n;
	atomic_int next;
};

static void *worker(void *arg)
{
	struct pool *pl = arg;
	for (int i; (i = atomic_fetch_add(&pl->next, 1)) < pl->n;)
		run_task(&pl->t[i]);
	return NULL;
}

static int build(const char *base, const char *id, struct file *f, int n, uint32_t slide, int jobs, int *nruns,
		 int *nref)
{
	char tmp[PATH_MAX], fin[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s/.tmp-XXXXXX", base);
	snprintf(fin, sizeof(fin), "%s/%s", base, id);
	if (!mkdtemp(tmp))
		return fprintf(stderr, "um-slidegen: mkdtemp in %s: %s\n", base, strerror(errno)), -1;
	int dfd = open(tmp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0)
		return fprintf(stderr, "um-slidegen: %s: %s\n", tmp, strerror(errno)), -1;
	int nt = 0;
	for (int i = 0; i < n; i++)
		nt += (int)f[i].c.nruns;
	struct task *t = calloc((size_t)nt + 1, sizeof(*t));
	if (!t)
		return fprintf(stderr, "um-slidegen: out of memory\n"), -1;
	for (int i = 0, k = 0; i < n; i++)
		for (uint32_t j = 0; j < f[i].c.nruns; j++, k++)
			t[k] = (struct task){ .f = &f[i], .r = &f[i].c.runs[j], .dfd = dfd, .n = k, .slide = slide };
	/* largest runs first, so the last worker is not left with one big run */
	for (int a = 1; a < nt; a++)
		for (int b = a; b > 0 && t[b].r->size > t[b - 1].r->size; b--) {
			struct task x = t[b];
			t[b] = t[b - 1];
			t[b - 1] = x;
		}
	struct pool pl = { .t = t, .n = nt };
	atomic_init(&pl.next, 0);
	if (jobs > nt)
		jobs = nt;
	pthread_t th[SG_MAX_JOBS];
	int started = 0;
	for (; started < jobs - 1; started++)
		if (pthread_create(&th[started], NULL, worker, &pl))
			break;
	worker(&pl);
	for (int i = 0; i < started; i++)
		pthread_join(th[i], NULL);

	int mfd = openat(dfd, "MANIFEST", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	FILE *m = mfd < 0 ? NULL : fdopen(mfd, "w");
	if (!m)
		return fprintf(stderr, "um-slidegen: %s/MANIFEST: %s\n", tmp, strerror(errno)), free(t), -1;
	fprintf(m, "# um-slidegen: sha256 name file uuid mapping file_off size slide (slide %#x)\n", slide);
	*nruns = *nref = 0;
	int bad = 0;
	for (int i = 0; i < nt; i++) {
		char uh[33];
		hex(t[i].f->c.uuid, 16, uh);
		if (t[i].state < 0) {
			fprintf(stderr, "um-slidegen: %s/%s\n", tmp, t[i].err);
			bad++;
		} else if (t[i].state > 0) {
			fprintf(m, "# refused %s m%u: %s\n", t[i].f->base, t[i].r->index, t[i].err);
			fprintf(stderr, "um-slidegen: %s mapping %u refused: %s\n", t[i].f->path, t[i].r->index, t[i].err);
			(*nref)++;
		} else {
			fprintf(m, "%s %s %s %s m%u %llx %llx %x\n", t[i].sha, t[i].name, t[i].f->base, uh, t[i].r->index,
				(unsigned long long)t[i].r->file_off, (unsigned long long)t[i].r->size, slide);
			(*nruns)++;
		}
	}
	free(t);
	if (fchmod(mfd, 0444) || fclose(m) || bad)
		return fprintf(stderr, "um-slidegen: %s not published (%s)\n", tmp, bad ? "I/O errors" : strerror(errno)), -1;
	if (fchmod(dfd, 0500) || close(dfd) || rename(tmp, fin))
		return fprintf(stderr, "um-slidegen: publishing %s: %s\n", fin, strerror(errno)), -1;
	return 0;
}

static int cpus(void)
{
	cpu_set_t s;
	int n = sched_getaffinity(0, sizeof(s), &s) ? 1 : CPU_COUNT(&s);
	return n < 1 ? 1 : n > SG_MAX_JOBS ? SG_MAX_JOBS : n;
}

int main(int argc, char **argv)
{
	const char *base = NULL;
	unsigned long long seed = 0;
	struct file f[MAXF];
	int n = 0, jobs = cpus();
	char err[256];
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--seed") && i + 1 < argc)
			seed = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--out") && i + 1 < argc)
			base = argv[++i];
		else if (!strcmp(argv[i], "--jobs") && i + 1 < argc)
			jobs = atoi(argv[++i]);
		else if (argv[i][0] == '-' || n == MAXF)
			return fprintf(stderr, "usage: um-slidegen [--jobs N] --seed N --out BASE CACHEFILE...\n"), 1;
		else
			f[n++].path = argv[i];
	}
	if (!base || !n || seed == 0 || seed > UINT32_MAX || jobs < 1 || jobs > SG_MAX_JOBS)
		return fprintf(stderr, "usage: um-slidegen [--jobs 1-%d] --seed N (nonzero, 32-bit) --out BASE CACHEFILE...\n",
			       SG_MAX_JOBS), 1;
	if (strlen(base) > PATH_MAX - 128)
		return fprintf(stderr, "um-slidegen: BASE path too long\n"), 1;
	if (base_ok(base))
		return 1;
	uint64_t max_slide = 0;
	int nmain = 0;
	for (int i = 0; i < n; i++) {
		const char *s = strrchr(f[i].path, '/');
		f[i].base = s ? s + 1 : f[i].path;
		f[i].fd = open(f[i].path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (f[i].fd < 0)
			return fprintf(stderr, "um-slidegen: %s: %s\n", f[i].path, strerror(errno)), 1;
		if (sg_parse(f[i].fd, &f[i].c, err, sizeof(err)))
			return fprintf(stderr, "um-slidegen: %s: %s\n", f[i].path, err), 1;
		if (f[i].c.max_slide) {
			max_slide = f[i].c.max_slide;
			nmain++;
		}
	}
	if (nmain != 1 || max_slide > UINT32_MAX)
		return fprintf(stderr, "um-slidegen: need exactly one main cache with a 32-bit maxSlide (found %d)\n", nmain), 1;
	uint32_t slide = sg_slide_amount((uint32_t)seed, (uint32_t)max_slide);
	char id[65], lk[PATH_MAX], dir[PATH_MAX];
	gen_id(f, n, (uint32_t)seed, slide, id);
	snprintf(lk, sizeof(lk), "%s/.lock", base);
	snprintf(dir, sizeof(dir), "%s/%s", base, id);
	int lfd = open(lk, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (lfd < 0 || flock(lfd, LOCK_EX))
		return fprintf(stderr, "um-slidegen: lock %s: %s\n", lk, strerror(errno)), 1;
	long long bt = host_btime();
	struct stat st;
	int nruns = 0, nref = 0;
	int reused = 0, full = 0;
	if (lstat(dir, &st) == 0) {
		full = !marker_is(base, id, bt);
		if (S_ISDIR(st.st_mode) && !verify(dir, full, &nruns))
			reused = 1;
		else {
			/* a damaged generation (e.g. a host crash before writeback) is moved aside, never removed, and rebuilt */
			char bad[PATH_MAX];
			snprintf(bad, sizeof(bad), "%s/.bad-%s-%ld", base, id, (long)getpid());
			if (rename(dir, bad))
				return fprintf(stderr, "um-slidegen: %s failed verification and cannot be moved aside: %s\n", dir,
					       strerror(errno)), 2;
			printf("bad: %s (failed verification, moved aside)\n", bad);
		}
	}
	if (reused) {
		if (full)
			write_marker(base, id, bt);
	} else {
		if (build(base, id, f, n, slide, jobs, &nruns, &nref))
			return 1;
		write_marker(base, id, bt);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
	if (reused)
		printf("um-slidegen: %s: %d runs, slide %#x, reused (%s), %ld ms\n", dir, nruns, slide,
		       full ? "sha256 verified" : "sizes", ms);
	else {
		printf("um-slidegen: %s: %d runs (%d refused), slide %#x, created, %d jobs, %ld ms\n", dir, nruns, nref, slide,
		       jobs, ms);
		list_old(base, id);
	}
	printf("dir: %s\n", dir);
	return 0;
}
