/*
 * test_hash: policy/um_hash_core.h against the vectors of the standards.
 *   SHA-1   FIPS 180-4 examples ("", "abc", 448 bits, a million "a") and RFC 3174 TEST4
 *   MD5     RFC 1321 A.5, all seven
 *   SHA-384 the start values, through a small SHA-512 block function of this test: "", "abc", 896 bits
 * and every length from 0 to 200 bytes written in two parts of every size, against one call (the padding's edges).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "um_hash_core.h"

static int checks, failures;

static void check(const char *name, const uint8_t *got, size_t n, const char *want)
{
	char hex[129];
	for (size_t i = 0; i < n; i++)
		snprintf(hex + 2 * i, 3, "%02x", got[i]);
	checks++;
	if (strcmp(hex, want)) {
		failures++;
		printf("FAIL %s: %s, not %s\n", name, hex, want);
	}
}

/* as ccdigest_update/final use the block functions: NUM bytes wait in BUF, NBITS counts the full blocks */
struct ctx { int big; uint32_t h[5]; uint8_t buf[64]; size_t num; uint64_t nbits; };
static void blocks(struct ctx *c, size_t n, const uint8_t *p)
{
	if (c->big)
		um_sha1_blocks(c->h, n, p);
	else
		um_md5_blocks(c->h, n, p);
}
static void init(struct ctx *c, int sha1)
{
	memset(c, 0, sizeof(*c));
	c->big = sha1;
	memcpy(c->h, sha1 ? um_sha1_start : um_md5_start, sha1 ? 20 : 16);
}
static void update(struct ctx *c, const uint8_t *p, size_t len)
{
	while (len) {
		if (!c->num && len >= 64) {
			blocks(c, len / 64, p);
			c->nbits += len / 64 * 512;
			p += len / 64 * 64;
			len %= 64;
			continue;
		}
		size_t k = 64 - c->num < len ? 64 - c->num : len;
		memcpy(c->buf + c->num, p, k);
		c->num += k; p += k; len -= k;
		if (c->num == 64) {
			blocks(c, 1, c->buf);
			c->nbits += 512;
			c->num = 0;
		}
	}
}
static void final(struct ctx *c, uint8_t *out)
{
	uint8_t tail[128];
	size_t n = um_hash_pad(tail, c->buf, c->num, c->nbits + 8 * c->num, c->big);
	blocks(c, n, tail);
	um_hash_out(out, c->h, c->big ? 5 : 4, c->big);
}
static void hash(int sha1, const char *s, const char *want)
{
	struct ctx c;
	uint8_t out[20];
	init(&c, sha1);
	update(&c, (const uint8_t *)s, strlen(s));
	final(&c, out);
	check(sha1 ? "SHA-1" : "MD5", out, sha1 ? 20 : 16, want);
}

/* SHA-512's block function with its constants computed: the first 64 bits after the point of the cube roots of the first
 * 80 primes (FIPS 180-4, 4.2.3) */
