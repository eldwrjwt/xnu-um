/*
 * xnu-um: static trust cache builder for boot-time CDHash entries.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_TRUSTCACHE_H_
#define _UM_TRUSTCACHE_H_

#include <stddef.h>
#include <stdint.h>

/* Build an iBoot static trust cache segment (trust_cache_offsets_t + TrustCacheModule1_t)
 * from all um_trust_cdhash=<40hex[,40hex...]> tokens in cmdline.
 * Returns total byte length written into dst (0 if none); sets *count_out if non-NULL. */
uint32_t um_trustcache_build(const char *cmdline, uint8_t *dst, uint32_t cap, uint32_t *count_out);

#endif /* _UM_TRUSTCACHE_H_ */
