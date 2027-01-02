/*
 * xnu-um: SHA-1, SHA-384 and MD5 for the kernel crypto table (um_crypto.c), for a kernel without corecrypto.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * XNU's own sources have SHA-256 and SHA-512 only. SHA-1 makes the platform UUID (IOPlatformExpert) and checks code pages
 * of old signatures, MD5 makes TCP's first sequence numbers, SHA-384 is one of the code signing hashes. The block
 * functions are in um_hash_core.h. SHA-384 is XNU's SHA-512 with other start values and a shorter result. Each hash is
 * checked with the standard's "abc" when it is registered.
 */
#include <string.h>
#include <libkern/crypto/register_crypto.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/ccsha1.h>
#include <corecrypto/ccsha2.h>
#include "um_hash_core.h"

__attribute__((noreturn)) void um_fatal(const char *msg);
void um_hash_install(struct crypto_functions *f);

static void
um_sha1_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	um_sha1_blocks(ccdigest_u32(state), nblocks, data);
}

static void
um_md5_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	um_md5_blocks(ccdigest_u32(state), nblocks, data);
}

/* CTX stays as it is, as with XNU's own hashes */
static void
um_hash_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest, int big)
{
	_Alignas(8) uint32_t h[5];
	uint8_t tail[128];
	const size_t num = ccdigest_num(di, ctx) % 64;      /* ccdigest_nbits counts the full blocks only */

	memcpy(h, ccdigest_state_u8(di, ctx), di->state_size);
	const size_t n = um_hash_pad(tail, ccdigest_data(di, ctx), num, ccdigest_nbits(di, ctx) + 8 * num, big);
	di->compress((ccdigest_state_t)(void *)h, n, tail);
	um_hash_out(digest, h, (unsigned)(di->output_size / 4), big);
	cc_clear(sizeof(h), h);
	cc_clear(sizeof(tail), tail);
}

static void
um_sha1_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	um_hash_final(di, ctx, digest, 1);
}

static void
um_md5_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	um_hash_final(di, ctx, digest, 0);
}

static const struct ccdigest_info um_sha1_di = {
	.output_size = CCSHA1_OUTPUT_SIZE,
	.state_size = CCSHA1_STATE_SIZE,
	.block_size = CCSHA1_BLOCK_SIZE,
	.oid_size = ccoid_sha1_len,
	.oid = ccoid_sha1,
	.initial_state = um_sha1_start,
	.compress = um_sha1_compress,
	.final = um_sha1_final,
};

static const struct ccdigest_info um_md5_di = {
	.output_size = 16,
	.state_size = 16,
	.block_size = 64,
	.oid_size = 10,
	.oid = (const unsigned char *)"\x06\x08\x2a\x86\x48\x86\xf7\x0d\x02\x05",       /* 1.2.840.113549.2.5 */
	.initial_state = um_md5_start,
	.compress = um_md5_compress,
	.final = um_md5_final,
};

static struct ccdigest_info um_sha384_di;

static void
um_hash_check(const struct ccdigest_info *di, const uint8_t *want, const char *msg)
{
	uint8_t got[CCSHA384_OUTPUT_SIZE];
	ccdigest_di_decl(di, ctx);

	ccdigest_init(di, ctx);
	ccdigest_update(di, ctx, 3, "abc");
	ccdigest_final(di, ctx, got);
	ccdigest_di_clear(di, ctx);
	if (memcmp(got, want, di->output_size) != 0) {
		um_fatal(msg);
	}
}

void
um_hash_install(struct crypto_functions *f)
{
	static const uint8_t sha1_abc[] = {
		0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e, 0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d,
	};
	static const uint8_t md5_abc[] = {
		0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0, 0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72,
	};
	static const uint8_t sha384_abc[] = {
		0xcb, 0x00, 0x75, 0x3f, 0x45, 0xa3, 0x5e, 0x8b, 0xb5, 0xa0, 0x3d, 0x69, 0x9a, 0xc6, 0x50, 0x07,
		0x27, 0x2c, 0x32, 0xab, 0x0e, 0xde, 0xd1, 0x63, 0x1a, 0x8b, 0x60, 0x5a, 0x43, 0xff, 0x5b, 0xed,
		0x80, 0x86, 0x07, 0x2b, 0xa1, 0xe7, 0xcc, 0x23, 0x58, 0xba, 0xec, 0xa1, 0x34, 0xc8, 0x25, 0xa7,
	};

	um_sha384_di = *ccsha512_di();
	um_sha384_di.output_size = CCSHA384_OUTPUT_SIZE;
	um_sha384_di.oid_size = ccoid_sha384_len;
	um_sha384_di.oid = ccoid_sha384;
	um_sha384_di.initial_state = um_sha384_start;
	um_sha384_di.impl = CC_IMPL_UNKNOWN;
	um_hash_check(&um_sha1_di, sha1_abc, "xnu-um: SHA-1 gives a wrong result");
	um_hash_check(&um_md5_di, md5_abc, "xnu-um: MD5 gives a wrong result");
	um_hash_check(&um_sha384_di, sha384_abc, "xnu-um: SHA-384 gives a wrong result");
	f->ccsha1_di = &um_sha1_di;
	f->ccmd5_di = &um_md5_di;
	f->ccsha384_di = &um_sha384_di;
}
