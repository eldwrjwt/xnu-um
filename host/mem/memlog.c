/*
 * xnu-um host: per-memfd memory logger. The container's shmem is mostly ours and comes in a few big pieces:
 * the guest RAM memfd (with the slide window past the RAM at offset = RAM size), the GPU window memfd, small
 * runtime memfds (SKAS stub code, mailboxes) and the helpers' own memfds. An OOM kill (EXIT=137) leaves no exit
 * report, so this samples periodically and writes one
 * line per sample to stderr (the run log):
 *   memlog <t> s: MiB ram R slide S gpu G own O | cg shmem C anon A file F cur U max X | rest Z | <helper> shmem H anon N [| lazy L (of A), fast mode only]
 *     ram/slide/gpu/own: allocated blocks of our memfds (fstat st_blocks; slide: mincore over the slide window VA, as
 *       the slide window shares the RAM memfd); rest = cgroup shmem - (ram + slide + gpu + own), i.e. helper memfds
 *       and anything else in the container; per helper: /proc/<pid>/status RssShmem (includes the GPU window pages it
 *       maps, so it overlaps the gpu column) and RssAnon.
 * Interval XNU_UM_MEMLOG_S (default 10, 0 = off). When cgroup shmem grows by >= 128 MiB between samples the line is
 * tagged "SPIKE" and the next 30 samples come every second, so a runaway is attributed before an OOM kill.
 * Cost per sample: a few fstat/read calls plus one mincore over the slide window (1 GiB -> 256 K vector bytes, about
 * 0.2 ms). The thread inherits the main thread's signal mask (IRQ signals blocked), like the timer thread.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "runtime_int.h"
#include "inproc.h"
#include "um_helper.h"

#define MIB (1024.0 * 1024.0)

static uint64_t g_t0;
static double g_last_cg = -1;
static int g_maps;                              /* XNU_UM_MEMLOG_MAPS=1 */

static uint64_t fd_blocks(int fd)
{
	struct stat st;
	return fd >= 0 && !fstat(fd, &st) ? (uint64_t)st.st_blocks * 512u : 0;
}

/* resident pages of the slide window (part of the RAM memfd) */
static uint64_t slide_resident(void)
{
	uint64_t pa = 0, size = 0, off = 0;
	if (!um_slide_window(&pa, &size, &off))
		return 0;
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	uint8_t *va = (uint8_t *)um_physmem_map() + (pa - um_physmem_base());
	static unsigned char vec[65536];
	uint64_t res = 0;
	for (uint64_t o = 0; o < size; o += sizeof(vec) * pg) {
		uint64_t n = size - o < sizeof(vec) * pg ? size - o : sizeof(vec) * pg;
		if (mincore(va + o, n, vec))
			return 0;
		for (uint64_t i = 0; i < n / pg; i++)
			res += vec[i] & 1;
	}
	return res * pg;
}

/* our memfds other than RAM and GPU (from /proc/self/fd) */
static uint64_t own_memfds(int ramfd, int gpufd)
{
	DIR *d = opendir("/proc/self/fd");
	if (!d)
		return 0;
	uint64_t sum = 0;
	struct dirent *e;
	char p[64], l[96];
	while ((e = readdir(d))) {
		int fd = atoi(e->d_name);
		if (e->d_name[0] < '0' || e->d_name[0] > '9' || fd == ramfd || fd == gpufd || fd == dirfd(d))
			continue;
		snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
		ssize_t n = readlink(p, l, sizeof(l) - 1);
		if (n > 7 && !memcmp(l, "/memfd:", 7))
			sum += fd_blocks(fd);
	}
	closedir(d);
	return sum;
}

