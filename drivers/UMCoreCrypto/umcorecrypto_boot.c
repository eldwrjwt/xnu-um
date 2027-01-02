/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMCoreCrypto: start the statically linked corecrypto provider (com.apple.kec.corecrypto equivalent; the
 * corecrypto_kext target of corecrypto-2023 @ 11fba65, built by xnu/build/corecrypto/build-corecrypto.py from a
 * local, never-redistributed source: see README.md) as the kernel would start that kext.
 *
 * corecrypto_kext_start() runs the FIPS POST (all KATs plus the module-integrity HMAC), then register_crypto_functions() (SHA-1/2, MD5, HMAC, AES
 * ECB/CBC/CTR/GCM/XTS, DES/3DES, ChaCha20-Poly1305, CTS3, RSA verify, ccrng, random_kmem_*) and
 * register_and_init_prng() (Fortuna kernel PRNG). Placement as UniXNU's source_corecrypto14_bootstrap:
 * STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST), i.e. after SYSCTL (it registers kern.prng / kern.crypto oids) and before
 * the first EARLY_BOOT consumer (vm_map_store_crypto_init, RANK_MIDDLE) and LOCKDOWN.
 *
 * Linked only when link.sh links corecrypto (UM_CORECRYPTO=1). It then drops the machine layer's interim provider
 * (machine/um/policy/um_crypto.c, um_aes.c, um_hash.c) and um_crypto_register() below takes its place in um_start's call.
 * UM-COMPONENT: osfmk
 */
#include <kern/startup.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <libkern/section_keywords.h>
#include <mach/kmod.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <string.h>
#include <libkern/crypto/register_crypto.h>
extern crypto_functions_t g_crypto_funcs;      /* libkern/crypto/register_crypto.c (crypto_internal.h) */
#include <corecrypto/cc.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>

/*
 * The "module" for the POST integrity test. In a real kext ki->address is the kext's own Mach-O header, and
 * fipspost_get_hmac() hashes its __TEXT_EXEC,__text, which holds only corecrypto code. Here the provider's code
 * is compiled into its own section, __TEXT,__cctext (build-corecrypto.py). After the link, seal-fips-hmac.py
 * writes into this blob a minimal mach_header_64 + LC_SEGMENT_64 "__TEXT" + section "__text". That section
 * describes __cctext by offset from this header, so it must lie below __cctext (the seal checks this). The
 * seal also writes the HMAC of __cctext into __TEXT,__fips_hmacs. The rest of the kernel patches its own text at
 * boot (static_if), so hashing the image's __text would not be stable.
 */
#define UMCC_MODULE_MH_SIZE (32 + 72 + 80)
/* a code-type section, so ld places it with the code sections, before __cctext (input order) */
__attribute__((section("__TEXT,__cc_mh,regular,pure_instructions"), used, aligned(16)))
const uint8_t umcorecrypto_module_mh[UMCC_MODULE_MH_SIZE] = { 0 };

#define MAX_DIGEST_SIZE_UMCC 64   /* SHA-512 */
extern kern_return_t corecrypto_kext_start(kmod_info_t *ki, void *d);

void um_crypto_register(void);

SECURITY_READ_ONLY_LATE(kern_return_t) umcorecrypto_start_status = KERN_FAILURE;

static kmod_info_t umcorecrypto_kmod_info = {
	.info_version = KMOD_INFO_VERSION,
	.name = "com.apple.kec.corecrypto",
	.version = "14.0",
};

/* replaces machine/um/um_crypto.c's interim provider; the real one is registered at EARLY_BOOT below */
void
um_crypto_register(void)
{
}

/*
 * KPI slots that xnu-12377's struct crypto_functions has and corecrypto-2023 (macOS 14) does not fill:
 * ccdigest_final_fn and the algorithm-id digest_* / hmac_* family. Nothing in XNU calls them; newer kexts may.
 * They are thin adapters over the provider's own entries (ccdigest_*_fn, cchmac_*_fn, the *_di digests), so all
 * the crypto still comes from corecrypto. Misuse panics with a name, it never reaches a NULL slot.
 */
static const struct ccdigest_info *
umcc_di(crypto_digest_alg_t alg)
{
	switch (alg) {
	case CRYPTO_DIGEST_ALG_MD5:    return g_crypto_funcs->ccmd5_di;
	case CRYPTO_DIGEST_ALG_SHA1:   return g_crypto_funcs->ccsha1_di;
	case CRYPTO_DIGEST_ALG_SHA256: return g_crypto_funcs->ccsha256_di;
	case CRYPTO_DIGEST_ALG_SHA384: return g_crypto_funcs->ccsha384_di;
	case CRYPTO_DIGEST_ALG_SHA512: return g_crypto_funcs->ccsha512_di;
	default: panic("UMCoreCrypto: unknown crypto_digest_alg_t %u", alg);
	}
}

