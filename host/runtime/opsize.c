/*
 * xnu-um host runtime: the size of the hostops table the kernel sees (appended ops are optional on both sides).
 *
 * The host always fills its whole struct um_hostops and reports size = sizeof. An older kernel reads only the
 * prefix it knows (it requires size >= its own minimum); a newer kernel treats every slot at or past ops->size as
 * absent (um_hostop_sz). XNU_UM_HOSTOPS_SIZE=<bytes> makes this host look like an older one to test the second
 * case on a real boot: the size is cut there and every slot from it on is cleared.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime_int.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* smallest table any supported kernel accepts: everything before the first appended op (P-PERF5 b) */
#ifdef UM_HOSTOPS_SLIDE_SHARE
#define OPS_MIN_SIZE offsetof(struct um_hostops, slide_share)
#else
#define OPS_MIN_SIZE sizeof(struct um_hostops)
#endif

uint32_t um_hostops_min_size(void) { return (uint32_t)OPS_MIN_SIZE; }

int um_hostops_trim(struct um_hostops *ops, const char *want)
{
	if (!want || !*want)
		return 0;
	char *end;
	unsigned long long sz = strtoull(want, &end, 0);
	if (*end || sz < OPS_MIN_SIZE || sz > sizeof(*ops) || (sz & 7))
		return -1;
	memset((char *)ops + sz, 0, sizeof(*ops) - (size_t)sz);
	ops->size = (uint32_t)sz;
	return 1;
}

int um_hostop_present(const struct um_hostops *ops, size_t off)
{
	uint64_t v;
	if (off + sizeof(v) > ops->size || off + sizeof(v) > sizeof(*ops))
		return 0;
	memcpy(&v, (const char *)ops + off, sizeof(v));
	return v != 0;
}
