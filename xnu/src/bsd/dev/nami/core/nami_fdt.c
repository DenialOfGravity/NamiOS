/*
 * nami_fdt.c — Self-contained read-only Linux FDT parser and SoC/board resolver (SYS-13).
 *
 * Compiles both in XNU (bsd/dev/nami/core/) and standalone on host for unit tests.
 * Zero heap allocation: uses bounded static tables indexed once at boot.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)

#ifdef KERNEL
#include <string.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#include <pexpert/arm64/nami_board.h>
extern vm_map_address_t phystokv(uint64_t pa);
#else
#include <string.h>
#endif

#include "nami_fdt.h"

/* FDT specification constants (devicetree-spec v0.4) */
#define FDT_MAGIC       0xd00dfeedU
#define FDT_BEGIN_NODE  0x00000001U
#define FDT_END_NODE    0x00000002U
#define FDT_PROP        0x00000003U
#define FDT_NOP         0x00000004U
#define FDT_END         0x00000009U
#define FDT_HDR_SIZE    40U

#define NAMI_FDT_MAX_DEPTH     32
#define NAMI_FDT_PHANDLE_CAP   4096
#define NAMI_FDT_NODE_CAP      8192
#define NAMI_FDT_MODEL_MAX     128

struct fdt_phandle_ent {
	uint32_t phandle;
	int32_t  node_off;
};

struct fdt_node_ent {
	int32_t node_off;
	int32_t parent_off;
};

static const uint8_t *g_fdt_blob = NULL;
static uint32_t g_fdt_totalsize = 0;
static uint32_t g_fdt_off_struct = 0;
static uint32_t g_fdt_size_struct = 0;
static uint32_t g_fdt_off_strings = 0;
static uint32_t g_fdt_size_strings = 0;
static uint64_t g_fdt_pa = 0;
static uint64_t g_fdt_orig_pa = 0;
static bool     g_fdt_valid = false;

static char g_fdt_model[NAMI_FDT_MODEL_MAX];
static char g_fdt_compat[NAMI_FDT_MODEL_MAX];

static struct fdt_phandle_ent g_phandles[NAMI_FDT_PHANDLE_CAP];
static uint32_t g_phandle_count = 0;
static bool     g_phandle_overflow = false;

static struct fdt_node_ent g_nodes[NAMI_FDT_NODE_CAP];
static uint32_t g_node_count = 0;
static bool     g_node_overflow = false;

/* --- Byte-order and safe access helpers --- */

static inline uint32_t
rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint32_t
align4_u32(uint32_t v)
{
	return (v + 3U) & ~3U;
}

static bool
struct_rd32(uint32_t off, uint32_t *out)
{
	if (off > g_fdt_size_struct || g_fdt_size_struct - off < 4U) {
		return false;
	}
	*out = rd_be32(g_fdt_blob + g_fdt_off_struct + off);
	return true;
}

static const char *
fdt_string_at(uint32_t nameoff)
{
	if (nameoff >= g_fdt_size_strings) {
		return NULL;
	}
	const char *s = (const char *)(g_fdt_blob + g_fdt_off_strings + nameoff);
	uint32_t max_len = g_fdt_size_strings - nameoff;
	for (uint32_t i = 0; i < max_len; i++) {
		if (s[i] == '\0') {
			return s;
		}
	}
	return NULL;
}

/* Validate and skip the NUL-terminated node name starting at struct offset `off`. */
static bool
skip_node_name(uint32_t off, uint32_t *out_next)
{
	if (off >= g_fdt_size_struct) {
		return false;
	}
	const uint8_t *base = g_fdt_blob + g_fdt_off_struct;
	uint32_t i = off;
	while (i < g_fdt_size_struct && base[i] != 0) {
		i++;
	}
	if (i >= g_fdt_size_struct) {
		return false;
	}
	uint32_t next = align4_u32(i + 1U);
	if (next > g_fdt_size_struct) {
		return false;
	}
	*out_next = next;
	return true;
}

static void
copy_cstr(char *dst, size_t dst_len, const char *src)
{
	if (dst_len == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_len) {
		n = dst_len - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* Iterative heapsort for phandle table (no recursion, O(N log N) worst-case). */
static void
sort_phandles(void)
{
	if (g_phandle_count < 2U) {
		return;
	}
	uint32_t n = g_phandle_count;
	for (uint32_t start = n / 2U; start > 0; start--) {
		uint32_t root = start - 1U;
		while (2U * root + 1U < n) {
			uint32_t child = 2U * root + 1U;
			if (child + 1U < n && g_phandles[child].phandle < g_phandles[child + 1U].phandle) {
				child++;
			}
			if (g_phandles[root].phandle < g_phandles[child].phandle) {
				struct fdt_phandle_ent tmp = g_phandles[root];
				g_phandles[root] = g_phandles[child];
				g_phandles[child] = tmp;
				root = child;
			} else {
				break;
			}
		}
	}
	for (uint32_t end = n - 1U; end > 0; end--) {
		struct fdt_phandle_ent tmp = g_phandles[end];
		g_phandles[end] = g_phandles[0];
		g_phandles[0] = tmp;
		uint32_t root = 0;
		while (2U * root + 1U < end) {
			uint32_t child = 2U * root + 1U;
			if (child + 1U < end && g_phandles[child].phandle < g_phandles[child + 1U].phandle) {
				child++;
			}
			if (g_phandles[root].phandle < g_phandles[child].phandle) {
				struct fdt_phandle_ent t2 = g_phandles[root];
				g_phandles[root] = g_phandles[child];
				g_phandles[child] = t2;
				root = child;
			} else {
				break;
			}
		}
	}
}

void
nami_fdt_reset(void)
{
	g_fdt_blob = NULL;
	g_fdt_totalsize = 0;
	g_fdt_off_struct = 0;
	g_fdt_size_struct = 0;
	g_fdt_off_strings = 0;
	g_fdt_size_strings = 0;
	g_fdt_pa = 0;
	g_fdt_orig_pa = 0;
	g_fdt_valid = false;
	g_fdt_model[0] = '\0';
	g_fdt_compat[0] = '\0';
	g_phandle_count = 0;
	g_phandle_overflow = false;
	g_node_count = 0;
	g_node_overflow = false;
}

bool
nami_fdt_init_blob(const void *blob, size_t max_len)
{
	nami_fdt_reset();
	if (blob == NULL || max_len < FDT_HDR_SIZE) {
		return false;
	}
	const uint8_t *b = (const uint8_t *)blob;
	uint32_t magic      = rd_be32(b + 0);
	uint32_t totalsize  = rd_be32(b + 4);
	uint32_t off_struct = rd_be32(b + 8);
	uint32_t off_str    = rd_be32(b + 12);
	uint32_t version    = rd_be32(b + 20);
	uint32_t last_comp  = rd_be32(b + 24);
	uint32_t sz_str     = rd_be32(b + 32);
	uint32_t sz_struct  = rd_be32(b + 36);

	if (magic != FDT_MAGIC || totalsize < FDT_HDR_SIZE ||
	    totalsize > NAMI_FDT_MAX_SIZE || (size_t)totalsize > max_len) {
		return false;
	}
	if (version < 16U || last_comp > 17U) {
		return false;
	}
	if ((off_struct & 3U) != 0 || off_struct < FDT_HDR_SIZE || off_struct >= totalsize) {
		return false;
	}
	if (off_str < FDT_HDR_SIZE || off_str > totalsize) {
		return false;
	}
	if (version >= 17U) {
		if (sz_struct == 0 || sz_struct > totalsize - off_struct) {
			return false;
		}
	} else {
		sz_struct = totalsize - off_struct;
	}
	if (sz_str > totalsize - off_str) {
		return false;
	}

	g_fdt_blob = b;
	g_fdt_totalsize = totalsize;
	g_fdt_off_struct = off_struct;
	g_fdt_size_struct = sz_struct;
	g_fdt_off_strings = off_str;
	g_fdt_size_strings = sz_str;

	/* Single linear validation & indexing pass over the struct block. */
	int32_t stack[NAMI_FDT_MAX_DEPTH];
	int depth = 0;
	uint32_t p = 0;
	bool saw_end = false;
	bool saw_root = false;

	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			nami_fdt_reset();
			return false;
		}
		uint32_t tok_off = p;
		p += 4U;

		if (tok == FDT_BEGIN_NODE) {
			if (depth >= NAMI_FDT_MAX_DEPTH) {
				nami_fdt_reset();
				return false;
			}
			uint32_t next_p = 0;
			if (!skip_node_name(p, &next_p)) {
				nami_fdt_reset();
				return false;
			}
			int32_t parent_off = (depth > 0) ? stack[depth - 1] : NAMI_FDT_NODE_INVALID;
			if (!saw_root && depth == 0) {
				saw_root = true;
			}
			if (g_node_count < NAMI_FDT_NODE_CAP) {
				g_nodes[g_node_count].node_off = (int32_t)tok_off;
				g_nodes[g_node_count].parent_off = parent_off;
				g_node_count++;
			} else {
				g_node_overflow = true;
			}
			stack[depth++] = (int32_t)tok_off;
			p = next_p;
		} else if (tok == FDT_END_NODE) {
			if (depth <= 0) {
				nami_fdt_reset();
				return false;
			}
			depth--;
		} else if (tok == FDT_PROP) {
			uint32_t len = 0, nameoff = 0;
			if (depth <= 0 || !struct_rd32(p, &len) || !struct_rd32(p + 4U, &nameoff)) {
				nami_fdt_reset();
				return false;
			}
			p += 8U;
			uint32_t aligned = align4_u32(len);
			if (aligned < len || aligned > g_fdt_size_struct - p) {
				nami_fdt_reset();
				return false;
			}
			const char *pname = fdt_string_at(nameoff);
			if (pname == NULL) {
				nami_fdt_reset();
				return false;
			}
			if (len == 4U && (strcmp(pname, "phandle") == 0 || strcmp(pname, "linux,phandle") == 0)) {
				uint32_t ph = rd_be32(g_fdt_blob + g_fdt_off_struct + p);
				if (ph != 0 && ph != 0xffffffffU) {
					if (g_phandle_count < NAMI_FDT_PHANDLE_CAP) {
						g_phandles[g_phandle_count].phandle = ph;
						g_phandles[g_phandle_count].node_off = stack[depth - 1];
						g_phandle_count++;
					} else {
						g_phandle_overflow = true;
					}
				}
			}
			p += aligned;
		} else if (tok == FDT_NOP) {
			continue;
		} else if (tok == FDT_END) {
			if (depth != 0) {
				nami_fdt_reset();
				return false;
			}
			saw_end = true;
			break;
		} else {
			nami_fdt_reset();
			return false;
		}
	}

	if (!saw_end || !saw_root) {
		nami_fdt_reset();
		return false;
	}

	sort_phandles();
	g_fdt_valid = true;

	/* Copy root model & first compatible string into static buffers. */
	nami_fdt_node_t root = nami_fdt_root();
	copy_cstr(g_fdt_model, sizeof(g_fdt_model), nami_fdt_get_string(root, "model"));
	copy_cstr(g_fdt_compat, sizeof(g_fdt_compat), nami_fdt_get_string(root, "compatible"));
	return true;
}