/* "key value" lines (cgroup memory.stat, /proc/pid/status "Key:   N kB") */
static int read_keys(const char *path, const char *const *keys, double *out, int n, double unit)
{
	FILE *f = fopen(path, "re");
	if (!f)
		return -1;
	char line[256];
	while (fgets(line, sizeof(line), f))
		for (int i = 0; i < n; i++) {
			size_t k = strlen(keys[i]);
			if (!strncmp(line, keys[i], k) && (line[k] == ' ' || line[k] == '\t'))
				out[i] = strtod(line + k + 1, NULL) * unit / MIB;
		}
	fclose(f);
	return 0;
}

static double read_one(const char *path)
{
	FILE *f = fopen(path, "re");
	char b[64] = "";
	if (!f)
		return -1;
	if (!fgets(b, sizeof(b), f))
		b[0] = 0;
	fclose(f);
	return !strncmp(b, "max", 3) ? -2 : b[0] ? strtod(b, NULL) / MIB : -1;
}

/* the /proc/self/fd walk (a readlink per fd; thousands with the SKAS stubs' fds) was most of the 13 ms/s
   this thread used on an idle GUI boot. Their sum changes rarely: walk at most once a minute, and always for tagged
   samples (exit). Fast mode after a spike must not walk either: a login spikes all the time, and a walk a second cost
   8 to 10 CPU s of it (about 3%), in ring mode as well.
   the once-a-minute walk (about 130 ms) was still most of this thread's 0.2% of a CPU on an idle desktop.
   An own memfd that grows or shrinks moves the cgroup shmem not explained by ram + slide + gpu (rest0), so the walk
   is skipped while rest0 stays within OWN_REWALK_MIB of its value at the last walk; it still runs at least every
   OWN_REWALK_MAX_NS (10 min), and every sample when rest0 is unknown (no cgroup memory.stat). */
#define OWN_REWALK_MIB 4.0
#define OWN_REWALK_MAX_NS 600000000000ull
static unsigned g_fast;
static int64_t g_own_memfds = -1;              /* own_cached's last figure, for um_mem_room_own; -1: none yet */
static int64_t g_own_big_at;                   /* of it, big_memfds() at that walk */
static int64_t big_memfds(void);
static uint64_t own_cached(int ramfd, int gpufd, int force, double rest0)
{
	static uint64_t val, at;
	static double rest0_at;
	static int have;
	const uint64_t now = um_now_ns();
	const int moved = rest0 < 0 || rest0_at < 0 || rest0 - rest0_at >= OWN_REWALK_MIB ||
			  rest0_at - rest0 >= OWN_REWALK_MIB;
	if (force || !have || now - at >= OWN_REWALK_MAX_NS || (moved && now - at >= 60000000000ull)) {
		val = own_memfds(ramfd, gpufd);
		at = now;
		rest0_at = rest0;
		have = 1;
		__atomic_store_n(&g_own_big_at, big_memfds(), __ATOMIC_RELAXED);
		__atomic_store_n(&g_own_memfds, (int64_t)val, __ATOMIC_RELAXED);
	}
	return val;
}

