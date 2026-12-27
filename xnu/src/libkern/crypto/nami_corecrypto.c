/*
 * nami_corecrypto.c — Drop-in NamiCoreCrypto provider for NamiOS (SYS-33).
 *
 * Registers with stock XNU via the standard Apple corecrypto kext hooks:
 *   - register_crypto_functions(&nami_crypto_funcs)  (libkern/crypto/register_crypto.c)
 *   - register_and_init_prng(&nami_prng_ctx, &nami_prng_funcs)  (osfmk/prng/prng_random.c)
 *
 * Compiles identically either in-tree (`config_nami_corecrypto`) or as a
 * standalone relocatable drop-in `NamiCoreCrypto.kext`, using only exported
 * XNU kext KPIs (`xnu/src/config/*.exports`) and zero modifications to stock
 * Apple `libkern/crypto/corecrypto_*.c` or `osfmk/prng/prng_random.c`.
 *
 * Algorithms provided (all integer-only, `-mgeneral-regs-only` safe):
 *   - AES-128/192/256 CBC/ECB via BearSSL constant-time bitslice AES
 *   - MD5 and SHA-1 via BearSSL `br_md5_round` / `br_sha1_round`
 *   - SHA-256, SHA-384, SHA-512 via portable FIPS 180-4 compression
 *   - HMAC over all five digest descriptors
 *   - `ccrng_fn` backed by `read_random()` and lock-free SplitMix64 kmem RNG
 *   - NIST SP 800-90A HMAC-SHA256 DRBG for `cckprng`
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <libkern/crypto/aes.h>
#include <libkern/crypto/md5.h>
#include <libkern/crypto/rand.h>
#include <libkern/crypto/register_crypto.h>
#include <libkern/crypto/sha1.h>
#include <libkern/crypto/sha2.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/cckprng.h>
#include <corecrypto/ccmode.h>
#include <corecrypto/ccrng.h>
#include <prng/random.h>
#include <sys/random.h>

#include "sweet_bearssl/inc/bearssl_block.h"
#include "sweet_bearssl/src/inner.h"

#ifndef MAX_CPUS
#define MAX_CPUS 64
#endif

#ifndef CCKPRNG_GENERATE_MAX_NBYTES
#define CCKPRNG_GENERATE_MAX_NBYTES 256
#endif

#define NAMI_PRNG_SEED_SIZE SHA512_DIGEST_LENGTH

static void
nami_memzero(void *buf, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)buf;
	while (len--) {
		*p++ = 0;
	}
}

static inline uint32_t
nami_load32_be(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void
nami_store32_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline void
nami_store32_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint64_t
nami_load64_be(const uint8_t *p)
{
	return ((uint64_t)nami_load32_be(p) << 32) | (uint64_t)nami_load32_be(p + 4);
}

static inline void
nami_store64_be(uint8_t *p, uint64_t v)
{
	nami_store32_be(p, (uint32_t)(v >> 32));
	nami_store32_be(p + 4, (uint32_t)v);
}

static inline void
nami_store64_le(uint8_t *p, uint64_t v)
{
	nami_store32_le(p, (uint32_t)v);
	nami_store32_le(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t
nami_rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static inline uint64_t
nami_rotr64(uint64_t x, unsigned n)
{
	return (x >> n) | (x << (64u - n));
}

/* =========================================================================
 * 1. AES-CBC (128/192/256) via BearSSL constant-time bitslice AES
 * ========================================================================= */

_Static_assert(sizeof(br_aes_ct_cbcenc_keys) <= sizeof(aes_encrypt_ctx),
    "BearSSL AES encryption context does not fit XNU aes_encrypt_ctx");
_Static_assert(sizeof(br_aes_ct_cbcdec_keys) <= sizeof(aes_decrypt_ctx),
    "BearSSL AES decryption context does not fit XNU aes_decrypt_ctx");

static int
nami_aes_encrypt_init(const struct ccmode_cbc *mode, cccbc_ctx *ctx,
    size_t key_len, const void *key)
{
	(void)mode;
	if (ctx == NULL) {
		return CCERR_PARAMETER;
	}
	nami_memzero(ctx, sizeof(br_aes_ct_cbcenc_keys));
	if (key == NULL || (key_len != 16 && key_len != 24 && key_len != 32)) {
		return CCERR_PARAMETER;
	}
	br_aes_ct_cbcenc_init((br_aes_ct_cbcenc_keys *)(void *)ctx, key, key_len);
	return CCERR_OK;
}

static int
nami_aes_decrypt_init(const struct ccmode_cbc *mode, cccbc_ctx *ctx,
    size_t key_len, const void *key)
{
	(void)mode;
	if (ctx == NULL) {
		return CCERR_PARAMETER;
	}
	nami_memzero(ctx, sizeof(br_aes_ct_cbcdec_keys));
	if (key == NULL || (key_len != 16 && key_len != 24 && key_len != 32)) {
		return CCERR_PARAMETER;
	}
	br_aes_ct_cbcdec_init((br_aes_ct_cbcdec_keys *)(void *)ctx, key, key_len);
	return CCERR_OK;
}