#ifdef KERNEL
bool
nami_fdt_init_from_boot_args(const void *boot_args_ptr, bool vm_ready)
{
	const boot_args *ba = (const boot_args *)boot_args_ptr;
	if (ba == NULL) {
		return false;
	}
	uint64_t need = NAMI_FDT_SHIMLOG_SIZE + sizeof(struct nami_fdt_handoff);
	if (ba->topOfKernelData < ba->physBase + need) {
		return false;
	}
	uint64_t tr_pa = ba->topOfKernelData - need;
	uintptr_t tr_va = vm_ready
	    ? (uintptr_t)phystokv(tr_pa)
	    : (uintptr_t)(tr_pa - ba->physBase + ba->virtBase);

	struct nami_fdt_handoff tr;
	memcpy(&tr, (const void *)tr_va, sizeof(tr));
	if (memcmp(tr.magic, "NAMIFDT\0", 8) != 0 || tr.version != NAMI_FDT_HANDOFF_VERSION) {
		return false;
	}
	if (tr.fdt_size < FDT_HDR_SIZE || tr.fdt_size > NAMI_FDT_MAX_SIZE) {
		return false;
	}
	if (tr.fdt_pa < ba->physBase || tr.fdt_pa > tr_pa || tr_pa - tr.fdt_pa < tr.fdt_size) {
		return false;
	}
	uintptr_t fdt_va = vm_ready
	    ? (uintptr_t)phystokv(tr.fdt_pa)
	    : (uintptr_t)(tr.fdt_pa - ba->physBase + ba->virtBase);

	if (!nami_fdt_init_blob((const void *)fdt_va, tr.fdt_size)) {
		return false;
	}
	g_fdt_pa = tr.fdt_pa;
	g_fdt_orig_pa = tr.orig_fdt_pa;
	return true;
}

void
nami_fdt_rebase_post_vm(void)
{
	if (!g_fdt_valid || g_fdt_pa == 0) {
		return;
	}
	g_fdt_blob = (const uint8_t *)phystokv(g_fdt_pa);
}
#endif /* KERNEL */

bool
nami_fdt_available(void)
{
	return g_fdt_valid;
}

uint32_t
nami_fdt_size(void)
{
	return g_fdt_valid ? g_fdt_totalsize : 0U;
}

uint64_t
nami_fdt_pa(void)
{
	return g_fdt_valid ? g_fdt_pa : 0ULL;
}

uint64_t
nami_fdt_orig_pa(void)
{
	return g_fdt_valid ? g_fdt_orig_pa : 0ULL;
}

const char *
nami_fdt_model(void)
{
	return g_fdt_valid ? g_fdt_model : "";
}

const char *
nami_fdt_compatible(void)
{
	return g_fdt_valid ? g_fdt_compat : "";
}

/* --- Node helpers --- */

static bool
node_body_start(nami_fdt_node_t node, uint32_t *out_p)
{
	if (!g_fdt_valid || node < 0) {
		return false;
	}
	uint32_t tok = 0;
	if (!struct_rd32((uint32_t)node, &tok) || tok != FDT_BEGIN_NODE) {
		return false;
	}
	return skip_node_name((uint32_t)node + 4U, out_p);
}

nami_fdt_node_t
nami_fdt_root(void)
{
	if (!g_fdt_valid || g_node_count == 0) {
		return NAMI_FDT_NODE_INVALID;
	}
	return g_nodes[0].node_off;
}

nami_fdt_node_t
nami_fdt_parent(nami_fdt_node_t node)
{
	if (!g_fdt_valid || node < 0) {
		return NAMI_FDT_NODE_INVALID;
	}
	/* Binary search in g_nodes (sorted by ascending node_off). */
	uint32_t lo = 0, hi = g_node_count;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2U;
		if (g_nodes[mid].node_off == node) {
			return g_nodes[mid].parent_off;
		} else if (g_nodes[mid].node_off < node) {
			lo = mid + 1U;
		} else {
			hi = mid;
		}
	}
	if (!g_node_overflow) {
		return NAMI_FDT_NODE_INVALID;
	}
	/* Overflow fallback: linear scan from root. */
	int32_t stack[NAMI_FDT_MAX_DEPTH];
	int depth = 0;
	uint32_t p = 0;
	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			break;
		}
		uint32_t tok_off = p;
		p += 4U;
		if (tok == FDT_BEGIN_NODE) {
			if ((int32_t)tok_off == node) {
				return (depth > 0) ? stack[depth - 1] : NAMI_FDT_NODE_INVALID;
			}
			if (depth >= NAMI_FDT_MAX_DEPTH || !skip_node_name(p, &p)) {
				break;
			}
			stack[depth++] = (int32_t)tok_off;
		} else if (tok == FDT_END_NODE) {
			if (depth <= 0) {
				break;
			}
			depth--;
		} else if (tok == FDT_PROP) {
			uint32_t len = 0;
			if (!struct_rd32(p, &len)) {
				break;
			}
			p += 8U + align4_u32(len);
		} else if (tok == FDT_END) {
			break;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

nami_fdt_node_t
nami_fdt_next_node(nami_fdt_node_t node, int *depth)
{
	if (!g_fdt_valid) {
		return NAMI_FDT_NODE_INVALID;
	}
	int d = (depth != NULL) ? *depth : 0;
	uint32_t p = 0;
	if (node < 0) {
		d = 0;
		p = 0;
	} else {
		if (!node_body_start(node, &p)) {
			return NAMI_FDT_NODE_INVALID;
		}
	}
	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			return NAMI_FDT_NODE_INVALID;
		}
		uint32_t tok_off = p;
		p += 4U;
		if (tok == FDT_BEGIN_NODE) {
			d++;
			if (depth != NULL) {
				*depth = d;
			}
			return (nami_fdt_node_t)tok_off;
		} else if (tok == FDT_END_NODE) {
			if (depth != NULL) {
				d--;
				*depth = d;
				if (d < 0) {
					return NAMI_FDT_NODE_INVALID;
				}
			}
		} else if (tok == FDT_PROP) {
			uint32_t len = 0;
			if (!struct_rd32(p, &len)) {
				return NAMI_FDT_NODE_INVALID;
			}
			p += 8U + align4_u32(len);
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			return NAMI_FDT_NODE_INVALID;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

nami_fdt_node_t
nami_fdt_first_child(nami_fdt_node_t parent)
{
	uint32_t p = 0;
	if (!node_body_start(parent, &p)) {
		return NAMI_FDT_NODE_INVALID;
	}
	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			return NAMI_FDT_NODE_INVALID;
		}
		uint32_t tok_off = p;
		p += 4U;
		if (tok == FDT_PROP) {
			uint32_t len = 0;
			if (!struct_rd32(p, &len)) {
				return NAMI_FDT_NODE_INVALID;
			}
			p += 8U + align4_u32(len);
		} else if (tok == FDT_BEGIN_NODE) {
			return (nami_fdt_node_t)tok_off;
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			return NAMI_FDT_NODE_INVALID;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

nami_fdt_node_t
nami_fdt_next_sibling(nami_fdt_node_t node)
{
	uint32_t p = 0;
	if (!node_body_start(node, &p)) {
		return NAMI_FDT_NODE_INVALID;
	}
	int sub = 1;
	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			return NAMI_FDT_NODE_INVALID;
		}
		uint32_t tok_off = p;
		p += 4U;
		if (tok == FDT_BEGIN_NODE) {
			if (sub == 0) {
				return (nami_fdt_node_t)tok_off;
			}
			if (!skip_node_name(p, &p)) {
				return NAMI_FDT_NODE_INVALID;
			}
			sub++;
		} else if (tok == FDT_END_NODE) {
			if (sub == 0) {
				return NAMI_FDT_NODE_INVALID;
			}
			sub--;
		} else if (tok == FDT_PROP) {
			uint32_t len = 0;
			if (!struct_rd32(p, &len)) {
				return NAMI_FDT_NODE_INVALID;
			}
			p += 8U + align4_u32(len);
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			return NAMI_FDT_NODE_INVALID;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

const char *
nami_fdt_node_name(nami_fdt_node_t node)
{
	if (!g_fdt_valid || node < 0) {
		return NULL;
	}
	uint32_t tok = 0;
	if (!struct_rd32((uint32_t)node, &tok) || tok != FDT_BEGIN_NODE) {
		return NULL;
	}
	if ((uint32_t)node + 4U >= g_fdt_size_struct) {
		return NULL;
	}
	return (const char *)(g_fdt_blob + g_fdt_off_struct + (uint32_t)node + 4U);
}

/* --- Property readers --- */

const void *
nami_fdt_get_prop(nami_fdt_node_t node, const char *name, uint32_t *out_len)
{
	uint32_t p = 0;
	if (name == NULL || !node_body_start(node, &p)) {
		return NULL;
	}
	while (p < g_fdt_size_struct) {
		uint32_t tok = 0;
		if (!struct_rd32(p, &tok)) {
			return NULL;
		}
		p += 4U;
		if (tok == FDT_PROP) {
			uint32_t len = 0, nameoff = 0;
			if (!struct_rd32(p, &len) || !struct_rd32(p + 4U, &nameoff)) {
				return NULL;
			}
			p += 8U;
			const char *pname = fdt_string_at(nameoff);
			if (pname != NULL && strcmp(pname, name) == 0) {
				if (out_len != NULL) {
					*out_len = len;
				}
				return (const void *)(g_fdt_blob + g_fdt_off_struct + p);
			}
			p += align4_u32(len);
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			/* Properties always precede child nodes and FDT_END_NODE. */
			return NULL;
		}
	}
	return NULL;
}

bool
nami_fdt_get_u32(nami_fdt_node_t node, const char *name, uint32_t *out)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, name, &len);
	if (v == NULL || len < 4U) {
		return false;
	}
	if (out != NULL) {
		*out = rd_be32(v);
	}
	return true;
}

bool
nami_fdt_get_u64(nami_fdt_node_t node, const char *name, uint64_t *out)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, name, &len);
	if (v == NULL) {
		return false;
	}
	uint64_t val = 0;
	if (len >= 8U) {
		val = ((uint64_t)rd_be32(v) << 32) | (uint64_t)rd_be32(v + 4U);
	} else if (len == 4U) {
		val = (uint64_t)rd_be32(v);
	} else {
		return false;
	}
	if (out != NULL) {
		*out = val;
	}
	return true;
}

