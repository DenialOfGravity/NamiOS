/*
 * nami_dt_raw.h — Freestanding, zero-allocation, alignment-safe read-only
 * binary primitives for Linux FDT (v16/v17, big-endian) and Apple Device Tree
 * (ADT, little-endian) parsing (SYS-76).
 *
 * Shared by:
 *   - shim/fdt.c and shim/adt.c (define NAMI_DT_RAW_VOLATILE before including
 *     so all loads use volatile accesses safe under MMU-off Device-nGnRnE and
 *     -mstrict-align; zero static data / pointer tables -> 0 R_AARCH64_ABS64)
 *   - xnu/src/bsd/dev/nami/core/nami_fdt.c (XNU early boot + post-VM + host tests)
 *   - Host C/Python unit tests (tools/tests/test_sys76_dt_mmu.py)
 */
#ifndef _NAMI_DT_RAW_H_
#define _NAMI_DT_RAW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Linux Flattened Device Tree (devicetree-spec v0.4) constants --- */

#define NAMI_FDT_MAGIC          0xd00dfeedU
#define NAMI_FDT_BEGIN_NODE     0x00000001U
#define NAMI_FDT_END_NODE       0x00000002U
#define NAMI_FDT_PROP           0x00000003U
#define NAMI_FDT_NOP            0x00000004U
#define NAMI_FDT_END            0x00000009U
#define NAMI_FDT_HDR_SIZE       40U

/* Header parsing flags for nami_fdt_raw_parse_hdr() */
#define NAMI_FDT_RAW_NONE           0U
#define NAMI_FDT_RAW_STRICT_VERSION (1U << 0) /* Require version >= 16, last_comp <= 17, v17 sz_struct > 0 */
#define NAMI_FDT_RAW_REQUIRE_ALIGN4 (1U << 1) /* Require 4-byte aligned blob base address */

/* --- Apple Device Tree (ADT, little-endian) constants --- */

#define NAMI_ADT_PROP_NAME_LEN  32U
#define NAMI_ADT_PROP_HDR_LEN   36U
#define NAMI_ADT_SIZE_MASK      0x7fffffffU
#define NAMI_ADT_PLACEHOLDER    0x80000000U
#define NAMI_ADT_MAX_DEPTH      32

/* --- Alignment and byte-order helpers --- */

static inline uint32_t
nami_dt_align4_u32(uint32_t v)
{
	return (v + 3U) & ~3U;
}

static inline bool
nami_dt_align4_checked(uint32_t v, uint32_t *out)
{
	if (v > 0xfffffffcU) {
		return false;
	}
	*out = (v + 3U) & ~3U;
	return true;
}

static inline uintptr_t
nami_dt_align4_uintptr(uintptr_t v)
{
	return (v + 3UL) & ~3UL;
}

static inline uint8_t
nami_dt_rd_u8(const uint8_t *p)
{
#ifdef NAMI_DT_RAW_VOLATILE
	return *(volatile const uint8_t *)p;
#else
	return *p;
#endif
}

static inline uint32_t
nami_dt_rd_be32(const uint8_t *p)
{
#ifdef NAMI_DT_RAW_VOLATILE
	if (((uintptr_t)p & 3UL) == 0UL) {
		return __builtin_bswap32(*(volatile const uint32_t *)p);
	}
#endif
	return ((uint32_t)nami_dt_rd_u8(p + 0) << 24) |
	       ((uint32_t)nami_dt_rd_u8(p + 1) << 16) |
	       ((uint32_t)nami_dt_rd_u8(p + 2) << 8)  |
	       (uint32_t)nami_dt_rd_u8(p + 3);
}

static inline uint64_t
nami_dt_rd_be64(const uint8_t *p)
{
	return ((uint64_t)nami_dt_rd_be32(p) << 32) |
	       (uint64_t)nami_dt_rd_be32(p + 4);
}

/* Read `ncells` big-endian 32-bit cells; for >2 cells, take the low 64 bits. */
static inline uint64_t
nami_dt_rd_be_cells(const uint8_t *p, uint32_t ncells)
{
	if (ncells == 0U) {
		return 0ULL;
	}
	if (ncells == 1U) {
		return (uint64_t)nami_dt_rd_be32(p);
	}
	if (ncells == 2U) {
		return nami_dt_rd_be64(p);
	}
	return nami_dt_rd_be64(p + (size_t)(ncells - 2U) * 4U);
}