static int
nami_aes_check(const void *ctx, const void *iv, size_t nblocks,
    const void *in, void *out, unsigned rounds)
{
	if (ctx == NULL || iv == NULL ||
	    (rounds != 10 && rounds != 12 && rounds != 14)) {
		return CCERR_PARAMETER;
	}
	if (nblocks > SIZE_MAX / 16) {
		return CCERR_OVERFLOW;
	}
	if (nblocks != 0 && (in == NULL || out == NULL)) {
		return CCERR_PARAMETER;
	}
	return CCERR_OK;
}

static int
nami_aes_encrypt_cbc(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks,
    const void *in, void *out)
{
	const br_aes_ct_cbcenc_keys *key = (const void *)ctx;
	int error = nami_aes_check(ctx, iv, nblocks, in, out,
	    key == NULL ? 0 : key->num_rounds);
	if (error != CCERR_OK || nblocks == 0) {
		return error;
	}
	memmove(out, in, nblocks * 16);
	br_aes_ct_cbcenc_run(key, iv, out, nblocks * 16);
	return CCERR_OK;
}

static int
nami_aes_decrypt_cbc(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks,
    const void *in, void *out)
{
	const br_aes_ct_cbcdec_keys *key = (const void *)ctx;
	int error = nami_aes_check(ctx, iv, nblocks, in, out,
	    key == NULL ? 0 : key->num_rounds);
	if (error != CCERR_OK || nblocks == 0) {
		return error;
	}
	memmove(out, in, nblocks * 16);
	br_aes_ct_cbcdec_run(key, iv, out, nblocks * 16);
	return CCERR_OK;
}

static const struct ccmode_cbc nami_aes_cbc_encrypt = {
	.size = sizeof(br_aes_ct_cbcenc_keys),
	.block_size = 16,
	.init = nami_aes_encrypt_init,
	.cbc = nami_aes_encrypt_cbc,
};

static const struct ccmode_cbc nami_aes_cbc_decrypt = {
	.size = sizeof(br_aes_ct_cbcdec_keys),
	.block_size = 16,
	.init = nami_aes_decrypt_init,
	.cbc = nami_aes_decrypt_cbc,
};

/* =========================================================================
 * 2. CoreCrypto ccdigest engine + MD5 / SHA-1 / SHA-256 / SHA-384 / SHA-512
 * ========================================================================= */

static void
nami_ccdigest_init(const struct ccdigest_info *di, ccdigest_ctx_t ctx)
{
	ccdigest_nbits(di, ctx) = 0;
	ccdigest_num(di, ctx) = 0;
	memcpy(ccdigest_state(di, ctx), di->initial_state, di->state_size);
}

static void
nami_ccdigest_update(const struct ccdigest_info *di, ccdigest_ctx_t ctx,
    unsigned long len, const void *data)
{
	const uint8_t *src = (const uint8_t *)data;
	size_t block = di->block_size;
	unsigned int num = ccdigest_num(di, ctx);
	uint8_t *buf = ccdigest_data(di, ctx);

	if (len == 0) {
		return;
	}
	if (num > 0) {
		size_t need = block - num;
		if (len < need) {
			memcpy(buf + num, src, len);
			ccdigest_num(di, ctx) = num + (unsigned int)len;
			return;
		}
		memcpy(buf + num, src, need);
		di->compress(ccdigest_state(di, ctx), 1, buf);
		ccdigest_nbits(di, ctx) += (uint64_t)block * 8ULL;
		src += need;
		len -= need;
		ccdigest_num(di, ctx) = 0;
	}
	if (len >= block) {
		size_t nblocks = len / block;
		di->compress(ccdigest_state(di, ctx), nblocks, src);
		ccdigest_nbits(di, ctx) += (uint64_t)nblocks * (uint64_t)block * 8ULL;
		src += nblocks * block;
		len -= nblocks * block;
	}
	if (len > 0) {
		memcpy(buf, src, len);
		ccdigest_num(di, ctx) = (unsigned int)len;
	}
}

static void
nami_ccdigest_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, void *digest)
{
	di->final(di, ctx, (unsigned char *)digest);
}

static void
nami_ccdigest(const struct ccdigest_info *di, unsigned long len,
    const void *data, void *digest)
{
	ccdigest_ctx_decl(MAX_DIGEST_STATE_SIZE, MAX_DIGEST_BLOCK_SIZE, ctx);
	nami_ccdigest_init(di, ctx);
	nami_ccdigest_update(di, ctx, len, data);
	di->final(di, ctx, (unsigned char *)digest);
	nami_memzero(ctx, ccdigest_di_size(di));
}

/* MD5 */
static void
nami_md5_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	const unsigned char *p = (const unsigned char *)data;
	uint32_t *val = ccdigest_u32(state);
	for (size_t i = 0; i < nblocks; i++) {
		br_md5_round(p, val);
		p += 64;
	}
}

