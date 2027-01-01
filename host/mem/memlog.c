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
	um_log("memlog %.0f s%s%s: MiB ram %.0f slide %.0f gpu %.0f own %.1f | cg shmem %.0f anon %.0f file %.0f cur %.0f max %s"
	       " | rest %.0f%s%s%s",
	       (double)(um_now_ns() - g_t0) / 1e9, tag ? " " : "", tag ? tag : spike, ram, slide, gpu, own, cg[0], cg[1], cg[2],
	       cur, mxs, rest, hb, lz, mp);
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