static uint64_t cbrt_frac(unsigned p)
{
	unsigned __int128 lo = 0, hi = (unsigned __int128)8 << 64;      /* x * 2^64 with x^3 <= p < 512 */
	while (hi - lo > 1) {
		unsigned __int128 m = lo + (hi - lo) / 2;
		/* m^3 <= p * 2^192, in 32-bit digits */
		uint32_t a[3] = { (uint32_t)m, (uint32_t)(m >> 32), (uint32_t)(m >> 64) }, q[6] = { 0 }, c[9] = { 0 };
		for (int i = 0; i < 3; i++) {
			uint64_t cy = 0;
			for (int j = 0; j < 3; j++) {
				cy += (uint64_t)a[i] * a[j] + q[i + j];
				q[i + j] = (uint32_t)cy;
				cy >>= 32;
			}
			q[i + 3] = (uint32_t)cy;
		}
		for (int i = 0; i < 6; i++) {
			uint64_t cy = 0;
			for (int j = 0; j < 3; j++) {
				cy += (uint64_t)q[i] * a[j] + c[i + j];
				c[i + j] = (uint32_t)cy;
				cy >>= 32;
			}
			c[i + 3] = (uint32_t)cy;
		}
		int over = c[8] || c[7] || c[6] >= p;
		if (over)
			hi = m;
		else
			lo = m;
	}
	return (uint64_t)lo;
}
#define ROR(x, n) ((x) >> (n) | (x) << (64 - (n)))
static void sha512_block(uint64_t h[8], const uint8_t *p)
{
	static uint64_t k[80];
	for (unsigned n = 0, q = 2; !k[79]; q++) {
		unsigned d = 2;
		while (d * d <= q && q % d)
			d++;
		if (d * d > q)
			k[n++] = cbrt_frac(q);
	}
	uint64_t w[80], s[8];
	for (int t = 0; t < 16; t++) {
		w[t] = 0;
		for (int i = 0; i < 8; i++)
			w[t] = w[t] << 8 | p[8 * t + i];
	}
	for (int t = 16; t < 80; t++)
		w[t] = (ROR(w[t - 2], 19) ^ ROR(w[t - 2], 61) ^ w[t - 2] >> 6) + w[t - 7] +
		       (ROR(w[t - 15], 1) ^ ROR(w[t - 15], 8) ^ w[t - 15] >> 7) + w[t - 16];
	memcpy(s, h, sizeof(s));
	for (int t = 0; t < 80; t++) {
		uint64_t x = s[7] + (ROR(s[4], 14) ^ ROR(s[4], 18) ^ ROR(s[4], 41)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[t] + w[t];
		uint64_t y = (ROR(s[0], 28) ^ ROR(s[0], 34) ^ ROR(s[0], 39)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
		memmove(s + 1, s, 7 * sizeof(*s));
		s[4] += x;
		s[0] = x + y;
	}
	for (int i = 0; i < 8; i++)
		h[i] += s[i];
}
static void sha384(const char *s, const char *want)
{
	uint8_t m[256] = { 0 }, out[48];
	uint64_t h[8];
	size_t n = strlen(s), end = n < 112 ? 128 : 256;
	memcpy(m, s, n);
	m[n] = 0x80;
	m[end - 1] = (uint8_t)(n << 3);
	m[end - 2] = (uint8_t)(n >> 5);
	memcpy(h, um_sha384_start, sizeof(h));
	for (size_t i = 0; i < end; i += 128)
		sha512_block(h, m + i);
	for (int i = 0; i < 48; i++)
		out[i] = (uint8_t)(h[i / 8] >> 8 * (7 - i % 8));
	check("SHA-384", out, 48, want);
}

int main(void)
{
	hash(1, "", "da39a3ee5e6b4b0d3255bfef95601890afd80709");
	hash(1, "abc", "a9993e364706816aba3e25717850c26c9cd0d89d");
	hash(1, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
	static char big[1000001];
	memset(big, 'a', 1000000);
	hash(1, big, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
	for (int i = 0; i < 640; i++)
		big[i] = (char)('0' + i % 8);
	big[640] = 0;
	hash(1, big, "dea356a2cddd90c7a7ecedc5ebb563934f460452");

	hash(0, "", "d41d8cd98f00b204e9800998ecf8427e");
	hash(0, "a", "0cc175b9c0f1b6a831c399e269772661");
	hash(0, "abc", "900150983cd24fb0d6963f7d28e17f72");
	hash(0, "message digest", "f96b697d7cb7938d525a2f31aaf161d0");
	hash(0, "abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b");
	hash(0, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", "d174ab98d277d9f5a5611c2c9f419d9f");
	hash(0, "12345678901234567890123456789012345678901234567890123456789012345678901234567890",
	     "57edf4a22be3c955ac49da2e2107b67a");

	sha384("", "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b");
	sha384("abc", "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
	sha384("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
	       "09330c33f71147e83d192fc782cd1b4753111b173b3b05d22fa08086e3b0f712fcc7c71a557e2db966c3e9fa91746039");

	int split = 0;
	for (int sha1 = 0; sha1 < 2; sha1++)
		for (size_t n = 0; n <= 200; n++)
			for (size_t k = 0; k <= n; k++) {
				struct ctx a, b;
				uint8_t x[20] = { 0 }, y[20] = { 0 };
				init(&a, sha1); update(&a, (const uint8_t *)big, n); final(&a, x);
				init(&b, sha1); update(&b, (const uint8_t *)big, k); update(&b, (const uint8_t *)big + k, n - k); final(&b, y);
				split += memcmp(x, y, 20) != 0;
			}
	checks++;
	if (split) {
		failures++;
		printf("FAIL %d messages in two parts differ from one call\n", split);
	}
	printf("test_hash: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
