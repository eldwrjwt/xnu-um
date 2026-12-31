/*
 * xnu-um host runtime: P-PERF5 (b) shared slid shared-region pages (hostops slide_share / slide_share_commit),
 * strict variant: the host computes every run, the guest only looks them up.
 *
 * Opt-in: XNU_UM_SLIDE_DIR=<dir> (the kernel side needs its um_slide_fixed boot-arg, with the seed the dir was
 * built for). Without it, or without the DAX window, both ops stay NULL and the kernel slides every run itself.
 *
 * The dir is built by the host tool um-slidegen (host/tools/slidegen/) from the dyld cache files, one file per slid run,
 * slide-<key hex>, mode 0444; the launcher mounts it read-only. key = sha256 over "xnu-um slide v2", the dyld cache
 * UUID, file offset, size, slide and page size (slidegen.h); the kernel computes the same key. A hit maps the file
 * read-only into the DAX window, so every VM on this host shares one page-cache copy.
 *
 * Trust: the pages come from a host tool over the host's own copy of the cache files, never from a guest. The
 * commit op stays in the ABI but refuses (-EROFS): no guest output is ever shared with another VM.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef UM_HOSTOPS_SLIDE_SHARE

#define SLIDE_SHARE_MAX (4ull << 30)   /* largest run, as um-slidegen's SG_MAX_RUN */
#define UM_DARWIN_EROFS 30

static int g_dirfd = -1;
static _Atomic uint64_t g_hits, g_misses, g_fails, g_commits_refused;

/* "slide-" + 64 hex digits; an all-zero key is refused (an unset key, not a hash) */
static int key_name(const uint8_t *key, char *out, size_t n)
{
	if (!key || n < 6 + 64 + 1)
		return -1;
	uint8_t any = 0;
	for (int i = 0; i < 32; i++)
		any |= key[i];
	if (!any)
		return -1;
	memcpy(out, "slide-", 6);
	for (int i = 0; i < 32; i++)
		snprintf(out + 6 + 2 * i, 3, "%02x", key[i]);
	return 0;
}

static int size_ok(uint64_t size)
{
	uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	return size && !(size & (pg - 1)) && !(size & 0xfff) && size <= SLIDE_SHARE_MAX;
}

static int64_t op_slide_share(const uint8_t key[32], uint64_t size, uint64_t *pa)
{
	char name[80];
	if (!pa || !size_ok(size) || key_name(key, name, sizeof(name)))
		return -UM_DARWIN_EINVAL;
	int fd = openat(g_dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT) {
			atomic_fetch_add(&g_misses, 1);
			return -UM_DARWIN_ENOENT;
		}
		atomic_fetch_add(&g_fails, 1);
		return um_err(errno);
	}
	struct stat st;
	int64_t r = 0;
	if (fstat(fd, &st))
		r = um_err(errno);
	else if (!S_ISREG(st.st_mode) || (st.st_mode & 0222))   /* the tool writes 0444; anything else is not its run */
		r = -UM_DARWIN_EINVAL;
	else if ((uint64_t)st.st_size != size)                    /* another run's key would differ: a damaged file */
		r = -UM_DARWIN_EINVAL;
	else
		r = um_dax_map_fd(fd, 0, size, pa);   /* dups fd; a second lookup of the same file reuses the range */
	close(fd);
	if (r) {
		atomic_fetch_add(&g_fails, 1);
		return r;
	}
	if (atomic_fetch_add(&g_hits, 1) == 0 && um_verbose)
		um_log("slide share (P-PERF5 b): first hit %s, %llu KiB at pa %#llx", name, (unsigned long long)(size >> 10),
		       (unsigned long long)*pa);
	return 0;
}

/* strict variant: guests never publish pages */
static int64_t op_slide_share_commit(const uint8_t key[32], uint64_t window_pa, uint64_t size, uint64_t *pa)
{
	(void)key;
	(void)window_pa;
	(void)size;
	(void)pa;
	atomic_fetch_add(&g_commits_refused, 1);
	return -UM_DARWIN_EROFS;
}

void um_slideshare_setup(struct um_hostops *ops)
{
	ops->slide_share = NULL;
	ops->slide_share_commit = NULL;
	const char *d = getenv("XNU_UM_SLIDE_DIR");
	if (!d || !*d) {
		const char *e = getenv("XNU_UM_SLIDE_SHARE");
		if (e && !strcmp(e, "1"))
			um_log("XNU_UM_SLIDE_SHARE=1 ignored: guest commits are gone; set XNU_UM_SLIDE_DIR to an um-slidegen dir");
		return;
	}
	uint64_t a, b;
	if (!um_dax_window(&a, &b)) {
		um_log("XNU_UM_SLIDE_DIR ignored: no DAX window; slide_share stays NULL");
		return;
	}
	if (g_dirfd < 0) {
		int fd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd < 0) {
			um_log("XNU_UM_SLIDE_DIR=%s ignored: %s; slide_share stays NULL", d, strerror(errno));
			return;
		}
		g_dirfd = fd;
	}
	ops->slide_share = op_slide_share;
	ops->slide_share_commit = op_slide_share_commit;
	um_log("slide share (P-PERF5 b): on, read-only runs from %s", d);
}

void um_slideshare_log(void)
{
	uint64_t h = atomic_load(&g_hits), m = atomic_load(&g_misses), f = atomic_load(&g_fails),
	         c = atomic_load(&g_commits_refused);
	if (h || m || f || c)
		um_log("slide share (P-PERF5 b): %llu hits, %llu misses, %llu failed, %llu commits refused",
		       (unsigned long long)h, (unsigned long long)m, (unsigned long long)f, (unsigned long long)c);
}

#else
void um_slideshare_setup(struct um_hostops *ops) { (void)ops; }
void um_slideshare_log(void) {}
#endif
