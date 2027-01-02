/*
 * have_wp_async(): does this Linux have what write tracking needs (Linux 6.7: userfaultfd with UFFD_FEATURE_WP_ASYNC, and
 * PAGEMAP_SCAN)? Asks the kernel itself, without the engine: when Linux has it and the engine does not track, a test
 * must fail, not skip. XNU_UM_TEST_ALL=1 (set by tools/ci/unit.sh on GitHub) takes it as there, so nothing is skipped.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef WP_ASYNC_H
#define WP_ASYNC_H
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static int have_wp_async(void)
{
	const char *all = getenv("XNU_UM_TEST_ALL");
	if (all && !strcmp(all, "1"))
		return 1;
	const char *what = NULL;
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_WP_ASYNC };
	struct pm_scan_arg a = { .size = sizeof(a) };      /* an empty range: 0 from a Linux that knows the call */
	int pm = -1, e = 0, u = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	if (u < 0)
		what = "userfaultfd";
	else if (ioctl(u, UFFDIO_API, &api))
		what = "UFFD_FEATURE_WP_ASYNC";
	else if ((pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) < 0)
		what = "/proc/self/pagemap";
	else if (ioctl(pm, PAGEMAP_SCAN, &a) < 0)
		what = "PAGEMAP_SCAN";
	if (what)
		e = errno;
	if (u >= 0)
		close(u);
	if (pm >= 0)
		close(pm);
	if (what)
		printf("SKIP write tracking: this Linux does not have what it needs (Linux 6.7): %s: %s\n", what, strerror(e));
	return !what;
}
#endif