/* Unaligned-safe little-endian readers (always byte-wise). */
static inline uint32_t
nami_dt_rd_le32(const uint8_t *p)
{
	return (uint32_t)nami_dt_rd_u8(p + 0) |
	       ((uint32_t)nami_dt_rd_u8(p + 1) << 8) |
	       ((uint32_t)nami_dt_rd_u8(p + 2) << 16) |
	       ((uint32_t)nami_dt_rd_u8(p + 3) << 24);
}

static inline uint64_t
nami_dt_rd_le64(const uint8_t *p)
{
	return (uint64_t)nami_dt_rd_le32(p) |
	       ((uint64_t)nami_dt_rd_le32(p + 4) << 32);
}

/* --- Bounded string and stringlist primitives (freestanding) --- */

static inline bool
nami_dt_streq_bounded(const uint8_t *s, const uint8_t *limit, const char *want)
{
	if (s == NULL || limit == NULL || want == NULL) {
		return false;
	}
	while (s < limit) {
		uint8_t c = nami_dt_rd_u8(s++);
		uint8_t w = (uint8_t)*want++;
		if (c != w) {
			return false;
		}
		if (c == 0U) {
			return true;
		}
	}
	return false;
}

static inline bool
nami_dt_strprefix_bounded(const uint8_t *s, const uint8_t *limit, const char *prefix)
{
	if (s == NULL || limit == NULL || prefix == NULL) {
		return false;
	}
	while (*prefix != '\0') {
		if (s >= limit || nami_dt_rd_u8(s++) != (uint8_t)*prefix++) {
			return false;
		}
	}
	return true;
}

static inline bool
nami_dt_strcontains_len(const uint8_t *s, uint32_t len, const char *sub)
{
	if (sub == NULL) {
		return false;
	}
	if (sub[0] == '\0') {
		return true;
	}
	if (s == NULL || len == 0U) {
		return false;
	}
	for (uint32_t i = 0; i < len; i++) {
		uint32_t j = 0;
		while (sub[j] != '\0' && i + j < len &&
		       nami_dt_rd_u8(s + i + j) == (uint8_t)sub[j]) {
			j++;
		}
		if (sub[j] == '\0') {
			return true;
		}
	}
	return false;
}

static inline int
nami_dt_strlist_index(const uint8_t *prop, uint32_t len, const char *want, bool require_nul)
{
	if (prop == NULL || want == NULL || len == 0U) {
		return -1;
	}
	int idx = 0;
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && nami_dt_rd_u8(prop + pos) != 0U) {
			pos++;
		}
		if (require_nul && pos >= len) {
			break;
		}
		uint32_t slen = pos - start;
		uint32_t k = 0;
		while (k < slen && want[k] != '\0' &&
		       nami_dt_rd_u8(prop + start + k) == (uint8_t)want[k]) {
			k++;
		}
		if (k == slen && want[k] == '\0') {
			return idx;
		}
		idx++;
		if (pos < len) {
			pos++;
		}
	}
	return -1;
}

static inline bool
nami_dt_strlist_has(const uint8_t *prop, uint32_t len, const char *want, bool require_nul)
{
	return nami_dt_strlist_index(prop, len, want, require_nul) >= 0;
}

static inline bool
nami_dt_strlist_has_prefix(const uint8_t *prop, uint32_t len, const char *prefix, bool require_nul)
{
	if (prop == NULL || prefix == NULL || len == 0U) {
		return false;
	}
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && nami_dt_rd_u8(prop + pos) != 0U) {
			pos++;
		}
		if (require_nul && pos >= len) {
			break;
		}
		if (nami_dt_strprefix_bounded(prop + start, prop + pos, prefix)) {
			return true;
		}
		if (pos < len) {
			pos++;
		}
	}
	return false;
}

static inline bool
nami_dt_strlist_contains(const uint8_t *prop, uint32_t len, const char *sub, bool require_nul)
{
	if (prop == NULL || sub == NULL || len == 0U) {
		return false;
	}
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && nami_dt_rd_u8(prop + pos) != 0U) {
			pos++;
		}
		if (require_nul && pos >= len) {
			break;
		}
		if (nami_dt_strcontains_len(prop + start, pos - start, sub)) {
			return true;
		}
		if (pos < len) {
			pos++;
		}
	}
	return false;
}

