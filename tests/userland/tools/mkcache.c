/*
 * xnu-um tests/userland: host tool that writes a small synthetic shared cache in the dyld cache
 * format subset XNU's shared-region code reads (osfmk/vm/vm_shared_region.c: the _dyld_cache_header
 * at the first mapping, its uuid and locallyBuiltCache; bsd/vm/vm_unix.c: with code-signing enforcement
 * every file-backed mapping must be covered by a registered code signature). Layout:
 *   file 0x0000-0x3fff -> 0x7FF800000000 R-X : header ("dyld_v1  x86_64"), 2 mapping_info records,
 *                                               a marker string at +0x1000
 *   file 0x4000-0x7fff -> 0x7FF800004000 RW- : u64 pattern i * 0x0101010101010101
 *   file 0x8000-       : ad-hoc code signature (SuperBlob with one SHA-256 CodeDirectory, 4 KiB pages,
 *                        codeLimit 0x8000), referenced by header codeSignatureOffset/Size; the test
 *                        registers it with fcntl(F_ADDFILESIGS_RETURN) as dyld does.
 * Usage: mkcache <out-file>.  Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- SHA-256 (FIPS 180-4) ---- */
static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
	0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
	0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
	0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_block(uint32_t h[8], const unsigned char *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, hh;
	for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
static void sha256(const unsigned char *m, size_t n, unsigned char out[32])
{
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	unsigned char t[128];
	size_t i = 0;
	for (; i + 64 <= n; i += 64) sha256_block(h, m + i);
	size_t r = n - i, tl = r < 56 ? 64 : 128;
	memset(t, 0, sizeof(t));
	memcpy(t, m + i, r);
	t[r] = 0x80;
	for (int k = 0; k < 8; k++) t[tl - 1 - k] = (unsigned char)((uint64_t)n * 8 >> (8 * k));
	sha256_block(h, t);
	if (tl == 128) sha256_block(h, t + 64);
	for (int k = 0; k < 8; k++) { out[4 * k] = h[k] >> 24; out[4 * k + 1] = h[k] >> 16; out[4 * k + 2] = h[k] >> 8; out[4 * k + 3] = h[k]; }
}

static void be32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

#define DATA 0x8000u
#define PAGES (DATA / 4096u)

int main(int argc, char **argv)
{
	static unsigned char f[DATA + 4096];
	static const unsigned char abc_sha[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
	                                           0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
	unsigned char d[32];
	if (argc != 2) { fprintf(stderr, "usage: mkcache out\n"); return 2; }
	sha256((const unsigned char *)"abc", 3, d);
	if (memcmp(d, abc_sha, 32)) { fprintf(stderr, "mkcache: SHA-256 self-test failed\n"); return 1; }

	memcpy(f, "dyld_v1  x86_64", 16);                 /* magic[16] */
	*(uint32_t *)(f + 16) = 0x200;                     /* mappingOffset */
	*(uint32_t *)(f + 20) = 2;                         /* mappingCount */
	for (int i = 0; i < 16; i++) f[88 + i] = (unsigned char)(0xa0 + i); /* uuid at 0x58 */
	struct { uint64_t address, size, fileOffset; uint32_t maxProt, initProt; } m[2] = {
		{ 0x7FF800000000ull, 0x4000, 0x0000, 5, 5 },
		{ 0x7FF800004000ull, 0x4000, 0x4000, 3, 3 },
	};
	memcpy(f + 0x200, m, sizeof(m));
	strcpy((char *)f + 0x1000, "xnu-um synthetic shared cache");
	for (unsigned i = 0; i < 0x4000 / 8; i++) ((uint64_t *)(f + 0x4000))[i] = (uint64_t)i * 0x0101010101010101ull;

	/* ad-hoc signature: SuperBlob { CodeDirectory v0x20400 } */
	static const char ident[] = "org.xnu-um.synthetic-shared-cache";
	const uint32_t cd_hdr = 88, ident_off = cd_hdr, hash_off = (uint32_t)(ident_off + sizeof(ident) + 7) & ~7u;
	const uint32_t cd_len = hash_off + PAGES * 32, sb_len = 12 + 8 + cd_len;
	unsigned char *sb = f + DATA, *cd = sb + 20;
	be32(sb, 0xfade0cc0); be32(sb + 4, sb_len); be32(sb + 8, 1);
	be32(sb + 12, 0 /* CSSLOT_CODEDIRECTORY */); be32(sb + 16, 20);
	be32(cd, 0xfade0c02); be32(cd + 4, cd_len); be32(cd + 8, 0x20400); be32(cd + 12, 0x2 /* CS_ADHOC */);
	be32(cd + 16, hash_off); be32(cd + 20, ident_off); be32(cd + 24, 0 /* nSpecialSlots */); be32(cd + 28, PAGES);
	be32(cd + 32, DATA /* codeLimit */);
	cd[36] = 32; cd[37] = 2 /* CS_HASHTYPE_SHA256 */; cd[38] = 0; cd[39] = 12 /* 4 KiB pages */;
	/* 40 spare2, 44 scatterOffset, 48 teamOffset, 52 spare3, 56 codeLimit64, 64 execSegBase/Limit/Flags: 0 */
	memcpy(cd + ident_off, ident, sizeof(ident));
	for (unsigned p = 0; p < PAGES; p++) sha256(f + 4096 * p, 4096, cd + hash_off + 32 * p);
	*(uint64_t *)(f + 0x28) = DATA;                   /* codeSignatureOffset */
	*(uint64_t *)(f + 0x30) = sb_len;                 /* codeSignatureSize */
	/* the header lives in page 0, which is hashed: hash page 0 again now that the header is final */
	sha256(f, 4096, cd + hash_off);

	FILE *o = fopen(argv[1], "wb");
	if (!o || fwrite(f, 1, DATA + sb_len, o) != DATA + sb_len || fclose(o)) { perror(argv[1]); return 1; }
	return 0;
}
