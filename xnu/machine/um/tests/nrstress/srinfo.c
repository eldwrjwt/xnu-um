/*
 * srinfo: print this process's shared cache range ("srinfo: start 0x... len 0x... slide 0x..."), so a shared-region
 * fault histogram in slid addresses can be mapped onto the cache's .map file (unslid, base 0x7FF800000000).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long size_t;
typedef long ssize_t;
ssize_t write(int, const void *, size_t);
int snprintf(char *, size_t, const char *, ...);
const void *_dyld_get_shared_cache_range(size_t *length);

int
main(void)
{
	char buf[160];
	size_t len = 0;
	unsigned long start = (unsigned long)_dyld_get_shared_cache_range(&len);
	int n = snprintf(buf, sizeof(buf), "srinfo: start %#lx len %#lx slide %#lx\n", start, len,
	    start ? start - 0x7FF800000000ul : 0);
	(void)write(1, buf, (size_t)n);
	return start ? 0 : 1;
}