/* =========================================================================
 * Linux FDT read-only binary header, token, and ranges primitives
 * ========================================================================= */

struct nami_fdt_raw_hdr {
	const uint8_t *blob;
	uint32_t       totalsize;
	uint32_t       off_struct;
	uint32_t       size_struct;
	uint32_t       off_strings;
	uint32_t       size_strings;
	uint32_t       off_mem_rsvmap;
	uint32_t       version;
	uint32_t       last_comp_version;
};

struct nami_fdt_raw_prop {
	uint32_t len;
	uint32_t nameoff;
	uint32_t val_off; /* offset inside struct block */
};

static inline bool
nami_fdt_raw_parse_hdr(const void *blob, size_t max_len, uint32_t flags,
    struct nami_fdt_raw_hdr *out)
{
	if (blob == NULL || max_len < NAMI_FDT_HDR_SIZE) {
		return false;
	}
	if ((flags & NAMI_FDT_RAW_REQUIRE_ALIGN4) != 0U &&
	    (((uintptr_t)blob & 3UL) != 0UL)) {
		return false;
	}
	const uint8_t *b = (const uint8_t *)blob;
	uint32_t magic = nami_dt_rd_be32(b + 0);
	if (magic != NAMI_FDT_MAGIC) {
		return false;
	}
	uint32_t totalsize  = nami_dt_rd_be32(b + 4);
	uint32_t off_struct = nami_dt_rd_be32(b + 8);
	uint32_t off_str    = nami_dt_rd_be32(b + 12);
	uint32_t off_rsv    = nami_dt_rd_be32(b + 16);
	uint32_t version    = nami_dt_rd_be32(b + 20);
	uint32_t last_comp  = nami_dt_rd_be32(b + 24);
	uint32_t sz_str     = nami_dt_rd_be32(b + 32);
	uint32_t sz_struct  = nami_dt_rd_be32(b + 36);

	if (totalsize < NAMI_FDT_HDR_SIZE || (size_t)totalsize > max_len) {
		return false;
	}
	if ((off_struct & 3U) != 0U || off_struct < NAMI_FDT_HDR_SIZE || off_struct >= totalsize) {
		return false;
	}
	if (off_str < NAMI_FDT_HDR_SIZE || off_str > totalsize) {
		return false;
	}
	if ((flags & NAMI_FDT_RAW_STRICT_VERSION) != 0U) {
		if (version < 16U || last_comp > 17U) {
			return false;
		}
		if (version >= 17U) {
			if (sz_struct == 0U || sz_struct > totalsize - off_struct) {
				return false;
			}
		} else {
			sz_struct = totalsize - off_struct;
		}
		if (sz_str > totalsize - off_str) {
			return false;
		}
	} else {
		if (sz_struct > totalsize - off_struct) {
			return false;
		}
		if (sz_struct == 0U) {
			sz_struct = totalsize - off_struct;
		}
		if (sz_str > totalsize - off_str) {
			return false;
		}
		if (sz_str == 0U) {
			sz_str = totalsize - off_str;
		}
	}

	if (out != NULL) {
		out->blob              = b;
		out->totalsize         = totalsize;
		out->off_struct        = off_struct;
		out->size_struct       = sz_struct;
		out->off_strings       = off_str;
		out->size_strings      = sz_str;
		out->off_mem_rsvmap    = off_rsv;
		out->version           = version;
		out->last_comp_version = last_comp;
	}
	return true;
}

static inline bool
nami_fdt_raw_struct_rd32(const struct nami_fdt_raw_hdr *h, uint32_t off, uint32_t *out)
{
	if (h == NULL || off > h->size_struct || h->size_struct - off < 4U) {
		return false;
	}
	*out = nami_dt_rd_be32(h->blob + h->off_struct + off);
	return true;
}

static inline const char *
nami_fdt_raw_string_at(const struct nami_fdt_raw_hdr *h, uint32_t nameoff)
{
	if (h == NULL || nameoff >= h->size_strings) {
		return NULL;
	}
	const uint8_t *s = h->blob + h->off_strings + nameoff;
	uint32_t max_len = h->size_strings - nameoff;
	for (uint32_t i = 0; i < max_len; i++) {
		if (nami_dt_rd_u8(s + i) == 0U) {
			return (const char *)s;
		}
	}
	return NULL;
}