static void
umcc_ccdigest_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, void *digest)
{
	di->final(di, ctx, digest);
}

static size_t
umcc_digest_ctx_size(crypto_digest_alg_t alg)
{
	return ccdigest_di_size(umcc_di(alg));
}

static const struct ccdigest_info *
umcc_digest_ctx(crypto_digest_alg_t alg, size_t ctx_size, const char *fn)
{
	const struct ccdigest_info *di = umcc_di(alg);
	if (ctx_size < ccdigest_di_size(di)) {
		panic("UMCoreCrypto: %s: ctx_size %zu < %zu", fn, ctx_size, (size_t)ccdigest_di_size(di));
	}
	return di;
}

static void
umcc_digest_init(crypto_digest_alg_t alg, void *ctx, size_t ctx_size)
{
	g_crypto_funcs->ccdigest_init_fn(umcc_digest_ctx(alg, ctx_size, __func__), ctx);
}

static void
umcc_digest_update(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, const void *data, size_t data_size)
{
	g_crypto_funcs->ccdigest_update_fn(umcc_digest_ctx(alg, ctx_size, __func__), ctx, data_size, data);
}

static void
umcc_digest_final(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, void *digest, size_t digest_size)
{
	const struct ccdigest_info *di = umcc_digest_ctx(alg, ctx_size, __func__);
	if (digest_size < di->output_size) {
		panic("UMCoreCrypto: digest_final: digest_size %zu < %zu", digest_size, di->output_size);
	}
	di->final(di, ctx, digest);
}

static void
umcc_digest(crypto_digest_alg_t alg, const void *data, size_t data_size, void *digest, size_t digest_size)
{
	const struct ccdigest_info *di = umcc_di(alg);
	if (digest_size < di->output_size) {
		panic("UMCoreCrypto: digest: digest_size %zu < %zu", digest_size, di->output_size);
	}
	g_crypto_funcs->ccdigest_fn(di, data_size, data, digest);
}

static size_t
umcc_hmac_ctx_size(crypto_digest_alg_t alg)
{
	return cchmac_di_size(umcc_di(alg));
}

static const struct ccdigest_info *
umcc_hmac_ctx(crypto_digest_alg_t alg, size_t ctx_size, const char *fn)
{
	const struct ccdigest_info *di = umcc_di(alg);
	if (ctx_size < cchmac_di_size(di)) {
		panic("UMCoreCrypto: %s: ctx_size %zu < %zu", fn, ctx_size, (size_t)cchmac_di_size(di));
	}
	return di;
}

static void
umcc_hmac_init(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, const void *key, size_t key_size)
{
	g_crypto_funcs->cchmac_init_fn(umcc_hmac_ctx(alg, ctx_size, __func__), ctx, key_size, key);
}

static void
umcc_hmac_update(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, const void *data, size_t data_size)
{
	g_crypto_funcs->cchmac_update_fn(umcc_hmac_ctx(alg, ctx_size, __func__), ctx, data_size, data);
}

/* tags may be truncated (tag_size <= output size), as HMAC allows */
static void
umcc_hmac_final_generate(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, void *tag, size_t tag_size)
{
	const struct ccdigest_info *di = umcc_hmac_ctx(alg, ctx_size, __func__);
	uint8_t mac[MAX_DIGEST_SIZE_UMCC];
	if (tag_size == 0 || tag_size > di->output_size || di->output_size > sizeof(mac)) {
		panic("UMCoreCrypto: hmac_final_generate: tag_size %zu (output %zu)", tag_size, di->output_size);
	}
	g_crypto_funcs->cchmac_final_fn(di, ctx, mac);
	memcpy(tag, mac, tag_size);
	cc_clear(sizeof(mac), mac);
}

static bool
umcc_hmac_final_verify(crypto_digest_alg_t alg, void *ctx, size_t ctx_size, const void *tag, size_t tag_size)
{
	const struct ccdigest_info *di = umcc_hmac_ctx(alg, ctx_size, __func__);
	uint8_t mac[MAX_DIGEST_SIZE_UMCC];
	if (tag_size == 0 || tag_size > di->output_size || di->output_size > sizeof(mac)) {
		panic("UMCoreCrypto: hmac_final_verify: tag_size %zu (output %zu)", tag_size, di->output_size);
	}
	g_crypto_funcs->cchmac_final_fn(di, ctx, mac);
	bool ok = cc_cmp_safe(tag_size, mac, tag) == 0;
	cc_clear(sizeof(mac), mac);
	return ok;
}