extern double um_ip_lazy_mib(void) __attribute__((weak));       /* in-process mode: MADV_FREE pages still there, part of cg anon */
void um_memlog_sample(const char *tag)
{
	int gfd = -1;
	uint64_t gpa = 0, gsz = 0;
	int ramfd = um_physmem_fd();
	if (!um_gpu_window(&gpa, &gsz, &gfd))
		gfd = -1;
	double slide = slide_resident() / MIB;
	double ram = fd_blocks(ramfd) / MIB - slide;
	double gpu = fd_blocks(gfd) / MIB;
	static const char *const ck[] = { "shmem", "anon", "file" };
	double cg[3] = { -1, -1, -1 };
	read_keys("/sys/fs/cgroup/memory.stat", ck, cg, 3, 1.0);
	double own = own_cached(ramfd, gfd, tag != NULL, cg[0] >= 0 ? cg[0] - (ram + slide + gpu) : -1) / MIB;
	double cur = read_one("/sys/fs/cgroup/memory.current"), mx = read_one("/sys/fs/cgroup/memory.max");
	char hb[256] = "";
	size_t hl = 0;
	for (int i = 0; i < UM_HELPER_LIVE_MAX; i++) {
		pid_t pid;
		char name[32];
		if (!um_helper_live(i, &pid, name, sizeof(name)))
			continue;
		static const char *const sk[] = { "RssShmem:", "RssAnon:" };
		double sv[2] = { -1, -1 };
		char p[48];
		snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
		read_keys(p, sk, sv, 2, 1024.0);
		int w = snprintf(hb + hl, sizeof(hb) - hl, " | %s shmem %.0f anon %.0f", name, sv[0], sv[1]);
		hl = w < 0 || (size_t)w >= sizeof(hb) - hl ? sizeof(hb) - 1 : hl + (size_t)w;
	}
	char mxs[24];
	if (mx == -2)
		snprintf(mxs, sizeof(mxs), "none");
	else
		snprintf(mxs, sizeof(mxs), "%.0f", mx);
	double rest = cg[0] >= 0 ? cg[0] - (ram + slide + gpu + own) : -1;
	const char *spike = g_last_cg >= 0 && cg[0] >= 0 && cg[0] - g_last_cg >= 128 ? " SPIKE" : "";
	char lz[32] = "";
	if (um_ip_on && um_ip_lazy_mib)
		snprintf(lz, sizeof(lz), " | lazy %.0f", um_ip_lazy_mib());
	char mp[32] = "";
	if (g_maps) {                                 /* XNU_UM_MEMLOG_MAPS=1: this process's mappings (Linux allows vm.max_map_count) */
		static char mb[65536];
		long n = 0, r;
		const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
		while (fd >= 0 && (r = read(fd, mb, sizeof(mb))) > 0)
			for (long i = 0; i < r; i++)
				n += mb[i] == '\n';
		if (fd >= 0)
			close(fd);
		snprintf(mp, sizeof(mp), " | maps %ld", n);
	}
	char os_[64] = "";
	uint64_t osn, osmax;
	um_mem_room_own_stats(&osn, &osmax);
	if (osn)                                      /* the room's own use (XNU_UM_JOB_MB without a container limit) */
		snprintf(os_, sizeof(os_), " | ownsums %llu max %llu us", (unsigned long long)osn,
		         (unsigned long long)(osmax / 1000));
	um_log("memlog %.0f s%s%s: MiB ram %.0f slide %.0f gpu %.0f own %.1f | cg shmem %.0f anon %.0f file %.0f cur %.0f max %s"
	       " | rest %.0f%s%s%s%s",
	       (double)(um_now_ns() - g_t0) / 1e9, tag ? " " : "", tag ? tag : spike, ram, slide, gpu, own, cg[0], cg[1], cg[2],
	       cur, mxs, rest, hb, lz, mp, os_);
	if (cg[0] >= 0)
		g_last_cg = cg[0];
}

static void *memlog_main(void *arg)
{
	unsigned iv = (unsigned)(uintptr_t)arg;
	for (;;) {
		double before = g_last_cg;
		struct timespec ts = { .tv_sec = g_fast ? 1 : iv, .tv_nsec = 0 };
		while (nanosleep(&ts, &ts) && errno == EINTR)
			;
		um_memlog_sample(NULL);
		if (before >= 0 && g_last_cg - before >= 128)
			g_fast = 30;
		else if (g_fast)
			g_fast--;
	}
	return NULL;
}

void um_memlog_start(void)
{
	const char *m = getenv("XNU_UM_MEMLOG_MAPS");
	g_maps = m && *m == '1';
	const char *e = getenv("XNU_UM_MEMLOG_S");
	long iv = e && *e ? strtol(e, NULL, 10) : 10;
	g_t0 = um_now_ns();
	if (iv <= 0)
		return;
	if (iv > 3600)
		iv = 3600;
	pthread_t t;
	if (!pthread_create(&t, NULL, memlog_main, (void *)(uintptr_t)iv)) {
		pthread_setname_np(t, "um-memlog");
		pthread_detach(t);
	}
}