static void
nami_md5_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	unsigned int num = ccdigest_num(di, ctx);
	uint8_t *buf = ccdigest_data(di, ctx);
	uint64_t total_bits = ccdigest_nbits(di, ctx) + (uint64_t)num * 8ULL;

	buf[num++] = 0x80;
	if (num > 56) {
		memset(buf + num, 0, 64 - num);
		di->compress(ccdigest_state(di, ctx), 1, buf);
		num = 0;
	}
	memset(buf + num, 0, 56 - num);
	nami_store64_le(buf + 56, total_bits);
	di->compress(ccdigest_state(di, ctx), 1, buf);

	const uint32_t *val = ccdigest_u32(ccdigest_state(di, ctx));
	for (size_t i = 0; i < 4; i++) {
		nami_store32_le(digest + i * 4, val[i]);
	}
	memset(buf, 0, 64);
}

static const struct ccdigest_info nami_ccmd5_di = {
	.output_size = MD5_DIGEST_LENGTH,
	.state_size = 16,
	.block_size = 64,
	.oid_size = 10,
	.oid = CC_DIGEST_OID_MD5,
	.initial_state = br_md5_IV,
	.compress = nami_md5_compress,
	.final = nami_md5_final,
};

/* SHA-1 */
static void
nami_sha1_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	const unsigned char *p = (const unsigned char *)data;
	uint32_t *val = ccdigest_u32(state);
	for (size_t i = 0; i < nblocks; i++) {
		br_sha1_round(p, val);
		p += 64;
	}
}

static void
nami_final_64be(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	unsigned int num = ccdigest_num(di, ctx);
	uint8_t *buf = ccdigest_data(di, ctx);
	uint64_t total_bits = ccdigest_nbits(di, ctx) + (uint64_t)num * 8ULL;

	buf[num++] = 0x80;
	if (num > 56) {
		memset(buf + num, 0, 64 - num);
		di->compress(ccdigest_state(di, ctx), 1, buf);
		num = 0;
	}
	memset(buf + num, 0, 56 - num);
	nami_store64_be(buf + 56, total_bits);
	di->compress(ccdigest_state(di, ctx), 1, buf);

	const uint32_t *val = ccdigest_u32(ccdigest_state(di, ctx));
	size_t nwords = di->output_size / 4;
	for (size_t i = 0; i < nwords; i++) {
		nami_store32_be(digest + i * 4, val[i]);
	}
	memset(buf, 0, 64);
}

static const struct ccdigest_info nami_ccsha1_di = {
	.output_size = SHA_DIGEST_LENGTH,
	.state_size = 20,
	.block_size = 64,
	.oid_size = 7,
	.oid = CC_DIGEST_OID_SHA1,
	.initial_state = br_sha1_IV,
	.compress = nami_sha1_compress,
	.final = nami_final_64be,
};

