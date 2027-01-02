/*
 * xnu-um: interim kernel crypto provider (register_crypto_functions) built from XNU's in-tree corecrypto
 * subset (osfmk/corecrypto: SHA-256/SHA-512, HMAC, NIST HMAC-DRBG).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * On hardware the corecrypto kext (com.apple.kec.corecrypto, Apple binary in the kernelcache) registers
 * g_crypto_funcs before STARTUP(EARLY_BOOT) (vm_map_store_crypto_init needs random_kmem_*). xnu-um has
 * no kernelcache kexts yet, so the machine layer registers this table at entry. Covered: ccdigest_*,
 * cchmac_*, SHA-256/SHA-512 digest infos, random_* (from read_random: the early DRBG until a kernel
 * PRNG is registered), ccrng (same source), AES ECB/CBC/XTS (um_aes.c), SHA-1, SHA-384 and MD5 (um_hash.c). NULL (a caller
 * faults at the NULL slot, which names the gap): AES-CTR/GCM, DES/3DES, ChaCha, PBKDF2, RSA, the crypto_digest_* and
 * crypto_hmac_* ctx APIs.
 *
 * Kernel PRNG (register_and_init_prng, also done by the corecrypto kext on hardware): one SP 800-90A
 * HMAC_DRBG(SHA-256) per generator (= cpu), each under its own spin lock; seeded by prng_random.c with
 * the bootloader seed (DT /chosen/random-seed, RDSEED-derived) + nonce, reseeded with kprng_reseed.
 * refresh() does not pull from the entropy pool yet (planned).
 */
#include <string.h>
#include <libkern/crypto/register_crypto.h>
#include <libkern/crypto/rand.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
#include <corecrypto/cckprng.h>
#include <corecrypto/ccrng.h>
#include <kern/simple_lock.h>
#include <kern/startup.h>
#include <prng/random.h>

/* bsd/sys/random.h and um_private.h do not mix with the libkern headers */
extern void read_random(void *buffer, u_int numBytes);
__attribute__((noreturn)) void um_fatal(const char *msg);

void um_crypto_register(void);

static void
um_ccdigest(const struct ccdigest_info *di, unsigned long len, const void *data, void *digest)
{
	ccdigest_di_decl(di, ctx);
	ccdigest_init(di, ctx);
	ccdigest_update(di, ctx, len, data);
	ccdigest_final(di, ctx, digest);
	ccdigest_di_clear(di, ctx);
}

static void
um_ccdigest_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, void *digest)
{
	ccdigest_final(di, ctx, digest);
}

static void
um_ccdigest_update(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned long len, const void *data)
{
	ccdigest_update(di, ctx, len, data);
}

static void
um_cchmac_init(const struct ccdigest_info *di, cchmac_ctx_t ctx, unsigned long key_len, const void *key)
{
	cchmac_init(di, ctx, key_len, key);
}

static void
um_cchmac_update(const struct ccdigest_info *di, cchmac_ctx_t ctx, unsigned long data_len, const void *data)
{
	cchmac_update(di, ctx, data_len, data);
}

static void
um_cchmac_final(const struct ccdigest_info *di, cchmac_ctx_t ctx, unsigned char *mac)
{
	cchmac_final(di, ctx, mac);
}

static void
um_cchmac(const struct ccdigest_info *di, unsigned long key_len, const void *key,
    unsigned long data_len, const void *data, unsigned char *mac)
{
	cchmac(di, key_len, key, data_len, data, mac);
}

static void
um_random_generate(__unused crypto_random_ctx_t ctx, void *random, size_t random_size)
{
	uint8_t *p = random;

	while (random_size > 0) {
		u_int n = random_size > (1u << 20) ? (1u << 20) : (u_int)random_size;
		read_random(p, n);
		p += n;
		random_size -= n;
	}
}

static void
um_random_uniform(crypto_random_ctx_t ctx, uint64_t bound, uint64_t *random)
{
	uint64_t x, limit;

	if (bound <= 1) {
		*random = 0;
		return;
	}
	limit = UINT64_MAX - (UINT64_MAX % bound);     /* reject the biased tail */
	do {
		um_random_generate(ctx, &x, sizeof(x));
	} while (x >= limit);
	*random = x % bound;
}

