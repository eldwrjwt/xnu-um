/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Has a killed stub process really stopped? SIGKILL only asks: threads on other CPUs run user code until the interrupt
 * reaches them, and may write to memory that the caller already counts as unmapped. Also used by scratch t/killw.c. */
#ifndef UM_STUBGONE_H
#define UM_STUBGONE_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
/* every thread is a zombie or gone, i.e. past exit_mm: none can run user code again. For traced stubs: their dead threads
   stay until the tracer reaps them, and the pidfd reports nothing before that. The caller has not reaped pid */
static inline int um_stub_threads_gone(int pid)
{
	char p[64], b[512];
	snprintf(p, sizeof(p), "/proc/%d/task", pid);
	DIR *d = opendir(p);
	if (!d)
		return errno == ENOENT || errno == ESRCH;
	int gone = 1;
	struct dirent *e;
	errno = 0;
	while (gone && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/proc/%d/task/%.20s/stat", pid, e->d_name);
		const int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			gone = errno == ENOENT || errno == ESRCH;
			errno = 0;
			continue;
		}
		const ssize_t n = read(fd, b, sizeof(b) - 1);
		const int er = errno;
		close(fd);
		errno = 0;
		if (n <= 0) {
			gone = n < 0 && er == ESRCH;
			continue;
		}
		b[n] = 0;
		const char *c = strrchr(b, ')');          /* the name may hold anything */
		gone = c && c[1] == ' ' && (c[2] == 'Z' || c[2] == 'X');
	}
	if (errno)
		gone = 0;
	closedir(d);
	return gone;
}
/* after SIGKILL: wait until no thread of pid can run user code. fd: a pidfd or -1. 1 = gone, 0 = not within max_ms */
static inline int um_stub_wait_gone(int pid, int fd, int traced, uint32_t max_ms)
{
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (fd >= 0) {
			/* readable once the last thread has exited, each of them after it left its address space */
			struct pollfd p = { .fd = fd, .events = POLLIN };
			if (poll(&p, 1, traced ? 1 : 100) == 1 && (p.revents & POLLIN))
				return 1;
		} else {
			const struct timespec ts = { 0, 200000 };
			nanosleep(&ts, NULL);
		}
		if ((fd < 0 || traced) && um_stub_threads_gone(pid))
			return 1;
		clock_gettime(CLOCK_MONOTONIC, &t);
		if ((uint64_t)(t.tv_sec - t0.tv_sec) * 1000 + (uint64_t)t.tv_nsec / 1000000 > max_ms + (uint64_t)t0.tv_nsec / 1000000)
			return 0;
	}
}
#endif
