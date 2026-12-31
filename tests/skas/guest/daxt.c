/*
 * daxt: xnu-um P-S4 (DAX) guest test, run inside the macOS guest on a UMHostFS directory. Static, raw syscalls
 * (tests/userland/lib: no Apple headers or libraries); build with build.sh here.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * usage: daxt DIR [HOSTWAIT]
 *   1. read-only MAP_SHARED and MAP_PRIVATE mappings of a hostfs file see the file bytes; a store to the private
 *      mapping copies the page (the file and the shared mapping are unchanged)
 *   2. pwrite(2) to the file, then the shared mapping: coherence of the DAX mapping with the write path
 *      (reported as INFO, not a failure)
 *   3. another process truncates the file to 2 pages: pages 0-1 still read; a load from page 2 or 5 in a child kills
 *      that child with SIGBUS; in this process a load from an unwritten private page past EOF raises SIGBUS (the
 *      handler maps an anonymous page there and the load retries); the private mapping's copied pages survive;
 *      write(2) from the dead range returns EFAULT
 *   4. HOSTWAIT > 0: prints "DAXT-HOST-READY <file>" and sleeps HOSTWAIT seconds while the host truncates <file>
 *      behind the guest's back (to 1 page); a child's load from page 6 must end in SIGBUS, write(2) from page 7 in
 *      this process must not crash the kernel, page 0 still reads
 * Prints "DAXT PASS|FAIL|INFO name ..." and "DAXT DONE pass=N fail=M", plus the machdep.um.dax_* counters.
 */
#include "lib/sys.h"

#define PG 4096
#define NP 8
enum { SYS_pread = 153, SYS_pwrite = 154, SYS_sysctlbyname = 274 };
#define WIFSIGNALED(s) (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#define WTERMSIG(s) ((s) & 0x7f)

static int npass, nfail;

static void
check(int ok, const char *name, const char *detail, long v)
{
	um_printf("DAXT %s %s %s %ld\n", ok ? "PASS" : "FAIL", name, detail, v);
	if (ok) {
		npass++;
	} else {
		nfail++;
	}
}

static void
fill(char *buf, int c)
{
	memset(buf, c, PG);
}

static long
mkfile(const char *path, int npages)
{
	static char buf[PG];
	long fd = sys3(SYS_open, path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return fd;
	}
	for (int i = 0; i < npages; i++) {
		fill(buf, 'A' + i);
		if (sys3(SYS_write, fd, buf, PG) != PG) {
			sys1(SYS_close, fd);
			return -1;
		}
	}
	sys1(SYS_fsync, fd);
	return fd;
}

static int
pages_ok(const volatile char *m, int from, int to)
{
	for (int i = from; i < to; i++) {
		if (m[i * PG] != 'A' + i || m[i * PG + PG - 1] != 'A' + i) {
			return 0;
		}
	}
	return 1;
}

/* fork a child that loads m[off]: its termination signal, 0 if it exited with 0, 1000 + status otherwise */
static long
touch_in_child(const volatile char *m, size_t off)
{
	long pid = um_fork();
	if (pid == 0) {
		volatile char c = m[off];
		(void)c;
		um_exit(0);
	}
	int st = 0;
	long r;
	if (pid < 0) {
		return -1;
	}
	do {
		r = sys4(SYS_wait4, pid, &st, 0, 0);
	} while (r == -EINTR);
	if (r != pid) {
		return -2;
	}
	return WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st) ? 1000 + WEXITSTATUS(st) : 0;
}

static volatile long g_bus, g_bus_addr;
static volatile char *g_lo, *g_hi;

static void
on_bus(int sig, struct siginfo *si, void *uc)
{
	(void)uc;
	char *a = (char *)si->si_addr;
	if ((sig == SIGBUS || sig == SIGSEGV) && a >= g_lo && a < g_hi) {
		g_bus = sig;
		g_bus_addr = (long)a;
		um_mmap((void *)((long)a & ~(long)(PG - 1)), PG, PROT_READ, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	} else {
		um_exit(100 + sig);
	}
}

static void
counters(void)
{
	static const char *names[] = { "pagers", "maps", "sr", "pages", "validated", "sidt", "eof", "trunc", "sigbus",
		                       "fallback" };
	char n[64];
	um_printf("DAXT INFO counters");
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		u64 v = 0;
		size_t len = sizeof(v);
		size_t l = strlen("machdep.um.dax_");
		memcpy(n, "machdep.um.dax_", l);
		memcpy(n + l, names[i], strlen(names[i]) + 1);
		if (sys6(SYS_sysctlbyname, n, strlen(n), &v, &len, 0, 0) == 0) {
			um_printf(" %s=%lu", names[i], v);
		}
	}
	um_printf("\n");
}

static void
mkpath(char *out, const char *dir, const char *name)
{
	size_t a = strlen(dir), b = strlen(name);
	memcpy(out, dir, a);
	out[a] = '/';
	memcpy(out + a + 1, name, b + 1);
}

int
um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	const char *dir = argc > 1 ? argv[1] : "/private/var/tmp";
	long hostwait = 0;
	static char path[1024], buf[PG];
	int pfd[2];
	long r, sig;

	for (const char *s = argc > 2 ? argv[2] : ""; *s >= '0' && *s <= '9'; s++) {
		hostwait = hostwait * 10 + (*s - '0');
	}
	counters();
	mkpath(path, dir, "daxt.bin");
	long fdw = mkfile(path, NP);
	check(fdw >= 0, "create", path, fdw);
	if (fdw < 0) {
		return 1;
	}
	long fdr = sys2(SYS_open, path, O_RDONLY);
	volatile char *m = um_mmap(NULL, NP * PG, PROT_READ, MAP_SHARED, (int)fdr, 0);
	volatile char *p = um_mmap(NULL, NP * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, (int)fdw, 0);
	check(m != MAP_FAILED && p != MAP_FAILED, "mmap", "", 0);
	if (m == MAP_FAILED || p == MAP_FAILED) {
		return 1;
	}

	/* 1. contents and copy-on-write */
	check(pages_ok(m, 0, NP), "shared-ro.read", "", 0);
	check(pages_ok(p, 0, NP), "private.read", "", 0);
	p[0] = 'z';
	p[PG + 7] = 'y';
	check(p[0] == 'z' && p[PG + 7] == 'y' && m[0] == 'A' && m[PG + 7] == 'B', "private.cow", "", 0);
	r = sys4(SYS_pread, fdr, buf, 16, 0);
	check(r == 16 && buf[0] == 'A', "private.cow.file-unchanged", "pread", r);

	/* 2. pwrite(2), then the shared mapping */
	fill(buf, 'Q');
	r = sys4(SYS_pwrite, fdw, buf, PG, 3 * PG);
	check(r == PG, "pwrite", "", r);
	um_printf("DAXT INFO coherence mapped page 3 after pwrite = '%c' (Q: coherent, D: stale)\n", m[3 * PG]);
	fill(buf, 'A' + 3);
	sys4(SYS_pwrite, fdw, buf, PG, 3 * PG);

	/* 3. truncate from another process */
	long pid = um_fork();
	if (pid == 0) {
		long f = sys2(SYS_open, path, O_RDWR);
		um_exit(f >= 0 && sys2(SYS_ftruncate, f, 2 * PG) == 0 ? 0 : 1);
	}
	int st = -1;
	do {
		r = sys4(SYS_wait4, pid, &st, 0, 0);
	} while (r == -EINTR);
	check(r == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, "truncate.other-process", "status", st);
	check(pages_ok(m, 0, 2), "truncate.pages0-1-still-read", "", 0);
	sig = touch_in_child(m, 5 * PG);
	check(sig == SIGBUS, "truncate.page5-sigbus-child", "signal", sig);
	sig = touch_in_child(m, 2 * PG + 100);
	check(sig == SIGBUS, "truncate.page2-sigbus-child", "signal", sig);

	struct __sigaction sa = { (void *)on_bus, (void *)um_sigtramp, 0, SA_SIGINFO };
	struct sigaction_old old;
	sys3(SYS_sigaction, SIGBUS, &sa, &old);
	sys3(SYS_sigaction, SIGSEGV, &sa, &old);
	g_lo = p + 2 * PG;
	g_hi = p + NP * PG;
	g_bus = 0;
	{
		volatile char c = p[6 * PG + 5];
		(void)c;
	}
	check(g_bus == SIGBUS && g_bus_addr == (long)(p + 6 * PG + 5), "truncate.private-unwritten-page-sigbus-self",
	    "signal", g_bus);
	check(p[0] == 'z' && p[PG + 7] == 'y' && p[PG] == 'B', "truncate.private-copied-pages-survive", "", 0);
	sa.handler = 0; /* SIG_DFL again: children must die of the signal, not run on_bus */
	sys3(SYS_sigaction, SIGBUS, &sa, &old);
	sys3(SYS_sigaction, SIGSEGV, &sa, &old);

	check(um_pipe(pfd) == 0, "pipe", "", 0);
	r = sys3(SYS_write, pfd[1], (const void *)(m + 5 * PG), 16);
	check(r == -EFAULT, "truncate.write-from-dead-range-efault", "write", r);
	check(pages_ok(m, 0, 2), "truncate.pages0-1-still-read-after", "", 0);
	sys2(SYS_munmap, m, NP * PG);
	sys2(SYS_munmap, p, NP * PG);
	sys1(SYS_close, fdr);
	sys1(SYS_close, fdw);
	sys1(SYS_unlink, path);

	/* recreate after the truncate: a new mapping sees the new file */
	fdw = mkfile(path, NP);
	m = um_mmap(NULL, NP * PG, PROT_READ, MAP_SHARED, (int)fdw, 0);
	check(m != MAP_FAILED && pages_ok(m, 0, NP), "recreate.read", "", 0);
	if (m != MAP_FAILED) {
		sys2(SYS_munmap, m, NP * PG);
	}
	sys1(SYS_close, fdw);
	sys1(SYS_unlink, path);

	/* 4. host-side truncate */
	if (hostwait > 0) {
		mkpath(path, dir, "daxh.bin");
		fdw = mkfile(path, NP);
		sys1(SYS_close, fdw);
		fdr = sys2(SYS_open, path, O_RDONLY);
		m = um_mmap(NULL, NP * PG, PROT_READ, MAP_SHARED, (int)fdr, 0);
		check(m != MAP_FAILED && pages_ok(m, 0, NP), "host.read", "", 0);
		if (m != MAP_FAILED) {
			um_printf("DAXT-HOST-READY %s\n", path);
			um_sleep_ms(hostwait * 1000);
			sig = touch_in_child(m, 6 * PG);
			check(sig == SIGBUS, "host.page6-sigbus-child", "signal", sig);
			r = sys3(SYS_write, pfd[1], (const void *)(m + 7 * PG), 16);
			check(1, "host.write-from-dead-range-no-crash", "write", r);
			check(m[0] == 'A', "host.page0-still-reads", "", 0);
			sys2(SYS_munmap, m, NP * PG);
		}
		sys1(SYS_close, fdr);
		sys1(SYS_unlink, path);
	}
	counters();
	um_printf("DAXT DONE pass=%d fail=%d\n", npass, nfail);
	return nfail != 0;
}
