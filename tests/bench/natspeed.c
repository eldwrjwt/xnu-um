/*
 * natspeed: does guest user code run at native speed when it makes no system calls? (coordinator 12-26 11:0x; no
 * hardware counters on this host). The same source is built for the macOS guest and for Linux with the same clang-19
 * flags (-O2 -ffreestanding -fno-builtin -fno-stack-protector); every timed loop is pure user code, single thread.
 *
 *   natspeed all [DIR [PAUSE]]   every case below; DIR is where the file-backed chains go (default
 *                                /private/var/tmp/xnu-um-perf on macOS, required on Linux); PAUSE s (default 0) before
 *                                each timed chase / call loop, after its memory is touched, so the host can read the
 *                                mapping's smaps ("@@PERF ns map LABEL ADDR LEN" names it)
 * Cases ("@@PERF ns LABEL ns_per_op N best_of 3 wall_ms W cpu_ms C ..."):
 *   int        dependent integer chain (xorshift + multiply), 200M steps: the control
 *   anon-MB    pointer chase over MB MiB of anonymous memory (64-byte nodes, one random cycle, touched first), 4/64/256
 *   file-MB    the same chase over a MAP_SHARED read-only mapping of a file holding the chain, 4/64/256
 *   huge-MB    Linux only: the anonymous chase with madvise(MADV_HUGEPAGE) (what Linux could get; the guest cannot)
 *   icall-64   indirect calls in random order to 16384 one-instruction functions, one per 4 KiB page of a 64 MiB
 *              area (instruction TLB / cache), and icall-0.06 the same over 16 pages (64 KiB, the call cost alone)
 * On Linux each mapping's /proc/self/smaps AnonHugePages / FilePmdMapped / ShmemPmdMapped (kB) are printed too.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef __APPLE__
#include "darwin.h"
void *dlsym(void *, const char *);
#define RTLD_DEFAULT ((void *)-2)
#define PROT_EXEC 0x04
struct dtimeval { long tv_sec; int tv_usec; };
struct drusage {
	struct dtimeval ru_utime, ru_stime;
	long ru_rest[14];
};
int getrusage(int, struct drusage *);
static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }
#define DEFDIR "/private/var/tmp/xnu-um-perf"
#else
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#define MAP_ANON MAP_ANONYMOUS
#define drusage rusage
static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
#define DEFDIR NULL
#endif

static uint64_t cpu_us(void)
{
	struct drusage r;
	getrusage(0, &r);
	return (uint64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000ULL + (uint64_t)(r.ru_utime.tv_usec + r.ru_stime.tv_usec);
}

static uint64_t rs = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void)
{
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return rs;
}

static int pause_s;
static volatile uint64_t sink;

static void smaps(const char *lab, void *addr, size_t len)
{
	dprintf(1, "@@PERF ns map %s 0x%lx %lu\n", lab, (unsigned long)addr, (unsigned long)len);
#ifndef __APPLE__
	FILE *f = fopen("/proc/self/smaps", "r");
	if (f != NULL) {
		char line[512];
		int in = 0;
		unsigned long a, b, ah = 0, fp = 0, sp = 0, rss = 0;
		while (fgets(line, sizeof line, f)) {
			if (sscanf(line, "%lx-%lx ", &a, &b) == 2) {
				in = a <= (unsigned long)addr && (unsigned long)addr < b;
				continue;
			}
			if (!in)
				continue;
			sscanf(line, "Rss: %lu", &rss);
			sscanf(line, "AnonHugePages: %lu", &ah);
			sscanf(line, "FilePmdMapped: %lu", &fp);
			sscanf(line, "ShmemPmdMapped: %lu", &sp);
		}
		fclose(f);
		dprintf(1, "@@PERF ns smaps %s Rss %lu AnonHugePages %lu FilePmdMapped %lu ShmemPmdMapped %lu kB\n", lab, rss, ah, fp, sp);
	}
#endif
	if (pause_s > 0)
		usleep((unsigned)pause_s * 1000000u);
}

static void report(const char *lab, double best_ns, uint64_t ops, double wall_ms, double cpu_ms)
{
	dprintf(1, "@@PERF ns %s ns_per_op %.3f ops %lu best_of 3 wall_ms %.1f cpu_ms %.1f\n", lab, best_ns, (unsigned long)ops,
	    wall_ms, cpu_ms);
}

static void case_int(void)
{
	const uint64_t n = 200000000ULL;
	double best = 1e30, w = 0, c = 0;
	for (int k = 0; k < 3; k++) {
		uint64_t x = 88172645463325252ULL + (uint64_t)k, t0 = now_ns(), c0 = cpu_us();
		for (uint64_t i = 0; i < n; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			x *= 0x2545f4914f6cdd1dULL;
		}
		sink = x;
		double d = (double)(now_ns() - t0);
		w += d / 1e6; c += (double)(cpu_us() - c0) / 1e3;
		if (d / (double)n < best)
			best = d / (double)n;
	}
	report("int", best, n, w, c);
}

/* one random cycle over n 64-byte nodes; each node's first word = byte offset of the next node */
static void build_chain(uint64_t *base, size_t n)
{
	uint32_t *perm = malloc(n * sizeof(uint32_t));
	if (perm == NULL)
		return;
	for (size_t i = 0; i < n; i++)
		perm[i] = (uint32_t)i;
	for (size_t i = n - 1; i > 0; i--) {   /* Sattolo: a single cycle */
		size_t j = (size_t)(rnd() % i);
		uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
	}
	for (size_t i = 0; i < n; i++)
		base[(size_t)perm[i] * 8] = (uint64_t)perm[(i + 1) % n] * 64;
	free(perm);
}

