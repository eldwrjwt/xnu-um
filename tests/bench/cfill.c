/*
 * cfill CASE MB ROUNDS: memory that XNU itself holds (not Linux, also with um_hosted=1), more of it than the guest has, with
 * content that compresses well but is not zero, so that the compressor takes it (and swap, when it is full).
 *   shared MB ROUNDS   MB of shared anonymous memory. A child writes every page; then, ROUNDS times, the parent and the
 *                      child each check all pages and rewrite every fourth one with the round's value. Nothing may be
 *                      wrong, and neither may end. After each of its rounds the parent asks a test kernel for contiguous
 *                      memory (machdep.um.test_contig: 16 pages anywhere, 16 in the lower half of RAM, ten times
 *                      each); with the compressor's pages in the heap file the search must pass them by, not move them.
 *   cow MB ROUNDS      MB of private memory written before a fork: the child's copy-on-write pages are XNU's. The child
 *                      rewrites every other page, then both check their own view ROUNDS times.
 *   files MB ROUNDS    MB of shared memory as in shared (so that the compressor has it), then ROUNDS times: all threads
 *                      block for 5 s, so that the host can trim the process (host: XNU_UM_INPROC_TRIM=2,
 *                      XNU_UM_INPROC_TRIM_MIN=2), then at once four threads call getxattr on a file by a path of over
 *                      256 bytes (Linux writes the value into a zone buffer of XNU's driver) while two read the
 *                      compressed pages (the compressor's range comes back). No call may fail: an EFAULT would mean a
 *                      heap file range was mapped again under a Linux call. The host log's heap file line says how often
 *                      a process had one range and lacked another ("partly"); 0 means the case was not reached.
 * Give MB well over the guest's memory (MEM=1G: 1536). Lines: "@@CF ..."; the last one has PASS or FAIL. Watch the host
 * log's memlog lines (XNU_UM_MEMLOG_MAPS=1: " | maps N") for the kernel process's mappings.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
ssize_t getxattr(const char *, const char *, void *, size_t, uint32_t, int);
int setxattr(const char *, const char *, const void *, size_t, uint32_t, int);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
#define PG 512ul                        /* words of a page */
static uint64_t *m;
static size_t n;                        /* pages */

static uint64_t now_ms(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

static size_t gcd(size_t a, size_t b)
{
	while (b != 0) {
		const size_t t = a % b;
		a = b;
		b = t;
	}
	return a;
}
static size_t far(size_t k)             /* i * far(k) % k visits every page, neighbours far apart */
{
	size_t s = k / 3 * 2 + 1;
	while (gcd(s, k) != 1)
		s++;
	return s;
}

/* one word in 64 carries the page and the value, the rest is one repeated word: compresses to little, never zero */
static void put(size_t p, uint64_t v)
{
	uint64_t *q = m + p * PG;
	for (size_t w = 0; w < PG; w++)
		q[w] = w % 64 == 0 ? (p << 24) ^ (w << 8) ^ v : 0x5a5a5a5a5a5a5a5aull;
}

static uint64_t check(size_t p, uint64_t v)
{
	const uint64_t *q = m + p * PG;
	uint64_t bad = 0;
	for (size_t w = 0; w < PG; w++)
		bad += q[w] != (w % 64 == 0 ? (p << 24) ^ (w << 8) ^ v : 0x5a5a5a5a5a5a5a5aull);
	return bad != 0;
}

/* the value of page p after round r (0: the first write); step: every step-th page is rewritten each round */
static uint64_t value(size_t p, uint64_t r, size_t step, uint64_t who)
{
	if (r == 0 || step == 0)
		return who;
	return p % step == 0 ? (r << 4) | who : who;
}

static uint64_t pass(const char *who, uint64_t rounds, size_t step, uint64_t tag)
{
	uint64_t bad = 0;
	for (uint64_t r = 1; r <= rounds; r++) {
		const uint64_t t0 = now_ms();
		uint64_t wrong = 0;
		for (size_t p = 0; p < n; p++) {
			wrong += check(p, value(p, r - 1, step, tag));
			if (step != 0 && p % step == 0)
				put(p, value(p, r, step, tag));
		}
		dprintf(1, "@@CF %s round %llu: %lu pages in %llu ms, wrong %llu\n", who, (unsigned long long)r, n,
		        (unsigned long long)(now_ms() - t0), (unsigned long long)wrong);
		bad += wrong;
	}
	return bad;
}

/* the contiguous allocator with guest RAM full (test kernels); 0 = fine or not there */
static uint64_t contig(void)
{
	uint64_t fail[2] = { 0, 0 };            /* anywhere, in the lower half of guest RAM */
	for (int i = 0; i < 20; i++) {
		int v = i % 2 ? -16 : 16, last = -1;
		size_t l = sizeof(last);
		if (sysctlbyname("machdep.um.test_contig", NULL, NULL, &v, sizeof(v)) != 0) {
			if (i == 0)
				dprintf(1, "@@CF contig: no machdep.um.test_contig (%s): not a test kernel\n", strerror(errno));
			return 0;
		}
		if (sysctlbyname("machdep.um.test_contig", &last, &l, NULL, 0) == 0 && last != 0)
			fail[i % 2]++;          /* KERN_RESOURCE_SHORTAGE and the like: memory may truly be short */
	}
	dprintf(1, "@@CF contig: 16 pages, refused: anywhere %llu of 10, lower half of RAM %llu of 10%s\n",
	        (unsigned long long)fail[0], (unsigned long long)fail[1], fail[1] == 10 ? " (all low ones: look at it)" : "");
	return 0;
}

static int child_end(pid_t c)
{
	int st = 0;
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) {
		dprintf(1, "@@CF child ended by a signal or lost (status 0x%x)\n", st);
		return 1;
	}
	return WEXITSTATUS(st) != 0;
}