static void
umcc_hmac_generate(crypto_digest_alg_t alg, const void *key, size_t key_size, const void *data, size_t data_size,
    void *tag, size_t tag_size)
{
	const struct ccdigest_info *di = umcc_di(alg);
	cchmac_di_decl(di, ctx);
	umcc_hmac_init(alg, ctx, cchmac_di_size(di), key, key_size);
	umcc_hmac_update(alg, ctx, cchmac_di_size(di), data, data_size);
	umcc_hmac_final_generate(alg, ctx, cchmac_di_size(di), tag, tag_size);
	cchmac_di_clear(di, ctx);
}

static bool
umcc_hmac_verify(crypto_digest_alg_t alg, const void *key, size_t key_size, const void *data, size_t data_size,
    const void *tag, size_t tag_size)
{
	const struct ccdigest_info *di = umcc_di(alg);
	cchmac_di_decl(di, ctx);
	umcc_hmac_init(alg, ctx, cchmac_di_size(di), key, key_size);
	umcc_hmac_update(alg, ctx, cchmac_di_size(di), data, data_size);
	bool ok = umcc_hmac_final_verify(alg, ctx, cchmac_di_size(di), tag, tag_size);
	cchmac_di_clear(di, ctx);
	return ok;
}

static void
umcc_complete_kpis(crypto_functions_t f)
{
#define UMCC_FILL(slot, fn) do { if (f->slot == NULL) { f->slot = (fn); n++; } } while (0)
	int n = 0;
	UMCC_FILL(ccdigest_final_fn, umcc_ccdigest_final);
	UMCC_FILL(digest_ctx_size_fn, umcc_digest_ctx_size);
	UMCC_FILL(digest_init_fn, umcc_digest_init);
	UMCC_FILL(digest_update_fn, umcc_digest_update);
	UMCC_FILL(digest_final_fn, umcc_digest_final);
	UMCC_FILL(digest_fn, umcc_digest);
	UMCC_FILL(hmac_ctx_size_fn, umcc_hmac_ctx_size);
	UMCC_FILL(hmac_init_fn, umcc_hmac_init);
	UMCC_FILL(hmac_update_fn, umcc_hmac_update);
	UMCC_FILL(hmac_final_generate_fn, umcc_hmac_final_generate);
	UMCC_FILL(hmac_final_verify_fn, umcc_hmac_final_verify);
	UMCC_FILL(hmac_generate_fn, umcc_hmac_generate);
	UMCC_FILL(hmac_verify_fn, umcc_hmac_verify);
#undef UMCC_FILL
	/* every slot of the table is now set */
	const void * const *slot = (const void * const *)f;
	for (size_t i = 0; i < sizeof(*f) / sizeof(void *); i++) {
		if (slot[i] == NULL) {
			panic("UMCoreCrypto: crypto_functions slot %zu is NULL after registration", i);
		}
	}
	/* known-answer checks of the adapters (FIPS 180-2 "abc"; RFC 4231 test case 2), through the table */
	static const uint8_t abc_sha256[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
	static const uint8_t rfc4231_2[32] = {
		0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
		0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43 };
	uint8_t out[32];
	f->digest_fn(CRYPTO_DIGEST_ALG_SHA256, "abc", 3, out, sizeof(out));
	if (memcmp(out, abc_sha256, sizeof(out)) != 0) {
		panic("UMCoreCrypto: digest_fn SHA-256 known answer mismatch");
	}
	if (!f->hmac_verify_fn(CRYPTO_DIGEST_ALG_SHA256, "Jefe", 4, "what do ya want for nothing?", 28,
	    rfc4231_2, sizeof(rfc4231_2)) ||
	    f->hmac_verify_fn(CRYPTO_DIGEST_ALG_SHA256, "Jefe", 4, "what do ya want for nothing!", 28,
	    rfc4231_2, sizeof(rfc4231_2))) {
		panic("UMCoreCrypto: hmac_verify_fn HMAC-SHA-256 known answer mismatch");
	}
	printf("UMCoreCrypto: crypto_functions complete (%zu slots, %d filled by adapters, adapter KATs passed)\n",
	    sizeof(*f) / sizeof(void *), n);
}

static void
umcorecrypto_bootstrap(void)
{
	umcorecrypto_kmod_info.address = (vm_address_t)umcorecrypto_module_mh;
	umcorecrypto_start_status = corecrypto_kext_start(&umcorecrypto_kmod_info, NULL);
	if (umcorecrypto_start_status != KERN_SUCCESS) {
		panic("UMCoreCrypto: corecrypto_kext_start failed: %d", umcorecrypto_start_status);
	}
	if (g_crypto_funcs == NULL) {
		panic("UMCoreCrypto: corecrypto did not register its crypto_functions");
	}
	umcc_complete_kpis(g_crypto_funcs);
	printf("UMCoreCrypto: com.apple.kec.corecrypto 14.0 (corecrypto-2023 11fba65) registered (static)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, umcorecrypto_bootstrap);