/* SHA-256 (FIPS 180-4) */
static const uint32_t nami_sha256_iv[8] = {
	0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
	0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

static const uint32_t nami_sha256_k[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static void
nami_sha256_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t *h = ccdigest_u32(state);

	for (size_t blk = 0; blk < nblocks; blk++, p += 64) {
		uint32_t w[64];
		for (int i = 0; i < 16; i++) {
			w[i] = nami_load32_be(p + i * 4);
		}
		for (int i = 16; i < 64; i++) {
			uint32_t s0 = nami_rotr32(w[i - 15], 7) ^ nami_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = nami_rotr32(w[i - 2], 17) ^ nami_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
		uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; i++) {
			uint32_t S1 = nami_rotr32(e, 6) ^ nami_rotr32(e, 11) ^ nami_rotr32(e, 25);
			uint32_t ch = (e & f) ^ ((~e) & g);
			uint32_t t1 = hh + S1 + ch + nami_sha256_k[i] + w[i];
			uint32_t S0 = nami_rotr32(a, 2) ^ nami_rotr32(a, 13) ^ nami_rotr32(a, 22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = S0 + maj;

			hh = g; g = f; f = e; e = d + t1;
			d = c; c = b; b = a; a = t1 + t2;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
	}
}

static const struct ccdigest_info nami_ccsha256_di = {
	.output_size = CCSHA256_OUTPUT_SIZE,
	.state_size = CCSHA256_STATE_SIZE,
	.block_size = CCSHA256_BLOCK_SIZE,
	.oid_size = 11,
	.oid = CC_DIGEST_OID_SHA256,
	.initial_state = nami_sha256_iv,
	.compress = nami_sha256_compress,
	.final = nami_final_64be,
};

/* SHA-384 / SHA-512 (FIPS 180-4) */
static const uint64_t nami_sha384_iv[8] = {
	0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL,
	0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
	0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL,
	0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
};

static const uint64_t nami_sha512_iv[8] = {
	0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
	0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
	0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
	0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};

static const uint64_t nami_sha512_k[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
	0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
	0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
	0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
	0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
	0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
	0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
	0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
	0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
	0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
	0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static void
nami_sha512_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	const uint8_t *p = (const uint8_t *)data;
	uint64_t *h = ccdigest_u64(state);

	for (size_t blk = 0; blk < nblocks; blk++, p += 128) {
		uint64_t w[80];
		for (int i = 0; i < 16; i++) {
			w[i] = nami_load64_be(p + i * 8);
		}
		for (int i = 16; i < 80; i++) {
			uint64_t s0 = nami_rotr64(w[i - 15], 1) ^ nami_rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
			uint64_t s1 = nami_rotr64(w[i - 2], 19) ^ nami_rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint64_t a = h[0], b = h[1], c = h[2], d = h[3];
		uint64_t e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 80; i++) {
			uint64_t S1 = nami_rotr64(e, 14) ^ nami_rotr64(e, 18) ^ nami_rotr64(e, 41);
			uint64_t ch = (e & f) ^ ((~e) & g);
			uint64_t t1 = hh + S1 + ch + nami_sha512_k[i] + w[i];
			uint64_t S0 = nami_rotr64(a, 28) ^ nami_rotr64(a, 34) ^ nami_rotr64(a, 39);
			uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint64_t t2 = S0 + maj;

			hh = g; g = f; f = e; e = d + t1;
			d = c; c = b; b = a; a = t1 + t2;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
	}
}

static void
nami_final_128be(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	unsigned int num = ccdigest_num(di, ctx);
	uint8_t *buf = ccdigest_data(di, ctx);
	uint64_t add_bits = (uint64_t)num * 8ULL;
	uint64_t lo = ccdigest_nbits(di, ctx) + add_bits;
	uint64_t hi = (lo < add_bits) ? 1ULL : 0ULL;

	buf[num++] = 0x80;
	if (num > 112) {
		memset(buf + num, 0, 128 - num);
		di->compress(ccdigest_state(di, ctx), 1, buf);
		num = 0;
	}
	memset(buf + num, 0, 112 - num);
	nami_store64_be(buf + 112, hi);
	nami_store64_be(buf + 120, lo);
	di->compress(ccdigest_state(di, ctx), 1, buf);

	const uint64_t *val = ccdigest_u64(ccdigest_state(di, ctx));
	size_t nwords = di->output_size / 8;
	for (size_t i = 0; i < nwords; i++) {
		nami_store64_be(digest + i * 8, val[i]);
	}
	memset(buf, 0, 128);
}

static const struct ccdigest_info nami_ccsha384_di = {
	.output_size = CCSHA384_OUTPUT_SIZE,
	.state_size = CCSHA512_STATE_SIZE,
	.block_size = CCSHA512_BLOCK_SIZE,
	.oid_size = 11,
	.oid = CC_DIGEST_OID_SHA384,
	.initial_state = nami_sha384_iv,
	.compress = nami_sha512_compress,
	.final = nami_final_128be,
};

static const struct ccdigest_info nami_ccsha512_di = {
	.output_size = CCSHA512_OUTPUT_SIZE,
	.state_size = CCSHA512_STATE_SIZE,
	.block_size = CCSHA512_BLOCK_SIZE,
	.oid_size = 11,
	.oid = CC_DIGEST_OID_SHA512,
	.initial_state = nami_sha512_iv,
	.compress = nami_sha512_compress,
	.final = nami_final_128be,
};

/* =========================================================================
 * 3. CoreCrypto HMAC (over any ccdigest_info)
 * ========================================================================= */

static void
nami_cchmac_init(const struct ccdigest_info *di, cchmac_ctx_t hc,
    unsigned long key_len, const void *key)
{
	uint8_t kbuf[MAX_DIGEST_BLOCK_SIZE];
	memset(kbuf, 0, di->block_size);
	if (key_len > di->block_size) {
		nami_ccdigest(di, key_len, key, kbuf);
	} else if (key_len > 0) {
		memcpy(kbuf, key, key_len);
	}

	uint8_t ipad[MAX_DIGEST_BLOCK_SIZE];
	uint8_t opad[MAX_DIGEST_BLOCK_SIZE];
	for (size_t i = 0; i < di->block_size; i++) {
		ipad[i] = kbuf[i] ^ 0x36u;
		opad[i] = kbuf[i] ^ 0x5cu;
	}

	nami_ccdigest_init(di, cchmac_digest_ctx(di, hc));
	nami_ccdigest_update(di, cchmac_digest_ctx(di, hc), di->block_size, ipad);

	/* Precompute outer key block into cchmac_ostate(di, hc). */
	memcpy(cchmac_ostate(di, hc), di->initial_state, di->state_size);
	di->compress(cchmac_ostate(di, hc), 1, opad);

	nami_memzero(kbuf, sizeof(kbuf));
	nami_memzero(ipad, sizeof(ipad));
	nami_memzero(opad, sizeof(opad));
}

static void
nami_cchmac_update(const struct ccdigest_info *di, cchmac_ctx_t hc,
    unsigned long data_len, const void *data)
{
	nami_ccdigest_update(di, cchmac_digest_ctx(di, hc), data_len, data);
}

static void
nami_cchmac_final(const struct ccdigest_info *di, cchmac_ctx_t hc, unsigned char *mac)
{
	uint8_t inner[MAX_DIGEST_OUTPUT_SIZE];
	nami_ccdigest_final(di, cchmac_digest_ctx(di, hc), inner);

	ccdigest_ctx_decl(MAX_DIGEST_STATE_SIZE, MAX_DIGEST_BLOCK_SIZE, octx);
	ccdigest_nbits(di, octx) = (uint64_t)di->block_size * 8ULL;
	ccdigest_num(di, octx) = 0;
	memcpy(ccdigest_state(di, octx), cchmac_ostate(di, hc), di->state_size);
	nami_ccdigest_update(di, octx, di->output_size, inner);
	nami_ccdigest_final(di, octx, mac);

	nami_memzero(inner, sizeof(inner));
	nami_memzero(octx, ccdigest_di_size(di));
}

static void
nami_cchmac(const struct ccdigest_info *di, unsigned long key_len, const void *key,
    unsigned long data_len, const void *data, unsigned char *mac)
{
	cchmac_ctx_decl(MAX_DIGEST_STATE_SIZE, MAX_DIGEST_BLOCK_SIZE, hc);
	nami_cchmac_init(di, hc, key_len, key);
	nami_cchmac_update(di, hc, data_len, data);
	nami_cchmac_final(di, hc, mac);
	nami_memzero(hc, cchmac_di_size(di));
}

/* =========================================================================
 * 4. Random (ccrng_fn + lock-free SplitMix64 kmem RNG)
 * ========================================================================= */

static int
nami_ccrng_generate(struct ccrng_state *rng __unused, size_t outlen, void *out)
{
	uint8_t *p = (uint8_t *)out;
	while (outlen > 0) {
		unsigned int chunk = outlen > (size_t)UINT_MAX ? UINT_MAX : (unsigned int)outlen;
		read_random(p, chunk);
		p += chunk;
		outlen -= chunk;
	}
	return 0;
}

static struct ccrng_state nami_ccrng_state = {
	.generate = nami_ccrng_generate,
};

static struct ccrng_state *
nami_ccrng_fn(int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return &nami_ccrng_state;
}

/* SplitMix64: Sebastiano Vigna, 2015, public domain. */
struct nami_kmem_rng {
	uint64_t state;
};

static uint64_t
nami_kmem_random64(struct nami_kmem_rng *rng)
{
	uint64_t value = (rng->state += 0x9e3779b97f4a7c15ULL);
	value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
	return value ^ (value >> 31);
}

static void
nami_random_generate(crypto_random_ctx_t ctx, void *random, size_t random_size)
{
	uint8_t *out = (uint8_t *)random;
	while (random_size > 0) {
		uint64_t v = nami_kmem_random64((struct nami_kmem_rng *)ctx);
		size_t n = random_size < sizeof(v) ? random_size : sizeof(v);
		memcpy(out, &v, n);
		out += n;
		random_size -= n;
	}
}

static void
nami_random_uniform(crypto_random_ctx_t ctx, uint64_t bound, uint64_t *random)
{
	if (bound == 0) {
		*random = 0;
		return;
	}
	const uint64_t threshold = (uint64_t)(-(int64_t)bound) % bound;
	uint64_t value;
	do {
		value = nami_kmem_random64((struct nami_kmem_rng *)ctx);
	} while (value < threshold);
	*random = value % bound;
}

static size_t
nami_random_kmem_ctx_size(void)
{
	return sizeof(struct nami_kmem_rng);
}

static void
nami_random_kmem_init(crypto_random_ctx_t ctx)
{
	uint64_t seed = 0;
	read_frandom(&seed, sizeof(seed));
	((struct nami_kmem_rng *)ctx)->state = seed;
}

/* =========================================================================
 * 5. Self-contained NIST SP 800-90A HMAC-SHA256 DRBG for cckprng
 * ========================================================================= */

struct nami_hmac_drbg {
	uint8_t key[32];
	uint8_t val[32];
};

static LCK_GRP_DECLARE(nami_prng_group, "nami-prng");
static LCK_MTX_DECLARE(nami_prng_lock, &nami_prng_group);
static struct cckprng_ctx nami_prng_ctx;
static struct nami_hmac_drbg nami_drbg_state;
static cckprng_getentropy nami_prng_getentropy;
static void *nami_prng_getentropy_arg;
static unsigned nami_prng_max_ngens;
static bool nami_prng_generators[MAX_CPUS];

static void
nami_hmac_sha256_multi(const uint8_t key[32],
    const uint8_t *a, size_t alen,
    const uint8_t *b, size_t blen,
    const uint8_t *c, size_t clen,
    const uint8_t *d, size_t dlen,
    uint8_t out[32])
{
	cchmac_ctx_decl(CCSHA256_STATE_SIZE, CCSHA256_BLOCK_SIZE, hc);
	nami_cchmac_init(&nami_ccsha256_di, hc, 32, key);
	if (alen) {
		nami_cchmac_update(&nami_ccsha256_di, hc, alen, a);
	}
	if (blen) {
		nami_cchmac_update(&nami_ccsha256_di, hc, blen, b);
	}
	if (clen) {
		nami_cchmac_update(&nami_ccsha256_di, hc, clen, c);
	}
	if (dlen) {
		nami_cchmac_update(&nami_ccsha256_di, hc, dlen, d);
	}
	nami_cchmac_final(&nami_ccsha256_di, hc, out);
	nami_memzero(hc, cchmac_di_size(&nami_ccsha256_di));
}

static void
nami_drbg_update(struct nami_hmac_drbg *st,
    const uint8_t *d1, size_t l1,
    const uint8_t *d2, size_t l2,
    const uint8_t *d3, size_t l3)
{
	uint8_t sep0 = 0x00;
	uint8_t sep1 = 0x01;
	uint8_t v_sep[33];
	memcpy(v_sep, st->val, 32);
	v_sep[32] = sep0;

	nami_hmac_sha256_multi(st->key, v_sep, sizeof(v_sep), d1, l1, d2, l2, d3, l3, st->key);
	nami_cchmac(&nami_ccsha256_di, 32, st->key, 32, st->val, st->val);

	if ((l1 | l2 | l3) != 0) {
		memcpy(v_sep, st->val, 32);
		v_sep[32] = sep1;
		nami_hmac_sha256_multi(st->key, v_sep, sizeof(v_sep), d1, l1, d2, l2, d3, l3, st->key);
		nami_cchmac(&nami_ccsha256_di, 32, st->key, 32, st->val, st->val);
	}
	nami_memzero(v_sep, sizeof(v_sep));
}

static void
nami_prng_init_with_getentropy(struct cckprng_ctx *ctx __unused, unsigned max_ngens,
    size_t seed_nbytes, const void *seed, size_t nonce_nbytes, const void *nonce,
    cckprng_getentropy getentropy, void *getentropy_arg)
{
	if (max_ngens == 0 || max_ngens > MAX_CPUS) {
		panic("NAMI PRNG: invalid max_ngens=%u", max_ngens);
	}
	memset(nami_drbg_state.key, 0x00, 32);
	memset(nami_drbg_state.val, 0x01, 32);
	static const uint8_t ps[] = "namios kernel hmac-sha256 drbg";
	nami_drbg_update(&nami_drbg_state,
	    (const uint8_t *)seed, seed_nbytes,
	    (const uint8_t *)nonce, nonce_nbytes,
	    ps, sizeof(ps) - 1);
	nami_prng_getentropy = getentropy;
	nami_prng_getentropy_arg = getentropy_arg;
	nami_prng_max_ngens = max_ngens;
}

static void
nami_prng_init(struct cckprng_ctx *ctx, size_t seed_nbytes, const void *seed,
    size_t nonce_nbytes, const void *nonce, cckprng_getentropy getentropy,
    void *getentropy_arg)
{
	nami_prng_init_with_getentropy(ctx, MAX_CPUS, seed_nbytes, seed,
	    nonce_nbytes, nonce, getentropy, getentropy_arg);
}

static void
nami_prng_initgen(struct cckprng_ctx *ctx __unused, unsigned gen_idx)
{
	lck_mtx_lock(&nami_prng_lock);
	if (gen_idx >= nami_prng_max_ngens || nami_prng_generators[gen_idx]) {
		lck_mtx_unlock(&nami_prng_lock);
		panic("NAMI PRNG: invalid initgen(%u)", gen_idx);
	}
	nami_prng_generators[gen_idx] = true;
	lck_mtx_unlock(&nami_prng_lock);
}

static void
nami_prng_reseed(struct cckprng_ctx *ctx __unused, size_t nbytes, const void *seed)
{
	lck_mtx_lock(&nami_prng_lock);
	nami_drbg_update(&nami_drbg_state, (const uint8_t *)seed, nbytes, NULL, 0, NULL, 0);
	lck_mtx_unlock(&nami_prng_lock);
}

static void
nami_prng_refresh(struct cckprng_ctx *ctx __unused)
{
	if (!lck_mtx_try_lock(&nami_prng_lock)) {
		return;
	}
	uint8_t entropy[CCKPRNG_ENTROPY_SIZE];
	size_t nbytes = sizeof(entropy);
	int32_t nsamples = nami_prng_getentropy(&nbytes, entropy, nami_prng_getentropy_arg);
	if (nsamples < 0) {
		lck_mtx_unlock(&nami_prng_lock);
		panic("NAMI PRNG: entropy health test failed (%d)", nsamples);
	}
	if (nsamples >= 256 && nbytes >= NAMI_PRNG_SEED_SIZE && nbytes <= sizeof(entropy)) {
		nami_drbg_update(&nami_drbg_state, entropy, nbytes, NULL, 0, NULL, 0);
	}
	nami_memzero(entropy, sizeof(entropy));
	lck_mtx_unlock(&nami_prng_lock);
}

static void
nami_prng_generate(struct cckprng_ctx *ctx __unused, unsigned gen_idx,
    size_t nbytes, void *out)
{
	if (nbytes > CCKPRNG_GENERATE_MAX_NBYTES) {
		panic("NAMI PRNG: oversized generate (%zu)", nbytes);
	}
	lck_mtx_lock(&nami_prng_lock);
	if (gen_idx >= nami_prng_max_ngens || !nami_prng_generators[gen_idx]) {
		lck_mtx_unlock(&nami_prng_lock);
		panic("NAMI PRNG: uninitialized generator %u", gen_idx);
	}
	uint8_t *dst = (uint8_t *)out;
	size_t rem = nbytes;
	while (rem > 0) {
		nami_cchmac(&nami_ccsha256_di, 32, nami_drbg_state.key,
		    32, nami_drbg_state.val, nami_drbg_state.val);
		size_t take = rem < 32 ? rem : 32;
		memcpy(dst, nami_drbg_state.val, take);
		dst += take;
		rem -= take;
	}
	nami_drbg_update(&nami_drbg_state, NULL, 0, NULL, 0, NULL, 0);
	lck_mtx_unlock(&nami_prng_lock);
}

/* =========================================================================
 * 6. Crypto table registration + boot Known-Answer Self-Test (KAT)
 * ========================================================================= */

static struct crypto_functions nami_crypto_funcs = {
	.ccdigest_init_fn = nami_ccdigest_init,
	.ccdigest_update_fn = nami_ccdigest_update,
	.ccdigest_final_fn = nami_ccdigest_final,
	.ccdigest_fn = nami_ccdigest,
	.ccmd5_di = &nami_ccmd5_di,
	.ccsha1_di = &nami_ccsha1_di,
	.ccsha256_di = &nami_ccsha256_di,
	.ccsha384_di = &nami_ccsha384_di,
	.ccsha512_di = &nami_ccsha512_di,
	.cchmac_init_fn = nami_cchmac_init,
	.cchmac_update_fn = nami_cchmac_update,
	.cchmac_final_fn = nami_cchmac_final,
	.cchmac_fn = nami_cchmac,
	.ccaes_cbc_encrypt = &nami_aes_cbc_encrypt,
	.ccaes_cbc_decrypt = &nami_aes_cbc_decrypt,
	.ccrng_fn = nami_ccrng_fn,
	.random_generate_fn = nami_random_generate,
	.random_uniform_fn = nami_random_uniform,
	.random_kmem_ctx_size_fn = nami_random_kmem_ctx_size,
	.random_kmem_init_fn = nami_random_kmem_init,
};

static void
nami_corecrypto_selftest(void)
{
	static const uint8_t msg[3] = { 'a', 'b', 'c' };

	/* MD5("abc") */
	static const uint8_t want_md5[16] = {
		0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0,
		0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72,
	};
	MD5_CTX md5;
	uint8_t out_md5[16];
	MD5Init(&md5);
	MD5Update(&md5, msg, 1);
	MD5Update(&md5, msg + 1, 2);
	MD5Final(out_md5, &md5);
	if (memcmp(out_md5, want_md5, sizeof(want_md5)) != 0) {
		panic("NAMI CRYPTO: MD5 selftest failed");
	}

	/* SHA-1("abc") */
	static const uint8_t want_sha1[20] = {
		0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
		0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d,
	};
	SHA1_CTX sha1;
	uint8_t out_sha1[20];
	SHA1Init(&sha1);
	SHA1Update(&sha1, msg, 1);
	SHA1Update(&sha1, msg + 1, 2);
	SHA1Final(out_sha1, &sha1);
	if (memcmp(out_sha1, want_sha1, sizeof(want_sha1)) != 0) {
		panic("NAMI CRYPTO: SHA-1 selftest failed");
	}

	/* SHA-256("abc") */
	static const uint8_t want_sha256[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
		0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
		0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
	};
	SHA256_CTX sha256;
	uint8_t out_sha256[32];
	SHA256_Init(&sha256);
	SHA256_Update(&sha256, msg, sizeof(msg));
	SHA256_Final(out_sha256, &sha256);
	if (memcmp(out_sha256, want_sha256, sizeof(want_sha256)) != 0) {
		panic("NAMI CRYPTO: SHA-256 selftest failed");
	}

	/* SHA-384("abc") */
	static const uint8_t want_sha384[48] = {
		0xcb, 0x00, 0x75, 0x3f, 0x45, 0xa3, 0x5e, 0x8b,
		0xb5, 0xa0, 0x3d, 0x69, 0x9a, 0xc6, 0x50, 0x07,
		0x27, 0x2c, 0x32, 0xab, 0x0e, 0xde, 0xd1, 0x63,
		0x1a, 0x8b, 0x60, 0x5a, 0x43, 0xff, 0x5b, 0xed,
		0x80, 0x86, 0x07, 0x2b, 0xa1, 0xe7, 0xcc, 0x23,
		0x58, 0xba, 0xec, 0xa1, 0x34, 0xc8, 0x25, 0xa7,
	};
	SHA384_CTX sha384;
	uint8_t out_sha384[48];
	SHA384_Init(&sha384);
	SHA384_Update(&sha384, msg, sizeof(msg));
	SHA384_Final(out_sha384, &sha384);
	if (memcmp(out_sha384, want_sha384, sizeof(want_sha384)) != 0) {
		panic("NAMI CRYPTO: SHA-384 selftest failed");
	}

	/* SHA-512("abc") */
	static const uint8_t want_sha512[64] = {
		0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba,
		0xcc, 0x41, 0x73, 0x49, 0xae, 0x20, 0x41, 0x31,
		0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2,
		0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a,
		0x21, 0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1, 0xa8,
		0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
		0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e,
		0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f,
	};
	SHA512_CTX sha512;
	uint8_t out_sha512[64];
	SHA512_Init(&sha512);
	SHA512_Update(&sha512, msg, sizeof(msg));
	SHA512_Final(out_sha512, &sha512);
	if (memcmp(out_sha512, want_sha512, sizeof(want_sha512)) != 0) {
		panic("NAMI CRYPTO: SHA-512 selftest failed");
	}

	/* AES-128-CBC (NIST SP 800-38A F.2.1 block 1) */
	static const uint8_t aes_key[16] = {
		0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
		0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
	};
	static const uint8_t aes_iv[16] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	};
	static const uint8_t aes_pt[16] = {
		0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
		0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
	};
	static const uint8_t aes_ct[16] = {
		0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46,
		0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
	};
	aes_encrypt_ctx ectx[1];
	aes_decrypt_ctx dctx[1];
	uint8_t blk[16];
	if (aes_encrypt_key128(aes_key, ectx) != 0 ||
	    aes_encrypt_cbc(aes_pt, aes_iv, 1, blk, ectx) != 0 ||
	    memcmp(blk, aes_ct, 16) != 0) {
		panic("NAMI CRYPTO: AES-128-CBC encrypt selftest failed");
	}
	if (aes_decrypt_key128(aes_key, dctx) != 0 ||
	    aes_decrypt_cbc(aes_ct, aes_iv, 1, blk, dctx) != 0 ||
	    memcmp(blk, aes_pt, 16) != 0) {
		panic("NAMI CRYPTO: AES-128-CBC decrypt selftest failed");
	}

	/* cckprng + random_buf (through g_crypto_funcs->ccrng_fn) + kmem RNG */
	uint8_t rnd[16] = { 0 };
	if (random_buf(rnd, sizeof(rnd)) != 0) {
		panic("NAMI CRYPTO: random_buf selftest failed");
	}
	uint8_t nonzero = 0;
	for (size_t i = 0; i < sizeof(rnd); i++) {
		nonzero |= rnd[i];
	}
	if (nonzero == 0) {
		panic("NAMI CRYPTO: cc_rand_generate produced all zeros");
	}
	struct nami_kmem_rng krng;
	if (nami_random_kmem_ctx_size() != sizeof(krng)) {
		panic("NAMI CRYPTO: unexpected kmem rng ctx size");
	}
	nami_random_kmem_init(&krng);
	uint64_t uval = 999;
	nami_random_uniform(&krng, 100, &uval);
	if (uval >= 100) {
		panic("NAMI CRYPTO: nami_random_uniform out of range");
	}
}

__startup_func
static void
nami_corecrypto_register_funcs(void)
{
	if (register_crypto_functions(&nami_crypto_funcs) != 0) {
		panic("NAMI CRYPTO: register_crypto_functions failed");
	}
}
/*
 * Register g_crypto_funcs before PE_init_iokit() (IOPlatformExpertDevice::
 * generatePlatformUUID() calls SHA1Init() right after STARTUP_SUB_SYSCTL).
 */
STARTUP(SYSCTL, STARTUP_RANK_FIRST, nami_corecrypto_register_funcs);

__startup_func
void
nami_corecrypto_startup(void)
{
	/*
	 * early_random() has populated kprngseed/entropyseed in kernel_bootstrap_thread()
	 * after STARTUP_SUB_SYSCTL, and g_crypto_funcs is already registered so
	 * register_and_init_prng() -> entropy_init() -> SHA512_Init() succeeds.
	 */
	const struct cckprng_funcs prng_funcs = {
		.init = nami_prng_init,
		.initgen = nami_prng_initgen,
		.reseed = nami_prng_reseed,
		.refresh = nami_prng_refresh,
		.generate = nami_prng_generate,
		.init_with_getentropy = nami_prng_init_with_getentropy,
	};
	register_and_init_prng(&nami_prng_ctx, &prng_funcs);

	nami_corecrypto_selftest();
	printf("NAMI CRYPTO: registered (MD5/SHA1/SHA256/SHA384/SHA512/AES-CBC/HMAC-DRBG, selftest OK)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, nami_corecrypto_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */
