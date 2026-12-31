/*
 * kdrec: record kdebug (ktrace) events in an xnu-um guest to raw files the host parses (tools/bench/kdtl.py).
 * Run as root (macOS only; built by build.sh).
 *
 *   kdrec run OUT SECS [NBUF_K [timer|vm|timer,vm|wait]]
 *       "wait" records a light set for wait chains (perf 28 Dec, login idle gap): no traps, faults, VM or DYLD
 *       (the bulk of the events), only interrupts, Mach and BSD syscalls, IPC, sched, BSD proc, TRACE and APPS.
 *       "timer" also records MACH subclass DBG_MACH_EXCP_DECI (timer-interrupt service latency DECR_TRAP_LATENCY,
 *       timer callouts, deadline programming): tests/bench/guest/tmrlat.sh.
 *       "vm" also records MACH subclass DBG_MACH_WORKINGSET (VM_MAP_LOOKUP_OBJECT in vm_map_lookup_and_lock_object:
 *       the object and VM tag of each fault's map entry; tools/bench census, perf 12-27).
 *       Owns kdebug: remove, set NBUF_K*1024 event buffers (default 512), set up, install a type filter (below),
 *       enable. Writes OUT.thr (kd_threadmap at enable: thread id, pid, name). Then drains the buffers every 100 ms
 *       into OUT.raw (64-byte kd_buf records) until SECS s pass or the file OUT.stop exists. At the end: disable,
 *       write OUT.cthr (live thread map), remove. OUT.hdr has the timebase and a mach_absolute_time/gettimeofday pair.
 *       Prints "@@PERF kd ..." with the event count, reads, and whether the buffer ever wrapped (lost events).
 *   Classes in the filter: MACH (traps, syscalls, interrupts, IPC, VM, sched), BSD proc + syscalls,
 *   TRACE (thread names / exec), DYLD, APPS (appwin's launch markers: DBG_APPS subclass 0xfe).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

int sysctl(int *, unsigned int, void *, size_t *, void *, size_t);
struct timeval { long tv_sec; int tv_usec; };
int gettimeofday(struct timeval *, void *);

#define CTL_KERN 1
#define KERN_KDEBUG 24
#define KERN_KDENABLE 3
#define KERN_KDSETBUF 4
#define KERN_KDGETBUF 5
#define KERN_KDSETUP 6
#define KERN_KDREMOVE 7
#define KERN_KDREADTR 10
#define KERN_KDTHRMAP 12
#define KERN_KDREADCURTHRMAP 21
#define KERN_KDSET_TYPEFILTER 22
#define KDBG_WRAPPED 0x8

typedef struct { int nkdbufs, nolog; unsigned int flags; int nkdthreads, bufid; } kbufinfo_t;
typedef struct { uint64_t thread; int valid; char command[20]; } kd_threadmap;

static int kd(int op, int val, void *buf, size_t *sz)
{
	int mib[4] = { CTL_KERN, KERN_KDEBUG, op, val };
	size_t z = 0;
	return sysctl(mib, 4, buf, sz ? sz : &z, NULL, 0);
}

static unsigned char tf[8192];
static void allow(int cls, int sub) /* sub < 0: the whole class */
{
	for (int s = 0; s < 256; s++)
		if (sub < 0 || s == sub) {
			int b = (cls << 8) | s;
			tf[b >> 3] |= (unsigned char)(1 << (b & 7));
		}
}

static int wfile(const char *path, const void *p, size_t n)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	const char *c = p;
	while (n) {
		ssize_t w = write(fd, c, n);
		if (w <= 0) {
			close(fd);
			return -1;
		}
		c += w;
		n -= (size_t)w;
	}
	close(fd);
	return 0;
}

static int thrmap(int op, const char *path, int n)
{
	if (n < 1024)
		n = 1024;
	size_t sz = (size_t)n * 4 * sizeof(kd_threadmap);
	void *m = malloc(sz);
	if (!m)
		return -1;
	memset(m, 0, sz);
	int r = kd(op, 0, m, &sz);
	if (r == 0)
		r = wfile(path, m, op == KERN_KDREADCURTHRMAP ? sz : (size_t)n * sizeof(kd_threadmap));
	free(m);
	return r;
}

static double now_s(struct mach_timebase_info *tb)
{
	return (double)mach_absolute_time() * tb->numer / tb->denom / 1e9;
}