const char *
nami_fdt_get_string(nami_fdt_node_t node, const char *name)
{
	uint32_t len = 0;
	const char *v = (const char *)nami_fdt_get_prop(node, name, &len);
	if (v == NULL || len == 0 || v[len - 1U] != '\0') {
		return NULL;
	}
	return v;
}

int
nami_fdt_stringlist_index(nami_fdt_node_t node, const char *prop_name, const char *want)
{
	uint32_t len = 0;
	const char *v = (const char *)nami_fdt_get_prop(node, prop_name, &len);
	if (v == NULL || want == NULL || len == 0) {
		return -1;
	}
	uint32_t pos = 0;
	int idx = 0;
	while (pos < len) {
		const char *s = v + pos;
		uint32_t slen = 0;
		while (pos + slen < len && s[slen] != '\0') {
			slen++;
		}
		if (pos + slen >= len) {
			break;
		}
		if (strcmp(s, want) == 0) {
			return idx;
		}
		pos += slen + 1U;
		idx++;
	}
	return -1;
}

uint32_t
nami_fdt_u32_count(nami_fdt_node_t node, const char *name)
{
	uint32_t len = 0;
	if (nami_fdt_get_prop(node, name, &len) == NULL) {
		return 0U;
	}
	return len / 4U;
}

bool
nami_fdt_get_u32_index(nami_fdt_node_t node, const char *name, uint32_t index, uint32_t *out)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, name, &len);
	if (v == NULL || (uint64_t)(index + 1U) * 4ULL > len) {
		return false;
	}
	if (out != NULL) {
		*out = rd_be32(v + index * 4U);
	}
	return true;
}

/* --- Node predicates and search --- */

bool
nami_fdt_node_enabled(nami_fdt_node_t node)
{
	const char *st = nami_fdt_get_string(node, "status");
	if (st == NULL) {
		return true;
	}
	return strcmp(st, "okay") == 0 || strcmp(st, "ok") == 0;
}

bool
nami_fdt_node_is_compatible(nami_fdt_node_t node, const char *compat)
{
	return nami_fdt_stringlist_index(node, "compatible", compat) >= 0;
}

bool
nami_fdt_node_compatible_has_prefix(nami_fdt_node_t node, const char *prefix)
{
	uint32_t len = 0;
	const char *v = (const char *)nami_fdt_get_prop(node, "compatible", &len);
	if (v == NULL || prefix == NULL || len == 0) {
		return false;
	}
	size_t plen = strlen(prefix);
	uint32_t pos = 0;
	while (pos < len) {
		const char *s = v + pos;
		uint32_t slen = 0;
		while (pos + slen < len && s[slen] != '\0') {
			slen++;
		}
		if (pos + slen >= len) {
			break;
		}
		if (slen >= plen && memcmp(s, prefix, plen) == 0) {
			return true;
		}
		pos += slen + 1U;
	}
	return false;
}