/*
 * Our own use for memroom.c, where the container has no memory limit of its own and XNU_UM_JOB_MB counts, in bytes;
 * -1 when it cannot be read. Each page once:
 *   - private memory of the processes of our cgroup (own_procs): /proc/<pid>/statm resident less shared, so that the
 *     pages of memory files a process maps are not counted per process;
 *   - the allocated blocks of our memory files: at every full sum those of the RAM memfd (with the slide window in it),
 *     the GPU and native windows', and in fast mode the heap file's (zones and the compressor's region, it grows in a
 *     shortage) and the shared heap's; the others, small ones that change little, as the memory log last found them
 *     (own_cached, at most a minute old where there is no memory.stat, less the big ones at that walk).
 *     Blocks that Linux has swapped out count as used: fstat does not tell them apart, and telling them apart needs a
 *     look at every page of every memfd, which costs what the room's bound saves. So on a machine that swaps our memory
 *     files XNU acts somewhat earlier than it must.
 * Private memory that Linux swapped out does not count (statm shows what is resident).
 * A full sum at most every OWN_SUM_NS; in between the last sum and what MemAvailable lost since, never less, as what it
 * gained may have been freed by another program. In a shortage the room is read every 2 ms.
 */
#define OWN_SUM_NS 100000000ull
static char g_own_path[320] = "/proc/self/cgroup";
static char g_own_why[sizeof(g_own_path) + 80];  /* why own_procs failed, for the log */
static uint64_t sums, sum_max;                  /* full sums of um_mem_room_own, the longest one in ns */
static int have_path;
/* the file that lists our threads, in place of our cgroup's cgroup.threads (unit test: a memfd with its own pid) */
void um_mem_room_own_procs(const char *path)
{
	snprintf(g_own_path, sizeof(g_own_path), "%s", path);
	have_path = 1;
}
static int cmp_long(const void *a, const void *b)
{
	const long x = *(const long *)a, y = *(const long *)b;
	return x < y ? -1 : x > y;
}
static int64_t own_fail(const char *what, int err)
{
	snprintf(g_own_why, sizeof(g_own_why), "%s: %s", what, err ? strerror(err) : "none listed");
	return -1;
}
/* The processes of our cgroup: cgroup.threads lists the threads (cgroup.procs cannot be read where the cgroup is
   threaded, as on some machines the whole tree is); a thread counts where /proc lists it as a process, so each process
   counts once. */