static inline bool
nami_fdt_raw_skip_node_name(const struct nami_fdt_raw_hdr *h, uint32_t off, uint32_t *out_next)
{
	if (h == NULL || off >= h->size_struct) {
		return false;
	}
	const uint8_t *base = h->blob + h->off_struct;
	uint32_t i = off;
	while (i < h->size_struct && nami_dt_rd_u8(base + i) != 0U) {
		i++;
	}
	if (i >= h->size_struct) {
		return false;
	}
	uint32_t next = 0;
	if (!nami_dt_align4_checked(i + 1U, &next) || next > h->size_struct) {
		return false;
	}
	if (out_next != NULL) {
		*out_next = next;
	}
	return true;
}

static inline bool
nami_fdt_raw_read_prop(const struct nami_fdt_raw_hdr *h, uint32_t off_after_tok,
    struct nami_fdt_raw_prop *out, uint32_t *out_next)
{
	uint32_t len = 0, nameoff = 0;
	if (!nami_fdt_raw_struct_rd32(h, off_after_tok, &len) ||
	    !nami_fdt_raw_struct_rd32(h, off_after_tok + 4U, &nameoff)) {
		return false;
	}
	uint32_t val_off = off_after_tok + 8U;
	uint32_t aligned = 0;
	if (!nami_dt_align4_checked(len, &aligned)) {
		return false;
	}
	if (aligned > h->size_struct - val_off) {
		return false;
	}
	if (out != NULL) {
		out->len     = len;
		out->nameoff = nameoff;
		out->val_off = val_off;
	}
	if (out_next != NULL) {
		*out_next = val_off + aligned;
	}
	return true;
}

/*
 * Match one bus level's `ranges` property to translate `addr` from child space
 * to parent space. Returns true if an entry matched (and writes `*out_addr`).
 * When `zero_size_wildcard` is true, a range entry with size == 0 matches any
 * address >= child_base (used by shim/fdt.c for permissive bootloader FDTs).
 */
static inline bool
nami_fdt_raw_translate_range(const uint8_t *ranges, uint32_t ranges_len,
    uint32_t child_ac, uint32_t parent_ac, uint32_t child_sc,
    uint64_t addr, bool zero_size_wildcard, uint64_t *out_addr)
{
	if (ranges == NULL || ranges_len == 0U ||
	    child_ac == 0U || child_ac > 4U ||
	    parent_ac == 0U || parent_ac > 4U ||
	    child_sc > 4U) {
		return false;
	}
	uint32_t step = (child_ac + parent_ac + child_sc) * 4U;
	if (step == 0U || ranges_len < step) {
		return false;
	}
	for (uint32_t off = 0; off + step <= ranges_len; off += step) {
		const uint8_t *ep = ranges + off;
		uint64_t cbase = nami_dt_rd_be_cells(ep, child_ac);
		uint64_t pbase = nami_dt_rd_be_cells(ep + (size_t)child_ac * 4U, parent_ac);
		uint64_t rlen  = child_sc ? nami_dt_rd_be_cells(ep + (size_t)(child_ac + parent_ac) * 4U, child_sc) : 0ULL;
		if (addr >= cbase && ((zero_size_wildcard && rlen == 0ULL) || (addr - cbase) < rlen)) {
			if (out_addr != NULL) {
				*out_addr = pbase + (addr - cbase);
			}
			return true;
		}
	}
	return false;
}

/* =========================================================================
 * Apple Device Tree (ADT, little-endian) read-only binary primitives
 * ========================================================================= */

struct nami_adt_node_loc {
	uint32_t node_off;    /* byte offset of { nprops, nchildren } */
	uint32_t nprops;
	uint32_t nchildren;
	uint32_t props_start; /* node_off + 8 */
	uint32_t props_end;   /* byte offset immediately after last property */
};

struct nami_adt_prop_view {
	uint32_t prop_off;
	uint32_t val_off;
	uint32_t val_len;
	uint32_t aligned_len;
	bool     placeholder;
};

static inline bool
nami_adt_prop_name_eq(const uint8_t *name_slot, const char *want)
{
	if (name_slot == NULL || want == NULL) {
		return false;
	}
	for (uint32_t i = 0; i < NAMI_ADT_PROP_NAME_LEN; i++) {
		uint8_t c = nami_dt_rd_u8(name_slot + i);
		uint8_t w = (uint8_t)want[i];
		if (c != w) {
			return false;
		}
		if (w == 0U) {
			return true;
		}
	}
	return false;
}

