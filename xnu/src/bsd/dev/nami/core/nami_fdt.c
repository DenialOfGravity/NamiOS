/*
 * nami_fdt.c — Self-contained vendor-neutral read-only Linux FDT parser (SYS-13, SYS-19).
 *
 * Compiles both in XNU (bsd/dev/nami/core/) and standalone on host for unit tests.
 * Zero heap allocation: uses bounded static tables indexed once at boot.
 * Vendor-specific IRQ domains, regulator extractors, and board-key resolvers
 * register via nami_fdt_register_*() (and NAMI_FDT_EARLY_RESOLVER in XNU).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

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
#ifdef KERNEL
#include "nami_kext.h"
#endif

/* FDT specification constants (devicetree-spec v0.4) */
#define FDT_MAGIC       0xd00dfeedU
#define FDT_BEGIN_NODE  0x00000001U
#define FDT_END_NODE    0x00000002U
#define FDT_PROP        0x00000003U
#define FDT_NOP         0x00000004U
#define FDT_END         0x00000009U
#define FDT_HDR_SIZE    40U

#define NAMI_FDT_MAX_DEPTH      32
#define NAMI_FDT_PHANDLE_CAP    4096
#define NAMI_FDT_NODE_CAP       8192
#define NAMI_FDT_MODEL_MAX      128
#define NAMI_FDT_MAX_RESOLVERS  8

struct fdt_phandle_ent {
	uint32_t phandle;
	int32_t  node_off;
};

struct fdt_node_ent {
	int32_t node_off;
	int32_t parent_off;
};

struct fdt_irq_domain_ent {
	const char            *name;
	nami_fdt_irq_domain_fn fn;
};

struct fdt_reg_resolver_ent {
	const char                     *name;
	nami_fdt_regulator_resolver_fn  fn;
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
static bool g_fdt_psci_hvc = false;

static struct fdt_phandle_ent g_phandles[NAMI_FDT_PHANDLE_CAP];
static uint32_t g_phandle_count = 0;
static bool     g_phandle_overflow = false;

static struct fdt_node_ent g_nodes[NAMI_FDT_NODE_CAP];
static uint32_t g_node_count = 0;
static bool     g_node_overflow = false;

/* Vendor extension registries (lockless append-only, bounded static tables). */
static struct fdt_irq_domain_ent   g_irq_domains[NAMI_FDT_MAX_RESOLVERS];
static uint32_t                    g_irq_domain_count = 0;

static struct fdt_reg_resolver_ent g_reg_resolvers[NAMI_FDT_MAX_RESOLVERS];
static uint32_t                    g_reg_resolver_count = 0;

#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)
static const struct nami_fdt_soc_resolver *g_soc_resolvers[NAMI_FDT_MAX_RESOLVERS];
static uint32_t                            g_soc_resolver_count = 0;
#endif

#ifdef KERNEL
extern const struct nami_fdt_early_entry nami_fdt_early_start[]
    __SECTION_START_SYM(NAMI_FDT_EARLY_SEGMENT, NAMI_FDT_EARLY_SECTION);
extern const struct nami_fdt_early_entry nami_fdt_early_end[]
    __SECTION_END_SYM(NAMI_FDT_EARLY_SEGMENT, NAMI_FDT_EARLY_SECTION);

static bool g_early_resolvers_loaded = false;

static void
nami_fdt_load_early_resolvers(void)
{
	if (g_early_resolvers_loaded) {
		return;
	}
	g_early_resolvers_loaded = true;
	uintptr_t bytes = (uintptr_t)nami_fdt_early_end - (uintptr_t)nami_fdt_early_start;
	size_t n = bytes / sizeof(struct nami_fdt_early_entry);
	for (size_t i = 0; i < n; i++) {
		const struct nami_fdt_early_entry *e = &nami_fdt_early_start[i];
		if (e->register_fn != NULL) {
			e->register_fn();
		}
	}
	nami_kext_run_fdt_resolvers();
}
#endif /* KERNEL */

/* --- Vendor extension registration --- */

bool
nami_fdt_register_irq_domain(const char *name, nami_fdt_irq_domain_fn fn)
{
	if (fn == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_irq_domain_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_irq_domains[i].fn == fn) {
			return true;
		}
	}
	if (n >= NAMI_FDT_MAX_RESOLVERS) {
		return false;
	}
	g_irq_domains[n].name = name;
	g_irq_domains[n].fn = fn;
	__atomic_store_n(&g_irq_domain_count, n + 1U, __ATOMIC_RELEASE);
	return true;
}