int main(int argc, char **argv)
{
	if (argc < 4 || strcmp(argv[1], "run") != 0) {
		dprintf(2, "usage: kdrec run OUT SECS [NBUF_K [timer]]\n");
		return 2;
	}
	const char *out = argv[2];
	double secs = (double)strtol(argv[3], NULL, 10);
	int nbuf = (argc > 4 ? (int)strtol(argv[4], NULL, 10) : 512) * 1024;
	char p[512];
	struct mach_timebase_info tb;
	mach_timebase_info(&tb);

	kd(KERN_KDREMOVE, 0, NULL, NULL);
	if (kd(KERN_KDSETBUF, nbuf, NULL, NULL) != 0 || kd(KERN_KDSETUP, 0, NULL, NULL) != 0) {
		dprintf(1, "@@PERF kd error setup errno=%d\n", errno);
		return 1;
	}
	const int wait = argc > 5 && strcmp(argv[5], "wait") == 0;  /* light set: who sleeps on whom, no faults / VM */
	if (!wait) {
		allow(1, 0x02); allow(1, 0x03); allow(1, 0x30); allow(31, -1);    /* traps, faults, VM, DYLD */
	}
	allow(1, 0x05); allow(1, 0x07); allow(1, 0x0c);                           /* intr, sc */
	allow(1, 0x20); allow(1, 0x40);                                           /* IPC, sched */
	allow(4, 0x01); allow(4, 0x0c);                                           /* BSD proc, syscalls */
	allow(7, -1); allow(33, -1);                                              /* TRACE APPS */
	if (argc > 5 && (strcmp(argv[5], "timer") == 0 || strcmp(argv[5], "timer,vm") == 0))
		allow(1, 0x09);                                                           /* timer latency, callouts */
	if (argc > 5 && (strcmp(argv[5], "vm") == 0 || strcmp(argv[5], "timer,vm") == 0))
		allow(1, 0x32);                     /* DBG_MACH_WORKINGSET: VM_MAP_LOOKUP_OBJECT (object, VM tag per fault) */
	size_t tsz = sizeof(tf);
	if (kd(KERN_KDSET_TYPEFILTER, 0, tf, &tsz) != 0) {
		dprintf(1, "@@PERF kd error typefilter errno=%d\n", errno);
		kd(KERN_KDREMOVE, 0, NULL, NULL);
		return 1;
	}
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uint64_t a0 = mach_absolute_time();
	if (kd(KERN_KDENABLE, 1, NULL, NULL) != 0) {
		dprintf(1, "@@PERF kd error enable errno=%d\n", errno);
		kd(KERN_KDREMOVE, 0, NULL, NULL);
		return 1;
	}
	kbufinfo_t bi;
	size_t bsz = sizeof(bi);
	memset(&bi, 0, sizeof(bi));
	kd(KERN_KDGETBUF, 0, &bi, &bsz);
	snprintf(p, sizeof(p), "%s.thr", out);
	int thr_rc = thrmap(KERN_KDTHRMAP, p, bi.nkdthreads);

	snprintf(p, sizeof(p), "%s.raw", out);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		dprintf(1, "@@PERF kd error open %s errno=%d\n", p, errno);
		kd(KERN_KDENABLE, 0, NULL, NULL);
		kd(KERN_KDREMOVE, 0, NULL, NULL);
		return 1;
	}
	size_t cap = (size_t)nbuf * 64;
	char *buf = malloc(cap);
	char stp[512];
	snprintf(stp, sizeof(stp), "%s.stop", out);
	double t0 = now_s(&tb);
	uint64_t total = 0, reads = 0, maxread = 0;
	int wrapped = 0, stop = 0, werr = 0;
	char st[256];
	for (;;) {
		struct stat_buf_ { char b[256]; } sb;
		if (now_s(&tb) - t0 >= secs || stat(stp, &sb) == 0)
			stop = 1;
		if (stop)
			kd(KERN_KDENABLE, 0, NULL, NULL);
		size_t n = cap;
		if (kd(KERN_KDREADTR, 0, buf, &n) != 0) {
			dprintf(1, "@@PERF kd error readtr errno=%d\n", errno);
			break;
		}
		reads++;
		if (n > maxread)
			maxread = n;
		if (n && write(fd, buf, n * 64) != (ssize_t)(n * 64))
			werr++;
		total += n;
		bsz = sizeof(bi);
		if (kd(KERN_KDGETBUF, 0, &bi, &bsz) == 0 && (bi.flags & KDBG_WRAPPED))
			wrapped = 1;
		if (stop)
			break;
		usleep(100000);
	}
	close(fd);
	double el = now_s(&tb) - t0;
	snprintf(p, sizeof(p), "%s.cthr", out);
	int cthr_rc = thrmap(KERN_KDREADCURTHRMAP, p, bi.nkdthreads);
	kd(KERN_KDREMOVE, 0, NULL, NULL);
	int k = snprintf(st, sizeof(st), "numer %u\ndenom %u\nabs0 %lu\ntv0 %ld.%06d\nnbuf %d\nevents %lu\nwrapped %d\n",
	    tb.numer, tb.denom, a0, tv.tv_sec, tv.tv_usec, nbuf, total, wrapped);
	snprintf(p, sizeof(p), "%s.hdr", out);
	wfile(p, st, (size_t)k);
	dprintf(1, "@@PERF kd done out=%s secs=%.2f events=%lu reads=%lu maxread=%lu nbuf=%d wrapped=%d werr=%d thr_rc=%d "
	    "cthr_rc=%d\n", out, el, total, reads, maxread, nbuf, wrapped, werr, thr_rc, cthr_rc);
	return 0;
}