static bool
str_contains(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t nlen = strlen(needle);
	if (nlen == 0) {
		return true;
	}
	size_t hlen = strlen(hay);
	if (hlen < nlen) {
		return false;
	}
	for (size_t i = 0; i + nlen <= hlen; i++) {
		if (memcmp(hay + i, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

bool
nami_fdt_node_compatible_contains(nami_fdt_node_t node, const char *substr)
{
	uint32_t len = 0;
	const char *v = (const char *)nami_fdt_get_prop(node, "compatible", &len);
	if (v == NULL || substr == NULL || len == 0) {
		return false;
	}
	uint32_t pos = 0;
	while (pos < len) {
		const char *s = v + pos;
		uint32_t slen = 0;
		while (pos + slen < len && s[slen] != '\0') {
			slen++;
		}
		if (pos + slen >= len) {
			break;
		}
		if (str_contains(s, substr)) {
			return true;
		}
		pos += slen + 1U;
	}
	return false;
}

bool
nami_fdt_node_name_has_prefix(nami_fdt_node_t node, const char *prefix)
{
	const char *name = nami_fdt_node_name(node);
	if (name == NULL || prefix == NULL) {
		return false;
	}
	size_t plen = strlen(prefix);
	return strncmp(name, prefix, plen) == 0;
}

nami_fdt_node_t
nami_fdt_find_path(const char *path)
{
	if (!g_fdt_valid || path == NULL || path[0] != '/') {
		return NAMI_FDT_NODE_INVALID;
	}
	nami_fdt_node_t cur = nami_fdt_root();
	const char *p = path + 1;
	while (*p != '\0') {
		while (*p == '/') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *seg = p;
		while (*p != '\0' && *p != '/') {
			p++;
		}
		size_t seglen = (size_t)(p - seg);
		nami_fdt_node_t found = NAMI_FDT_NODE_INVALID;
		for (nami_fdt_node_t ch = nami_fdt_first_child(cur); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
			const char *cname = nami_fdt_node_name(ch);
			if (cname != NULL && strlen(cname) == seglen && memcmp(cname, seg, seglen) == 0) {
				found = ch;
				break;
			}
		}
		if (found < 0) {
			return NAMI_FDT_NODE_INVALID;
		}
		cur = found;
	}
	return cur;
}

nami_fdt_node_t
nami_fdt_find_phandle(uint32_t phandle)
{
	if (!g_fdt_valid || phandle == 0 || phandle == 0xffffffffU) {
		return NAMI_FDT_NODE_INVALID;
	}
	uint32_t lo = 0, hi = g_phandle_count;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2U;
		if (g_phandles[mid].phandle == phandle) {
			return g_phandles[mid].node_off;
		} else if (g_phandles[mid].phandle < phandle) {
			lo = mid + 1U;
		} else {
			hi = mid;
		}
	}
	if (!g_phandle_overflow) {
		return NAMI_FDT_NODE_INVALID;
	}
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		uint32_t ph = 0;
		if ((nami_fdt_get_u32(n, "phandle", &ph) || nami_fdt_get_u32(n, "linux,phandle", &ph)) &&
		    ph == phandle) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

nami_fdt_node_t
nami_fdt_find_alias(const char *alias)
{
	if (!g_fdt_valid || alias == NULL) {
		return NAMI_FDT_NODE_INVALID;
	}
	nami_fdt_node_t aliases = nami_fdt_find_path("/aliases");
	if (aliases < 0) {
		return NAMI_FDT_NODE_INVALID;
	}
	const char *target = nami_fdt_get_string(aliases, alias);
	if (target == NULL) {
		return NAMI_FDT_NODE_INVALID;
	}
	return nami_fdt_find_path(target);
}

nami_fdt_node_t
nami_fdt_find_compatible(nami_fdt_node_t start, const char *compat)
{
	if (!g_fdt_valid || compat == NULL) {
		return NAMI_FDT_NODE_INVALID;
	}
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(start, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (nami_fdt_node_enabled(n) && nami_fdt_node_is_compatible(n, compat)) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

nami_fdt_node_t
nami_fdt_find_by_name_prefix(nami_fdt_node_t start, const char *prefix)
{
	if (!g_fdt_valid || prefix == NULL) {
		return NAMI_FDT_NODE_INVALID;
	}
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(start, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (nami_fdt_node_enabled(n) && nami_fdt_node_name_has_prefix(n, prefix)) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

/* --- Address translation & reg helpers --- */

static uint32_t
ncells(nami_fdt_node_t node, const char *prop, uint32_t def)
{
	uint32_t v = def;
	if (node >= 0 && nami_fdt_get_u32(node, prop, &v) && v <= 4U) {
		return v;
	}
	return def;
}

static uint64_t
rd_cells(const uint8_t *p, uint32_t count)
{
	uint64_t v = 0;
	for (uint32_t i = 0; i < count; i++) {
		v = (v << 32) | (uint64_t)rd_be32(p + i * 4U);
	}
	return v;
}

static bool
translate_address(nami_fdt_node_t node, uint64_t addr, uint64_t *out_pa)
{
	nami_fdt_node_t bus = nami_fdt_parent(node);
	while (bus >= 0) {
		nami_fdt_node_t grand = nami_fdt_parent(bus);
		if (grand < 0) {
			/* Reached root: addr is now in CPU physical address space. */
			*out_pa = addr;
			return true;
		}
		uint32_t rlen = 0;
		const uint8_t *r = (const uint8_t *)nami_fdt_get_prop(bus, "ranges", &rlen);
		if (r == NULL) {
			/* No `ranges` property => bus is not memory-mapped into parent. */
			return false;
		}
		if (rlen > 0) {
			uint32_t ca = ncells(bus, "#address-cells", 2U);
			uint32_t pa = ncells(grand, "#address-cells", 2U);
			uint32_t sc = ncells(bus, "#size-cells", 1U);
			uint32_t step = (ca + pa + sc) * 4U;
			if (step == 0 || rlen < step) {
				return false;
			}
			bool hit = false;
			for (uint32_t off = 0; off + step <= rlen; off += step) {
				uint64_t child  = rd_cells(r + off, ca);
				uint64_t parent = rd_cells(r + off + ca * 4U, pa);
				uint64_t size   = rd_cells(r + off + (ca + pa) * 4U, sc);
				if (addr >= child && (addr - child) < size) {
					addr = parent + (addr - child);
					hit = true;
					break;
				}
			}
			if (!hit) {
				return false;
			}
		}
		bus = grand;
	}
	*out_pa = addr;
	return true;
}

bool
nami_fdt_get_reg_raw(nami_fdt_node_t node, uint32_t index, uint64_t *out_addr, uint64_t *out_size)
{
	nami_fdt_node_t parent = nami_fdt_parent(node);
	if (parent < 0) {
		return false;
	}
	uint32_t len = 0;
	const uint8_t *reg = (const uint8_t *)nami_fdt_get_prop(node, "reg", &len);
	if (reg == NULL || len == 0) {
		return false;
	}
	uint32_t ac = ncells(parent, "#address-cells", 2U);
	uint32_t sc = ncells(parent, "#size-cells", 1U);
	uint32_t stride = (ac + sc) * 4U;
	if (stride == 0 || (uint64_t)(index + 1U) * stride > len) {
		return false;
	}
	const uint8_t *ent = reg + index * stride;
	if (out_addr != NULL) {
		*out_addr = rd_cells(ent, ac);
	}
	if (out_size != NULL) {
		*out_size = (sc > 0) ? rd_cells(ent + ac * 4U, sc) : 0ULL;
	}
	return true;
}

bool
nami_fdt_get_reg(nami_fdt_node_t node, uint32_t index, uint64_t *out_pa, uint64_t *out_size)
{
	uint64_t raw = 0, sz = 0;
	if (!nami_fdt_get_reg_raw(node, index, &raw, &sz)) {
		return false;
	}
	uint64_t pa = 0;
	if (!translate_address(node, raw, &pa)) {
		return false;
	}
	if (out_pa != NULL) {
		*out_pa = pa;
	}
	if (out_size != NULL) {
		*out_size = sz;
	}
	return true;
}

bool
nami_fdt_get_reg_by_name(nami_fdt_node_t node, const char *reg_name, uint64_t *out_pa, uint64_t *out_size)
{
	int idx = nami_fdt_stringlist_index(node, "reg-names", reg_name);
	if (idx < 0) {
		return false;
	}
	return nami_fdt_get_reg(node, (uint32_t)idx, out_pa, out_size);
}

bool
nami_fdt_get_child_addr(nami_fdt_node_t node, uint32_t index, uint64_t *out_addr)
{
	return nami_fdt_get_reg_raw(node, index, out_addr, NULL);
}

/* --- Interrupt translation (GIC SPI + Qualcomm PDC qcom,pdc-ranges) --- */

static bool
pdc_translate_pin(nami_fdt_node_t pdc, uint32_t pin, uint32_t *out_intid)
{
	uint32_t len = 0;
	const uint8_t *r = (const uint8_t *)nami_fdt_get_prop(pdc, "qcom,pdc-ranges", &len);
	if (r == NULL || len < 12U) {
		return false;
	}
	for (uint32_t off = 0; off + 12U <= len; off += 12U) {
		uint32_t pin_base = rd_be32(r + off);
		uint32_t spi_base = rd_be32(r + off + 4U);
		uint32_t count    = rd_be32(r + off + 8U);
		if (pin >= pin_base && (pin - pin_base) < count) {
			*out_intid = 32U + spi_base + (pin - pin_base);
			return true;
		}
	}
	return false;
}

static nami_fdt_node_t
find_interrupt_parent(nami_fdt_node_t node)
{
	for (nami_fdt_node_t cur = node; cur >= 0; cur = nami_fdt_parent(cur)) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32(cur, "interrupt-parent", &ph)) {
			return nami_fdt_find_phandle(ph);
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static bool
decode_irq_spec(nami_fdt_node_t ic, const uint8_t *cells, uint32_t icells, uint32_t *out_intid)
{
	if (icells == 3U) {
		uint32_t type = rd_be32(cells);
		uint32_t num  = rd_be32(cells + 4U);
		if (type == 0U) {
			/* GIC SPI -> GIC INTID = 32 + SPI */
			*out_intid = 32U + num;
			return true;
		}
		if (type == 1U) {
			/* GIC PPI -> GIC INTID = 16 + PPI */
			*out_intid = 16U + num;
			return true;
		}
		return false;
	}
	if (icells == 2U && ic >= 0) {
		/* Qualcomm PDC: <pin flags> mapped via qcom,pdc-ranges */
		uint32_t pin = rd_be32(cells);
		return pdc_translate_pin(ic, pin, out_intid);
	}
	return false;
}

bool
nami_fdt_get_irq(nami_fdt_node_t node, uint32_t index, uint32_t *out_intid)
{
	/* Prefer `interrupts-extended` if present (per devicetree spec). */
	uint32_t elen = 0;
	const uint8_t *ext = (const uint8_t *)nami_fdt_get_prop(node, "interrupts-extended", &elen);
	if (ext != NULL && elen >= 8U) {
		uint32_t pos = 0;
		uint32_t cur_idx = 0;
		while (pos + 4U <= elen) {
			uint32_t ic_ph = rd_be32(ext + pos);
			pos += 4U;
			nami_fdt_node_t ic = nami_fdt_find_phandle(ic_ph);
			uint32_t icells = (ic >= 0) ? ncells(ic, "#interrupt-cells", 3U) : 3U;
			if (icells == 0 || pos + icells * 4U > elen) {
				return false;
			}
			if (cur_idx == index) {
				uint32_t intid = 0;
				if (!decode_irq_spec(ic, ext + pos, icells, &intid)) {
					return false;
				}
				if (out_intid != NULL) {
					*out_intid = intid;
				}
				return true;
			}
			pos += icells * 4U;
			cur_idx++;
		}
		return false;
	}

	uint32_t len = 0;
	const uint8_t *irqs = (const uint8_t *)nami_fdt_get_prop(node, "interrupts", &len);
	if (irqs == NULL || len < 8U) {
		return false;
	}
	nami_fdt_node_t ic = find_interrupt_parent(node);
	uint32_t icells = (ic >= 0) ? ncells(ic, "#interrupt-cells", 3U) : 3U;
	if (icells == 0 || (uint64_t)(index + 1U) * icells * 4ULL > len) {
		return false;
	}
	uint32_t intid = 0;
	if (!decode_irq_spec(ic, irqs + index * icells * 4U, icells, &intid)) {
		return false;
	}
	if (out_intid != NULL) {
		*out_intid = intid;
	}
	return true;
}

bool
nami_fdt_get_irq_by_name(nami_fdt_node_t node, const char *irq_name, uint32_t *out_intid)
{
	int idx = nami_fdt_stringlist_index(node, "interrupt-names", irq_name);
	if (idx < 0) {
		return false;
	}
	return nami_fdt_get_irq(node, (uint32_t)idx, out_intid);
}

/* --- IOMMU / SMMU stream IDs --- */

bool
nami_fdt_get_iommu(nami_fdt_node_t node, uint32_t index, uint32_t *out_sid, uint32_t *out_mask,
    nami_fdt_node_t *out_smmu)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, "iommus", &len);
	if (v == NULL || len < 8U) {
		return false;
	}
	uint32_t pos = 0;
	uint32_t cur = 0;
	while (pos + 4U <= len) {
		uint32_t smmu_ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t smmu = nami_fdt_find_phandle(smmu_ph);
		uint32_t nc = (smmu >= 0) ? ncells(smmu, "#iommu-cells", 2U) : 2U;
		if (pos + nc * 4U > len) {
			return false;
		}
		if (cur == index) {
			uint32_t sid  = (nc >= 1U) ? rd_be32(v + pos) : 0U;
			uint32_t mask = (nc >= 2U) ? rd_be32(v + pos + 4U) : 0U;
			if (out_sid != NULL) {
				*out_sid = sid;
			}
			if (out_mask != NULL) {
				*out_mask = mask;
			}
			if (out_smmu != NULL) {
				*out_smmu = smmu;
			}
			return true;
		}
		pos += nc * 4U;
		cur++;
	}
	return false;
}

uint32_t
nami_fdt_get_iommu_count(nami_fdt_node_t node)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, "iommus", &len);
	if (v == NULL || len < 8U) {
		return 0U;
	}
	uint32_t pos = 0, cnt = 0;
	while (pos + 4U <= len) {
		uint32_t smmu_ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t smmu = nami_fdt_find_phandle(smmu_ph);
		uint32_t nc = (smmu >= 0) ? ncells(smmu, "#iommu-cells", 2U) : 2U;
		if (pos + nc * 4U > len) {
			break;
		}
		pos += nc * 4U;
		cnt++;
	}
	return cnt;
}

/* --- memory-region, hwlocks, gpios, operating-points-v2 --- */

bool
nami_fdt_get_memory_region(nami_fdt_node_t node, const char *prop_name, uint32_t index,
    uint64_t *out_pa, uint64_t *out_size)
{
	uint32_t ph = 0;
	const char *prop = (prop_name != NULL) ? prop_name : "memory-region";
	if (!nami_fdt_get_u32_index(node, prop, index, &ph)) {
		return false;
	}
	nami_fdt_node_t target = nami_fdt_find_phandle(ph);
	if (target < 0) {
		return false;
	}
	return nami_fdt_get_reg(target, 0U, out_pa, out_size);
}

bool
nami_fdt_get_hwlock(nami_fdt_node_t node, uint32_t index, uint64_t *out_base_pa, uint64_t *out_lock_pa)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, "hwlocks", &len);
	if (v == NULL || len < 8U) {
		return false;
	}
	uint32_t pos = 0, cur = 0;
	while (pos + 4U <= len) {
		uint32_t ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t ctrl = nami_fdt_find_phandle(ph);
		uint32_t nc = (ctrl >= 0) ? ncells(ctrl, "#hwlock-cells", 1U) : 1U;
		if (pos + nc * 4U > len) {
			return false;
		}
		if (cur == index) {
			if (ctrl < 0) {
				return false;
			}
			uint32_t lock_idx = (nc >= 1U) ? rd_be32(v + pos) : 0U;
			nami_fdt_node_t block = ctrl;
			uint64_t offset = 0;
			uint64_t stride = 0x1000ULL;

			uint32_t sclen = 0;
			const uint8_t *sc = (const uint8_t *)nami_fdt_get_prop(ctrl, "syscon", &sclen);
			if (sc != NULL && sclen >= 4U) {
				nami_fdt_node_t sc_node = nami_fdt_find_phandle(rd_be32(sc));
				if (sc_node >= 0) {
					block = sc_node;
				}
				if (sclen >= 8U) {
					offset = rd_be32(sc + 4U);
				}
				if (sclen >= 12U) {
					stride = rd_be32(sc + 8U);
				}
			}
			uint64_t pa = 0;
			if (!nami_fdt_get_reg(block, 0U, &pa, NULL)) {
				return false;
			}
			uint64_t base = pa + offset;
			if (out_base_pa != NULL) {
				*out_base_pa = base;
			}
			if (out_lock_pa != NULL) {
				*out_lock_pa = base + stride * (uint64_t)lock_idx;
			}
			return true;
		}
		pos += nc * 4U;
		cur++;
	}
	return false;
}

bool
nami_fdt_get_gpio(nami_fdt_node_t node, const char *prop_name, uint32_t index,
    nami_fdt_node_t *out_ctrl, uint32_t *out_pin, uint32_t *out_flags)
{
	uint32_t len = 0;
	const char *prop = (prop_name != NULL) ? prop_name : "gpios";
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, prop, &len);
	if (v == NULL || len < 8U) {
		return false;
	}
	uint32_t pos = 0, cur = 0;
	while (pos + 4U <= len) {
		uint32_t ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t ctrl = nami_fdt_find_phandle(ph);
		uint32_t nc = (ctrl >= 0) ? ncells(ctrl, "#gpio-cells", 2U) : 2U;
		if (pos + nc * 4U > len) {
			return false;
		}
		if (cur == index) {
			if (out_ctrl != NULL) {
				*out_ctrl = ctrl;
			}
			if (out_pin != NULL) {
				*out_pin = (nc >= 1U) ? rd_be32(v + pos) : 0U;
			}
			if (out_flags != NULL) {
				*out_flags = (nc >= 2U) ? rd_be32(v + pos + 4U) : 0U;
			}
			return true;
		}
		pos += nc * 4U;
		cur++;
	}
	return false;
}

uint32_t
nami_fdt_get_opps(nami_fdt_node_t node, struct nami_fdt_opp *out_opps, uint32_t max_opps)
{
	uint32_t ph = 0;
	if (out_opps == NULL || max_opps == 0 || !nami_fdt_get_u32(node, "operating-points-v2", &ph)) {
		return 0U;
	}
	nami_fdt_node_t tbl = nami_fdt_find_phandle(ph);
	if (tbl < 0) {
		return 0U;
	}
	uint32_t count = 0;
	for (nami_fdt_node_t ch = nami_fdt_first_child(tbl);
	     ch >= 0 && count < max_opps; ch = nami_fdt_next_sibling(ch)) {
		uint64_t hz = 0;
		uint32_t uv = 0, lvl = 0;
		bool has_hz = nami_fdt_get_u64(ch, "opp-hz", &hz);
		bool has_lvl = nami_fdt_get_u32(ch, "opp-level", &lvl);
		if (!has_hz && !has_lvl) {
			continue;
		}
		(void)nami_fdt_get_u32(ch, "opp-microvolt", &uv);
		out_opps[count].hz = hz;
		out_opps[count].microvolt = uv;
		out_opps[count].level = lvl;
		count++;
	}
	return count;
}

static bool
fdt_extract_regulator_node(nami_fdt_node_t reg_node, char *res_out, size_t res_cap,
    uint32_t *min_uv_out, uint32_t *max_uv_out)
{
	if (reg_node < 0) {
		return false;
	}
	char name_buf[32];
	name_buf[0] = '\0';

	/* 1. Downstream Android DT: qcom,resource-name on regulator node or its parent. */
	const char *rname = nami_fdt_get_string(reg_node, "qcom,resource-name");
	nami_fdt_node_t par = nami_fdt_parent(reg_node);
	if ((rname == NULL || rname[0] == '\0') && par >= 0) {
		rname = nami_fdt_get_string(par, "qcom,resource-name");
	}
	if (rname != NULL && rname[0] != '\0') {
		copy_cstr(name_buf, sizeof(name_buf), rname);
	} else if (par >= 0) {
		/* 2. Upstream Linux DT: parent has qcom,pmic-id ("a", "c", ...) and child is ldoN/smpsN/bob. */
		const char *pmic_id = nami_fdt_get_string(par, "qcom,pmic-id");
		const char *nname = nami_fdt_node_name(reg_node);
		if (pmic_id != NULL && pmic_id[0] != '\0' && pmic_id[1] == '\0' && nname != NULL) {
			const char *pfx = NULL;
			const char *num = NULL;
			if (strncmp(nname, "ldo", 3) == 0 && nname[3] >= '0' && nname[3] <= '9') {
				pfx = "ldo";
				num = nname + 3;
			} else if (strncmp(nname, "smps", 4) == 0 && nname[4] >= '0' && nname[4] <= '9') {
				pfx = "smp";
				num = nname + 4;
			} else if (strcmp(nname, "bob") == 0) {
				pfx = "bob";
				num = "1";
			} else if (strncmp(nname, "bob", 3) == 0 && nname[3] >= '0' && nname[3] <= '9') {
				pfx = "bob";
				num = nname + 3;
			}
			if (pfx != NULL && num != NULL) {
				size_t pos = 0;
				while (pfx[pos] != '\0' && pos + 1 < sizeof(name_buf)) {
					name_buf[pos] = pfx[pos];
					pos++;
				}
				if (pos + 1 < sizeof(name_buf)) {
					name_buf[pos++] = pmic_id[0];
				}
				while (*num >= '0' && *num <= '9' && pos + 1 < sizeof(name_buf)) {
					name_buf[pos++] = *num++;
				}
				name_buf[pos] = '\0';
			}
		}
	}

	if (name_buf[0] == '\0') {
		return false;
	}
	if (res_out != NULL && res_cap > 0) {
		copy_cstr(res_out, res_cap, name_buf);
	}

	uint32_t min_uv = 0, max_uv = 0, init_uv = 0;
	bool has_min = nami_fdt_get_u32(reg_node, "regulator-min-microvolt", &min_uv);
	bool has_max = nami_fdt_get_u32(reg_node, "regulator-max-microvolt", &max_uv);
	if (!has_min && !has_max && nami_fdt_get_u32(reg_node, "qcom,init-voltage", &init_uv)) {
		min_uv = init_uv;
		max_uv = init_uv;
	} else {
		if (!has_min) {
			min_uv = max_uv;
		}
		if (!has_max) {
			max_uv = min_uv;
		}
	}
	if (min_uv_out != NULL) {
		*min_uv_out = min_uv;
	}
	if (max_uv_out != NULL) {
		*max_uv_out = max_uv;
	}
	return true;
}

bool
nami_fdt_get_regulator(nami_fdt_node_t node, const char *supply_prop,
    char *res_out, size_t res_cap, uint32_t *min_uv_out, uint32_t *max_uv_out)
{
	if (!g_fdt_valid || node < 0 || supply_prop == NULL) {
		return false;
	}
	uint32_t ph = 0;
	if (!nami_fdt_get_u32(node, supply_prop, &ph)) {
		return false;
	}
	nami_fdt_node_t reg_node = nami_fdt_find_phandle(ph);
	if (reg_node < 0) {
		return false;
	}
	return fdt_extract_regulator_node(reg_node, res_out, res_cap, min_uv_out, max_uv_out);
}

bool
nami_fdt_find_regulator(const char *res_name, uint32_t *min_uv_out, uint32_t *max_uv_out)
{
	if (!g_fdt_valid || res_name == NULL || res_name[0] == '\0') {
		return false;
	}
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		/* Only consider leaf regulator nodes (have min/max uV or init-voltage). */
		uint32_t tmp = 0;
		if (!nami_fdt_get_u32(n, "regulator-min-microvolt", &tmp) &&
		    !nami_fdt_get_u32(n, "regulator-max-microvolt", &tmp) &&
		    !nami_fdt_get_u32(n, "qcom,init-voltage", &tmp)) {
			continue;
		}
		char found[32];
		uint32_t min_uv = 0, max_uv = 0;
		if (fdt_extract_regulator_node(n, found, sizeof(found), &min_uv, &max_uv) &&
		    strcmp(found, res_name) == 0) {
			if (min_uv_out != NULL) {
				*min_uv_out = min_uv;
			}
			if (max_uv_out != NULL) {
				*max_uv_out = max_uv;
			}
			return true;
		}
	}
	return false;
}

/* =========================================================================
 * SYS-11 Board Schema Resolvers (NAMI_PA_* / NAMI_IRQ_* / NAMI_STREAM_*)
 * ========================================================================= */
#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)

/* Find N-th smallest PA across nodes matching a predicate. */
typedef bool (*node_match_fn)(nami_fdt_node_t node, const void *ctx);

static bool
find_nth_pa_by_addr(node_match_fn match, const void *ctx, uint32_t reg_idx, uint32_t nth, uint64_t *out_pa)
{
	uint64_t hits[16];
	uint32_t nhits = 0;
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !match(n, ctx)) {
			continue;
		}
		uint64_t pa = 0;
		if (!nami_fdt_get_reg(n, reg_idx, &pa, NULL)) {
			continue;
		}
		bool dup = false;
		for (uint32_t i = 0; i < nhits; i++) {
			if (hits[i] == pa) {
				dup = true;
				break;
			}
		}
		if (!dup && nhits < 16U) {
			hits[nhits++] = pa;
		}
	}
	if (nth >= nhits) {
		return false;
	}
	/* Insertion sort hits ascending so nth is deterministic regardless of DT order. */
	for (uint32_t i = 1U; i < nhits; i++) {
		uint64_t v = hits[i];
		uint32_t j = i;
		while (j > 0 && hits[j - 1U] > v) {
			hits[j] = hits[j - 1U];
			j--;
		}
		hits[j] = v;
	}
	*out_pa = hits[nth];
	return true;
}

