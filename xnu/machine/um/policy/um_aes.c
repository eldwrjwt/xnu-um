/*
 * xnu-um: interim AES (FIPS-197) ECB, CBC and XTS modes for the kernel crypto table (um_crypto.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Stand-in for the corecrypto kext's ccaes_{ecb,cbc}_{encrypt,decrypt} modes (libkern/crypto/
 * corecrypto_aes.c: aes_encrypt_key128 & co, used by TCP Fast Open cookies at net init, among others) and for
 * ccaes_xts_{encrypt,decrypt} (corecrypto_aesxts.c: the compressor's swap files). The functions are in um_aes_core.h.
 * Plain byte-oriented software AES: the kernel is built -msoft-float, so AES-NI (xmm) is not used.
 * NOT constant-time (S-box table lookups); acceptable for an interim provider, to be replaced by the
 * real corecrypto provider (drivers/UMCoreCrypto). Known-answer tests (FIPS-197, IEEE 1619) run at
 * registration.
 */
#include <string.h>
#include <libkern/crypto/register_crypto.h>
#include <libkern/crypto/aesxts.h>
#include <corecrypto/ccmode.h>
#include "um_aes_core.h"

__attribute__((noreturn)) void um_fatal(const char *msg);
void um_aes_install(struct crypto_functions *f);

_Static_assert(sizeof(struct um_aes_key) <= 280, "AES_CBC_CTX_MAX_SIZE (libkern/crypto/aes.h)");
_Static_assert(sizeof(struct um_xts_key) <= AES_XTS_CTX_MAX_SIZE, "libkern/crypto/aesxts.h");

/* ---- corecrypto mode objects ---- */

static int
um_ecb_init(__unused const struct ccmode_ecb *ecb, ccecb_ctx *ctx, size_t key_nbytes, const void *key)
{
	return um_aes_expand((struct um_aes_key *)(void *)ctx, key_nbytes, key);
}

static int
um_ecb_enc(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++, i += 16, o += 16) {
		um_aes_encrypt_block((const struct um_aes_key *)(const void *)ctx, i, o);
	}
	return 0;
}

static int
um_ecb_dec(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++, i += 16, o += 16) {
		um_aes_decrypt_block((const struct um_aes_key *)(const void *)ctx, i, o);
	}
	return 0;
}

static int
um_cbc_init(__unused const struct ccmode_cbc *cbc, cccbc_ctx *ctx, size_t key_len, const void *key)
{
	return um_aes_expand((struct um_aes_key *)(void *)ctx, key_len, key);
}

static int
um_cbc_enc(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	const struct um_aes_key *k = (const struct um_aes_key *)(const void *)ctx;
	uint8_t *v = (uint8_t *)(void *)iv, b[16];
	const uint8_t *i = in;
	uint8_t *o = out;

	for (size_t n = 0; n < nblocks; n++, i += 16, o += 16) {
		for (int j = 0; j < 16; j++) {
			b[j] = i[j] ^ v[j];
		}
		um_aes_encrypt_block(k, b, o);
		memcpy(v, o, 16);
	}
	return 0;
}

static int
um_cbc_dec(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	const struct um_aes_key *k = (const struct um_aes_key *)(const void *)ctx;
	uint8_t *v = (uint8_t *)(void *)iv, c[16], b[16];
	const uint8_t *i = in;
	uint8_t *o = out;

	for (size_t n = 0; n < nblocks; n++, i += 16, o += 16) {
		memcpy(c, i, 16);               /* in == out is allowed */
		um_aes_decrypt_block(k, c, b);
		for (int j = 0; j < 16; j++) {
			o[j] = b[j] ^ v[j];
		}
		memcpy(v, c, 16);
	}
	return 0;
}

static const struct ccmode_ecb um_aes_ecb_enc = {
	.size = sizeof(struct um_aes_key), .block_size = 16, .init = um_ecb_init, .ecb = um_ecb_enc,
};
static const struct ccmode_ecb um_aes_ecb_dec = {
	.size = sizeof(struct um_aes_key), .block_size = 16, .init = um_ecb_init, .ecb = um_ecb_dec,
};
static const struct ccmode_cbc um_aes_cbc_enc = {
	.size = sizeof(struct um_aes_key), .block_size = 16, .init = um_cbc_init, .cbc = um_cbc_enc,
};
static const struct ccmode_cbc um_aes_cbc_dec = {
	.size = sizeof(struct um_aes_key), .block_size = 16, .init = um_cbc_init, .cbc = um_cbc_dec,
};

static int
um_xts_init(__unused const struct ccmode_xts *xts, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key,
    const void *tweak_key)
{
	struct um_xts_key *k = (struct um_xts_key *)(void *)ctx;

	if ((key_nbytes != 16 && key_nbytes != 32) || memcmp(data_key, tweak_key, key_nbytes) == 0) {
		return -1;              /* the two keys must differ (corecrypto/ccmode_impl.h) */
	}
	return um_aes_expand(&k->data, key_nbytes, data_key) | um_aes_expand(&k->tweak, key_nbytes, tweak_key);
}

static int
um_xts_set_tweak(const ccxts_ctx *ctx, ccxts_tweak *tweak, const void *iv)
{
	um_xts_tweak((const struct um_xts_key *)(const void *)ctx, (uint8_t *)(void *)tweak, iv);
	return 0;
}

