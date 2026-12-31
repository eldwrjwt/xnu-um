/*
 * xnu-um host: minimal SHA-256 (FIPS 180-4) for the slide-share tool and its host op.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SG_SHA256_H
#define UM_SG_SHA256_H
#include <stddef.h>
#include <stdint.h>

struct sg_sha256 {
	uint32_t h[8];
	uint64_t len;          /* bytes so far */
	uint8_t buf[64];
	size_t n;              /* bytes in buf */
};

void sg_sha256_init(struct sg_sha256 *c);
void sg_sha256_add(struct sg_sha256 *c, const void *p, size_t n);
void sg_sha256_done(struct sg_sha256 *c, uint8_t out[32]);
void sg_sha256(const void *p, size_t n, uint8_t out[32]);
#endif