static bool
match_compat_exact(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_is_compatible(n, (const char *)ctx);
}

static bool
match_compat_prefix(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_compatible_has_prefix(n, (const char *)ctx);
}

static bool
match_compat_substr(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_compatible_contains(n, (const char *)ctx);
}

static bool
match_name_prefix(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_name_has_prefix(n, (const char *)ctx);
}

static bool
match_pinctrl_main(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_compatible_contains(n, "-pinctrl") &&
	       !nami_fdt_node_compatible_contains(n, "lpi-pinctrl") &&
	       !nami_fdt_node_compatible_contains(n, "cdc-pinctrl");
}

static bool
match_pdc(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_compatible_contains(n, "-pdc") ||
	       nami_fdt_node_is_compatible(n, "qcom,pdc");
}

static bool
match_csiphy(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_is_compatible(n, "qcom,csiphy") ||
	       nami_fdt_node_name_has_prefix(n, "qcom,csiphy@");
}

static bool
match_llcc_ctrl(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_compatible_has_prefix(n, "qcom,llcc-") &&
	       !nami_fdt_node_compatible_contains(n, "pmu") &&
	       !nami_fdt_node_compatible_contains(n, "edac");
}

static bool
resolve_reg_by_compat(const char *compat, uint32_t reg_idx, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_reg(n, reg_idx, out_pa, NULL);
}

