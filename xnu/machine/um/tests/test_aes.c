/*
 * test_aes: policy/um_aes_core.h against the vectors of the standards, and XTS as XNU's swap uses it.
 *   block   FIPS-197 C.1, C.2, C.3 (128, 192, 256 bits), both ways
 *   XTS     IEEE 1619-2007 annex B, vectors 1, 2, 3 (AES-128) and 10 (AES-256, 512 bytes), both ways, in two buffers and
 *           in place, in one call and block by block
 *   swap    one key schedule for all pages, a sector number per page, 64 KiB in place (vm_swap_encrypt/_decrypt)
 * Prints the speed of both ways; not judged.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "um_aes_core.h"

static int checks, failures;
static void check(const char *name, int ok)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL %s\n", name);
	}
}
static size_t hex(uint8_t *out, const char *s)
{
	size_t n = strlen(s) / 2;
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		sscanf(s + 2 * i, "%2x", &v);
		out[i] = (uint8_t)v;
	}
	return n;
}
static void block(const char *name, size_t key_len, const char *want)
{
	uint8_t key[32], pt[16], ct[16], b[16];
	struct um_aes_key k;
	for (int i = 0; i < 32; i++)
		key[i] = (uint8_t)i;
	hex(pt, "00112233445566778899aabbccddeeff");
	hex(ct, want);
	um_aes_expand(&k, key_len, key);
	um_aes_encrypt_block(&k, pt, b);
	check(name, !memcmp(b, ct, 16));
	um_aes_decrypt_block(&k, b, b);
	check(name, !memcmp(b, pt, 16));
}
/* PT NULL: 00 01 .. ff 00 .. */
static void xts(const char *name, const char *k1, const char *k2, const char *sector, const char *pt, const char *ct)
{
	uint8_t key[32], s[16] = { 0 }, t[16], p[512], c[512], b[512];
	struct um_xts_key k;
	size_t n = hex(c, ct), kl = hex(key, k1);
	um_aes_expand(&k.data, kl, key);
	hex(key, k2);
	um_aes_expand(&k.tweak, kl, key);
	hex(s, sector);
	for (size_t i = 0; i < n; i++)
		p[i] = (uint8_t)i;
	if (pt)
		hex(p, pt);
	for (int dec = 0; dec < 2; dec++) {
		const uint8_t *in = dec ? c : p, *want = dec ? p : c;
		memset(b, 0, n);
		um_xts_tweak(&k, t, s);
		um_xts_blocks(&k, t, n / 16, in, b, dec);
		check(name, !memcmp(b, want, n));
		memcpy(b, in, n);
		um_xts_tweak(&k, t, s);
		um_xts_blocks(&k, t, n / 16, b, b, dec);
		check(name, !memcmp(b, want, n));
		memcpy(b, in, n);
		um_xts_tweak(&k, t, s);
		for (size_t i = 0; i < n; i += 16)
			um_xts_blocks(&k, t, 1, b + i, b + i, dec);
		check(name, !memcmp(b, want, n));
	}
}
static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

