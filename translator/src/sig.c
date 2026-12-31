/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Reads the code directories of a signature and compares them with what the kernel holds. Layout: cs_blobs.h, CS_CodeDirectory. */
#include "run.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* SHA-256 (FIPS 180-4), for the hash of a code directory. */
static uint32_t ror(uint32_t v, int n) { return v >> n | v << (32 - n); }

static void sha_block(uint32_t h[8], const unsigned char *p)
{
	static const uint32_t k[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
		0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
		0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
		0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
		0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
		0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
	uint32_t w[64], v[8];
	for (int i = 0; i < 16; i++)
		w[i] = be32(p + 4 * i);
	for (int i = 16; i < 64; i++)
		w[i] = w[i - 16] + w[i - 7] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) + (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
	memcpy(v, h, sizeof v);
	for (int i = 0; i < 64; i++) {
		uint32_t a = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
		uint32_t b = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
		memmove(v + 1, v, 7 * sizeof *v);
		v[4] += a;
		v[0] = a + b;
	}
	for (int i = 0; i < 8; i++)
		h[i] += v[i];
}

static void sha256(const unsigned char *p, size_t n, unsigned char out[32])
{
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	unsigned char b[128] = { 0 };
	size_t rest = n & 63, last = rest < 56 ? 64 : 128;
	for (size_t i = 0; i + 64 <= n; i += 64)
		sha_block(h, p + i);
	memcpy(b, p + n - rest, rest);
	b[rest] = 0x80;
	for (int i = 0; i < 8; i++)
		b[last - 1 - i] = (unsigned char)((uint64_t)n * 8 >> 8 * i);
	for (size_t i = 0; i < last; i += 64)
		sha_block(h, b + i);
	for (int i = 0; i < 32; i++)
		out[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i & 3)));
}

/* One look at the signature in the file, each code directory read once and in one piece. Every directory must have a page size
 * we know, no scatter table, and a hash for every page up to end: the kernel lets a page without a hash pass, and takes end from
 * the 32-bit code limit without counting the hashes. kernel: what the kernel holds; one directory with that hash algorithm must
 * have that hash, or the file no longer holds the signature the kernel checks pages with. NULL (test host): nothing to compare with.
 * file: the hash computed from the file, the equal one if there is one. Returns NULL or what is wrong. */
const char *sig_check(int fd, uint64_t at, uint64_t size, uint64_t end, bool *k16, const struct code_id *kernel, struct code_id *file)
{
	unsigned char b[12 + 8 * 32], sum[32];
	int found = 0;
	bool same = false;
	*k16 = true;
	if (size < 12 || pread(fd, b, 12, (off_t)at) != 12 || be32(b) != 0xfade0cc0)
		return "its signature can not be read";
	uint32_t n = be32(b + 8);
	if (n > 32 || pread(fd, b + 12, 8 * n, (off_t)at + 12) != (ssize_t)(8 * n))
		return "its signature has a bad index";
	for (uint32_t i = 0; i < n; i++) {
		uint32_t kind = be32(b + 12 + 8 * i), off = be32(b + 16 + 8 * i);
		unsigned char h[8];
		if (kind != 0 && (kind < 0x1000 || kind > 0x1005))
			continue;
		if (size < 64 || off > size - 64 || pread(fd, h, 8, (off_t)(at + off)) != 8 || be32(h) != 0xfade0c02 || be32(h + 4) < 64 ||
			be32(h + 4) > size - off)
			return "its code directory can not be read";
		uint32_t len = be32(h + 4);
		unsigned char *d = malloc(len);
		if (!d)
			quit("out of memory");
		const char *bad = NULL;
		if (pread(fd, d, len, (off_t)(at + off)) != (ssize_t)len || memcmp(d, h, 8)) {
			bad = "its code directory can not be read";
		} else {
			uint32_t version = be32(d + 8), shift = d[39];
			uint64_t slots = be32(d + 28);
			if (shift != 12 && shift != 14)
				bad = "its code directory has an unknown page size";
			else if (version >= 0x20100 && be32(d + 44))
				bad = "its code directory has a scatter table";
			else if (slots << shift < end)
				bad = "its code directory has fewer hashes than pages";
			if (shift != 14)
				*k16 = false;
			if (!bad && (d[37] == 2 || d[37] == 3)) {	/* SHA-256, whole or shortened; both give the same 20 bytes */
				sha256(d, len, sum);
				if (!same) {
					file->type = d[37];
					memcpy(file->cdhash, sum, sizeof file->cdhash);
					same = !kernel || (kernel->type == file->type && !memcmp(kernel->cdhash, file->cdhash, sizeof file->cdhash));
				}
			}
		}
		free(d);
		if (bad)
			return bad;
		found++;
	}
	if (!found)
		return "its signature has no code directory";
	return same ? NULL : !kernel ? "its code directory has no SHA-256 hash" : "the signature in the file is not the one the kernel holds";
}