/* shared: the parent and the child rewrite different pages (p % 4 == 0 and p % 4 == 2), so that both values are known */
static int shared(uint64_t rounds)
{
	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	const uint64_t t0 = now_ms();
	for (size_t p = 0; p < n; p++)
		put(p, 1);
	dprintf(1, "@@CF shared: %lu pages written in %llu ms\n", n, (unsigned long long)(now_ms() - t0));
	const pid_t c = fork();
	if (c < 0)
		return 1;
	uint64_t bad = 0;
	const uint64_t me = c == 0 ? 2 : 0;         /* the pages this process rewrites: p % 4 == me */
	for (uint64_t r = 1; r <= rounds; r++) {
		const uint64_t t1 = now_ms();
		uint64_t wrong = 0;
		for (size_t p = 0; p < n; p++) {
			const uint64_t v = p % 4 == me ? (r == 1 ? 1 : ((r - 1) << 4) | 1) : 0;
			if (v != 0)
				wrong += check(p, v);
			else if (p % 2 == 1)
				wrong += check(p, 1);           /* nobody rewrites these */
			if (p % 4 == me)
				put(p, (r << 4) | 1);
		}
		dprintf(1, "@@CF shared %s round %llu: %llu ms, wrong %llu\n", c == 0 ? "child" : "parent", (unsigned long long)r,
		        (unsigned long long)(now_ms() - t1), (unsigned long long)wrong);
		bad += wrong;
		if (c != 0)
			bad += contig();
	}
	if (c == 0)
		_exit(bad != 0);
	bad += (uint64_t)child_end(c);
	for (size_t p = 0; p < n; p++)             /* the end: every page as its last writer left it */
		bad += check(p, p % 2 == 1 ? 1 : (rounds << 4) | 1);
	return bad != 0;
}

static int cow(uint64_t rounds)
{
	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	for (size_t p = 0; p < n; p++)
		put(p, 1);
	const pid_t c = fork();
	if (c < 0)
		return 1;
	if (c == 0) {
		for (size_t p = 0; p < n; p += 2)
			put(p, 2);
		uint64_t bad = 0;
		for (uint64_t r = 1; r <= rounds; r++) {
			uint64_t wrong = 0;
			const uint64_t t1 = now_ms();
			for (size_t p = 0; p < n; p++)
				wrong += check(p, p % 2 == 0 ? 2 : 1);
			dprintf(1, "@@CF cow child round %llu: %llu ms, wrong %llu\n", (unsigned long long)r,
			        (unsigned long long)(now_ms() - t1), (unsigned long long)wrong);
			bad += wrong;
		}
		_exit(bad != 0);
	}
	uint64_t bad = pass("cow parent", rounds, 0, 1);
	bad += (uint64_t)child_end(c);
	return bad != 0;
}