static inline bool
nami_adt_val_eq_cstr(const uint8_t *val, uint32_t val_len, const char *want)
{
	if (val == NULL || want == NULL) {
		return false;
	}
	uint32_t i = 0;
	while (i < val_len && want[i] != '\0') {
		if (nami_dt_rd_u8(val + i) != (uint8_t)want[i]) {
			return false;
		}
		i++;
	}
	if (want[i] != '\0') {
		return false;
	}
	return (i == val_len) || (nami_dt_rd_u8(val + i) == 0U);
}

static inline bool
nami_adt_val_eq_slice(const uint8_t *val, uint32_t val_len, const char *want, size_t want_len)
{
	if (val == NULL || want == NULL) {
		return false;
	}
	if (want_len > val_len) {
		return false;
	}
	for (size_t i = 0; i < want_len; i++) {
		if (nami_dt_rd_u8(val + i) != (uint8_t)want[i]) {
			return false;
		}
	}
	return (want_len == val_len) || (nami_dt_rd_u8(val + want_len) == 0U);
}

static inline bool
nami_adt_inspect_node(const uint8_t *adt, uint32_t adt_size, uint32_t node_off,
    const char *want_name, size_t want_name_len,
    struct nami_adt_node_loc *loc, bool *name_matched)
{
	if (adt == NULL || node_off > adt_size || adt_size - node_off < 8U) {
		return false;
	}
	uint32_t nprops    = nami_dt_rd_le32(adt + node_off);
	uint32_t nchildren = nami_dt_rd_le32(adt + node_off + 4U);
	uint32_t off = node_off + 8U;
	bool matched = (want_name == NULL);

	for (uint32_t i = 0; i < nprops; i++) {
		if (adt_size - off < NAMI_ADT_PROP_HDR_LEN) {
			return false;
		}
		uint32_t sz = nami_dt_rd_le32(adt + off + NAMI_ADT_PROP_NAME_LEN) & NAMI_ADT_SIZE_MASK;
		uint32_t al = 0;
		if (!nami_dt_align4_checked(sz, &al)) {
			return false;
		}
		if (al > adt_size - (off + NAMI_ADT_PROP_HDR_LEN)) {
			return false;
		}
		if (want_name != NULL && !matched && nami_adt_prop_name_eq(adt + off, "name")) {
			if (nami_adt_val_eq_slice(adt + off + NAMI_ADT_PROP_HDR_LEN, sz,
			    want_name, want_name_len)) {
				matched = true;
			}
		}
		off += NAMI_ADT_PROP_HDR_LEN + al;
	}

	if (loc != NULL) {
		loc->node_off    = node_off;
		loc->nprops      = nprops;
		loc->nchildren   = nchildren;
		loc->props_start = node_off + 8U;
		loc->props_end   = off;
	}
	if (name_matched != NULL) {
		*name_matched = matched;
	}
	return true;
}

/* Skip one ADT node (and its entire subtree) starting at *off. */
static inline bool
nami_adt_skip_node(const uint8_t *adt, uint32_t adt_size, uint32_t *off)
{
	if (adt == NULL || off == NULL) {
		return false;
	}
	uint32_t rem[NAMI_ADT_MAX_DEPTH];
	int sp = 0;
	rem[sp++] = 1U;

	while (sp > 0) {
		if (rem[sp - 1] == 0U) {
			sp--;
			continue;
		}
		rem[sp - 1]--;

		if (*off > adt_size || adt_size - *off < 8U) {
			return false;
		}
		uint32_t nprops    = nami_dt_rd_le32(adt + *off);
		uint32_t nchildren = nami_dt_rd_le32(adt + *off + 4U);
		*off += 8U;

		for (uint32_t i = 0; i < nprops; i++) {
			if (adt_size - *off < NAMI_ADT_PROP_HDR_LEN) {
				return false;
			}
			uint32_t sz = nami_dt_rd_le32(adt + *off + NAMI_ADT_PROP_NAME_LEN) & NAMI_ADT_SIZE_MASK;
			uint32_t al = 0;
			if (!nami_dt_align4_checked(sz, &al)) {
				return false;
			}
			if (al > adt_size - (*off + NAMI_ADT_PROP_HDR_LEN)) {
				return false;
			}
			*off += NAMI_ADT_PROP_HDR_LEN + al;
		}
		if (nchildren > 0U) {
			if (sp >= NAMI_ADT_MAX_DEPTH) {
				return false;
			}
			rem[sp++] = nchildren;
		}
	}
	return true;
}