bool
nami_fdt_register_regulator_resolver(const char *name, nami_fdt_regulator_resolver_fn fn)
{
	if (fn == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_reg_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_reg_resolvers[i].fn == fn) {
			return true;
		}
	}
	if (n >= NAMI_FDT_MAX_RESOLVERS) {
		return false;
	}
	g_reg_resolvers[n].name = name;
	g_reg_resolvers[n].fn = fn;
	__atomic_store_n(&g_reg_resolver_count, n + 1U, __ATOMIC_RELEASE);
	return true;
}

#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)
bool
nami_fdt_register_soc_resolver(const struct nami_fdt_soc_resolver *resolver)
{
	resolver = NAMI_ABI_ADOPT("nami_fdt_soc_resolver", resolver, NAMI_FDT_SOC_RESOLVER_ABI_VERSION);
	if (resolver == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_soc_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_soc_resolvers[i] == resolver) {
			return true;
		}
	}
	if (n >= NAMI_FDT_MAX_RESOLVERS) {
		return false;
	}
	g_soc_resolvers[n] = resolver;
	__atomic_store_n(&g_soc_resolver_count, n + 1U, __ATOMIC_RELEASE);
	return true;
}
#endif

#ifndef KERNEL
void
nami_fdt_clear_resolvers(void)
{
	__atomic_store_n(&g_irq_domain_count, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&g_reg_resolver_count, 0U, __ATOMIC_RELEASE);
#if defined(NAMI_FDT_WITH_BOARD_SCHEMA)
	__atomic_store_n(&g_soc_resolver_count, 0U, __ATOMIC_RELEASE);
#endif
}
#endif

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
	g_fdt_psci_hvc = false;
	g_phandle_count = 0;
	g_phandle_overflow = false;
	g_node_count = 0;
	g_node_overflow = false;
}

bool
nami_fdt_init_blob(const void *blob, size_t max_len)
{
#ifdef KERNEL
	nami_fdt_load_early_resolvers();
#endif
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

	/* Cache PSCI conduit method ("hvc" vs default "smc") for interrupt-safe PSCI callers. */
	nami_fdt_node_t psci = nami_fdt_find_path("/psci");
	if (psci != NAMI_FDT_NODE_INVALID) {
		const char *method = nami_fdt_get_string(psci, "method");
		if (method != NULL && strcmp(method, "hvc") == 0) {
			g_fdt_psci_hvc = true;
		}
	}
	return true;
}