static void chase(const char *lab, const unsigned char *base, size_t len, uint64_t hops)
{
	uint64_t s = 0;
	for (size_t o = 0; o < len; o += 4096)   /* touch every page */
		s += base[o];
	sink = s;
	smaps(lab, (void *)base, len);
	double best = 1e30, w = 0, c = 0;
	for (int k = 0; k < 3; k++) {
		uint64_t off = 0, t0 = now_ns(), c0 = cpu_us();
		for (uint64_t i = 0; i < hops; i++)
			off = *(const uint64_t *)(base + off);
		sink = off;
		double d = (double)(now_ns() - t0);
		w += d / 1e6; c += (double)(cpu_us() - c0) / 1e3;
		if (d / (double)hops < best)
			best = d / (double)hops;
	}
	report(lab, best, hops, w, c);
}

static void case_anon(size_t mb, int huge)
{
	size_t len = mb << 20;
	unsigned char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	char lab[32];
	snprintf(lab, sizeof lab, "%s-%lu", huge ? "huge" : "anon", (unsigned long)mb);
	if (p == MAP_FAILED) {
		dprintf(1, "@@PERF ns %s mmap failed\n", lab);
		return;
	}
#ifndef __APPLE__
	if (huge)
		madvise(p, len, MADV_HUGEPAGE);
#endif
	memset(p, 0, len);
	build_chain((uint64_t *)p, len / 64);
	chase(lab, p, len, 20000000ULL);
	munmap(p, len);
}

static void case_file(const char *dir, size_t mb)
{
	size_t len = mb << 20;
	char path[512], lab[32];
	snprintf(path, sizeof path, "%s/natspeed-chain-%lu.bin", dir, (unsigned long)mb);
	snprintf(lab, sizeof lab, "file-%lu", (unsigned long)mb);
	unsigned char *tmp = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (tmp == MAP_FAILED) {
		dprintf(1, "@@PERF ns %s scratch mmap failed\n", lab);
		return;
	}
	memset(tmp, 0, len);
	build_chain((uint64_t *)tmp, len / 64);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		dprintf(1, "@@PERF ns %s open %s failed\n", lab, path);
		munmap(tmp, len);
		return;
	}
	for (size_t o = 0; o < len;) {
		ssize_t w = write(fd, tmp + o, len - o > (1u << 20) ? (1u << 20) : len - o);
		if (w <= 0) {
			dprintf(1, "@@PERF ns %s write failed\n", lab);
			close(fd);
			munmap(tmp, len);
			return;
		}
		o += (size_t)w;
	}
	fsync(fd);
	munmap(tmp, len);
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		dprintf(1, "@@PERF ns %s file mmap failed\n", lab);
		return;
	}
	chase(lab, p, len, 20000000ULL);
	munmap(p, len);
}

