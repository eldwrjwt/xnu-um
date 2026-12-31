/*
 * ciostress [REPS]: copyio fault-retry stress (P-CIOEF). A 64 KiB private anonymous buffer A (untagged below 1 MiB:
 * native under um_native_anon=1) is copied in (write() from A to a pipe) and out (read() from a pipe into A) by two
 * threads while the main thread changes exactly those pages REPS times (default 100000) in a tight loop. Every copy
 * then faults, and the page can change again between the fault and the retry: the retry window.
 *   A  replace: mmap MAP_FIXED over A. A is mapped and writable at every instant, so every copy must succeed;
 *      any EFAULT is spurious (the old one-fault-round rule).
 *   B  read-protect: mprotect A to PROT_READ and back to PROT_READ|PROT_WRITE, copy-in only (reads are legal at
 *      every instant): any EFAULT is spurious.
 *   C  EFAULT is the right answer: write() from and read() into an unmapped A must fail with EFAULT; then munmap and
 *      mmap A alternate while both copiers run (EFAULT and success are both legal): the copies must end.
 * Output lines "ciostress: A|B|C ..." and last "ciostress: PASS" or "ciostress: FAIL ...".
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef long off_t;
typedef void *pthread_t;
#define NULL ((void *)0)
#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define MAP_PRIVATE 0x0002
#define MAP_FIXED   0x0010
#define MAP_ANON    0x1000
#define MAP_FAILED  ((void *)-1)
#define EFAULT      14

ssize_t write(int, const void *, size_t);
ssize_t read(int, void *, size_t);
int pipe(int[2]);
int close(int);
int *__error(void);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int mprotect(void *, size_t, int);
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);

#define SZ      (64ul * 1024)

static char *base;
static volatile uint32_t stop;
static char s1[SZ], s2[SZ];
/* per side (0 copy-in, 1 copy-out): calls that succeeded, failed with EFAULT, failed otherwise */
static uint64_t c_ok[2], c_ef[2], c_other[2], c_lasterr[2];
static int p1[2], p2[2];

static void
say(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	(void)write(1, s, n);
}

static void
count(int side, ssize_t r)
{
	if (r >= 0) {
		c_ok[side]++;
	} else if (*__error() == EFAULT) {
		c_ef[side]++;
	} else {
		c_other[side]++;
		c_lasterr[side] = (uint64_t)*__error();
	}
}

/* copy-in: write() from A into p1 until stop, then close p1's write end (the drain thread sees EOF) */
static void *
cin(void *a)
{
	(void)a;
	while (!stop) {
		count(0, write(p1[1], base, SZ));
	}
	close(p1[1]);
	return NULL;
}

static void *
drain(void *a)
{
	(void)a;
	while (read(p1[0], s1, SZ) > 0) {
	}
	return NULL;
}

/* feeds p2 from a stable buffer until stop, then closes p2's write end (cout sees EOF) */
static void *
feed(void *a)
{
	(void)a;
	while (!stop) {
		if (write(p2[1], s2, SZ) < 0) {
			break;
		}
	}
	close(p2[1]);
	return NULL;
}

/* copy-out: read() from p2 into A until EOF */
static void *
cout(void *a)
{
	(void)a;
	for (;;) {
		ssize_t r = read(p2[0], base, SZ);
		if (r == 0) {
			break;
		}
		count(1, r);
		if (r < 0 && *__error() != EFAULT) {
			break;
		}
	}
	return NULL;
}

static void
zero(void)
{
	for (int i = 0; i < 2; i++) {
		c_ok[i] = c_ef[i] = c_other[i] = c_lasterr[i] = 0;
	}
}

static int
map_a(void)
{
	return mmap(base, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == base ? 0 : -1;
}

/* one phase: start the copiers (copy-out too when out), run the mutator, stop, join */
static int
phase(char m, long reps, int out)
{
	pthread_t t[4];
	int n = 0;
	long done = 0;

	if (pipe(p1) != 0 || pipe(p2) != 0) {
		say("ciostress: FAIL pipe\n");
		return -1;
	}
	zero();
	stop = 0;
	pthread_create(&t[n++], NULL, drain, NULL);
	pthread_create(&t[n++], NULL, cin, NULL);
	if (out) {
		pthread_create(&t[n++], NULL, feed, NULL);
		pthread_create(&t[n++], NULL, cout, NULL);
	}
	for (long i = 0; i < reps; i++) {
		int r = 0;
		if (m == 'A') {
			r = map_a();
		} else if (m == 'B') {
			r = mprotect(base, SZ, PROT_READ) | mprotect(base, SZ, PROT_READ | PROT_WRITE);
		} else {
			r = munmap(base, SZ) | map_a();
		}
		if (r != 0) {
			break;
		}
		done++;
	}
	if (m == 'C') {
		(void)map_a();
	}
	stop = 1;
	for (int i = 0; i < n; i++) {
		pthread_join(t[i], NULL);
	}
	close(p1[0]);
	close(p2[0]);
	char b[256];
	snprintf(b, sizeof(b), "ciostress: %c reps %ld in_ok %lu in_efault %lu in_other %lu out_ok %lu out_efault %lu "
	    "out_other %lu lasterr %lu/%lu\n", m, done, c_ok[0], c_ef[0], c_other[0], c_ok[1], c_ef[1], c_other[1],
	    c_lasterr[0], c_lasterr[1]);
	say(b);
	return done == reps ? 0 : -1;
}

int
main(int argc, char **argv)
{
	long reps = argc > 1 ? strtol(argv[1], NULL, 0) : 100000;
	int fail = 0;
	char b[160];

	base = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (base == MAP_FAILED) {
		say("ciostress: FAIL mmap\n");
		return 1;
	}
	for (size_t i = 0; i < SZ; i++) {
		s2[i] = (char)i;
	}

	if (phase('A', reps, 1) != 0 || c_ef[0] || c_ef[1] || c_other[0] || c_other[1] || c_ok[0] == 0 || c_ok[1] == 0) {
		fail |= 1;
	}
	if (phase('B', reps, 0) != 0 || c_ef[0] || c_other[0] || c_ok[0] == 0) {
		fail |= 2;
	}

	/* C: unmapped buffer, both directions: EFAULT is the right answer */
	int ok_c = 1;
	if (pipe(p1) != 0 || pipe(p2) != 0 || munmap(base, SZ) != 0) {
		ok_c = 0;
	} else {
		ssize_t w = write(p1[1], base, SZ);
		int ew = *__error();
		(void)write(p2[1], s2, 1);
		ssize_t r = read(p2[0], base, SZ);
		int er = *__error();
		snprintf(b, sizeof(b), "ciostress: C unmapped write %ld errno %d read %ld errno %d\n", (long)w, ew, (long)r, er);
		say(b);
		ok_c = w == -1 && ew == EFAULT && r == -1 && er == EFAULT;
		close(p1[0]);
		close(p1[1]);
		close(p2[0]);
		close(p2[1]);
		(void)map_a();
	}
	if (!ok_c || phase('C', reps, 1) != 0 || c_other[0] || c_other[1]) {
		fail |= 4;
	}

	if (fail) {
		snprintf(b, sizeof(b), "ciostress: FAIL %d (1 A replace, 2 B read-protect, 4 C unmapped)\n", fail);
	} else {
		snprintf(b, sizeof(b), "ciostress: PASS\n");
	}
	say(b);
	return fail ? 1 : 0;
}