static size_t
um_random_kmem_ctx_size(void)
{
	return sizeof(uint64_t);       /* the context is unused; read_random keeps its own state */
}

static void
um_random_kmem_init(crypto_random_ctx_t ctx)
{
	bzero(ctx, sizeof(uint64_t));
}

/* ccrng(): the kernel's random source (read_random -> registered kernel PRNG, early DRBG before it) */
static int
um_ccrng_generate(__unused struct ccrng_state *rng, size_t outlen, void *out)
{
	um_random_generate(NULL, out, outlen);
	return 0;
}

static struct ccrng_state um_ccrng_state = { .generate = um_ccrng_generate };

static struct ccrng_state *
um_ccrng(int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return &um_ccrng_state;
}

static struct crypto_functions um_crypto_funcs;
void um_aes_install(struct crypto_functions *f);
void um_hash_install(struct crypto_functions *f);

void
um_crypto_register(void)
{
	struct crypto_functions *f = &um_crypto_funcs;

	f->ccdigest_init_fn = ccdigest_init;
	f->ccdigest_update_fn = um_ccdigest_update;
	f->ccdigest_final_fn = um_ccdigest_final;
	f->ccdigest_fn = um_ccdigest;
	f->ccsha256_di = ccsha256_di();
	f->ccsha512_di = ccsha512_di();
	f->cchmac_init_fn = um_cchmac_init;
	f->cchmac_update_fn = um_cchmac_update;
	f->cchmac_final_fn = um_cchmac_final;
	f->cchmac_fn = um_cchmac;
	f->random_generate_fn = um_random_generate;
	f->random_uniform_fn = um_random_uniform;
	f->random_kmem_ctx_size_fn = um_random_kmem_ctx_size;
	f->random_kmem_init_fn = um_random_kmem_init;
	f->ccrng_fn = um_ccrng;
	um_aes_install(f);              /* um_aes.c: AES ECB/CBC/XTS, each with a KAT */
	um_hash_install(f);             /* um_hash.c: SHA-1, SHA-384, MD5, each with a KAT */
	if (register_crypto_functions(f) != 0) {
		um_fatal("xnu-um: crypto functions already registered");
	}
}

/* ---- kernel PRNG: HMAC_DRBG(SHA-256) per generator ---- */
#define UM_KPRNG_MAX_GENS 64
struct um_hmac_drbg {
	decl_simple_lock_data(, lock);
	uint8_t K[32], V[32];
	bool    ready;
};
static struct um_hmac_drbg um_kprng_gen[UM_KPRNG_MAX_GENS];
#if defined(__x86_64__)
extern void um_lk_mix_note(const void *l, uintptr_t pc);   /* um_intr.c: mixed interrupt-state check */
#define UM_LK_MIX(l) um_lk_mix_note((l), (uintptr_t)__builtin_return_address(0))
#else
#define UM_LK_MIX(l) ((void)(l))
#endif
static uint8_t um_kprng_seed[64];       /* init seed || nonce digest, mixed into each generator */
static struct cckprng_ctx *um_kprng_ctx_token = (struct cckprng_ctx *)&um_kprng_gen[0];

static void
um_drbg_update(struct um_hmac_drbg *d, const void *a, size_t alen, const void *b, size_t blen)
{
	const struct ccdigest_info *di = ccsha256_di();
	for (uint8_t round = 0; round < 2; round++) {
		cchmac_di_decl(di, hc);
		cchmac_init(di, hc, sizeof(d->K), d->K);
		cchmac_update(di, hc, sizeof(d->V), d->V);
		cchmac_update(di, hc, 1, &round);
		if (alen) {
			cchmac_update(di, hc, alen, a);
		}
		if (blen) {
			cchmac_update(di, hc, blen, b);
		}
		cchmac_final(di, hc, d->K);
		cchmac_di_clear(di, hc);
		cchmac(di, sizeof(d->K), d->K, sizeof(d->V), d->V, d->V);
		if (alen == 0 && blen == 0) {
			break;
		}
	}
}

static void
um_drbg_instantiate(struct um_hmac_drbg *d, unsigned idx)
{
	memset(d->K, 0x00, sizeof(d->K));
	memset(d->V, 0x01, sizeof(d->V));
	um_drbg_update(d, um_kprng_seed, sizeof(um_kprng_seed), &idx, sizeof(idx));
	d->ready = true;
}

