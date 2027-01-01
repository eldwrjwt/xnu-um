/*
 * xnu-um: static trust cache builder from um_trust_cdhash=<40hex[,40hex...]> boot-args.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Produces an iBoot-format static trust cache segment (trust_cache_offsets_t followed by a sorted
 * TrustCacheModule1_t) for load_static_trust_cache() via /chosen/memory-map/TrustCache.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "um_private.h"
#include "um_trustcache.h"

#define UM_TC_MAX_ENTRIES      64u
#define UM_TC_HASH_SIZE        20u
#define UM_TC_HASH_TYPE_SHA256 2u

struct um_tc_offsets {
	uint32_t num_caches;
	uint32_t offset0;
} __attribute__((packed));

struct um_tc_mod1 {
	uint32_t version;
	uint8_t  uuid[16];
	uint32_t num_entries;
} __attribute__((packed));

struct um_tc_entry1 {
	uint8_t cdhash[UM_TC_HASH_SIZE];
	uint8_t hash_type;
	uint8_t flags;
} __attribute__((packed));

static int
um_tc_hex_digit(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

static bool
um_tc_parse_hash(const char *s, size_t len, uint8_t out[UM_TC_HASH_SIZE])
{
	if (len != UM_TC_HASH_SIZE * 2u) {
		return false;
	}
	for (size_t i = 0; i < UM_TC_HASH_SIZE; i++) {
		int hi = um_tc_hex_digit(s[i * 2u]);
		int lo = um_tc_hex_digit(s[i * 2u + 1u]);
		if (hi < 0 || lo < 0) {
			return false;
		}
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

uint32_t
um_trustcache_build(const char *cmdline, uint8_t *dst, uint32_t cap, uint32_t *count_out)
{
	static const char key[] = "um_trust_cdhash=";
	const size_t key_len = sizeof(key) - 1u;
	uint8_t hashes[UM_TC_MAX_ENTRIES][UM_TC_HASH_SIZE];
	uint32_t count = 0;
	const char *p = cmdline;

	if (count_out != NULL) {
		*count_out = 0;
	}
	if (cmdline == NULL || dst == NULL) {
		return 0;
	}

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok_end = p;
		while (*tok_end != '\0' && *tok_end != ' ' && *tok_end != '\t') {
			tok_end++;
		}
		if ((size_t)(tok_end - p) >= key_len && strncmp(p, key, key_len) == 0) {
			const char *q = p + key_len;
			while (q <= tok_end) {
				const char *comma = q;
				while (comma < tok_end && *comma != ',') {
					comma++;
				}
				size_t item_len = (size_t)(comma - q);
				uint8_t h[UM_TC_HASH_SIZE];
				if (item_len == 0) {
					/* skip empty segment */
				} else if (!um_tc_parse_hash(q, item_len, h)) {
					um_early_puts("xnu-um: trust cache: ignoring invalid um_trust_cdhash entry\n");
				} else {
					bool dup = false;
					for (uint32_t i = 0; i < count; i++) {
						if (memcmp(hashes[i], h, UM_TC_HASH_SIZE) == 0) {
							dup = true;
							break;
						}
					}
					if (!dup && count < UM_TC_MAX_ENTRIES) {
						memcpy(hashes[count], h, UM_TC_HASH_SIZE);
						count++;
					} else if (!dup) {
						um_early_puts("xnu-um: trust cache: entry limit reached\n");
					}
				}
				if (comma == tok_end) {
					break;
				}
				q = comma + 1;
			}
		}
		p = tok_end;
	}

	if (count == 0) {
		return 0;
	}

	/* Sort entries ascending by CDHash (libTrustCache binary-searches them). */
	for (uint32_t i = 1; i < count; i++) {
		uint8_t tmp[UM_TC_HASH_SIZE];
		memcpy(tmp, hashes[i], UM_TC_HASH_SIZE);
		uint32_t j = i;
		while (j > 0 && memcmp(hashes[j - 1], tmp, UM_TC_HASH_SIZE) > 0) {
			memcpy(hashes[j], hashes[j - 1], UM_TC_HASH_SIZE);
			j--;
		}
		memcpy(hashes[j], tmp, UM_TC_HASH_SIZE);
	}

	uint32_t total = (uint32_t)(sizeof(struct um_tc_offsets) + sizeof(struct um_tc_mod1) +
	    (size_t)count * sizeof(struct um_tc_entry1));
	if (total > cap) {
		um_early_puts("xnu-um: trust cache: buffer too small\n");
		return 0;
	}

	struct um_tc_offsets off = {
		.num_caches = 1u,
		.offset0 = (uint32_t)sizeof(struct um_tc_offsets),
	};
	struct um_tc_mod1 mod = {
		.version = 1u,
		.uuid = { 'X', 'N', 'U', 'U', 'M', 'T', 'C', '1', 0, 0, 0, 0, 0, 0, 0, 1 },
		.num_entries = count,
	};
	for (size_t i = 0; i < sizeof(mod.uuid); i++) {
		mod.uuid[i] ^= hashes[0][i];
	}

	memcpy(dst, &off, sizeof(off));
	memcpy(dst + sizeof(off), &mod, sizeof(mod));
	uint8_t *ep = dst + sizeof(off) + sizeof(mod);
	for (uint32_t i = 0; i < count; i++) {
		struct um_tc_entry1 e;
		memcpy(e.cdhash, hashes[i], UM_TC_HASH_SIZE);
		e.hash_type = UM_TC_HASH_TYPE_SHA256;
		e.flags = 0;
		memcpy(ep + (size_t)i * sizeof(e), &e, sizeof(e));
	}

	if (count_out != NULL) {
		*count_out = count;
	}
	return total;
}
