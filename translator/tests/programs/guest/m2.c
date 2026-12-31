/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Milestone 2 test program: an ordinary dynamically linked arm64 macOS program (dyld, libSystem). Declares what it uses
 * itself, so that it needs no system headers. Prints one line per check, then M2 PASS or the number of failures. */
typedef unsigned long size_t;
typedef struct { long sig; char opaque[56]; } pthread_mutex_t;
typedef struct _pt *pthread_t;
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
int fflush(void *);
int strcmp(const char *, const char *);
void *malloc(size_t);
void free(void *);
char *getenv(const char *);
int setenv(const char *, const char *, int);
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
void *dlsym(void *, const char *);
int getpagesize(void);

static int bad;
static void check(const char *name, int ok)
{
	printf("%s %s\n", name, ok ? "ok" : "BAD");
	bad += !ok;
}

static int constructed;
__attribute__((constructor)) static void construct(void) { constructed = 1; }

static pthread_mutex_t lock = { 0x32AAABA7, { 0 } }; /* PTHREAD_MUTEX_INITIALIZER */
static long total;
static _Thread_local long mine = 7;

static void *work(void *arg)
{
	long ok = mine == 7;
	mine = (long)arg;
	for (int i = 0; i < 20000; i++) {
		pthread_mutex_lock(&lock);
		total++;
		pthread_mutex_unlock(&lock);
	}
	return (void *)(long)(ok && mine == (long)arg);
}

static int less(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;
	return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
	printf("hello from dynamic arm64, %d argument(s)\n", argc);
	check("argv", argc >= 1 && argv[0] && argv[0][0] && !argv[argc]);
	check("constructor ran before main", constructed);
	check("page size 16384", getpagesize() == 16384);

	char b[64];
	snprintf(b, sizeof b, "%.3f %s %lld", 2.5 / 4, "text", -(1ll << 40));
	check("snprintf", !strcmp(b, "0.625 text -1099511627776"));

	int v[1000];
	unsigned s = 1;
	for (int i = 0; i < 1000; i++)
		v[i] = (int)((s = s * 1103515245u + 12345u) >> 8);
	qsort(v, 1000, sizeof v[0], less);
	int sorted = 1;
	for (int i = 1; i < 1000; i++)
		sorted &= v[i - 1] <= v[i];
	check("qsort with callback", sorted);

	int heap = 1;
	void *p[200];
	for (int i = 0; i < 200; i++) {
		p[i] = malloc((size_t)(i * i * 13 + 1));
		heap &= p[i] != 0 && !((unsigned long)p[i] & 15);
		if (p[i])
			*(char *)p[i] = (char)i;
	}
	for (int i = 0; i < 200; i++) {
		heap &= p[i] && *(char *)p[i] == (char)i;
		free(p[i]);
	}
	check("malloc and free", heap);

	setenv("A64_TEST", "yes", 1);
	check("setenv and getenv", getenv("A64_TEST") && !strcmp(getenv("A64_TEST"), "yes"));

	pthread_t t[4];
	int threads = 1;
	for (long i = 0; i < 4; i++)
		threads &= !pthread_create(&t[i], 0, work, (void *)(i + 100));
	for (int i = 0; threads && i < 4; i++) {
		void *r = 0;
		threads &= !pthread_join(t[i], &r) && r;
	}
	check("4 threads, mutex, thread variables", threads && total == 80000 && mine == 7);

	int (*cmp)(const char *, const char *) = (int (*)(const char *, const char *))dlsym((void *)-2, "strcmp");
	check("dlsym and call through it", cmp && !cmp("same", "same") && cmp("a", "b") < 0);

	if (bad)
		printf("M2 FAIL %d\n", bad);
	else
		printf("M2 PASS\n");
	fflush(0);
	return bad != 0;
}