static bool
resolve_reg_by_name_prefix(const char *prefix, uint32_t reg_idx, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, prefix);
	return (n >= 0) && nami_fdt_get_reg(n, reg_idx, out_pa, NULL);
}

static bool
resolve_regname_by_compat(const char *compat, const char *rname, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_reg_by_name(n, rname, out_pa, NULL);
}

static bool
resolve_mem_by_compat_or_name(const char *key, const char *prop, bool want_size, uint64_t *out_val)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, key);
	if (n < 0) {
		n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, key);
	}
	if (n < 0) {
		return false;
	}
	uint64_t pa = 0, sz = 0;
	if (!nami_fdt_get_memory_region(n, prop, 0U, &pa, &sz)) {
		return false;
	}
	*out_val = want_size ? sz : pa;
	return true;
}

static bool
resolve_parent_reg(const char *child_compat, const char *required_parent_compat, uint64_t *out_pa)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, child_compat)) {
			continue;
		}
		nami_fdt_node_t par = nami_fdt_parent(n);
		if (par < 0 || !nami_fdt_node_enabled(par)) {
			continue;
		}
		if (required_parent_compat != NULL &&
		    !nami_fdt_node_is_compatible(par, required_parent_compat)) {
			continue;
		}
		if (nami_fdt_get_reg(par, 0U, out_pa, NULL)) {
			return true;
		}
	}
	return false;
}

static nami_fdt_node_t
find_compat_with_label(const char *compat, const char *label)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, compat)) {
			continue;
		}
		const char *lbl = nami_fdt_get_string(n, "label");
		if (lbl != NULL && strcmp(lbl, label) == 0) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static bool
resolve_lmh_cdev(const char *cdev_name, uint32_t fallback_idx, uint64_t *out_pa)
{
	nami_fdt_node_t cdev = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, cdev_name);
	if (cdev >= 0) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32_index(cdev, "cooling-device", 0U, &ph)) {
			nami_fdt_node_t lmh = nami_fdt_find_phandle(ph);
			if (lmh >= 0 && nami_fdt_get_reg(lmh, 0U, out_pa, NULL)) {
				return true;
			}
		}
	}
	/* Fallback: N-th qcom,lmh-cpu-vdd in DT order. */
	uint32_t idx = 0;
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,lmh-cpu-vdd");
	     n >= 0; n = nami_fdt_find_compatible(n, "qcom,lmh-cpu-vdd")) {
		if (idx == fallback_idx) {
			return nami_fdt_get_reg(n, 0U, out_pa, NULL);
		}
		idx++;
	}
	return false;
}