#ifdef KERNEL
bool
nami_fdt_init_from_boot_args(const void *boot_args_ptr, bool vm_ready)
{
	nami_kext_early_init(boot_args_ptr);
	nami_fdt_load_early_resolvers();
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

bool
nami_fdt_psci_is_hvc(void)
{
	return g_fdt_valid && g_fdt_psci_hvc;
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
	/* the whole rest of the tree: a depth counter would stop at the end of start's own subtree */
	for (nami_fdt_node_t n = nami_fdt_next_node(start, NULL);
	     n >= 0; n = nami_fdt_next_node(n, NULL)) {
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
	/* the whole rest of the tree: a depth counter would stop at the end of start's own subtree */
	for (nami_fdt_node_t n = nami_fdt_next_node(start, NULL);
	     n >= 0; n = nami_fdt_next_node(n, NULL)) {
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

/* --- Interrupt translation (standard ARM GIC + registered vendor domains) --- */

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
decode_irq_spec(nami_fdt_node_t ic, const uint8_t *raw_cells, uint32_t icells, uint32_t *out_intid)
{
	if (icells == 0U || icells > 8U) {
		return false;
	}
	uint32_t cells[8];
	for (uint32_t i = 0; i < icells; i++) {
		cells[i] = rd_be32(raw_cells + i * 4U);
	}

	/* Consult registered vendor interrupt-domain translators first. */
	uint32_t n = __atomic_load_n(&g_irq_domain_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_irq_domains[i].fn != NULL &&
		    g_irq_domains[i].fn(ic, cells, icells, out_intid)) {
			return true;
		}
	}

	/* Standard ARM GIC 3-cell / GICv3 4-cell specifier: <type num flags [affinity]>. */
	if (icells == 3U || icells == 4U) {
		uint32_t type = cells[0];
		uint32_t num  = cells[1];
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
		if (type == 2U && num < 1024U) {
			/* GICv3.1 Extended SPI (GIC_ESPI) -> GIC INTID = 4096 + ESPI */
			*out_intid = 4096U + num;
			return true;
		}
		if (type == 3U && num < 64U) {
			/* GICv3.1 Extended PPI (GIC_EPPI) -> GIC INTID = 1056 + EPPI */
			*out_intid = 1056U + num;
			return true;
		}
		return false;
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

/* --- IOMMU stream IDs --- */

bool
nami_fdt_get_iommu(nami_fdt_node_t node, uint32_t index, uint32_t *out_sid, uint32_t *out_mask,
    nami_fdt_node_t *out_iommu)
{
	uint32_t len = 0;
	const uint8_t *v = (const uint8_t *)nami_fdt_get_prop(node, "iommus", &len);
	if (v == NULL || len < 8U) {
		return false;
	}
	uint32_t pos = 0;
	uint32_t cur = 0;
	while (pos + 4U <= len) {
		uint32_t iommu_ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t iommu = nami_fdt_find_phandle(iommu_ph);
		uint32_t nc = (iommu >= 0) ? ncells(iommu, "#iommu-cells", 2U) : 2U;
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
			if (out_iommu != NULL) {
				*out_iommu = iommu;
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
		uint32_t iommu_ph = rd_be32(v + pos);
		pos += 4U;
		nami_fdt_node_t iommu = nami_fdt_find_phandle(iommu_ph);
		uint32_t nc = (iommu >= 0) ? ncells(iommu, "#iommu-cells", 2U) : 2U;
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

/* --- Regulator helpers (registered vendor resolvers + generic DT fallback) --- */

static bool
fdt_extract_regulator_node(nami_fdt_node_t reg_node, bool require_bounds,
    char *res_out, size_t res_cap, uint32_t *min_uv_out, uint32_t *max_uv_out)
{
	if (reg_node < 0) {
		return false;
	}

	/* 1. Consult registered vendor regulator resolvers first. */
	uint32_t n = __atomic_load_n(&g_reg_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_reg_resolvers[i].fn != NULL &&
		    g_reg_resolvers[i].fn(reg_node, require_bounds, res_out, res_cap,
		        min_uv_out, max_uv_out)) {
			return true;
		}
	}

	/* 2. Generic devicetree regulator binding: regulator-name + regulator-{min,max}-microvolt. */
	uint32_t min_uv = 0, max_uv = 0;
	bool has_min = nami_fdt_get_u32(reg_node, "regulator-min-microvolt", &min_uv);
	bool has_max = nami_fdt_get_u32(reg_node, "regulator-max-microvolt", &max_uv);
	if (require_bounds && !has_min && !has_max) {
		return false;
	}

	const char *rname = nami_fdt_get_string(reg_node, "regulator-name");
	if (rname == NULL || rname[0] == '\0') {
		if (!has_min && !has_max) {
			return false;
		}
		rname = nami_fdt_node_name(reg_node);
		if (rname == NULL || rname[0] == '\0') {
			return false;
		}
	}
	if (res_out != NULL && res_cap > 0) {
		copy_cstr(res_out, res_cap, rname);
	}
	if (!has_min) {
		min_uv = max_uv;
	}
	if (!has_max) {
		max_uv = min_uv;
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
	return fdt_extract_regulator_node(reg_node, false, res_out, res_cap, min_uv_out, max_uv_out);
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
		char found[32];
		uint32_t min_uv = 0, max_uv = 0;
		if (fdt_extract_regulator_node(n, true, found, sizeof(found), &min_uv, &max_uv) &&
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
 * SYS-11 Board Schema Resolvers (vendor dispatch + generic ARM/DT fallback)
 * ========================================================================= */
#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)

bool
nami_fdt_resolve_pa(nami_pa_id_t id, uint64_t *out_pa)
{
	if (!g_fdt_valid || out_pa == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_soc_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		const struct nami_fdt_soc_resolver *r = g_soc_resolvers[i];
		uint64_t val = 0;
		if (r != NULL && r->resolve_pa != NULL && r->resolve_pa(id, &val) && val != 0) {
			*out_pa = val;
			return true;
		}
	}

	/* Generic standard ARM/DT fallbacks (active even when no vendor driver is linked). */
	uint64_t val = 0;
	bool ok = false;
	switch (id) {
	case NAMI_PA_BC_TIMER_CTL: {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "arm,armv7-timer-mem");
		ok = (node >= 0) && nami_fdt_get_reg(node, 0U, &val, NULL);
		break;
	}
	case NAMI_PA_SPLASH_FB: {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "simple-framebuffer");
		ok = (node >= 0) && nami_fdt_get_reg(node, 0U, &val, NULL);
		break;
	}
	case NAMI_PA_USB_DWC3: {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "snps,dwc3");
		ok = (node >= 0) && nami_fdt_get_reg(node, 0U, &val, NULL);
		break;
	}
	default:
		return false;
	}
	if (ok && val != 0) {
		*out_pa = val;
		return true;
	}
	return false;
}

bool
nami_fdt_resolve_irq(nami_irq_id_t id, uint32_t *out_intid)
{
	if (!g_fdt_valid || out_intid == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_soc_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		const struct nami_fdt_soc_resolver *r = g_soc_resolvers[i];
		uint32_t val = 0;
		if (r != NULL && r->resolve_irq != NULL && r->resolve_irq(id, &val) && val != 0) {
			*out_intid = val;
			return true;
		}
	}

	/* Generic standard ARM/DT fallbacks. */
	uint32_t val = 0;
	bool ok = false;
	switch (id) {
	case NAMI_IRQ_BC_TIMER: {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "arm,armv7-timer-mem");
		if (node >= 0) {
			ok = nami_fdt_get_irq(node, 0U, &val);
			if (!ok) {
				for (nami_fdt_node_t ch = nami_fdt_first_child(node);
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
	case NAMI_IRQ_USB_DWC3: {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "snps,dwc3");
		ok = (node >= 0) && nami_fdt_get_irq(node, 0U, &val);
		break;
	}
	default:
		return false;
	}
	if (ok && val != 0) {
		*out_intid = val;
		return true;
	}
	return false;
}

bool
nami_fdt_resolve_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask)
{
	if (!g_fdt_valid || out_sid == NULL || out_mask == NULL) {
		return false;
	}
	uint32_t n = __atomic_load_n(&g_soc_resolver_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		const struct nami_fdt_soc_resolver *r = g_soc_resolvers[i];
		uint32_t sid = 0, mask = 0;
		if (r != NULL && r->resolve_stream != NULL && r->resolve_stream(id, &sid, &mask)) {
			*out_sid = sid;
			*out_mask = mask;
			return true;
		}
	}
	return false;
}
#endif /* KERNEL || NAMI_FDT_WITH_BOARD_SCHEMA */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