typedef int (*fn_t)(void);

static void case_icall(size_t kb, const char *lab)
{
	size_t len = kb << 10, n = len / 4096;
	unsigned char *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) {
		dprintf(1, "@@PERF ns %s rwx mmap failed\n", lab);
		return;
	}
	fn_t *tab = malloc(n * sizeof(fn_t));
	uint32_t *ord = malloc(n * sizeof(uint32_t));
	if (tab == NULL || ord == NULL)
		return;
	for (size_t i = 0; i < n; i++) {
		unsigned char *f = p + i * 4096 + (i * 64) % 4096;   /* spread over cache sets */
		f[0] = 0xb8;                                             /* mov eax, imm32 */
		f[1] = (unsigned char)i; f[2] = (unsigned char)(i >> 8); f[3] = 0; f[4] = 0;
		f[5] = 0xc3;                                             /* ret */
		tab[i] = (fn_t)(void *)f;
		ord[i] = (uint32_t)i;
	}
	for (size_t i = n - 1; i > 0; i--) {
		size_t j = (size_t)(rnd() % (i + 1));
		uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t;
	}
	fn_t *seq = malloc(n * sizeof(fn_t));
	if (seq == NULL)
		return;
	for (size_t i = 0; i < n; i++)
		seq[i] = tab[ord[i]];
	uint64_t s = 0;
	for (size_t i = 0; i < n; i++)   /* fault everything in once */
		s += (uint64_t)seq[i]();
	smaps(lab, p, len);
	const uint64_t calls = 20000000ULL;
	double best = 1e30, w = 0, c = 0;
	for (int k = 0; k < 3; k++) {
		uint64_t t0 = now_ns(), c0 = cpu_us();
		size_t j = 0;
		for (uint64_t i = 0; i < calls; i++) {
			s += (uint64_t)seq[j]();
			if (++j == n)
				j = 0;
		}
		double d = (double)(now_ns() - t0);
		w += d / 1e6; c += (double)(cpu_us() - c0) / 1e3;
		if (d / (double)calls < best)
			best = d / (double)calls;
	}
	sink = s;
	report(lab, best, calls, w, c);
	free(seq); free(tab); free(ord);
	munmap(p, len);
}

#ifdef NATSPEED_REP
/*
 * Built only as the separate binary natspeed-rep (-DNATSPEED_REP; the natspeed binary itself is unchanged):
 *   natspeed-rep icallrep SECS   icall-0.06's setup and loop (16 callees, 20M calls per block), blocks back to back for
 *                                about SECS s, so a host sampler gets a long window (coordinator 12-26 12:5x). Prints
 *   "@@PERF ns icallrep-0.06 ns_per_op MIN ops CALLS blocks N first X median Y max Z wall_ms W cpu_ms C"
 */
static void sortd(double *v, int n)   /* insertion sort: no qsort in the guest stub libSystem (darwin.h) */
{
	for (int i = 1; i < n; i++) {
		double x = v[i];
		int j = i - 1;
		while (j >= 0 && v[j] > x) {
			v[j + 1] = v[j];
			j--;
		}
		v[j + 1] = x;
	}
}