bool
nami_fdt_resolve_pa(nami_pa_id_t id, uint64_t *out_pa)
{
	if (!g_fdt_valid || out_pa == NULL) {
		return false;
	}
	uint64_t val = 0;
	bool ok = false;

	switch (id) {
	case NAMI_PA_SMEM:
		ok = resolve_mem_by_compat_or_name("qcom,smem", "memory-region", false, &val);
		break;
	case NAMI_PA_SMEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,smem", "memory-region", true, &val);
		break;
	case NAMI_PA_TCSR_MUTEX: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smem");
		ok = (n >= 0) && nami_fdt_get_hwlock(n, 0U, &val, NULL);
		break;
	}
	case NAMI_PA_SMEM_LOCK: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smem");
		ok = (n >= 0) && nami_fdt_get_hwlock(n, 0U, NULL, &val);
		break;
	}
	case NAMI_PA_APPS_SMMU:
		ok = resolve_reg_by_name_prefix("apps-smmu@", 0U, &val);
		break;
	case NAMI_PA_AOSS_QMP:
		ok = resolve_reg_by_compat("qcom,qmp-mbox", 0U, &val);
		break;
	case NAMI_PA_IPCC:
		ok = resolve_reg_by_compat("qcom,ipcc", 0U, &val);
		break;
	case NAMI_PA_TSENS0_TM:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,tsens", 1U, 0U, &val);
		break;
	case NAMI_PA_TSENS1_TM:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,tsens", 1U, 1U, &val);
		break;
	case NAMI_PA_GPU:
		ok = resolve_reg_by_compat("qcom,kgsl-3d0", 0U, &val);
		break;
	case NAMI_PA_GPU_RSCC:
		ok = resolve_regname_by_compat("qcom,kgsl-3d0", "rscc", &val);
		break;
	case NAMI_PA_GPUCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "gpucc", 0U, 0U, &val);
		break;
	case NAMI_PA_GPU_SMMU:
		ok = resolve_reg_by_name_prefix("kgsl-smmu@", 0U, &val);
		break;
	case NAMI_PA_GPU_ZAP:
		ok = resolve_reg_by_name_prefix("pil_gpu_region", 0U, &val);
		break;
	case NAMI_PA_KREGISTRY:
		ok = resolve_reg_by_name_prefix("kregistry_mem", 0U, &val);
		break;
	case NAMI_PA_ADSP_MEM:
		ok = resolve_mem_by_compat_or_name("qcom,lpass@", "memory-region", false, &val);
		break;
	case NAMI_PA_ADSP_MEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,lpass@", "memory-region", true, &val);
		break;
	case NAMI_PA_MPSS_MEM:
		ok = resolve_mem_by_compat_or_name("qcom,mss@", "memory-region", false, &val);
		break;
	case NAMI_PA_MPSS_MEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,mss@", "memory-region", true, &val);
		break;
	case NAMI_PA_WLAN_MSA:
		ok = resolve_mem_by_compat_or_name("qcom,icnss", "qcom,wlan-msa-fixed-region", false, &val);
		break;
	case NAMI_PA_WLAN_WCSS:
		ok = resolve_reg_by_compat("qcom,icnss", 0U, &val);
		break;
	case NAMI_PA_QUP0_WRAPPER:
		ok = find_nth_pa_by_addr(match_compat_exact, "qcom,qupv3-geni-se", 0U, 0U, &val);
		break;
	case NAMI_PA_BT_UART_SE:
		ok = resolve_reg_by_compat("qcom,msm-geni-serial-hs", 0U, &val);
		break;
	case NAMI_PA_HAPTICS_SE:
		ok = resolve_parent_reg("ti,drv2624", NULL, &val);
		break;
	case NAMI_PA_GCC:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,gcc-", 0U, 0U, &val);
		break;
	case NAMI_PA_CAMCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "camcc", 0U, 0U, &val);
		break;
	case NAMI_PA_SPMI_CORE:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "core", &val);
		break;
	case NAMI_PA_SPMI_CHNLS:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "chnls", &val);
		break;
	case NAMI_PA_SPMI_OBS:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "obsrvr", &val);
		break;
	case NAMI_PA_SPMI_INTR:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "intr", &val);
		break;
	case NAMI_PA_SPMI_CNFG:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "cnfg", &val);
		break;
	case NAMI_PA_TLMM:
		ok = find_nth_pa_by_addr(match_pinctrl_main, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CMD_DB:
		ok = resolve_reg_by_compat("qcom,cmd-db", 0U, &val) ||
		     resolve_reg_by_name_prefix("cmd_db", 0U, &val);
		break;
	case NAMI_PA_RPMH_RSC: {
		/* Prefer APPS RSC (label "apps_rsc" or drv-2 reg-name); fallback to reg[0]. */
		nami_fdt_node_t n = find_compat_with_label("qcom,rpmh-rsc", "apps_rsc");
		if (n >= 0) {
			ok = nami_fdt_get_reg_by_name(n, "drv-2", &val, NULL) ||
			     nami_fdt_get_reg(n, 0U, &val, NULL);
		}
		if (!ok) {
			for (n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,rpmh-rsc");
			     n >= 0; n = nami_fdt_find_compatible(n, "qcom,rpmh-rsc")) {
				if (nami_fdt_get_reg_by_name(n, "drv-2", &val, NULL)) {
					ok = true;
					break;
				}
			}
		}
		if (!ok) {
			ok = resolve_reg_by_compat("qcom,rpmh-rsc", 0U, &val);
		}
		break;
	}
	case NAMI_PA_PDC:
		ok = find_nth_pa_by_addr(match_pdc, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CPUFREQ_SILVER:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 0U, &val);
		break;
	case NAMI_PA_CPUFREQ_GOLD:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 1U, &val);
		break;
	case NAMI_PA_CPUFREQ_PRIME:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 2U, &val);
		break;
	case NAMI_PA_LMH_SILVER:
		ok = resolve_lmh_cdev("lmh_cpu0_cdev", 0U, &val);
		break;
	case NAMI_PA_LMH_GOLD:
		ok = resolve_lmh_cdev("lmh_cpu6_cdev", 1U, &val);
		break;
	case NAMI_PA_UFS_PHY:
		ok = resolve_reg_by_name_prefix("ufsphy_mem@", 0U, &val);
		break;
	case NAMI_PA_KLOG_LL:
		ok = resolve_reg_by_name_prefix("alt_ramoops_region", 0U, &val);
		break;
	case NAMI_PA_USB_DWC3:
		ok = resolve_reg_by_compat("snps,dwc3", 0U, &val) ||
		     resolve_reg_by_compat("qcom,dwc-usb3-msm", 0U, &val);
		break;
	case NAMI_PA_USB_QUSB2:
		ok = resolve_reg_by_name_prefix("qusb@", 0U, &val) ||
		     resolve_regname_by_compat("qcom,usb-hsphy-snps-femto", "eud_enable_reg", &val) ||
		     resolve_regname_by_compat("qcom,msm-eud", "eud_mode_mgr2", &val);
		break;
	case NAMI_PA_USB_HSPHY:
		ok = resolve_reg_by_name_prefix("hsphy@", 0U, &val);
		break;
	case NAMI_PA_USB_QMP:
		ok = resolve_reg_by_name_prefix("ssphy@", 0U, &val);
		break;
	case NAMI_PA_IPA_REG: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,ipa");
		if (n >= 0) {
			if (nami_fdt_get_reg_by_name(n, "ipa-shared", &val, NULL)) {
				ok = true;
			} else {
				uint64_t base = 0, sz = 0;
				if (nami_fdt_get_reg_by_name(n, "ipa-base", &base, &sz)) {
					val = (sz >= 0x50000ULL) ? (base + 0x40000ULL) : base;
					ok = true;
				}
			}
		}
		break;
	}
	case NAMI_PA_IPA_GSI:
		ok = resolve_regname_by_compat("qcom,ipa", "gsi-base", &val) ||
		     resolve_regname_by_compat("qcom,ipa", "gsi", &val);
		break;
	case NAMI_PA_IPA_FW_MEM:
		ok = resolve_reg_by_name_prefix("pil_ipa_fw_", 0U, &val);
		break;
	case NAMI_PA_LLCC:
		ok = find_nth_pa_by_addr(match_llcc_ctrl, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_LLCC_BCAST:
		ok = find_nth_pa_by_addr(match_llcc_ctrl, NULL, 1U, 0U, &val);
		break;
	case NAMI_PA_LPI_TLMM: {
		int depth = 0;
		for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
		     n >= 0; n = nami_fdt_next_node(n, &depth)) {
			if (!nami_fdt_node_enabled(n) ||
			    !nami_fdt_node_compatible_contains(n, "lpi-pinctrl")) {
				continue;
			}
			uint32_t reg0 = 0;
			if (nami_fdt_get_reg(n, 0U, &val, NULL) ||
			    nami_fdt_get_reg_raw(n, 0U, &val, NULL)) {
				ok = (val != 0);
				break;
			}
			if (nami_fdt_get_u32_index(n, "reg", 0U, &reg0) && reg0 != 0U) {
				val = (uint64_t)reg0;
				ok = true;
				break;
			}
		}
		break;
	}
	case NAMI_PA_MIC_SE:
		ok = resolve_parent_reg("realtek,rt5514", "qcom,i2c-geni", &val) ||
		     resolve_parent_reg("st,st21nfc", "qcom,i2c-geni", &val);
		break;
	case NAMI_PA_TOUCH_SE:
		ok = resolve_parent_reg("sec,sec_ts", NULL, &val);
		break;
	case NAMI_PA_APSS_WDT:
		ok = resolve_reg_by_compat("qcom,msm-watchdog", 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_prefix, "qcom,kpss-wdt", 0U, 0U, &val);
		break;
	case NAMI_PA_PS_HOLD:
		ok = resolve_reg_by_compat("qcom,pshold", 0U, &val);
		break;
	case NAMI_PA_IMEM_REASON:
		ok = resolve_reg_by_compat("qcom,msm-imem-restart_reason", 0U, &val);
		break;
	case NAMI_PA_BC_TIMER_CTL:
		ok = resolve_reg_by_compat("arm,armv7-timer-mem", 0U, &val);
		break;
	case NAMI_PA_SPLASH_FB:
		ok = resolve_reg_by_name_prefix("cont_splash_region", 0U, &val);
		break;
	case NAMI_PA_MDSS:
		ok = resolve_reg_by_compat("qcom,sde-kms", 0U, &val) ||
		     resolve_reg_by_compat("qcom,mdss", 0U, &val);
		break;
	case NAMI_PA_DSI0:
		ok = resolve_reg_by_compat("qcom,mdss-dsi-ctrl", 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_prefix, "qcom,dsi-ctrl-hw", 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_IFE_LITE:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,vfe-lite", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,ife-lite@", 0U, &val);
		break;
	case NAMI_PA_CAM_CSID_LITE:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,csid-lite", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,csid-lite@", 0U, &val);
		break;
	case NAMI_PA_CAM_CSIPHY0:
		ok = find_nth_pa_by_addr(match_csiphy, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_REFGEN:
		ok = find_nth_pa_by_addr(match_compat_substr, "refgen", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,refgen@", 0U, &val);
		break;
	case NAMI_PA_CAM_ICP_SIERRA:
		ok = resolve_regname_by_compat("qcom,cam-a5", "a5_sierra", &val) ||
		     resolve_reg_by_name_prefix("qcom,a5@", 0U, &val);
		break;
	case NAMI_PA_CAM_ICP_CPAS:
		ok = resolve_reg_by_compat("qcom,cam-cpas", 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,cam-cpas@", 0U, &val);
		break;
	case NAMI_PA_VENUS_CORE:
		ok = resolve_reg_by_compat("qcom,msm-vidc", 0U, &val);
		break;
	case NAMI_PA_VENUS_VCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "videocc", 0U, 0U, &val);
		break;
	case NAMI_PA_VENUS_TBU:
		ok = resolve_reg_by_name_prefix("apps-smmu@", 1U, &val);
		break;
	case NAMI_PA_VENUS_FW_MEM:
		ok = resolve_reg_by_name_prefix("pil_video_region", 0U, &val);
		break;
	case NAMI_PA_EFUSE: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qfprom");
		if (n < 0) {
			n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qfprom@");
		}
		if (n >= 0) {
			uint64_t base = 0, sz = 0;
			if (nami_fdt_get_reg(n, 0U, &base, &sz)) {
				/*
				 * Downstream QCOM FDT exposes raw+corrected QFPROM (size 0x7000)
				 * with corrected video fuse `iris@6008` at +0x6000; upstream FDT
				 * exposes corrected QFPROM directly (size <= 0x4000).
				 */
				uint64_t page_off = 0;
				bool found_iris = false;
				for (nami_fdt_node_t ch = nami_fdt_first_child(n);
				     ch >= 0; ch = nami_fdt_next_sibling(ch)) {
					if (nami_fdt_node_name_has_prefix(ch, "iris@")) {
						uint64_t coff = 0;
						if (nami_fdt_get_child_addr(ch, 0U, &coff)) {
							page_off = coff & ~0xfffULL;
							found_iris = true;
							break;
						}
					}
				}
				if (found_iris) {
					val = base + page_off;
				} else if (sz >= 0x7000ULL) {
					val = base + 0x6000ULL;
				} else {
					val = base;
				}
				ok = true;
			}
		}
		break;
	}
	default:
		/* Board-pack-only keys (NamiOS carve-outs, TLMM tiles, rpmh_dict). */
		return false;
	}

	if (ok && val != 0) {
		*out_pa = val;
		return true;
	}
	return false;
}

static bool
resolve_irq_by_compat(const char *compat, uint32_t idx, uint32_t *out_intid)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_irq(n, idx, out_intid);
}

static bool
resolve_irq_by_match(node_match_fn match, const void *ctx, uint32_t idx, uint32_t *out_intid)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !match(n, ctx)) {
			continue;
		}
		if (nami_fdt_get_irq(n, idx, out_intid)) {
			return true;
		}
	}
	return false;
}

