/*
 * um_fallocate (core/um_falloc.h) while another thread sends signals without a pause: every call must succeed, the file
 * must hold exactly what was allocated and nothing after the holes, and the signal mask must be as before. On older
 * Linux the plain call fails here (its count is printed, not judged).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "um_falloc.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define TOTAL (64ull << 20)
static _Atomic int g_stop;
static _Atomic unsigned long g_sig;
static int g_tid;
static void on(int s) { (void)s; g_sig++; }
static void *storm(void *a)
{
	(void)a;
	while (!g_stop)
		syscall(SYS_tgkill, getpid(), g_tid, SIGUSR1);
	return NULL;
}
static unsigned long long held(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? ~0ull : (unsigned long long)st.st_blocks * 512;
}

int main(void)
{
	static const uint64_t size[] = { 4096, 65536, 2ull << 20, TOTAL };
	const int fd = memfd_create("test-falloc", MFD_CLOEXEC);
	struct sigaction sa = { .sa_handler = on, .sa_flags = SA_RESTART };
	sigset_t m0 = { 0 }, m1 = { 0 };
	pthread_t th;
	int fail = 0;

	if (fd < 0 || ftruncate(fd, TOTAL) || sigaction(SIGUSR1, &sa, NULL))
		return 1;
	g_tid = (int)syscall(SYS_gettid);
	pthread_sigmask(SIG_SETMASK, NULL, &m0);
	if (pthread_create(&th, NULL, storm, NULL))
		return 1;
	while (g_sig == 0)
		;
	for (unsigned k = 0; k < sizeof(size) / sizeof(size[0]); k++) {
		unsigned long calls = 0, bad = 0, again = 0, plain = 0;
		for (uint64_t o = 0; o < TOTAL; o += size[k], calls++) {
			int a;
			bad += um_fallocate(fd, FALLOC_FL_KEEP_SIZE, o, size[k], &a) != 0;
			again += (unsigned long)a;
		}
		const unsigned long long full = held(fd);
		for (uint64_t o = 0; o < TOTAL; o += size[k])
			bad += um_fpunch(fd, o, size[k]) != 0;
		const unsigned long long none = held(fd);
		for (uint64_t o = 0; o < TOTAL; o += size[k])
			plain += fallocate(fd, FALLOC_FL_KEEP_SIZE, (off_t)o, (off_t)size[k]) != 0;
		bad += um_fpunch(fd, 0, TOTAL) != 0 || full != TOTAL || none != 0;
		fail += bad != 0;
		printf("test-falloc: %llu bytes: %lu calls, %lu bad, %lu repeated; plain calls that failed: %lu; held %llu, then %llu: %s\n",
		       (unsigned long long)size[k], calls, bad, again, plain, full, none, bad ? "FAIL" : "ok");
	}
	pthread_sigmask(SIG_SETMASK, NULL, &m1);
	fail += memcmp(&m0, &m1, sizeof(m0)) != 0;
	fail += um_fpunch(-1, 0, 4096) != EBADF;
	g_stop = 1;
	pthread_join(th, NULL);
	printf("test-falloc: %lu signals, %d failed\n", (unsigned long)g_sig, fail);
	return fail != 0;
}
