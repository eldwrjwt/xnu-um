/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Where this host keeps its snapshots of images (loader/imgcache.c). */
#define _GNU_SOURCE
#include "loader.h"
#include "os.h"
#include "runtime_int.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* XNU_UM_IMGCACHE=DIR, =0 for off; default: <d>/scratch/imgcache for the
 * nearest ancestor d of the kernel file (or of this executable) that has a scratch/ directory (/k in containers).
 * Without one, images are mapped from the files themselves. */
void um_image_cache_init(const char *kernel)
{
	const char *e = getenv("XNU_UM_IMGCACHE");
	char d[4096];
	if (e && !strcmp(e, "0"))
		return;
	if (e && *e) {
		if (um_image_set_cache_dir(e))
			um_log("XNU_UM_IMGCACHE=%s: cannot create it (%s); mapping images from their files", e, strerror(errno));
		return;
	}
	const char *from[2] = { kernel, "/proc/self/exe" };
	for (int i = 0; i < 2; i++) {
		if (!realpath(from[i], d))
			continue;
		for (char *sl = strrchr(d, '/'); sl; sl = strrchr(d, '/')) {
			*sl = 0;
			char c[4200];
			snprintf(c, sizeof(c), "%s/scratch", d);
			if (os_kind_of(c) == OS_FOLDER) {
				snprintf(c, sizeof(c), "%s/scratch/imgcache", d);
				if (!um_image_set_cache_dir(c)) {
					if (um_verbose) um_log("image snapshots in %s", c);
					return;
				}
			}
		}
	}
	if (um_verbose)
		um_log("no image snapshot cache (set XNU_UM_IMGCACHE=DIR): images are mapped from their files");
}