static inline bool
nami_adt_find_child_slice(const uint8_t *adt, uint32_t adt_size,
    const struct nami_adt_node_loc *parent, const char *child_name, size_t child_len,
    struct nami_adt_node_loc *out_loc)
{
	if (adt == NULL || parent == NULL || child_name == NULL || child_len == 0U) {
		return false;
	}
	uint32_t off = parent->props_end;
	for (uint32_t i = 0; i < parent->nchildren; i++) {
		bool matched = false;
		struct nami_adt_node_loc cloc;
		if (!nami_adt_inspect_node(adt, adt_size, off, child_name, child_len, &cloc, &matched)) {
			return false;
		}
		if (matched) {
			if (out_loc != NULL) {
				*out_loc = cloc;
			}
			return true;
		}
		if (!nami_adt_skip_node(adt, adt_size, &off)) {
			return false;
		}
	}
	return false;
}

static inline bool
nami_adt_find_path(const uint8_t *adt, uint32_t adt_size, const char *path,
    struct nami_adt_node_loc *out_loc)
{
	if (adt == NULL || adt_size < 8U || path == NULL || path[0] != '/') {
		return false;
	}
	struct nami_adt_node_loc cur;
	if (!nami_adt_inspect_node(adt, adt_size, 0U, NULL, 0U, &cur, NULL)) {
		return false;
	}
	const char *p = path + 1;
	int depth = 0;
	while (*p != '\0') {
		while (*p == '/') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		if (++depth >= NAMI_ADT_MAX_DEPTH) {
			return false;
		}
		const char *seg = p;
		while (*p != '\0' && *p != '/') {
			p++;
		}
		struct nami_adt_node_loc next;
		if (!nami_adt_find_child_slice(adt, adt_size, &cur, seg, (size_t)(p - seg), &next)) {
			return false;
		}
		cur = next;
	}
	if (out_loc != NULL) {
		*out_loc = cur;
	}
	return true;
}

static inline bool
nami_adt_find_prop(const uint8_t *adt, uint32_t adt_size,
    const struct nami_adt_node_loc *loc, const char *prop_name,
    struct nami_adt_prop_view *out)
{
	if (adt == NULL || loc == NULL || prop_name == NULL || prop_name[0] == '\0') {
		return false;
	}
	uint32_t off = loc->props_start;
	for (uint32_t i = 0; i < loc->nprops; i++) {
		if (off > adt_size || adt_size - off < NAMI_ADT_PROP_HDR_LEN) {
			return false;
		}
		uint32_t raw_sz = nami_dt_rd_le32(adt + off + NAMI_ADT_PROP_NAME_LEN);
		uint32_t sz = raw_sz & NAMI_ADT_SIZE_MASK;
		uint32_t al = 0;
		if (!nami_dt_align4_checked(sz, &al) || al > adt_size - (off + NAMI_ADT_PROP_HDR_LEN)) {
			return false;
		}
		if (nami_adt_prop_name_eq(adt + off, prop_name)) {
			if (out != NULL) {
				out->prop_off    = off;
				out->val_off     = off + NAMI_ADT_PROP_HDR_LEN;
				out->val_len     = sz;
				out->aligned_len = al;
				out->placeholder = (raw_sz & NAMI_ADT_PLACEHOLDER) != 0U;
			}
			return true;
		}
		off += NAMI_ADT_PROP_HDR_LEN + al;
	}
	return false;
}

static inline bool
nami_adt_read_prop(const uint8_t *adt, uint32_t adt_size,
    const struct nami_adt_node_loc *loc, const char *prop_name,
    void *out, uint32_t max_len, uint32_t *out_len)
{
	struct nami_adt_prop_view pv;
	if (!nami_adt_find_prop(adt, adt_size, loc, prop_name, &pv)) {
		return false;
	}
	if (out != NULL && max_len > 0U) {
		uint32_t n = pv.val_len < max_len ? pv.val_len : max_len;
		uint8_t *dst = (uint8_t *)out;
		for (uint32_t k = 0; k < n; k++) {
			dst[k] = nami_dt_rd_u8(adt + pv.val_off + k);
		}
	}
	if (out_len != NULL) {
		*out_len = pv.val_len;
	}
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_DT_RAW_H_ */