bool
nami_fdt_resolve_irq(nami_irq_id_t id, uint32_t *out_intid)
{
	if (!g_fdt_valid || out_intid == NULL) {
		return false;
	}
	uint32_t val = 0;
	bool ok = false;

	switch (id) {
	case NAMI_IRQ_APSS_WDT:
		ok = resolve_irq_by_compat("qcom,msm-watchdog", 0U, &val) ||
		     resolve_irq_by_match(match_compat_prefix, "qcom,kpss-wdt", 0U, &val);
		break;
	case NAMI_IRQ_BC_TIMER: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "arm,armv7-timer-mem");
		if (n >= 0) {
			ok = nami_fdt_get_irq(n, 0U, &val);
			if (!ok) {
				for (nami_fdt_node_t ch = nami_fdt_first_child(n);
				     ch >= 0; ch = nami_fdt_next_sibling(ch)) {
					if (nami_fdt_node_enabled(ch) && nami_fdt_get_irq(ch, 0U, &val)) {
						ok = true;
						break;
					}
				}
			}
		}
		break;
	}
	case NAMI_IRQ_MDSS:
		ok = resolve_irq_by_compat("qcom,sde-kms", 0U, &val) ||
		     resolve_irq_by_compat("qcom,mdss", 0U, &val);
		break;
	case NAMI_IRQ_TOUCH:
		ok = resolve_irq_by_match(match_pinctrl_main, NULL, 0U, &val);
		break;
	case NAMI_IRQ_IPCC:
		ok = resolve_irq_by_compat("qcom,ipcc", 0U, &val);
		break;
	case NAMI_IRQ_USB_DWC3:
		ok = resolve_irq_by_compat("snps,dwc3", 0U, &val);
		break;
	case NAMI_IRQ_UFS:
		ok = resolve_irq_by_compat("qcom,ufshc", 0U, &val) ||
		     resolve_irq_by_match(match_name_prefix, "ufshc@", 0U, &val);
		break;
	case NAMI_IRQ_GPU:
		ok = resolve_irq_by_compat("qcom,kgsl-3d0", 0U, &val);
		break;
	case NAMI_IRQ_IPA_GSI: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,ipa");
		if (n >= 0) {
			ok = nami_fdt_get_irq_by_name(n, "gsi-irq", &val) ||
			     nami_fdt_get_irq_by_name(n, "gsi", &val);
		}
		break;
	}
	case NAMI_IRQ_CAM_ICP:
		ok = resolve_irq_by_compat("qcom,cam-a5", 0U, &val) ||
		     resolve_irq_by_match(match_name_prefix, "qcom,a5@", 0U, &val);
		break;
	case NAMI_IRQ_PMIC:
		ok = resolve_irq_by_compat("qcom,spmi-pmic-arb", 0U, &val);
		break;
	case NAMI_IRQ_BT_UART:
		ok = resolve_irq_by_compat("qcom,msm-geni-serial-hs", 0U, &val);
		break;
	case NAMI_IRQ_WLAN_CE0:  ok = resolve_irq_by_compat("qcom,icnss",  0U, &val); break;
	case NAMI_IRQ_WLAN_CE1:  ok = resolve_irq_by_compat("qcom,icnss",  1U, &val); break;
	case NAMI_IRQ_WLAN_CE2:  ok = resolve_irq_by_compat("qcom,icnss",  2U, &val); break;
	case NAMI_IRQ_WLAN_CE3:  ok = resolve_irq_by_compat("qcom,icnss",  3U, &val); break;
	case NAMI_IRQ_WLAN_CE4:  ok = resolve_irq_by_compat("qcom,icnss",  4U, &val); break;
	case NAMI_IRQ_WLAN_CE5:  ok = resolve_irq_by_compat("qcom,icnss",  5U, &val); break;
	case NAMI_IRQ_WLAN_CE6:  ok = resolve_irq_by_compat("qcom,icnss",  6U, &val); break;
	case NAMI_IRQ_WLAN_CE7:  ok = resolve_irq_by_compat("qcom,icnss",  7U, &val); break;
	case NAMI_IRQ_WLAN_CE8:  ok = resolve_irq_by_compat("qcom,icnss",  8U, &val); break;
	case NAMI_IRQ_WLAN_CE9:  ok = resolve_irq_by_compat("qcom,icnss",  9U, &val); break;
	case NAMI_IRQ_WLAN_CE10: ok = resolve_irq_by_compat("qcom,icnss", 10U, &val); break;
	case NAMI_IRQ_WLAN_CE11: ok = resolve_irq_by_compat("qcom,icnss", 11U, &val); break;
	default:
		return false;
	}

	if (ok && val != 0) {
		*out_intid = val;
		return true;
	}
	return false;
}

static bool
resolve_iommu_by_compat(const char *compat, uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_iommu(n, idx, out_sid, out_mask, NULL);
}

static bool
resolve_iommu_by_name_prefix(const char *prefix, uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, prefix);
	return (n >= 0) && nami_fdt_get_iommu(n, idx, out_sid, out_mask, NULL);
}

static bool
resolve_icp_stream(uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = find_compat_with_label("qcom,msm-cam-smmu-cb", "icp");
	if (n < 0) {
		return resolve_iommu_by_name_prefix("qcom,a5@", idx, out_sid, out_mask);
	}
	/*
	 * Deduplicate SMR-equivalent entries (where (sid & ~mask, mask) matches an
	 * earlier entry — e.g. <0x1300 0x20> and <0x1320 0x20> on SM7250).
	 */
	uint32_t sids[16], masks[16];
	uint32_t uniq = 0;
	uint32_t cnt = nami_fdt_get_iommu_count(n);
	for (uint32_t i = 0; i < cnt && uniq < 16U; i++) {
		uint32_t s = 0, m = 0;
		if (!nami_fdt_get_iommu(n, i, &s, &m, NULL)) {
			break;
		}
		uint32_t canon = s & ~m;
		bool dup = false;
		for (uint32_t j = 0; j < uniq; j++) {
			if ((sids[j] & ~masks[j]) == canon && masks[j] == m) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			sids[uniq] = canon;
			masks[uniq] = m;
			uniq++;
		}
	}
	if (idx >= uniq) {
		return false;
	}
	*out_sid = sids[idx];
	*out_mask = masks[idx];
	return true;
}

static bool
resolve_venus_ns_stream(uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = find_compat_with_label("qcom,msm-vidc,context-bank", "venus_ns");
	if (n < 0) {
		return resolve_iommu_by_compat("qcom,msm-vidc", idx, out_sid, out_mask);
	}
	/*
	 * Expand compact masked entries (e.g. <0x1380 0x60> -> 0x1380, 0x13a0, 0x13c0, 0x13e0)
	 * into individual SMR stream IDs, matching sweet_venus.c's 5-slot table.
	 */
	uint32_t sids[16], masks[16];
	uint32_t out_n = 0;
	uint32_t cnt = nami_fdt_get_iommu_count(n);
	for (uint32_t i = 0; i < cnt && out_n < 16U; i++) {
		uint32_t s = 0, m = 0;
		if (!nami_fdt_get_iommu(n, i, &s, &m, NULL)) {
			break;
		}
		uint32_t bits[4];
		uint32_t nbits = 0;
		for (uint32_t b = 0; b < 32U && nbits <= 3U; b++) {
			if ((m & (1U << b)) != 0U) {
				bits[nbits++] = 1U << b;
			}
		}
		if (nbits > 0U && nbits <= 3U) {
			uint32_t base = s & ~m;
			uint32_t combos = 1U << nbits;
			for (uint32_t c = 0; c < combos && out_n < 16U; c++) {
				uint32_t v = base;
				for (uint32_t k = 0; k < nbits; k++) {
					if ((c & (1U << k)) != 0U) {
						v |= bits[k];
					}
				}
				sids[out_n] = v;
				masks[out_n] = 0U;
				out_n++;
			}
		} else {
			sids[out_n] = s;
			masks[out_n] = m;
			out_n++;
		}
	}
	if (idx >= out_n) {
		return false;
	}
	*out_sid = sids[idx];
	*out_mask = masks[idx];
	return true;
}

bool
nami_fdt_resolve_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask)
{
	if (!g_fdt_valid || out_sid == NULL || out_mask == NULL) {
		return false;
	}
	uint32_t sid = 0, mask = 0;
	bool ok = false;

	switch (id) {
	case NAMI_STREAM_IPA_AP:
		ok = resolve_iommu_by_compat("qcom,ipa-smmu-ap-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,ipa", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_IPA_UC:
		ok = resolve_iommu_by_compat("qcom,ipa-smmu-uc-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,ipa", 1U, &sid, &mask);
		break;
	case NAMI_STREAM_WLAN:
		ok = resolve_iommu_by_compat("qcom,icnss", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_USB_DWC3:
		ok = resolve_iommu_by_compat("qcom,dwc-usb3-msm", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("snps,dwc3", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_AUDIO:
		ok = resolve_iommu_by_compat("qcom,msm-audio-ion", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB0:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb10", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB1:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb11", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB2:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb12", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_CAM_IFE: {
		nami_fdt_node_t n = find_compat_with_label("qcom,msm-cam-smmu-cb", "ife");
		if (n >= 0 && nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL)) {
			/* Canonicalize sid by clearing masked bits (e.g. 0x900/0x5e0 -> 0x800/0x5e0). */
			sid &= ~mask;
			ok = true;
		} else {
			ok = resolve_iommu_by_name_prefix("qcom,ife-lite@", 0U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_CAM_ICP0: ok = resolve_icp_stream(0U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP1: ok = resolve_icp_stream(1U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP2: ok = resolve_icp_stream(2U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP3: ok = resolve_icp_stream(3U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP4: ok = resolve_icp_stream(4U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP5: ok = resolve_icp_stream(5U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP6: ok = resolve_icp_stream(6U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP7: ok = resolve_icp_stream(7U, &sid, &mask); break;
	case NAMI_STREAM_VENUS0:   ok = resolve_venus_ns_stream(0U, &sid, &mask); break;
	case NAMI_STREAM_VENUS1:   ok = resolve_venus_ns_stream(1U, &sid, &mask); break;
	case NAMI_STREAM_VENUS2:   ok = resolve_venus_ns_stream(2U, &sid, &mask); break;
	case NAMI_STREAM_VENUS3:   ok = resolve_venus_ns_stream(3U, &sid, &mask); break;
	case NAMI_STREAM_VENUS4:   ok = resolve_venus_ns_stream(4U, &sid, &mask); break;
	case NAMI_STREAM_VENUS_NP: {
		nami_fdt_node_t n = find_compat_with_label("qcom,msm-vidc,context-bank", "venus_sec_non_pixel");
		if (n >= 0) {
			ok = nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL);
		} else {
			ok = resolve_iommu_by_compat("qcom,msm-vidc", 5U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_GPU_USER: {
		nami_fdt_node_t n = find_compat_with_label("qcom,smmu-kgsl-cb", "gfx3d_user");
		if (n >= 0) {
			ok = nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL);
		} else {
			ok = resolve_iommu_by_compat("qcom,kgsl-3d0", 0U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_GMU_KERNEL:
		ok = resolve_iommu_by_compat("qcom,smmu-gmu-kernel-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,kgsl-3d0", 1U, &sid, &mask);
		break;
	case NAMI_STREAM_GMU_AUX:
		ok = resolve_iommu_by_compat("qcom,smmu-gmu-user-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,kgsl-3d0", 2U, &sid, &mask);
		break;
	default:
		return false;
	}

	if (ok) {
		*out_sid = sid;
		*out_mask = mask;
		return true;
	}
	return false;
}
#endif /* KERNEL || NAMI_FDT_WITH_BOARD_SCHEMA */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
