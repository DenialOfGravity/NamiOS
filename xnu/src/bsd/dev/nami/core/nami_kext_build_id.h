/*
 * nami_kext_build_id.h — Pure-C early-boot & host-test validator for
 * `NAMI_BUILD_ID_KIND_UUID` (kind=1) and `NAMI_BUILD_ID_KIND_ABI_HASH` (kind=2)
 * records (SYS-74).
 *
 * Self-contained FIPS 180-4 SHA-256 (zero corecrypto dependency so it runs
 * during PE_init_platform() before NamiCoreCrypto initializes) and O(K log N)
 * lookup against the kernel's embedded `__DATA_CONST,__nami_kabi` table.
 *
 * Dual-compiles in XNU (core/nami_kext.c) and standalone C11/C++20 host tests.
 */
#ifndef _NAMI_KEXT_BUILD_ID_H_
#define _NAMI_KEXT_BUILD_ID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_kext.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nami_sha256_ctx {
	uint32_t state[8];
	uint64_t bitcount;
	uint8_t  buf[64];
	size_t   buf_len;
};

static inline uint32_t
nami_sha256_rotr(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static inline void
nami_sha256_transform(uint32_t state[8], const uint8_t block[64])
{
	static const uint32_t k[64] = {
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
	uint32_t w[64];
	for (unsigned i = 0; i < 16u; i++) {
		w[i] = ((uint32_t)block[i * 4u] << 24) |
		       ((uint32_t)block[i * 4u + 1u] << 16) |
		       ((uint32_t)block[i * 4u + 2u] << 8) |
		       ((uint32_t)block[i * 4u + 3u]);
	}
	for (unsigned i = 16u; i < 64u; i++) {
		uint32_t s0 = nami_sha256_rotr(w[i - 15u], 7u) ^
		              nami_sha256_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
		uint32_t s1 = nami_sha256_rotr(w[i - 2u], 17u) ^
		              nami_sha256_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
		w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
	}
	uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
	uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
	for (unsigned i = 0; i < 64u; i++) {
		uint32_t s1 = nami_sha256_rotr(e, 6u) ^ nami_sha256_rotr(e, 11u) ^ nami_sha256_rotr(e, 25u);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t temp1 = h + s1 + ch + k[i] + w[i];
		uint32_t s0 = nami_sha256_rotr(a, 2u) ^ nami_sha256_rotr(a, 13u) ^ nami_sha256_rotr(a, 22u);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t temp2 = s0 + maj;

		h = g; g = f; f = e; e = d + temp1;
		d = c; c = b; b = a; a = temp1 + temp2;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static inline void
nami_sha256_init(struct nami_sha256_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
	ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
	ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
	ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
	ctx->bitcount = 0;
	ctx->buf_len = 0;
}

static inline void
nami_sha256_update(struct nami_sha256_ctx *ctx, const uint8_t *data, size_t len)
{
	ctx->bitcount += (uint64_t)len * 8ULL;
	size_t off = 0;
	if (ctx->buf_len > 0) {
		size_t need = 64u - ctx->buf_len;
		size_t take = len < need ? len : need;
		memcpy(ctx->buf + ctx->buf_len, data, take);
		ctx->buf_len += take;
		off += take;
		if (ctx->buf_len == 64u) {
			nami_sha256_transform(ctx->state, ctx->buf);
			ctx->buf_len = 0;
		}
	}
	while (off + 64u <= len) {
		nami_sha256_transform(ctx->state, data + off);
		off += 64u;
	}
	if (off < len) {
		ctx->buf_len = len - off;
		memcpy(ctx->buf, data + off, ctx->buf_len);
	}
}

static inline void
nami_sha256_final(struct nami_sha256_ctx *ctx, uint8_t out[32])
{
	uint64_t bits = ctx->bitcount;
	uint8_t pad = 0x80u;
	nami_sha256_update(ctx, &pad, 1u);
	static const uint8_t zeros[64] = { 0 };
	if (ctx->buf_len > 56u) {
		nami_sha256_update(ctx, zeros, 64u - ctx->buf_len);
	}
	if (ctx->buf_len < 56u) {
		nami_sha256_update(ctx, zeros, 56u - ctx->buf_len);
	}
	uint8_t len_be[8];
	for (unsigned i = 0; i < 8u; i++) {
		len_be[i] = (uint8_t)(bits >> (56u - i * 8u));
	}
	nami_sha256_update(ctx, len_be, 8u);
	for (unsigned i = 0; i < 8u; i++) {
		out[i * 4u]      = (uint8_t)(ctx->state[i] >> 24);
		out[i * 4u + 1u] = (uint8_t)(ctx->state[i] >> 16);
		out[i * 4u + 2u] = (uint8_t)(ctx->state[i] >> 8);
		out[i * 4u + 3u] = (uint8_t)(ctx->state[i]);
	}
}

static inline const struct nami_kernel_abi_entry *
nami_kernel_abi_lookup(const struct nami_kernel_abi_header *hdr,
    const struct nami_kernel_abi_entry *entries, uint64_t type_id)
{
	if (hdr == NULL || entries == NULL || hdr->count == 0u) {
		return NULL;
	}
	uint32_t lo = 0u;
	uint32_t hi = hdr->count;
	while (lo < hi) {
		uint32_t mid = lo + ((hi - lo) >> 1);
		uint64_t cur = entries[mid].type_id;
		if (cur == type_id) {
			return &entries[mid];
		}
		if (cur < type_id) {
			lo = mid + 1u;
		} else {
			hi = mid;
		}
	}
	return NULL;
}

static inline const struct nami_build_id_record *
nami_kext_find_build_id_in_ro(const uint8_t *ro_base, size_t ro_size)
{
	if (ro_base == NULL || ro_size < sizeof(struct nami_build_id_record)) {
		return NULL;
	}
	for (size_t off = 0; off + sizeof(struct nami_build_id_record) <= ro_size; off += 8u) {
		const struct nami_build_id_record *rec =
		    (const struct nami_build_id_record *)(const void *)(ro_base + off);
		if (memcmp(rec->magic, NAMI_BUILD_ID_MAGIC, 8u) != 0) {
			continue;
		}
		bool res_zero = true;
		for (size_t r = 0; r < sizeof(rec->reserved); r++) {
			if (rec->reserved[r] != 0u) {
				res_zero = false;
				break;
			}
		}
		if (!res_zero) {
			continue;
		}
		if ((rec->kind == NAMI_BUILD_ID_KIND_UUID && rec->len == 16u) ||
		    (rec->kind == NAMI_BUILD_ID_KIND_ABI_HASH && rec->len == 32u)) {
			return rec;
		}
	}
	return NULL;
}

static inline const struct nami_abi_deps_header *
nami_kext_find_abi_deps_in_ro(const uint8_t *ro_base, size_t ro_size)
{
	if (ro_base == NULL || ro_size < sizeof(struct nami_abi_deps_header)) {
		return NULL;
	}
	for (size_t off = 0; off + sizeof(struct nami_abi_deps_header) <= ro_size; off += 8u) {
		const struct nami_abi_deps_header *hdr =
		    (const struct nami_abi_deps_header *)(const void *)(ro_base + off);
		if (memcmp(hdr->magic, NAMI_ABI_DEPS_MAGIC, 8u) != 0) {
			continue;
		}
		if (hdr->version != NAMI_ABI_DEPS_VERSION || hdr->count == 0u ||
		    hdr->count > NAMI_KERNEL_ABI_MAX_ENTRIES) {
			continue;
		}
		size_t need = sizeof(struct nami_abi_deps_header) + (size_t)hdr->count * sizeof(uint64_t);
		if (off + need > ro_size) {
			continue;
		}
		return hdr;
	}
	return NULL;
}

/*
 * Validate a build-bound kext's build-ID record against the running base kernel.
 *   - kind == 1 (NAMI_BUILD_ID_KIND_UUID): 16-byte kernel LC_UUID match.
 *   - kind == 2 (NAMI_BUILD_ID_KIND_ABI_HASH): 32-byte SHA-256 type-layout hash
 *     recomputed from `deps` + the kernel's embedded `kabi_hdr`/`kabi_entries`.
 */
static inline bool
nami_kext_verify_build_id(const struct nami_build_id_record *rec,
    const uint8_t *kernel_uuid, bool has_kernel_uuid,
    const struct nami_abi_deps_header *deps,
    const struct nami_kernel_abi_header *kabi_hdr,
    const struct nami_kernel_abi_entry *kabi_entries,
    const char **reason_out)
{
	if (reason_out != NULL) {
		*reason_out = NULL;
	}
	if (rec == NULL) {
		if (reason_out != NULL) {
			*reason_out = "no-build-id";
		}
		return false;
	}
	if (memcmp(rec->magic, NAMI_BUILD_ID_MAGIC, 8u) != 0) {
		if (reason_out != NULL) {
			*reason_out = "bad-build-id";
		}
		return false;
	}
	if (rec->kind == NAMI_BUILD_ID_KIND_UUID) {
		if (rec->len != 16u) {
			if (reason_out != NULL) {
				*reason_out = "bad-build-id";
			}
			return false;
		}
		if (has_kernel_uuid && kernel_uuid != NULL &&
		    memcmp(rec->value, kernel_uuid, 16u) != 0) {
			if (reason_out != NULL) {
				*reason_out = "uuid-mismatch";
			}
			return false;
		}
		return true;
	}
	if (rec->kind == NAMI_BUILD_ID_KIND_ABI_HASH) {
		if (rec->len != 32u) {
			if (reason_out != NULL) {
				*reason_out = "bad-build-id";
			}
			return false;
		}
		if (deps == NULL || memcmp(deps->magic, NAMI_ABI_DEPS_MAGIC, 8u) != 0 ||
		    deps->version != NAMI_ABI_DEPS_VERSION || deps->count == 0u) {
			if (reason_out != NULL) {
				*reason_out = "abi-hash-no-deps";
			}
			return false;
		}
		if (kabi_hdr == NULL || kabi_entries == NULL ||
		    memcmp(kabi_hdr->magic, NAMI_KERNEL_ABI_MAGIC, 8u) != 0 ||
		    kabi_hdr->version != NAMI_KERNEL_ABI_VERSION ||
		    kabi_hdr->count == 0u || kabi_hdr->count > kabi_hdr->max_entries) {
			if (reason_out != NULL) {
				*reason_out = "abi-hash-no-table";
			}
			return false;
		}

		const uint64_t *type_ids = (const uint64_t *)(const void *)(deps + 1);
		struct nami_sha256_ctx sha;
		nami_sha256_init(&sha);
		static const uint8_t domain[17] = "nami-abi-hash-v1";
		nami_sha256_update(&sha, domain, sizeof(domain));

		uint32_t cnt = deps->count;
		uint8_t cnt_le[4] = {
			(uint8_t)(cnt & 0xffu),
			(uint8_t)((cnt >> 8) & 0xffu),
			(uint8_t)((cnt >> 16) & 0xffu),
			(uint8_t)((cnt >> 24) & 0xffu),
		};
		nami_sha256_update(&sha, cnt_le, sizeof(cnt_le));

		uint64_t prev_tid = 0;
		for (uint32_t i = 0; i < cnt; i++) {
			uint64_t tid = type_ids[i];
			if (i > 0u && tid <= prev_tid) {
				if (reason_out != NULL) {
					*reason_out = "abi-hash-bad-deps";
				}
				return false;
			}
			prev_tid = tid;
			const struct nami_kernel_abi_entry *ent =
			    nami_kernel_abi_lookup(kabi_hdr, kabi_entries, tid);
			if (ent == NULL) {
				if (reason_out != NULL) {
					*reason_out = "abi-hash-missing-type";
				}
				return false;
			}
			uint8_t tid_le[8];
			for (unsigned b = 0; b < 8u; b++) {
				tid_le[b] = (uint8_t)((tid >> (b * 8u)) & 0xffu);
			}
			nami_sha256_update(&sha, tid_le, sizeof(tid_le));
			nami_sha256_update(&sha, ent->layout_hash, sizeof(ent->layout_hash));
		}

		uint8_t digest[32];
		nami_sha256_final(&sha, digest);
		if (memcmp(digest, rec->value, 32u) != 0) {
			if (reason_out != NULL) {
				*reason_out = "abi-hash-mismatch";
			}
			return false;
		}
		return true;
	}
	if (reason_out != NULL) {
		*reason_out = "bad-build-id";
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_KEXT_BUILD_ID_H_ */