/* files: see the top. One long path (over 256 bytes: XNU takes its buffer from a zone), one file, one attribute */
#define FVAL 2048
#define FCALLS 2000                     /* per thread and round: getxattr calls, or 64 compressed pages */
static char g_path[512];
static int g_go[2], g_done[2];
static volatile uint64_t g_fbad, g_fcalls, g_rounds;
static uint64_t fval(size_t i) { return 0x6366696c6c000000ull ^ i; }
static void *files_t(void *arg)
{
	const size_t k = (size_t)arg;
	static uint64_t buf[8][FVAL / 8 + 512];
	uint64_t *b = buf[k];
	char c;
	for (uint64_t r = 1; r <= g_rounds; r++) {
		if (read(g_go[0], &c, 1) != 1)
			break;
		for (uint64_t i = 0; i < FCALLS && g_fbad == 0; i++) {
			if (k < 4) {                    /* hostfs: a value that XNU's driver reads into a zone buffer, by a long path */
				const ssize_t x = getxattr(g_path, "user.cfill", b, FVAL, 0, 0);
				uint64_t bad = x != FVAL;
				for (size_t w = 0; !bad && w < FVAL / 8; w++)
					bad += b[w] != fval(w);
				if (bad) {
					dprintf(1, "@@CF files: getxattr gave %ld (%s)\n", (long)x, x < 0 ? strerror(errno) : "wrong bytes");
					__atomic_add_fetch(&g_fbad, 1, __ATOMIC_SEQ_CST);
				}
				__atomic_add_fetch(&g_fcalls, 1, __ATOMIC_RELAXED);
			} else {                        /* the compressed memory: its pages come back through the compressor's range */
				const size_t step = far(n), base = (k - 4) * (n / 2) + (size_t)(r * FCALLS + i) * 64;
				for (size_t j = 0; j < 64; j++) {
					const size_t p = (base + j) * step % n;
					if (check(p, 1)) {
						dprintf(1, "@@CF files: page %lu wrong\n", p);
						__atomic_add_fetch(&g_fbad, 1, __ATOMIC_SEQ_CST);
						break;
					}
				}
			}
		}
		if (write(g_done[1], "x", 1) != 1)
			break;
	}
	return NULL;
}
static int files(uint64_t rounds)
{
	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED || pipe(g_go) || pipe(g_done))
		return 1;
	for (size_t p = 0; p < n; p++)
		put(p, 1);
	int l = snprintf(g_path, sizeof(g_path), "/private/var/tmp/cfill-%d", (int)getpid());
	(void)mkdir(g_path, 0755);
	for (int d = 0; d < 5; d++) {
		l += snprintf(g_path + l, sizeof(g_path) - (size_t)l, "/%s", "a-folder-name-of-sixty-characters-for-a-path-of-over-256-bytes");
		(void)mkdir(g_path, 0755);
	}
	snprintf(g_path + l, sizeof(g_path) - (size_t)l, "/file");
	const int fd = open(g_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	static uint64_t v[FVAL / 8];
	for (size_t w = 0; w < FVAL / 8; w++)
		v[w] = fval(w);
	if (fd < 0 || write(fd, v, sizeof(v)) != (ssize_t)sizeof(v) || close(fd) || setxattr(g_path, "user.cfill", v, FVAL, 0, 0)) {
		dprintf(1, "@@CF files: cannot make %s: %s\n", g_path, strerror(errno));
		return 1;
	}
	dprintf(1, "@@CF files: path of %lu bytes, %lu pages of shared memory\n", strlen(g_path), n);
	g_rounds = rounds;
	pthread_t t[6];
	for (size_t k = 0; k < 6; k++)
		if (pthread_create(&t[k], NULL, files_t, (void *)k))
			return 1;
	for (uint64_t r = 1; r <= rounds; r++) {
		usleep(5000000);                /* everything blocks: the host may trim (XNU_UM_INPROC_TRIM=2, _TRIM_MIN=2) */
		const uint64_t t0 = now_ms();
		char c[6];
		if (write(g_go[1], "gggggg", 6) != 6)
			return 1;
		for (size_t got = 0; got < 6;) {
			const ssize_t x = read(g_done[0], c, 6 - got);
			if (x <= 0)
				return 1;
			got += (size_t)x;
		}
		dprintf(1, "@@CF files round %llu: %llu ms, getxattr calls %llu, wrong %llu\n", (unsigned long long)r,
		        (unsigned long long)(now_ms() - t0), (unsigned long long)g_fcalls, (unsigned long long)g_fbad);
		if (g_fbad)
			break;                  /* the threads finish their round and wait: the program's end ends them */
	}
	if (g_fbad)
		return 1;
	for (size_t k = 0; k < 6; k++)
		pthread_join(t[k], NULL);
	return 0;
}

int main(int argc, char **argv)
{
	const long mb = argc == 4 ? strtol(argv[2], NULL, 10) : 0, rounds = argc == 4 ? strtol(argv[3], NULL, 10) : 0;
	if (mb < 16 || mb > 65536 || rounds < 1 || rounds > 1000) {
		dprintf(2, "usage: cfill shared MB ROUNDS | cow MB ROUNDS | files MB ROUNDS\n");
		return 2;
	}
	n = (size_t)mb * 256;
	int bad = 1;
	if (strcmp(argv[1], "shared") == 0)
		bad = shared((uint64_t)rounds);
	else if (strcmp(argv[1], "cow") == 0)
		bad = cow((uint64_t)rounds);
	else if (strcmp(argv[1], "files") == 0)
		bad = files((uint64_t)rounds);
	dprintf(1, "@@CF %s %ld MB: %s\n", argv[1], mb, bad ? "FAIL" : "PASS");
	return bad != 0;
}
