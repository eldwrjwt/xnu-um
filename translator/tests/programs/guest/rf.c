/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * fork, exec and spawn from inside the shared arm64 region: an ordinary arm64 program with libSystem through Apple's dyld, started with a64run -R.
 * Each process checks that its libSystem lies in the shared cache's addresses and uses it. Expected last line: RF PASS, exit code 0. */
typedef unsigned long size_t;
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
int fflush(void *);
int strcmp(const char *, const char *);
size_t strlen(const char *);
void *malloc(size_t);
void free(void *);
void *dlsym(void *, const char *);
int fork(void);
int waitpid(int, int *, int);
int execv(const char *, char *const *);
int posix_spawn(int *, const char *, const void *, const void *, char *const *, char *const *);
void _exit(int) __attribute__((noreturn));
extern char **environ;

static int bad;
static void check(const char *who, const char *name, int ok)
{
	printf("%s: %s %s\n", who, name, ok ? "ok" : "BAD");
	fflush(0);
	bad += !ok;
}

static int uses(const char *who)	/* code and data of the cache, by address and by use */
{
	unsigned long at = (unsigned long)dlsym((void *)-2, "malloc") & 0x7fffffffffff;
	char b[64], *p = malloc(5000);
	check(who, "libSystem lies in the cache's addresses", at >= 0x180000000 && at < 0x300000000);
	snprintf(b, sizeof b, "%s %d %x", who, 42, 255);
	check(who, "snprintf", b[0] == who[0] && !strcmp(b + strlen(who), " 42 ff") && p);
	free(p);
	return bad;
}

static int ended(int pid)	/* exit code, or -1 */
{
	int st = 0;
	return pid > 0 && waitpid(pid, &st, 0) == pid && !(st & 0x7f) ? st >> 8 & 0xff : -1;
}

int main(int argc, char **argv)
{
	if (argc > 1) {		/* a new program, started from inside: enters the region again */
		uses(argv[1]);
		_exit(bad ? 1 : !strcmp(argv[1], "exec") ? 21 : 22);
	}
	uses("parent");
	int pid = fork();
	if (!pid) {
		uses("child");
		int g = fork();	/* and a child of the child */
		if (!g) {
			uses("grandchild");
			_exit(bad ? 1 : 12);
		}
		check("child", "its own child ended with 12", ended(g) == 12);
		_exit(bad ? 1 : 11);
	}
	check("parent", "child of fork ended with 11", ended(pid) == 11);
	pid = fork();
	if (!pid) {
		char *v[] = { argv[0], "exec", 0 };
		execv(argv[0], v);
		_exit(99);
	}
	check("parent", "program after fork and exec ended with 21", ended(pid) == 21);
	char *v[] = { argv[0], "spawn", 0 };
	int e = posix_spawn(&pid, argv[0], 0, 0, v, environ);
	check("parent", "spawned program ended with 22", !e && ended(pid) == 22);
	uses("parent again");
	printf(bad ? "RF FAIL\n" : "RF PASS\n");
	fflush(0);
	return bad != 0;
}