static void case_icallrep(int secs)
{
	size_t len = 64 << 10, n = len / 4096;
	unsigned char *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) {
		dprintf(1, "@@PERF ns icallrep rwx mmap failed\n");
		return;
	}
	fn_t tab[16], seq[16];
	uint32_t ord[16];
	for (size_t i = 0; i < n; i++) {
		unsigned char *f = p + i * 4096 + (i * 64) % 4096;
		f[0] = 0xb8;
		f[1] = (unsigned char)i; f[2] = (unsigned char)(i >> 8); f[3] = 0; f[4] = 0;
		f[5] = 0xc3;
		tab[i] = (fn_t)(void *)f;
		ord[i] = (uint32_t)i;
	}
	for (size_t i = n - 1; i > 0; i--) {
		size_t j = (size_t)(rnd() % (i + 1));
		uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t;
	}
	for (size_t i = 0; i < n; i++)
		seq[i] = tab[ord[i]];
	uint64_t s = 0;
	for (size_t i = 0; i < n; i++)
		s += (uint64_t)seq[i]();
	const uint64_t calls = 20000000ULL;
	static double blk[4096];
	int nb = 0;
	uint64_t start = now_ns(), c0 = cpu_us();
	while (nb < 4096 && (nb == 0 || now_ns() - start < (uint64_t)secs * 1000000000ULL)) {
		uint64_t t0 = now_ns();
		size_t j = 0;
		for (uint64_t i = 0; i < calls; i++) {
			s += (uint64_t)seq[j]();
			if (++j == n)
				j = 0;
		}
		blk[nb++] = (double)(now_ns() - t0) / (double)calls;
	}
	double wall = (double)(now_ns() - start) / 1e6, cpu = (double)(cpu_us() - c0) / 1e3, first = blk[0];
	sink = s;
	/* every block in order (40 per line, "@@PERF ns icallrep-blocks FIRST_INDEX v ..."), so a slow block can be matched
	   with host activity at that offset into the window (block k starts at about k * wall / blocks ms) */
	for (int i = 0; i < nb; i += 40) {
		char line[512];
		int l = snprintf(line, sizeof line, "@@PERF ns icallrep-blocks %d", i);
		for (int k = i; k < nb && k < i + 40 && l > 0 && l < (int)sizeof line - 8; k++)
			l += snprintf(line + l, sizeof line - (size_t)l, " %.3f", blk[k]);
		dprintf(1, "%s\n", line);
	}
	sortd(blk, nb);
	dprintf(1, "@@PERF ns icallrep-0.06 ns_per_op %.3f ops %lu blocks %d first %.3f median %.3f max %.3f wall_ms %.1f cpu_ms %.1f\n",
	    blk[0], (unsigned long)calls, nb, first, blk[nb / 2], blk[nb - 1], wall, cpu);
	munmap(p, len);
}
#endif

int main(int argc, char **argv)
{
#ifdef __APPLE__
	mach_timebase_info(&tb);
#endif
#ifdef NATSPEED_REP
	if (argc > 2 && strcmp(argv[1], "icallrep") == 0) {
		case_icallrep((int)strtol(argv[2], NULL, 10));
		return 0;
	}
#endif
	if (argc < 2 || strcmp(argv[1], "all") != 0) {
		dprintf(2, "usage: natspeed all [DIR [PAUSE]]\n");
		return 2;
	}
	const char *dir = argc > 2 ? argv[2] : DEFDIR;
	pause_s = argc > 3 ? (int)strtol(argv[3], NULL, 10) : 0;
	if (dir == NULL) {
		dprintf(2, "natspeed: DIR is required on Linux\n");
		return 2;
	}
	case_int();
	size_t sz[3] = { 4, 64, 256 };
	for (int i = 0; i < 3; i++)
		case_anon(sz[i], 0);
	for (int i = 0; i < 3; i++)
		case_file(dir, sz[i]);
#ifndef __APPLE__
	for (int i = 0; i < 3; i++)
		case_anon(sz[i], 1);
#endif
	case_icall(64, "icall-0.06");
	case_icall(65536, "icall-64");
	dprintf(1, "@@PERF ns done\n");
	return 0;
}
