/*
 * nrstress [ROUNDS] [THREADS]: native-range (G1.8) concurrency stress for the shared-lock clip (P-NRSH). One 512 KiB
 * private anonymous region (untagged below 1 MiB: granted native under um_native_anon=1). THREADS toucher threads
 * (default 3) each own one word (its own cache line) in every page: read it, check it, store a new marker; every 8th
 * page also through copyin (write() to a pipe) and copyout (read() from it). Meanwhile the main thread replaces the
 * region (or its first half, or a middle piece, which splits the range) with mmap MAP_FIXED, so pmap_remove clips the
 * native range while the touchers fault, copy and store, and every 64th round forks a child that reads the region and
 * exits (demote on share). Since only thread t writes word t, a read may only see the thread's last marker or 0 (the
 * page was replaced since); anything else is a stale (revived) page or junk: FAIL. The last line is
 * "nrstress: PASS ..." or "nrstress: FAIL n ...".
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef int pid_t;
typedef long off_t;
typedef void *pthread_t;
#define NULL ((void *)0)
#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define MAP_PRIVATE 0x0002
#define MAP_FIXED   0x0010
#define MAP_ANON    0x1000
#define MAP_FAILED  ((void *)-1)

ssize_t write(int, const void *, size_t);
ssize_t read(int, void *, size_t);
int pipe(int[2]);
int close(int);
int *__error(void);
void *mmap(void *, size_t, int, int, int, off_t);
pid_t fork(void);
pid_t waitpid(pid_t, int *, int);
void _exit(int) __attribute__((noreturn));
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);

#define PG      4096ul
#define NPG     128ul
#define SZ      (NPG * PG)
#define MAXT    8

static char *volatile base;
static volatile uint32_t stop;
static uint64_t st_fail[MAXT], st_reset[MAXT], st_ops[MAXT], st_cio[MAXT];
static uint64_t bad_v[MAXT], bad_last[MAXT], bad_pg[MAXT];
static uint64_t io_fail[MAXT], io_op[MAXT], io_err[MAXT];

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
check(uint32_t t, uint64_t p, uint64_t v, uint64_t *last)
{
	if (v == last[p]) {
		return;
	}
	if (v == 0) {
		st_reset[t]++;
		last[p] = 0;
		return;
	}
	if (st_fail[t]++ == 0) {
		bad_v[t] = v;
		bad_last[t] = last[p];
		bad_pg[t] = p;
	}
	last[p] = v;
}

static void *
toucher(void *arg)
{
	uint32_t t = (uint32_t)(uint64_t)arg;
	uint64_t last[NPG], seq = 0;
	int fd[2];

	for (uint64_t p = 0; p < NPG; p++) {
		last[p] = 0;
	}
	if (pipe(fd) != 0) {
		say("nrstress: pipe failed\n");
		st_fail[t]++;
		return NULL;
	}
	while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
		for (uint64_t p = 0; p < NPG; p++) {
			volatile uint64_t *w = (volatile uint64_t *)(base + p * PG) + t * 8;
			check(t, p, *w, last);
			uint64_t nv = ((uint64_t)(t + 1) << 56) | ++seq;
			*w = nv;
			last[p] = nv;
			st_ops[t]++;
			if ((p & 7) == (t & 7)) {
				uint64_t x = ~0ul;
				/* copyin from the native page */
				if (write(fd[1], (const void *)w, 8) != 8 || read(fd[0], &x, 8) != 8) {
					/* an I/O failure (EFAULT) can leave bytes in the pipe: count it, start a new pipe */
					if (io_fail[t]++ == 0) {
						io_op[t] = 1;
						io_err[t] = (uint64_t)*__error();
					}
					st_fail[t]++;
					(void)close(fd[0]);
					(void)close(fd[1]);
					if (pipe(fd) != 0) {
						return NULL;
					}
					continue;
				}
				if (x != nv && x != 0) {
					check(t, p, x, last);   /* records it as a failure (x != last, x != 0) */
				}
				/* copyout into the native page */
				uint64_t nv2 = ((uint64_t)(t + 1) << 56) | ++seq;
				if (write(fd[1], &nv2, 8) != 8 || read(fd[0], (void *)w, 8) != 8) {
					if (io_fail[t]++ == 0) {
						io_op[t] = 2;
						io_err[t] = (uint64_t)*__error();
					}
					st_fail[t]++;
					(void)close(fd[0]);
					(void)close(fd[1]);
					if (pipe(fd) != 0) {
						return NULL;
					}
					last[p] = *w;   /* the page may or may not hold nv2 now; this thread is its only writer */
					continue;
				}
				last[p] = nv2;
				check(t, p, *w, last);
				st_cio[t]++;
			}
		}
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	long rounds = argc > 1 ? strtol(argv[1], NULL, 10) : 20000;
	long nt = argc > 2 ? strtol(argv[2], NULL, 10) : 3;
	pthread_t th[MAXT];
	char line[512];
	uint64_t forks = 0, fail = 0, reset = 0, ops = 0, cio = 0;

	if (nt < 1 || nt > MAXT) {
		nt = 3;
	}
	base = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (base == MAP_FAILED) {
		say("nrstress: FAIL 1 mmap\n");
		return 1;
	}
	for (long t = 0; t < nt; t++) {
		if (pthread_create(&th[t], NULL, toucher, (void *)t) != 0) {
			say("nrstress: FAIL 1 pthread_create\n");
			return 1;
		}
	}
	for (long r = 0; r < rounds; r++) {
		/* full replace, first half, or a middle piece (splits the native range) */
		uint64_t off = 0, len = SZ;
		if (r % 3 == 1) {
			len = SZ / 2;
		} else if (r % 3 == 2) {
			off = SZ / 4;
			len = SZ / 2;
		}
		if (mmap(base + off, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != base + off) {
			say("nrstress: FAIL 1 mmap fixed\n");
			stop = 1;
			return 1;
		}
		if (r % 64 == 63) {
			pid_t c = fork();
			if (c == 0) {
				volatile uint64_t s = 0;
				for (uint64_t p = 0; p < NPG; p++) {
					s += *(volatile uint64_t *)(base + p * PG);
				}
				_exit(0);
			}
			int stv = 0;
			if (c < 0 || waitpid(c, &stv, 0) != c || stv != 0) {
				fail++;
			}
			forks++;
		}
	}
	__atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
	for (long t = 0; t < nt; t++) {
		(void)pthread_join(th[t], NULL);
		fail += st_fail[t];
		reset += st_reset[t];
		ops += st_ops[t];
		cio += st_cio[t];
		if (io_fail[t] != 0) {
			(void)snprintf(line, sizeof(line), "nrstress: thread %ld io failures %lu first op %lu (1 copyin, 2 copyout) errno %lu\n",
			    t, io_fail[t], io_op[t], io_err[t]);
			say(line);
		}
		if (st_fail[t] != 0) {
			(void)snprintf(line, sizeof(line), "nrstress: thread %ld first bad page %lu read %#lx last %#lx\n",
			    t, bad_pg[t], bad_v[t], bad_last[t]);
			say(line);
		}
	}
	(void)snprintf(line, sizeof(line), "nrstress: %s %lu rounds %ld threads %ld touches %lu copies %lu resets %lu forks %lu\n",
	    fail ? "FAIL" : "PASS", fail, rounds, nt, ops, cio, reset, forks);
	say(line);
	return fail ? 1 : 0;
}