static void
um_kprng_init_with_getentropy(__unused struct cckprng_ctx *ctx, unsigned max_ngens, size_t seed_nbytes,
    const void *seed, size_t nonce_nbytes, const void *nonce, __unused cckprng_getentropy getentropy,
    __unused void *getentropy_arg)
{
	const struct ccdigest_info *di = ccsha512_di();
	ccdigest_di_decl(di, dc);

	if (max_ngens > UM_KPRNG_MAX_GENS) {
		um_fatal("xnu-um kprng: too many generators");
	}
	ccdigest_init(di, dc);
	ccdigest_update(di, dc, seed_nbytes, seed);
	ccdigest_update(di, dc, nonce_nbytes, nonce);
	ccdigest_final(di, dc, um_kprng_seed);
	ccdigest_di_clear(di, dc);
	for (unsigned i = 0; i < UM_KPRNG_MAX_GENS; i++) {
		simple_lock_init(&um_kprng_gen[i].lock, 0);
	}
}

static void
um_kprng_init(struct cckprng_ctx *ctx, size_t seed_nbytes, const void *seed, size_t nonce_nbytes,
    const void *nonce, cckprng_getentropy getentropy, void *arg)
{
	um_kprng_init_with_getentropy(ctx, UM_KPRNG_MAX_GENS, seed_nbytes, seed, nonce_nbytes, nonce, getentropy, arg);
}

static void
um_kprng_initgen(__unused struct cckprng_ctx *ctx, unsigned gen_idx)
{
	struct um_hmac_drbg *d = &um_kprng_gen[gen_idx % UM_KPRNG_MAX_GENS];

	UM_LK_MIX(&d->lock);
	simple_lock(&d->lock, LCK_GRP_NULL);
	if (!d->ready) {
		um_drbg_instantiate(d, gen_idx);
	}
	simple_unlock(&d->lock);
}

static void
um_kprng_reseed(__unused struct cckprng_ctx *ctx, size_t nbytes, const void *seed)
{
	for (unsigned i = 0; i < UM_KPRNG_MAX_GENS; i++) {
		struct um_hmac_drbg *d = &um_kprng_gen[i];
		UM_LK_MIX(&d->lock);
		simple_lock(&d->lock, LCK_GRP_NULL);
		if (!d->ready) {
			um_drbg_instantiate(d, i);
		}
		um_drbg_update(d, seed, nbytes, NULL, 0);
		simple_unlock(&d->lock);
	}
}

static void
um_kprng_refresh(__unused struct cckprng_ctx *ctx)
{
}

static void
um_kprng_generate(__unused struct cckprng_ctx *ctx, unsigned gen_idx, size_t nbytes, void *out)
{
	const struct ccdigest_info *di = ccsha256_di();
	struct um_hmac_drbg *d = &um_kprng_gen[gen_idx % UM_KPRNG_MAX_GENS];
	uint8_t *p = out;

	UM_LK_MIX(&d->lock);
	simple_lock(&d->lock, LCK_GRP_NULL);
	if (!d->ready) {
		um_drbg_instantiate(d, gen_idx);
	}
	while (nbytes > 0) {
		size_t n = nbytes < sizeof(d->V) ? nbytes : sizeof(d->V);
		cchmac(di, sizeof(d->K), d->K, sizeof(d->V), d->V, d->V);
		memcpy(p, d->V, n);
		p += n;
		nbytes -= n;
	}
	um_drbg_update(d, NULL, 0, NULL, 0);
	simple_unlock(&d->lock);
}

static const struct cckprng_funcs um_kprng_funcs = {
	.init = um_kprng_init,
	.initgen = um_kprng_initgen,
	.reseed = um_kprng_reseed,
	.refresh = um_kprng_refresh,
	.generate = um_kprng_generate,
	.init_with_getentropy = um_kprng_init_with_getentropy,
};

/* the corecrypto kext's kprng registration point: before EARLY_BOOT users of read_random */
__startup_func
static void
um_kprng_register(void)
{
	register_and_init_prng(um_kprng_ctx_token, &um_kprng_funcs);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, um_kprng_register);
