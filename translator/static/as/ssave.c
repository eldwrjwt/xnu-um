/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * ssave.c: the part of the C library that saved translations (save.c, help.c) need in the static a64run: files, folders, limits and the helper's child. As slibc.c: Apple's types
 * and names, system calls go to the kernel directly. */
#include "as.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long ret(int e, const uint64_t r[2])
{
	if (!e)
		return (long)r[0];
	errno = e;
	return -1;
}
#define CALL(nr, a, b, c, d, e, f) ({ uint64_t r_[2] = { 0, 0 }; int e_ = st_sys(nr, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f), r_); ret(e_, r_); })

ssize_t read(int fd, void *p, size_t n) { return CALL(3, fd, p, n, 0, 0, 0); }
uid_t getuid(void) { return (uid_t)CALL(24, 0, 0, 0, 0, 0, 0); }
gid_t getgid(void) { return (gid_t)CALL(47, 0, 0, 0, 0, 0, 0); }
mode_t umask(mode_t m) { return (mode_t)CALL(60, m, 0, 0, 0, 0, 0); }
int fchmod(int fd, mode_t m) { return (int)CALL(124, fd, m, 0, 0, 0, 0); }
pid_t setsid(void) { return (pid_t)CALL(147, 0, 0, 0, 0, 0, 0); }
int getrlimit(int what, struct rlimit *l) { return (int)CALL(194, what, l, 0, 0, 0, 0); }
int setrlimit(int what, const struct rlimit *l) { return (int)CALL(195, what, l, 0, 0, 0, 0); }
int fstatfs(int fd, struct statfs *s) { return (int)CALL(346, fd, s, 0, 0, 0, 0); }
int renameat(int a, const char *from, int b, const char *to) { return (int)CALL(465, a, from, b, to, 0, 0); }
int fstatat(int fd, const char *path, struct stat *s, int flag) { return (int)CALL(470, fd, path, s, flag, 0, 0); }
int unlinkat(int fd, const char *path, int flag) { return (int)CALL(472, fd, path, flag, 0, 0, 0); }
int poll(struct pollfd *p, nfds_t n, int ms) { return (int)CALL(230, p, n, ms, 0, 0, 0); }
int waitid(idtype_t t, id_t id, siginfo_t *s, int how) { return (int)CALL(173, t, id, s, how, 0, 0); }
pid_t waitpid(pid_t p, int *status, int how) { return (pid_t)CALL(7, p, status, how, 0, 0, 0); }

int openat(int d, const char *path, int flags, ...)
{
	va_list ap;
	va_start(ap, flags);
	const int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
	va_end(ap);
	return (int)CALL(463, d, path, flags, mode, 0, 0);
}

int pipe(int fd[2])		/* the kernel gives both numbers in registers */
{
	uint64_t r[2] = { 0, 0 };
	const int e = st_sys(42, 0, 0, 0, 0, 0, 0, r);
	if (e) {
		errno = e;
		return -1;
	}
	fd[0] = (int)r[0];
	fd[1] = (int)r[1];
	return 0;
}

int futimens(int fd, const struct timespec t[2])	/* only "now" is asked for */
{
	if (t)
		st_die("futimens was asked for a given time", 0);
	return (int)CALL(139, fd, 0, 0, 0, 0, 0);
}

time_t time(time_t *t)
{
	struct timeval v = { 0, 0 };
	(void)CALL(116, &v, 0, 0, 0, 0, 0);
	if (t)
		*t = v.tv_sec;
	return v.tv_sec;
}

int access(const char *path, int mode) { return (int)CALL(33, path, mode, 0, 0, 0, 0); }

int nanosleep(const struct timespec *t, struct timespec *left)
{
	struct timeval v = { t->tv_sec, (int)(t->tv_nsec / 1000) };
	if (left)
		*left = (struct timespec){ 0, 0 };	/* cut short by a signal: the caller, a thread without any, does not wait again */
	return (int)CALL(93, 0, 0, 0, 0, &v, 0);
}

/* The one thread that save.c makes: always detached, with the usual attributes */
int pthread_create(pthread_t *restrict p, const pthread_attr_t *restrict a, void *(*fn)(void *), void *restrict arg)
{
	if (a)
		st_die("pthread_create was asked for attributes", 0);
	*p = NULL;
	return st_thread_new(0, 512 << 10, fn, arg, NULL);
}
int pthread_detach(pthread_t p) { return (void)p, 0; }

/* ---- folders: the names in the order of the kernel, no way back ---- */

enum { ROOM = 16384 };

DIR *fdopendir(int fd)
{
	DIR *d = calloc(1, sizeof *d);
	if (d && !(d->__dd_buf = malloc(ROOM))) {
		free(d);
		d = NULL;
	}
	if (!d) {
		errno = ENOMEM;
		return NULL;
	}
	d->__dd_fd = fd;
	return d;
}

struct dirent *readdir(DIR *d)
{
	for (;;) {
		if (d->__dd_loc >= d->__dd_size) {
			off_t at = 0;
			d->__dd_loc = 0;
			d->__dd_size = CALL(344, d->__dd_fd, d->__dd_buf, ROOM, &at, 0, 0);	/* getdirentries64 */
			if (d->__dd_size <= 0) {
				d->__dd_size = 0;
				return NULL;
			}
		}
		struct dirent *e = (struct dirent *)(void *)(d->__dd_buf + d->__dd_loc);
		if (e->d_reclen < offsetof(struct dirent, d_name) + 1 || e->d_reclen > d->__dd_size - d->__dd_loc)
			st_die("a folder's entry has a bad length", e->d_reclen);
		d->__dd_loc += e->d_reclen;
		if (e->d_ino)
			return e;
	}
}

int closedir(DIR *d)
{
	const int fd = d->__dd_fd;
	free(d->__dd_buf);
	free(d);
	return close(fd);
}

/* ---- strings, numbers, order ---- */

size_t strspn(const char *s, const char *any)
{
	size_t n = 0;
	while (s[n] && strchr(any, s[n]))
		n++;
	return n;
}

char *strcpy(char *restrict to, const char *restrict from)
{
	memcpy(to, from, strlen(from) + 1);
	return to;
}

unsigned long long strtoull(const char *s, char **end, int base)
{
	const long v = strtol(s, end, base);
	return v < 0 ? ~0ull : (unsigned long long)v;
}

char *strerror(int e)
{
	static char b[24];
	extern int snprintf(char *, size_t, const char *, ...);
	snprintf(b, sizeof b, "error %d", e);
	return b;
}

void exit(int code) { _exit(code); }		/* no stream has a buffer, and nothing is left for the end */

static void swap(char *a, char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		const char c = *a;
		*a = *b;
		*b = c;
	}
}

void qsort(void *base, size_t n, size_t size, int (*by)(const void *, const void *))	/* heap sort: in place, never slow for a given order */
{
	char *p = base;
	for (size_t start = n / 2, end = n; end > 1;) {
		if (start)
			start--;
		else
			swap(p, p + --end * size, size);
		for (size_t at = start, k; (k = 2 * at + 1) < end; at = k) {
			if (k + 1 < end && by(p + k * size, p + (k + 1) * size) < 0)
				k++;
			if (by(p + at * size, p + k * size) >= 0)
				break;
			swap(p + at * size, p + k * size, size);
		}
	}
}