static void *
um_xts_enc(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	um_xts_blocks((const struct um_xts_key *)(const void *)ctx, (uint8_t *)(void *)tweak, nblocks, in, out, 0);
	return tweak;
}

static void *
um_xts_dec(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	um_xts_blocks((const struct um_xts_key *)(const void *)ctx, (uint8_t *)(void *)tweak, nblocks, in, out, 1);
	return tweak;
}

/* key_sched stays NULL: the kernel calls init, set_tweak and xts only */
static const struct ccmode_xts um_aes_xts_enc = {
	.size = sizeof(struct um_xts_key), .tweak_size = 16, .block_size = 16, .init = um_xts_init,
	.set_tweak = um_xts_set_tweak, .xts = um_xts_enc,
};
static const struct ccmode_xts um_aes_xts_dec = {
	.size = sizeof(struct um_xts_key), .tweak_size = 16, .block_size = 16, .init = um_xts_init,
	.set_tweak = um_xts_set_tweak, .xts = um_xts_dec,
};

/* FIPS-197 appendix C.1 (AES-128) and C.3 (AES-256) */
static void
um_aes_kat(void)
{
	static const uint8_t pt[16] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	static const uint8_t ct128[16] = {
		0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
	static const uint8_t ct256[16] = {
		0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf, 0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 };
	uint8_t key[32], buf[16];
	struct um_aes_key k;

	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)i;
	}
	(void)um_aes_expand(&k, 16, key);
	um_aes_encrypt_block(&k, pt, buf);
	if (memcmp(buf, ct128, 16) != 0) {
		um_fatal("xnu-um: AES-128 known-answer test failed (encrypt)");
	}
	um_aes_decrypt_block(&k, buf, buf);
	if (memcmp(buf, pt, 16) != 0) {
		um_fatal("xnu-um: AES-128 known-answer test failed (decrypt)");
	}
	(void)um_aes_expand(&k, 32, key);
	um_aes_encrypt_block(&k, pt, buf);
	if (memcmp(buf, ct256, 16) != 0) {
		um_fatal("xnu-um: AES-256 known-answer test failed (encrypt)");
	}
	um_aes_decrypt_block(&k, buf, buf);
	if (memcmp(buf, pt, 16) != 0) {
		um_fatal("xnu-um: AES-256 known-answer test failed (decrypt)");
	}
}

/* IEEE 1619-2007 annex B, vector 10 (AES-256, sector 0xff): its first two blocks, in place as for swap */
static void
um_xts_kat(void)
{
	static const uint8_t key1[32] = {
		0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45, 0x23, 0x53, 0x60, 0x28, 0x74, 0x71, 0x35, 0x26,
		0x62, 0x49, 0x77, 0x57, 0x24, 0x70, 0x93, 0x69, 0x99, 0x59, 0x57, 0x49, 0x66, 0x96, 0x76, 0x27 };
	static const uint8_t key2[32] = {
		0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93, 0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95,
		0x02, 0x88, 0x41, 0x97, 0x16, 0x93, 0x99, 0x37, 0x51, 0x05, 0x82, 0x09, 0x74, 0x94, 0x45, 0x92 };
	static const uint8_t ct[32] = {
		0x1c, 0x3b, 0x3a, 0x10, 0x2f, 0x77, 0x03, 0x86, 0xe4, 0x83, 0x6c, 0x99, 0xe3, 0x70, 0xcf, 0x9b,
		0xea, 0x00, 0x80, 0x3f, 0x5e, 0x48, 0x23, 0x57, 0xa4, 0xae, 0x12, 0xd4, 0x14, 0xa3, 0xe6, 0x3b };
	static const uint8_t sector[16] = { 0xff };
	static struct um_xts_key k;     /* too large for the stack */
	uint8_t buf[32], t[16];
	int bad = 0;

	(void)um_aes_expand(&k.data, 32, key1);
	(void)um_aes_expand(&k.tweak, 32, key2);
	for (int i = 0; i < 32; i++) {
		buf[i] = (uint8_t)i;
	}
	um_xts_tweak(&k, t, sector);
	um_xts_blocks(&k, t, 2, buf, buf, 0);
	if (memcmp(buf, ct, 32) != 0) {
		um_fatal("xnu-um: AES-XTS known-answer test failed (encrypt)");
	}
	um_xts_tweak(&k, t, sector);
	um_xts_blocks(&k, t, 2, buf, buf, 1);
	for (int i = 0; i < 32; i++) {
		bad |= buf[i] != i;
	}
	if (bad) {
		um_fatal("xnu-um: AES-XTS known-answer test failed (decrypt)");
	}
}

void
um_aes_install(struct crypto_functions *f)
{
	um_aes_tables();
	um_aes_kat();
	um_xts_kat();
	f->ccaes_ecb_encrypt = &um_aes_ecb_enc;
	f->ccaes_ecb_decrypt = &um_aes_ecb_dec;
	f->ccaes_cbc_encrypt = &um_aes_cbc_enc;
	f->ccaes_cbc_decrypt = &um_aes_cbc_dec;
	f->ccaes_xts_encrypt = &um_aes_xts_enc;
	f->ccaes_xts_decrypt = &um_aes_xts_dec;
}
