/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The main thread ends and the process goes on, as every daemon with dispatch_main does. An ordinary arm64 program with libSystem through Apple's
 * dyld. The second thread then uses memory, takes a signal, makes a thread, forks, starts this program again and ends the process.
 * Expected last line: TE PASS, exit code 7.
 * With "undefined" it runs an unknown instruction, with "stop" it asks for writable code, which a64run stops: for a set-id copy, whose caller may read no more than its name. */
typedef unsigned long size_t;
typedef struct opaque_pthread *pthread_t;
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int fflush(void *);
int strcmp(const char *, const char *);
void *malloc(size_t);
void free(void *);
void *memset(void *, int, size_t);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
pthread_t pthread_self(void);
void pthread_exit(void *) __attribute__((noreturn));
void (*signal(int, void (*)(int)))(int);
int raise(int);
int fork(void);
int waitpid(int, int *, int);
int posix_spawn(int *, const char *, const void *, const void *, char *const *, char *const *);
void exit(int) __attribute__((noreturn));
void _exit(int) __attribute__((noreturn));
void *mmap(void *, size_t, int, int, int, long);
int issetugid(void);
extern char **environ;

static int bad;
static volatile int taken;
static pthread_t first;
static char *self;
static void check(const char *name, int ok) { printf("te: %s %s\n", name, ok ? "ok" : "BAD"); fflush(0); bad += !ok; }
static void on_usr1(int s) { taken = s; }
static void *other(void *a) { return (char *)a + 1; }
static int ended(int pid) { int st = 0; return pid > 0 && waitpid(pid, &st, 0) == pid && !(st & 0x7f) ? st >> 8 & 0xff : -1; }

static void *goes_on(void *arg)
{
	void *v = 0;
	pthread_t t;
	int pid;
	(void)arg;
	check("joined the main thread, with its value", !pthread_join(first, &v) && v == (void *)0x55);
	for (int i = 0; i < 200; i++) {		/* the places the main thread gave back are used again */
		char *p = malloc(300000);
		if (!p)
			check("memory", 0);
		memset(p, i, 300000);
		free(p);
	}
	signal(30, on_usr1);
	raise(30);
	check("a signal arrives", taken == 30);
	check("a new thread", !pthread_create(&t, 0, other, (void *)6) && !pthread_join(t, &v) && v == (void *)7);
	pid = fork();
	if (!pid)
		_exit(taken == 30 ? 11 : 1);
	check("fork", ended(pid) == 11);
	char *w[] = { self, "again", 0 };
	check("this program started again", !posix_spawn(&pid, self, 0, 0, w, environ) && ended(pid) == 12);
	printf(bad ? "TE FAIL\n" : "TE PASS\n");
	fflush(0);
	exit(bad ? 1 : 7);
}

int main(int argc, char **argv)
{
	static char path[1024];
	pthread_t t;
	if (argc > 1 && (!strcmp(argv[1], "undefined") || !strcmp(argv[1], "stop"))) {
		printf("te: issetugid %d\n", issetugid());
		fflush(0);
		if (argv[1][0] == 'u')
			__asm__ volatile("udf #0");
		mmap(0, 0x4000, 7, 0x1002, -1, 0);
		return 3;
	}
	if (argc > 1)
		return !strcmp(argv[1], "again") ? 12 : 2;
	for (int i = 0; i < 1023 && argv[0][i]; i++)	/* the main thread's stack can go with it */
		path[i] = argv[0][i];
	self = path;
	first = pthread_self();
	if (pthread_create(&t, 0, goes_on, 0))
		return 3;
	pthread_exit((void *)0x55);
}