#define SEG 65536
int main(void)
{
	um_aes_tables();
	block("AES-128", 16, "69c4e0d86a7b0430d8cdb78070b4c55a");
	block("AES-192", 24, "dda97ca4864cdfe06eaf70a0ec0d7191");
	block("AES-256", 32, "8ea2b7ca516745bfeafc49904b496089");
#define R32(x) x x x x x x x x x x x x x x x x
	xts("XTS vector 1", R32("00"), R32("00"), "00", R32("0000"),
	    "917cf69ebd68b2ec9b9fe9a3eadda692cd43d2f59598ed858c02c2652fbf922e");
	xts("XTS vector 2", R32("11"), R32("22"), "3333333333", R32("4444"),
	    "c454185e6a16936e39334038acef838bfb186fff7480adc4289382ecd6d394f0");
	xts("XTS vector 3", "fffefdfcfbfaf9f8f7f6f5f4f3f2f1f0", R32("22"), "3333333333", R32("4444"),
	    "af85336b597afc1a900b2eb21ec949d292df4c047e0b21532186a5971a227a89");
	xts("XTS vector 10", "2718281828459045235360287471352662497757247093699959574966967627",
	    "3141592653589793238462643383279502884197169399375105820974944592", "ff", NULL,
		"1c3b3a102f770386e4836c99e370cf9bea00803f5e482357a4ae12d414a3e63b5d31e276f8fe4a8d66b317f9ac683f44"
		"680a86ac35adfc3345befecb4bb188fd5776926c49a3095eb108fd1098baec70aaa66999a72a82f27d848b21d4a741b0"
		"c5cd4d5fff9dac89aeba122961d03a757123e9870f8acf1000020887891429ca2a3e7a7d7df7b10355165c8b9a6d0a7d"
		"e8b062c4500dc4cd120c0f7418dae3d0b5781c34803fa75421c790dfe1de1834f280d7667b327f6c8cd7557e12ac3a0f"
		"93ec05c52e0493ef31a12d3d9260f79a289d6a379bc70c50841473d1a8cc81ec583e9645e07b8d9670655ba5bbcfecc6"
		"dc3966380ad8fecb17b6ba02469a020a84e18e8f84252070c13e9f1f289be54fbc481457778f616015e1327a02b140f1"
		"505eb309326d68378f8374595c849d84f4c333ec4423885143cb47bd71c5edae9be69a2ffeceb1bec9de244fbe15992b"
		"11b77c040f12bd8f6a975a44a0f90c29a9abc3d4d893927284c58754cce294529f8614dcd2aba991925fedc4ae74ffac"
		"6e333b93eb4aff0479da9a410e4450e0dd7ae4c6e2910900575da401fc07059f645e8b7e9bfdef33943054ff84011493"
		"c27b3429eaedb4ed5376441a77ed43851ad77f16f541dfd269d50d6a5f14fb0aab1cbb4c1550be97f7ab4066193c4caa"
		"773dad38014bd2092fa755c824bb5e54c4f36ffda9fcea70b9c6e693e148c151");

	static uint8_t ref[4][SEG], page[4][SEG];
	struct um_xts_key k;
	uint8_t key[64], t[16];
	for (int i = 0; i < 64; i++)
		key[i] = (uint8_t)(i * 7 + 1);
	um_aes_expand(&k.data, 32, key);
	um_aes_expand(&k.tweak, 32, key + 32);
	for (int p = 0; p < 4; p++)
		for (int i = 0; i < SEG; i++)
			page[p][i] = ref[p][i] = (uint8_t)(i * 31 + (i >> 8));       /* the same in all pages */
	double t0 = now();
	for (int p = 0; p < 4; p++) {
		uint64_t sector[2] = { 0xffffff8012340000ull + 64 * (uint64_t)p, 0 };
		um_xts_tweak(&k, t, (const uint8_t *)sector);
		um_xts_blocks(&k, t, SEG / 16, page[p], page[p], 0);
	}
	double t1 = now();
	int same = 0, back = 0;
	for (int p = 0; p < 4; p++) {
		same += !memcmp(page[p], ref[p], SEG);
		for (int q = 0; q < p; q++)
			for (int i = 0; i < SEG; i += 16)
				same += !memcmp(page[p] + i, page[q] + i, 16);
	}
	check("swap: pages with the same content differ", !same);
	double t2 = now();
	for (int p = 3; p >= 0; p--) {
		uint64_t sector[2] = { 0xffffff8012340000ull + 64 * (uint64_t)p, 0 };
		um_xts_tweak(&k, t, (const uint8_t *)sector);
		um_xts_blocks(&k, t, SEG / 16, page[p], page[p], 1);
		back += !memcmp(page[p], ref[p], SEG);
	}
	double t3 = now();
	check("swap: read back in another order", back == 4);
	printf("XTS with 256-bit keys: %.0f MB/s to swap, %.0f MB/s back\n", 4 * SEG / (t1 - t0) / 1e6, 4 * SEG / (t3 - t2) / 1e6);
	printf("test_aes: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
