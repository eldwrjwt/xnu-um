/*
 * xnu-um: SHA-1 (FIPS 180-4, RFC 3174) and MD5 (RFC 1321) block functions, the padding both share, and the start values
 * of SHA-384 (FIPS 180-4, 5.3.4). Written from the standards for um_hash.c; no kernel header, so that the host's unit
 * test (tests/test_hash.c) compiles the same code. Plain C: the kernel is built without SSE.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HASH_CORE_H
#define UM_HASH_CORE_H
#include <stddef.h>
#include <stdint.h>

static const uint32_t um_sha1_start[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
static const uint32_t um_md5_start[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
static const uint64_t um_sha384_start[8] = {
	0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
	0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4,
};

static inline uint32_t
um_hash_rol(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32 - n));
}

static inline void
um_sha1_blocks(uint32_t h[5], size_t n, const uint8_t *p)
{
	uint32_t w[80];

	for (; n > 0; n--, p += 64) {
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (unsigned t = 0; t < 16; t++) {
			w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 | (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
		}
		for (unsigned t = 16; t < 80; t++) {
			w[t] = um_hash_rol(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
		}
		for (unsigned t = 0; t < 80; t++) {
			uint32_t f, k;
			if (t < 20) {
				f = (b & c) | (~b & d);
				k = 0x5a827999;
			} else if (t < 40) {
				f = b ^ c ^ d;
				k = 0x6ed9eba1;
			} else if (t < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8f1bbcdc;
			} else {
				f = b ^ c ^ d;
				k = 0xca62c1d6;
			}
			const uint32_t x = um_hash_rol(a, 5) + f + e + w[t] + k;
			e = d;
			d = c;
			c = um_hash_rol(b, 30);
			b = a;
			a = x;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
	}
}

/* floor(2^32 * abs(sin(i + 1))) */
static const uint32_t um_md5_t[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const uint8_t um_md5_s[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };

static inline void
um_md5_blocks(uint32_t h[4], size_t n, const uint8_t *p)
{
	uint32_t x[16];

	for (; n > 0; n--, p += 64) {
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
		for (unsigned i = 0; i < 16; i++) {
			x[i] = p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
		}
		for (unsigned i = 0; i < 64; i++) {
			uint32_t f;
			unsigned k;
			switch (i / 16) {
			case 0:
				f = (b & c) | (~b & d);
				k = i;
				break;
			case 1:
				f = (b & d) | (c & ~d);
				k = (5 * i + 1) % 16;
				break;
			case 2:
				f = b ^ c ^ d;
				k = (3 * i + 5) % 16;
				break;
			default:
				f = c ^ (b | ~d);
				k = (7 * i) % 16;
				break;
			}
			const uint32_t r = b + um_hash_rol(a + f + x[k] + um_md5_t[i], um_md5_s[i / 16 * 4 + i % 4]);
			a = d;
			d = c;
			c = b;
			b = r;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
	}
}

/* The end of a message: one 1 bit, zeros, the length in bits (big endian: SHA-1; little endian: MD5). IN: the NUM (< 64)
 * bytes after the last full block; NBITS: of the whole message. TAIL gets one or two blocks; returns how many. */
static inline size_t
um_hash_pad(uint8_t tail[128], const uint8_t *in, size_t num, uint64_t nbits, int big)
{
	const size_t n = num < 56 ? 1 : 2, end = 64 * n;

	for (size_t i = 0; i < end; i++) {
		tail[i] = i < num ? in[i] : i == num ? 0x80 : 0;
	}
	for (unsigned i = 0; i < 8; i++) {
		tail[end - 8 + i] = (uint8_t)(nbits >> 8 * (big ? 7 - i : i));
	}
	return n;
}

static inline void
um_hash_out(uint8_t *out, const uint32_t *h, unsigned words, int big)
{
	for (unsigned i = 0; i < 4 * words; i++) {
		out[i] = (uint8_t)(h[i / 4] >> 8 * (big ? 3 - i % 4 : i % 4));
	}
}
#endif