static int64_t own_procs(void)
{
	char *const path = g_own_path;
	if (!have_path) {
		char b[256];
		FILE *f = fopen("/proc/self/cgroup", "re");
		const int err = errno;
		const char *cg = NULL;
		while (f && fgets(b, sizeof(b), f))
			if (!strncmp(b, "0::", 3)) {
				b[strcspn(b, "\n")] = 0;
				cg = b + 3;
				break;
			}
		if (f)
			fclose(f);
		if (!cg)
			return own_fail("/proc/self/cgroup", f ? 0 : err);
		snprintf(path, sizeof(g_own_path), "/sys/fs/cgroup%s/cgroup.threads", strcmp(cg, "/") ? cg : "");
		have_path = 1;
	}
	FILE *f = fopen(path, "re");
	if (!f)
		return own_fail(path, errno);
	long *tid = NULL, t;
	size_t n = 0, cap = 0;
	while (fscanf(f, "%ld", &t) == 1) {
		if (n == cap) {
			long *const m = realloc(tid, (cap = cap ? 2 * cap : 256) * sizeof(*tid));
			if (!m) {
				fclose(f);
				free(tid);
				return own_fail(path, ENOMEM);
			}
			tid = m;
		}
		tid[n++] = t;
	}
	const int rerr = ferror(f) ? errno : 0;
	fclose(f);
	if (!n) {
		free(tid);
		return own_fail(path, rerr);
	}
	qsort(tid, n, sizeof(*tid), cmp_long);
	DIR *const d = opendir("/proc");
	if (!d) {
		free(tid);
		return own_fail("/proc", errno);
	}
	const int64_t pg = sysconf(_SC_PAGESIZE);
	int64_t sum = 0;
	int procs = 0;
	char p[48], b[128];
	struct dirent *e;
	while ((e = readdir(d))) {
		char *end;
		const long pid = strtol(e->d_name, &end, 10);
		if (pid <= 0 || *end || !bsearch(&pid, tid, n, sizeof(*tid), cmp_long))
			continue;
		procs++;
		snprintf(p, sizeof(p), "/proc/%ld/statm", pid);
		const int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;                       /* gone meanwhile */
		const ssize_t r = read(fd, b, sizeof(b) - 1);
		close(fd);
		unsigned long long size, res, shared;
		if (r <= 0)
			continue;
		b[r] = 0;
		if (sscanf(b, "%llu %llu %llu", &size, &res, &shared) == 3 && res > shared)
			sum += (int64_t)(res - shared) * pg;
	}
	closedir(d);
	free(tid);
	return procs ? sum : own_fail("/proc", 0);      /* we are in it ourselves: none found is an error */
}

extern int um_ip_heapfile_fd(void) __attribute__((weak));
extern int um_ip_heap_fd(void) __attribute__((weak));
/* the memfds that can grow much, other than RAM and GPU: native window, and in fast mode heap file and shared heap */
static int64_t big_memfds(void)
{
	int nfd = -1;
	uint64_t npa = 0, nsz = 0;
	if (!um_nat_window(&npa, &nsz, &nfd))
		nfd = -1;
	return (int64_t)fd_blocks(nfd) + (um_ip_heapfile_fd ? (int64_t)fd_blocks(um_ip_heapfile_fd()) : 0) +
	       (um_ip_heap_fd ? (int64_t)fd_blocks(um_ip_heap_fd()) : 0);
}

int64_t um_mem_room_own(int64_t avail)
{
	static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	static int64_t sum = -1, avail_at;
	static uint64_t at;
	static int told;

	pthread_mutex_lock(&mu);
	const uint64_t now = um_now_ns();
	if (sum < 0 || now - at >= OWN_SUM_NS) {
		const int64_t procs = own_procs();
		int gfd = -1;
		uint64_t gpa = 0, gsz = 0;
		if (!um_gpu_window(&gpa, &gsz, &gfd))
			gfd = -1;
		const int64_t walk = __atomic_load_n(&g_own_memfds, __ATOMIC_RELAXED);
		const int64_t others = walk >= 0 ? walk - __atomic_load_n(&g_own_big_at, __ATOMIC_RELAXED) : 0;
		sum = procs < 0 ? -1 : procs + (int64_t)fd_blocks(um_physmem_fd()) + (int64_t)fd_blocks(gfd) + big_memfds() +
		      (others > 0 ? others : 0);
		avail_at = avail;
		at = now;
		sums++;
		const uint64_t d = um_now_ns() - now;
		if (d > sum_max)
			sum_max = d;
		if (sum < 0 && !told) {
			told = 1;
			fprintf(stderr, "xnu-um: room: our own use cannot be read (%s); XNU_UM_JOB_MB less what the whole machine "
			        "uses counts, so other programs on the machine can make XNU end programs\n", g_own_why);
		}
	}
	const int64_t r = sum < 0 ? -1 : sum + (avail_at > avail ? avail_at - avail : 0);
	pthread_mutex_unlock(&mu);
	return r;
}

/* for the log: full sums of own use and the longest one */
void um_mem_room_own_stats(uint64_t *n, uint64_t *max_ns)
{
	*n = sums;
	*max_ns = sum_max;
}
