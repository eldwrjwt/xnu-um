/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Only for build-in.sh's unmap/ and unmapopen/ (own tests, Linux): save.c waits before it takes a mapped file's code away, so that the time between the engine's lock and
 * the unmapping is long enough for another thread to come in between. Given with -include; no source of a64run is changed. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/mman.h>
#include <unistd.h>
static inline void *slow_mmap(void *at, size_t n, int prot, int flags, int fd, off_t off)
{
	if (prot == PROT_NONE && (flags & MAP_FIXED))
		usleep(3000);
	return mmap(at, n, prot, flags, fd, off);
}
#define mmap slow_mmap
