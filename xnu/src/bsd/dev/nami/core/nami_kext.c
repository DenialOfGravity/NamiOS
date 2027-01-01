/*
 * nami_kext.c — In-kernel validation, W^X protection dispatch, and boot-order
 * activation for prelinked drop-in NamiOS kexts (SYS-29).
 *
 * Boot lifecycle:
 *   1. PE_init_platform(FALSE) -> nami_fdt_init_from_boot_args():
 *        nami_kext_early_init() reads /chosen/memory-map "NamiKexts", validates
 *        manifest magic/CRC32/bounds and each kext's __nami_kext_meta ABI version
 *        (failing closed on any mismatch, never panicking), then
 *        nami_kext_run_fdt_resolvers() executes accepted __nami_fdt entries.
 *   2. kernel_startup_bootstrap() (TUNABLES, LOCKS):
 *        Runs accepted kexts' __init_entry_set entries for those phases.
 *   3. arm_vm_init() -> arm_vm_physmap_init():
 *        nami_kext_apply_protections() sets strict W^X page permissions:
 *        manifest RNX, accepted text_rx ROX, data_const_ro RNX, data_rw RWNX,
 *        rejected kexts RNX (never executable).
 *   4. STARTUP(SYSCTL) & STARTUP(EARLY_BOOT):
 *        Runs remaining kext __init_entry_set entries, exposes nami.board.kexts,
 *        and logs one diagnostic line per loaded/rejected kext.
 *   5. InitIOKit() -> OSlibkernInit():
 *        nami_kext_run_mod_init() runs accepted kexts' C++ OSMetaClass ctors.
 *   6. core/nami_startup.c:
 *        Feeds accepted __nami_iokit_pub, __nami_rootdev, and __nami_init
 *        (merged and sorted by (rank, name) with base-kernel core/ entries).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <string.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <libkern/kernel_mach_header.h>
#include <libkern/zlib.h>
#include <mach-o/loader.h>
#include <os/atomic_private.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>

#include "nami_fdt.h"
#include "nami_kext.h"
#include "nami_kext_build_id.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_sysctl.h"

#define NAMI_KEXT_PAGE_SIZE      0x4000ULL
#define NAMI_KEXT_PAGE_MASK      (NAMI_KEXT_PAGE_SIZE - 1ULL)
#define NAMI_KEXT_SUMMARY_MAX    4096u
#define NAMI_KEXT_MAX_XNU_INIT   2048u

_Static_assert(sizeof(struct startup_entry) == 24, "startup_entry size mismatch");

struct nami_kext_state {
	struct nami_kext_entry entry;
	bool                   accepted;
	uint32_t               meta_abi_version;
	uint32_t               code_crc;
	uint64_t               dep_mask;
	const char            *reject_reason;
	const char            *reject_dep;
};

static bool                    g_kext_inited;
/* Exported constant read by tools/nami-kext-link.py to verify base kernel KPI ABI. */
const uint32_t                 nami_kext_kernel_kpi_abi_version = NAMI_KPI_ABI_VERSION;
/* Exported constant read by tools/nami-kext-link.py to enforce SYS-61/SYS-74 kext class/build stamps. */
const uint32_t                 nami_kext_kernel_build_policy = 1u;
/*
 * Embedded sorted kernel private ABI type-layout table (SYS-74).
 * Stamped post-link by tools/nami_abi_hash.py into __DATA_CONST,__nami_kabi and read
 * both by host prelink tools and during nami_kext_early_init() for kind=2 validation.
 */
const struct nami_kernel_abi_table
__PLACE_IN_SECTION(NAMI_KERNEL_ABI_SEGMENT "," NAMI_KERNEL_ABI_SECTION)
__attribute__((used, aligned(8)))
nami_kext_kernel_abi_table = {
	.hdr = {
		.magic       = { 'N', 'A', 'M', 'I', 'K', 'A', 'B', 'I' },
		.version     = NAMI_KERNEL_ABI_VERSION,
		.count       = 0u,
		.max_entries = NAMI_KERNEL_ABI_MAX_ENTRIES,
		.flags       = 0u,
		.reserved    = 0ULL,
	},
};

/*
 * Return an opaque pointer to nami_kext_kernel_abi_table so Clang/LLVM cannot
 * constant-fold the link-time `.hdr.count = 0` initializer over the post-link
 * bytes stamped into __DATA_CONST,__nami_kabi by tools/nami_abi_hash.py.
 */
static __attribute__((noinline)) const struct nami_kernel_abi_table *
nami_kext_kernel_abi_table_ptr(void)
{
	const struct nami_kernel_abi_table *tbl = &nami_kext_kernel_abi_table;
	__asm__ volatile("" : "+r"(tbl) :: "memory");
	return tbl;
}
static bool                    g_kext_region_valid;
static uint64_t                g_kext_region_va;
static uint64_t                g_kext_region_sz;
static uint64_t                g_kext_manifest_pages;

static struct nami_kext_state  g_kexts[NAMI_KEXT_MAX_BUNDLED];
static uint32_t                g_kext_total;
static uint32_t                g_kext_loaded;
static uint32_t                g_kext_rejected;
static const char             *g_manifest_error;
static uint32_t                g_manifest_crc;
static uint64_t                g_code_crc_ticks;
static char                    g_kext_summary[NAMI_KEXT_SUMMARY_MAX];

static int _Atomic             g_mod_init_done;
static bool                    g_fdt_resolvers_done;
static const struct startup_entry *g_xnu_init_scratch[NAMI_KEXT_MAX_XNU_INIT];

static uint32_t
nami_kext_crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (int b = 0; b < 8; b++) {
			uint32_t mask = -(crc & 1u);
			crc = (crc >> 1) ^ (0xedb88320u & mask);
		}
	}
	return crc;
}

static uint32_t
nami_kext_manifest_crc32(const struct nami_kext_manifest *m,
    const struct nami_kext_entry *entries, const uint64_t *dep_masks, uint32_t count)
{
	struct nami_kext_manifest copy = *m;
	copy.manifest_crc32 = 0;
	uint32_t crc = 0xffffffffu;
	crc = nami_kext_crc32_update(crc, (const uint8_t *)&copy, sizeof(copy));
	if (count > 0) {
		crc = nami_kext_crc32_update(crc, (const uint8_t *)entries,
		    (size_t)count * sizeof(struct nami_kext_entry));
		if (dep_masks != NULL) {
			crc = nami_kext_crc32_update(crc, (const uint8_t *)dep_masks,
			    (size_t)count * sizeof(uint64_t));
		}
	}
	return ~crc;
}

/*
 * Check whether boot-arg `namikextrefuse=<Name>[,<Name2>...]` requests refusing
 * `kext_name` on purpose (for boot dependency refusal verification, SYS-61).
 */
static bool
cmdline_refuses_kext(const char *cmdline, const char *kext_name)
{
	if (cmdline == NULL || kext_name == NULL || kext_name[0] == '\0') {
		return false;
	}
	static const char key[] = "namikextrefuse=";
	const size_t key_len = sizeof(key) - 1u;
	const size_t name_len = strlen(kext_name);
	const char *p = cmdline;

	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		if (strncmp(p, key, key_len) == 0) {
			const char *v = p + key_len;
			while (*v != '\0' && *v != ' ' && *v != '\t') {
				const char *end = v;
				while (*end != '\0' && *end != ' ' && *end != '\t' && *end != ',') {
					end++;
				}
				if ((size_t)(end - v) == name_len && strncmp(v, kext_name, name_len) == 0) {
					return true;
				}
				v = (*end == ',') ? (end + 1) : end;
			}
		}
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
	}
	return false;
}

/*
 * A kext as it came in the boot image. Only right before anything of it has run: its data changes then. The manifest's own
 * checksum covers names and addresses only, so two builds of a kext can share it.
 */
static uint32_t
nami_kext_code_crc32(const struct nami_kext_entry *e)
{
	const struct nami_kext_range *part[] = { &e->text_rx, &e->data_const_ro, &e->data_rw };
	unsigned long crc = 0;

	for (unsigned i = 0; i < sizeof(part) / sizeof(part[0]); i++) {
		if (part[i]->vmsize != 0) {
			crc = z_crc32(crc, (const void *)(uintptr_t)part[i]->vmaddr, (unsigned int)part[i]->vmsize);
		}
	}
	return (uint32_t)crc;
}

static bool
range_is_empty(const struct nami_kext_range *r)
{
	return r->vmaddr == 0 && r->vmsize == 0;
}

static bool
range_within(const struct nami_kext_range *inner, uint64_t base, uint64_t size)
{
	if (inner->vmsize == 0) {
		return inner->vmaddr == 0;
	}
	if (inner->vmaddr < base || inner->vmaddr + inner->vmsize < inner->vmaddr) {
		return false;
	}
	return (inner->vmaddr + inner->vmsize) <= (base + size);
}

static bool
seg_valid(const struct nami_kext_range *seg, uint64_t payload_base, uint64_t payload_size)
{
	if (range_is_empty(seg)) {
		return true;
	}
	if ((seg->vmaddr & NAMI_KEXT_PAGE_MASK) != 0 || (seg->vmsize & NAMI_KEXT_PAGE_MASK) != 0) {
		return false;
	}
	return range_within(seg, payload_base, payload_size);
}

static bool
sec_within_kext(const struct nami_kext_range *sec, const struct nami_kext_entry *e, size_t elem_sz)
{
	if (range_is_empty(sec)) {
		return true;
	}
	if (sec->vmsize == 0 || (sec->vmsize % elem_sz) != 0) {
		return false;
	}
	return range_within(sec, e->text_rx.vmaddr, e->text_rx.vmsize) ||
	       range_within(sec, e->data_const_ro.vmaddr, e->data_const_ro.vmsize) ||
	       range_within(sec, e->data_rw.vmaddr, e->data_rw.vmsize);
}

static void
summary_append(char *dst, size_t cap, size_t *pos, const char *s)
{
	if (s == NULL || *pos + 1u >= cap) {
		return;
	}
	while (*s != '\0' && *pos + 1u < cap) {
		dst[(*pos)++] = *s++;
	}
	dst[*pos] = '\0';
}

static void
sanitize_cstr(char *buf, size_t cap, const char *fallback)
{
	bool has_nul = false;
	for (size_t i = 0; i < cap; i++) {
		if (buf[i] == '\0') {
			has_nul = true;
			break;
		}
		unsigned char c = (unsigned char)buf[i];
		if (c < 0x20 || c > 0x7e) {
			buf[i] = '?';
		}
	}
	if (!has_nul) {
		buf[cap - 1u] = '\0';
	}
	if (buf[0] == '\0') {
		size_t n = strlen(fallback);
		if (n >= cap) {
			n = cap - 1u;
		}
		memcpy(buf, fallback, n);
		buf[n] = '\0';
	}
}

static void
rebuild_summary(void)
{
	size_t pos = 0;
	g_kext_summary[0] = '\0';

	if (g_manifest_error != NULL) {
		summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, "manifest-rejected:");
		summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, g_manifest_error);
		return;
	}

	for (uint32_t i = 0; i < g_kext_total; i++) {
		const struct nami_kext_state *st = &g_kexts[i];
		if (i > 0) {
			summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, ",");
		}
		summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, st->entry.name);
		summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, "@");
		summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, st->entry.version);
		if (!st->accepted) {
			if (st->reject_dep != NULL) {
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, "(skipped:dep:");
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, st->reject_dep);
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, ")");
			} else {
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, "(rejected:");
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos,
				    st->reject_reason ? st->reject_reason : "invalid");
				summary_append(g_kext_summary, sizeof(g_kext_summary), &pos, ")");
			}
		}
	}
}

static bool
nami_kext_read_kernel_uuid(uint8_t out[16])
{
	const kernel_mach_header_t *mh = &_mh_execute_header;
	if (mh->magic != MH_MAGIC_64) {
		return false;
	}
	const uint8_t *cmd_ptr = (const uint8_t *)(mh + 1);
	const uint8_t *cmd_end = cmd_ptr + mh->sizeofcmds;
	for (uint32_t i = 0; i < mh->ncmds && cmd_ptr + sizeof(struct load_command) <= cmd_end; i++) {
		const struct load_command *lc = (const struct load_command *)(const void *)cmd_ptr;
		if (lc->cmdsize < sizeof(struct load_command) || cmd_ptr + lc->cmdsize > cmd_end) {
			break;
		}
		if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
			const struct uuid_command *uc = (const struct uuid_command *)(const void *)cmd_ptr;
			memcpy(out, uc->uuid, 16u);
			return true;
		}
		cmd_ptr += lc->cmdsize;
	}
	return false;
}

void
nami_kext_early_init(const void *boot_args_ptr)
{
	if (g_kext_inited) {
		return;
	}
	g_kext_inited = true;

	const boot_args *ba = (const boot_args *)boot_args_ptr;
	if (ba == NULL) {
		return;
	}

	DTEntry mm = NULL;
	if (SecureDTLookupEntry(NULL, "/chosen/memory-map", &mm) != kSuccess || mm == NULL) {
		return;
	}
	const DTMemoryMapRange *range = NULL;
	unsigned int range_sz = 0;
	if (SecureDTGetProperty(mm, NAMI_KEXT_DT_PROP, (const void **)&range, &range_sz) != kSuccess ||
	    range == NULL) {
		return;
	}
	if (range_sz != sizeof(DTMemoryMapRange)) {
		g_manifest_error = "dt-size";
		rebuild_summary();
		return;
	}
	if (range->paddr < ba->physBase || range->length < sizeof(struct nami_kext_manifest) ||
	    (range->paddr & NAMI_KEXT_PAGE_MASK) != 0 || (range->length & NAMI_KEXT_PAGE_MASK) != 0 ||
	    range->paddr + range->length < range->paddr ||
	    range->paddr + range->length > ba->topOfKernelData) {
		g_manifest_error = "region-bounds";
		rebuild_summary();
		return;
	}

	uint64_t manifest_va = (range->paddr - ba->physBase) + ba->virtBase;
	g_kext_region_va = manifest_va;
	g_kext_region_sz = range->length;
	g_kext_region_valid = true;
	g_kext_manifest_pages = NAMI_KEXT_PAGE_SIZE;

	const struct nami_kext_manifest *m = (const struct nami_kext_manifest *)(uintptr_t)manifest_va;
	if (memcmp(m->magic, NAMI_KEXT_MAGIC, 8) != 0) {
		g_manifest_error = "bad-magic";
		rebuild_summary();
		return;
	}
	if (m->version != NAMI_KEXT_MANIFEST_VERSION ||
	    m->header_size != sizeof(struct nami_kext_manifest) ||
	    m->entry_size != sizeof(struct nami_kext_entry)) {
		g_manifest_error = "bad-version";
		rebuild_summary();
		return;
	}
	if (m->count > NAMI_KEXT_MAX_BUNDLED) {
		g_manifest_error = "too-many";
		rebuild_summary();
		return;
	}
	if ((m->flags & ~NAMI_KEXT_MANIFEST_F_DEPS) != 0u) {
		g_manifest_error = "bad-flags";
		rebuild_summary();
		return;
	}
	if (m->region_vmaddr != manifest_va || m->region_vmsize != range->length) {
		g_manifest_error = "va-mismatch";
		rebuild_summary();
		return;
	}

	bool has_deps = (m->flags & NAMI_KEXT_MANIFEST_F_DEPS) != 0u;
	uint64_t entries_bytes = (uint64_t)m->count * sizeof(struct nami_kext_entry);
	uint64_t deps_bytes = has_deps ? ((uint64_t)m->count * sizeof(uint64_t)) : 0ULL;
	uint64_t manifest_bytes = sizeof(struct nami_kext_manifest) + entries_bytes + deps_bytes;
	uint64_t manifest_pages = (manifest_bytes + NAMI_KEXT_PAGE_MASK) & ~NAMI_KEXT_PAGE_MASK;
	if (manifest_pages > range->length) {
		g_manifest_error = "truncated";
		rebuild_summary();
		return;
	}
	g_kext_manifest_pages = manifest_pages;

	const struct nami_kext_entry *entries =
	    (const struct nami_kext_entry *)(uintptr_t)(manifest_va + sizeof(struct nami_kext_manifest));
	const uint64_t *dep_masks = has_deps ?
	    (const uint64_t *)(uintptr_t)(manifest_va + sizeof(struct nami_kext_manifest) + entries_bytes) :
	    NULL;
	uint32_t want_crc = nami_kext_manifest_crc32(m, entries, dep_masks, m->count);
	if ((uint64_t)want_crc != m->manifest_crc32) {
		g_manifest_error = "bad-crc32";
		rebuild_summary();
		return;
	}

	g_manifest_crc = want_crc;

	uint64_t payload_base = manifest_va + manifest_pages;
	uint64_t payload_size = range->length - manifest_pages;
	uint32_t kernel_kpi_ver = nami_kpi_abi_version();
	uint64_t valid_idx_mask = (m->count == 64u) ? ~0ULL : ((1ULL << m->count) - 1ULL);
	uint8_t kernel_uuid[16];
	bool has_kernel_uuid = nami_kext_read_kernel_uuid(kernel_uuid);

	g_kext_total = m->count;
	for (uint32_t i = 0; i < m->count; i++) {
		struct nami_kext_state *st = &g_kexts[i];
		st->entry = entries[i];
		sanitize_cstr(st->entry.name, sizeof(st->entry.name), "unnamed");
		sanitize_cstr(st->entry.version, sizeof(st->entry.version), "0");
		st->accepted = false;
		st->meta_abi_version = 0;
		st->dep_mask = dep_masks != NULL ? dep_masks[i] : 0ULL;
		st->reject_reason = NULL;
		st->reject_dep = NULL;

		const struct nami_kext_entry *e = &st->entry;
		if ((st->dep_mask & ~valid_idx_mask) != 0ULL || (st->dep_mask & (1ULL << i)) != 0ULL) {
			st->reject_reason = "bad-deps";
			g_kext_rejected++;
			continue;
		}
		if (cmdline_refuses_kext(ba->CommandLine, e->name)) {
			st->reject_reason = "bootarg-refused";
			g_kext_rejected++;
			continue;
		}
		if (!seg_valid(&e->text_rx, payload_base, payload_size) ||
		    !seg_valid(&e->data_const_ro, payload_base, payload_size) ||
		    !seg_valid(&e->data_rw, payload_base, payload_size)) {
			st->reject_reason = "bad-bounds";
			g_kext_rejected++;
			continue;
		}
		if (!sec_within_kext(&e->sec_fdt, e, sizeof(struct nami_fdt_early_entry)) ||
		    !sec_within_kext(&e->sec_mod_init, e, sizeof(void *)) ||
		    !sec_within_kext(&e->sec_rootdev, e, sizeof(struct nami_rootdev_entry)) ||
		    !sec_within_kext(&e->sec_iokit_pub, e, sizeof(struct nami_iokit_pub_entry)) ||
		    !sec_within_kext(&e->sec_startup, e, sizeof(struct nami_startup_entry)) ||
		    !sec_within_kext(&e->sec_xnu_init, e, sizeof(struct startup_entry)) ||
		    !sec_within_kext(&e->sec_meta, e, sizeof(struct nami_kext_meta))) {
			st->reject_reason = "bad-section";
			g_kext_rejected++;
			continue;
		}
		if (range_is_empty(&e->sec_meta) || e->sec_meta.vmsize < sizeof(struct nami_kext_meta)) {
			st->reject_reason = "no-meta";
			g_kext_rejected++;
			continue;
		}
		const struct nami_kext_meta *meta =
		    (const struct nami_kext_meta *)(uintptr_t)e->sec_meta.vmaddr;
		if (memcmp(meta->magic, NAMI_KEXT_MAGIC, 8) != 0 ||
		    meta->meta_version != NAMI_KEXT_META_VERSION) {
			st->reject_reason = "bad-meta";
			g_kext_rejected++;
			continue;
		}
		st->meta_abi_version = meta->kpi_abi_version;
		if (e->kpi_abi_version != kernel_kpi_ver || meta->kpi_abi_version != kernel_kpi_ver) {
			st->reject_reason = "abi-mismatch";
			g_kext_rejected++;
			continue;
		}
		if ((meta->flags & NAMI_KEXT_F_BUILD_BOUND) != 0u) {
			const uint8_t *ro_base = (const uint8_t *)(uintptr_t)e->data_const_ro.vmaddr;
			size_t ro_size = (size_t)e->data_const_ro.vmsize;
			const struct nami_build_id_record *bid =
			    nami_kext_find_build_id_in_ro(ro_base, ro_size);
			const struct nami_abi_deps_header *deps =
			    (bid != NULL && bid->kind == NAMI_BUILD_ID_KIND_ABI_HASH)
			    ? nami_kext_find_abi_deps_in_ro(ro_base, ro_size)
			    : NULL;
			const struct nami_kernel_abi_table *kabi = nami_kext_kernel_abi_table_ptr();
			const char *bid_err = NULL;
			if (!nami_kext_verify_build_id(bid, kernel_uuid, has_kernel_uuid, deps,
			    &kabi->hdr, kabi->entries, &bid_err)) {
				st->reject_reason = bid_err ? bid_err : "bad-build-id";
				g_kext_rejected++;
				continue;
			}
		}

		/* The counter itself: mach_absolute_time() needs this CPU's data, which is not there yet. */
		uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
		st->code_crc = nami_kext_code_crc32(e);
		g_code_crc_ticks += __builtin_arm_rsr64("CNTVCT_EL0") - t0;
		st->accepted = true;
		g_kext_loaded++;
	}

	/*
	 * SYS-61 step 4: transitive boot dependency closure. If any kext was refused,
	 * do not start any kext that depends on it (nor its transitive dependents).
	 * Runs before FDT resolvers, W^X protection, __init_entry_set, mod_init, and startup.
	 */
	bool dep_changed;
	do {
		dep_changed = false;
		for (uint32_t i = 0; i < g_kext_total; i++) {
			struct nami_kext_state *st = &g_kexts[i];
			if (!st->accepted || st->dep_mask == 0ULL) {
				continue;
			}
			for (uint32_t j = 0; j < g_kext_total; j++) {
				if ((st->dep_mask & (1ULL << j)) != 0ULL && !g_kexts[j].accepted) {
					st->accepted = false;
					st->reject_reason = "dep-refused";
					st->reject_dep = g_kexts[j].entry.name;
					g_kext_loaded--;
					g_kext_rejected++;
					dep_changed = true;
					break;
				}
			}
		}
	} while (dep_changed);

	rebuild_summary();
}

bool
nami_kext_manifest_crc(uint32_t *out_crc)
{
	if (!g_kext_region_valid || g_manifest_error != NULL) {
		return false;
	}
	*out_crc = g_manifest_crc;
	return true;
}

const char *
nami_kext_manifest_error(void)
{
	return g_manifest_error;
}

bool
nami_kext_info(uint32_t idx, struct nami_kext_info *out)
{
	if (idx >= g_kext_total) {
		return false;
	}
	const struct nami_kext_state *st = &g_kexts[idx];
	out->name = st->entry.name;
	out->version = st->entry.version;
	out->abi = st->entry.kpi_abi_version;
	out->flags = st->entry.flags;
	out->code = st->code_crc;
	out->loaded = st->accepted;
	return true;
}

bool
nami_kext_region(uint64_t *out_vmaddr, uint64_t *out_vmsize)
{
	if (!g_kext_region_valid || g_kext_region_sz == 0) {
		return false;
	}
	if (out_vmaddr != NULL) {
		*out_vmaddr = g_kext_region_va;
	}
	if (out_vmsize != NULL) {
		*out_vmsize = g_kext_region_sz;
	}
	return true;
}

void
nami_kext_apply_protections(nami_kext_protect_fn fn)
{
	if (!g_kext_region_valid || fn == NULL) {
		return;
	}
	/* Manifest pages are read-only, non-executable. */
	fn(g_kext_region_va, g_kext_manifest_pages, NAMI_KEXT_PROT_RO);

	if (g_manifest_error != NULL) {
		if (g_kext_region_sz > g_kext_manifest_pages) {
			fn(g_kext_region_va + g_kext_manifest_pages,
			    g_kext_region_sz - g_kext_manifest_pages, NAMI_KEXT_PROT_RO);
		}
		return;
	}

	for (uint32_t i = 0; i < g_kext_total; i++) {
		const struct nami_kext_state *st = &g_kexts[i];
		const struct nami_kext_entry *e = &st->entry;
		if (!st->accepted) {
			/* Rejected kexts are never mapped executable. */
			if (e->text_rx.vmsize != 0) {
				fn(e->text_rx.vmaddr, e->text_rx.vmsize, NAMI_KEXT_PROT_RO);
			}
			if (e->data_const_ro.vmsize != 0) {
				fn(e->data_const_ro.vmaddr, e->data_const_ro.vmsize, NAMI_KEXT_PROT_RO);
			}
			if (e->data_rw.vmsize != 0) {
				fn(e->data_rw.vmaddr, e->data_rw.vmsize, NAMI_KEXT_PROT_RO);
			}
			continue;
		}
		if (e->text_rx.vmsize != 0) {
			fn(e->text_rx.vmaddr, e->text_rx.vmsize, NAMI_KEXT_PROT_RX);
		}
		if (e->data_const_ro.vmsize != 0) {
			fn(e->data_const_ro.vmaddr, e->data_const_ro.vmsize, NAMI_KEXT_PROT_RO);
		}
		if (e->data_rw.vmsize != 0) {
			fn(e->data_rw.vmaddr, e->data_rw.vmsize, NAMI_KEXT_PROT_RW);
		}
	}
}

void
nami_kext_run_fdt_resolvers(void)
{
	if (g_fdt_resolvers_done) {
		return;
	}
	g_fdt_resolvers_done = true;

	for (uint32_t i = 0; i < g_kext_total; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_fdt;
		if (range_is_empty(sec)) {
			continue;
		}
		const struct nami_fdt_early_entry *arr =
		    (const struct nami_fdt_early_entry *)(uintptr_t)sec->vmaddr;
		size_t n = (size_t)(sec->vmsize / sizeof(struct nami_fdt_early_entry));
		for (size_t j = 0; j < n; j++) {
			if (arr[j].register_fn != NULL) {
				arr[j].register_fn();
			}
		}
	}
}

static void
nami_kext_run_xnu_init_phase_ranked(uint32_t min_sub_excl, uint32_t max_sub_incl,
    uint32_t min_rank_incl, uint32_t max_rank_incl)
{
	const struct startup_entry **list = g_xnu_init_scratch;
	size_t n = 0;
	size_t dropped = 0;

	for (uint32_t i = 0; i < g_kext_total; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_xnu_init;
		if (range_is_empty(sec)) {
			continue;
		}
		const struct startup_entry *arr =
		    (const struct startup_entry *)(uintptr_t)sec->vmaddr;
		size_t cnt = (size_t)(sec->vmsize / sizeof(struct startup_entry));
		for (size_t j = 0; j < cnt; j++) {
			uint32_t sub = (uint32_t)arr[j].subsystem;
			uint32_t rank = (uint32_t)arr[j].rank;
			if (sub > min_sub_excl && sub <= max_sub_incl && arr[j].func != NULL) {
				if (sub == max_sub_incl &&
				    (rank < min_rank_incl || rank > max_rank_incl)) {
					continue;
				}
				if (n < NAMI_KEXT_MAX_XNU_INIT) {
					list[n++] = &arr[j];
				} else {
					dropped++;
				}
			}
		}
	}

	if (dropped > 0 && max_sub_incl >= STARTUP_SUB_KPRINTF) {
		printf("NAMI KEXT: WARNING: dropped %zu __init_entry_set entries in phase (%u..%u] (cap=%u)\n",
		    dropped, (unsigned)min_sub_excl, (unsigned)max_sub_incl, (unsigned)NAMI_KEXT_MAX_XNU_INIT);
	}

	/* Insertion sort by (subsystem, rank) matching XNU kernel_startup_bootstrap(). */
	for (size_t i = 1; i < n; i++) {
		const struct startup_entry *cur = list[i];
		size_t j = i;
		while (j > 0 &&
		    (cur->subsystem < list[j - 1]->subsystem ||
		    (cur->subsystem == list[j - 1]->subsystem && cur->rank < list[j - 1]->rank))) {
			list[j] = list[j - 1];
			j--;
		}
		list[j] = cur;
	}

	for (size_t i = 0; i < n; i++) {
		list[i]->func(list[i]->arg);
	}
}

static void
nami_kext_run_xnu_init_phase(uint32_t min_sub_excl, uint32_t max_sub_incl)
{
	nami_kext_run_xnu_init_phase_ranked(min_sub_excl, max_sub_incl,
	    0u, 0xffffffffu);
}

static void
nami_kext_startup_tunables(void)
{
	nami_kext_run_xnu_init_phase(STARTUP_SUB_NONE, STARTUP_SUB_TUNABLES);
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, nami_kext_startup_tunables);

static void
nami_kext_startup_locks(void)
{
	nami_kext_run_xnu_init_phase(STARTUP_SUB_TUNABLES, STARTUP_SUB_LOCKS);
}
STARTUP(LOCKS, STARTUP_RANK_LAST, nami_kext_startup_locks);

static void
nami_kext_startup_zalloc(void)
{
	nami_kext_run_xnu_init_phase(STARTUP_SUB_LOCKS, STARTUP_SUB_ZALLOC);
}
STARTUP(ZALLOC, STARTUP_RANK_LAST, nami_kext_startup_zalloc);

static void
nami_kext_startup_sysctl(void)
{
	nami_kext_run_xnu_init_phase(STARTUP_SUB_ZALLOC, STARTUP_SUB_SYSCTL);
}
STARTUP(SYSCTL, STARTUP_RANK_LAST, nami_kext_startup_sysctl);

/*
 * Run pre-MIDDLE EARLY_BOOT kext hooks (e.g. NamiCoreCrypto registering
 * g_crypto_funcs and cckprng) before vm_map_store_crypto_init() at
 * STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE).
 */
static void
nami_kext_startup_early_boot_first(void)
{
	nami_kext_run_xnu_init_phase_ranked(STARTUP_SUB_SYSCTL, STARTUP_SUB_EARLY_BOOT,
	    0u, (uint32_t)STARTUP_RANK_MIDDLE - 1u);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, nami_kext_startup_early_boot_first);

static void
nami_kext_startup_early_boot(void)
{
	if (g_manifest_error != NULL) {
		printf("NAMI KEXT: manifest rejected (%s); 0 kexts loaded\n", g_manifest_error);
		return;
	}
	if (g_kext_total == 0) {
		return;
	}
	uint32_t want_abi = nami_kpi_abi_version();
	uint64_t hz = __builtin_arm_rsr64("CNTFRQ_EL0");
	printf("NAMI KEXT: checksums of %u kexts took %llu us\n", (unsigned)g_kext_loaded,
	    hz ? g_code_crc_ticks * 1000000ull / hz : 0);
	for (uint32_t i = 0; i < g_kext_total; i++) {
		const struct nami_kext_state *st = &g_kexts[i];
		const struct nami_kext_entry *e = &st->entry;
		if (st->accepted) {
			printf("NAMI KEXT: loaded %s@%s (abi=%u text=0x%llx+0x%llx ro=0x%llx rw=0x%llx)\n",
			    e->name, e->version, (unsigned)e->kpi_abi_version,
			    (unsigned long long)e->text_rx.vmaddr,
			    (unsigned long long)e->text_rx.vmsize,
			    (unsigned long long)e->data_const_ro.vmsize,
			    (unsigned long long)e->data_rw.vmsize);
		} else if (st->reject_dep != NULL) {
			printf("NAMI KEXT: skipped %s@%s (dependency %s was refused)\n",
			    e->name, e->version, st->reject_dep);
		} else {
			printf("NAMI KEXT: rejected %s@%s (abi=%u meta_abi=%u want=%u reason=%s)\n",
			    e->name, e->version, (unsigned)e->kpi_abi_version,
			    (unsigned)st->meta_abi_version, (unsigned)want_abi,
			    st->reject_reason ? st->reject_reason : "invalid");
		}
	}
	/*
	 * XNU printf() caps a single formatted line at ~256 bytes (console_printbuf);
	 * print the full summary in <=160-byte chunks so klog/serial never truncates
	 * or drops the trailing newline when 15+ granular kexts are loaded.
	 */
	size_t sum_len = strlen(g_kext_summary);
	if (sum_len <= 160u) {
		printf("NAMI KEXT: summary loaded=%u rejected=%u [%s]\n",
		    (unsigned)g_kext_loaded, (unsigned)g_kext_rejected, g_kext_summary);
	} else {
		printf("NAMI KEXT: summary loaded=%u rejected=%u (%zu bytes)\n",
		    (unsigned)g_kext_loaded, (unsigned)g_kext_rejected, sum_len);
		for (size_t off = 0; off < sum_len; ) {
			size_t chunk = sum_len - off;
			if (chunk > 160u) {
				chunk = 160u;
				/* Break cleanly after a comma when possible. */
				for (size_t k = chunk; k > 40u; k--) {
					if (g_kext_summary[off + k - 1u] == ',') {
						chunk = k;
						break;
					}
				}
			}
			printf("NAMI KEXT: summary+ %.*s\n", (int)chunk, g_kext_summary + off);
			off += chunk;
		}
	}
	nami_kext_run_xnu_init_phase_ranked(STARTUP_SUB_EARLY_BOOT - 1u, STARTUP_SUB_EARLY_BOOT,
	    (uint32_t)STARTUP_RANK_MIDDLE, 0xffffffffu);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, nami_kext_startup_early_boot);

typedef void (*nami_mod_init_fn)(void);

void
nami_kext_run_mod_init(void)
{
	if (os_atomic_xchg(&g_mod_init_done, 1, acq_rel) != 0) {
		return;
	}
	for (uint32_t i = 0; i < g_kext_total; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_mod_init;
		if (range_is_empty(sec)) {
			continue;
		}
		const nami_mod_init_fn *arr = (const nami_mod_init_fn *)(uintptr_t)sec->vmaddr;
		size_t n = (size_t)(sec->vmsize / sizeof(nami_mod_init_fn));
		for (size_t j = 0; j < n; j++) {
			if (arr[j] != NULL) {
				arr[j]();
			}
		}
	}
}

int
nami_kext_rootdev_open(const char *rd_name, int *dev_out)
{
	if (rd_name == NULL || dev_out == NULL) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < g_kext_total; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_rootdev;
		if (range_is_empty(sec)) {
			continue;
		}
		const struct nami_rootdev_entry *arr =
		    (const struct nami_rootdev_entry *)(uintptr_t)sec->vmaddr;
		size_t n = (size_t)(sec->vmsize / sizeof(struct nami_rootdev_entry));
		for (size_t j = 0; j < n; j++) {
			if (arr[j].name != NULL && arr[j].open != NULL &&
			    strcmp(rd_name, arr[j].name) == 0) {
				return arr[j].open(dev_out);
			}
		}
	}
	return ENOENT;
}

void
nami_kext_run_iokit_publish(void)
{
	for (uint32_t i = 0; i < g_kext_total; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_iokit_pub;
		if (range_is_empty(sec)) {
			continue;
		}
		const struct nami_iokit_pub_entry *arr =
		    (const struct nami_iokit_pub_entry *)(uintptr_t)sec->vmaddr;
		size_t n = (size_t)(sec->vmsize / sizeof(struct nami_iokit_pub_entry));
		for (size_t j = 0; j < n; j++) {
			if (arr[j].publish != NULL) {
				arr[j].publish();
			}
		}
	}
}

size_t
nami_kext_collect_startup_entries(const struct nami_startup_entry **out_list, size_t max_entries)
{
	size_t added = 0;
	if (out_list == NULL || max_entries == 0) {
		return 0;
	}
	for (uint32_t i = 0; i < g_kext_total && added < max_entries; i++) {
		if (!g_kexts[i].accepted) {
			continue;
		}
		const struct nami_kext_range *sec = &g_kexts[i].entry.sec_startup;
		if (range_is_empty(sec)) {
			continue;
		}
		const struct nami_startup_entry *arr =
		    (const struct nami_startup_entry *)(uintptr_t)sec->vmaddr;
		size_t n = (size_t)(sec->vmsize / sizeof(struct nami_startup_entry));
		for (size_t j = 0; j < n && added < max_entries; j++) {
			out_list[added++] = &arr[j];
		}
	}
	return added;
}

uint32_t
nami_kext_loaded_count(void)
{
	return g_kext_loaded;
}

uint32_t
nami_kext_rejected_count(void)
{
	return g_kext_rejected;
}

const char *
nami_kext_summary_string(void)
{
	return g_kext_summary;
}

const char *
nami_kext_addr_info(uint64_t addr, uint64_t *offset_out, const char **seg_out)
{
	if (addr == 0) {
		return NULL;
	}
	uint32_t total = g_kext_total;
	if (total > NAMI_KEXT_MAX_BUNDLED) {
		total = NAMI_KEXT_MAX_BUNDLED;
	}
	for (uint32_t i = 0; i < total; i++) {
		const struct nami_kext_entry *e = &g_kexts[i].entry;
		if (e->text_rx.vmsize != 0 && addr >= e->text_rx.vmaddr &&
		    addr < e->text_rx.vmaddr + e->text_rx.vmsize) {
			if (offset_out != NULL) {
				*offset_out = addr - e->text_rx.vmaddr;
			}
			if (seg_out != NULL) {
				*seg_out = "text";
			}
			return e->name;
		}
		if (e->data_const_ro.vmsize != 0 && addr >= e->data_const_ro.vmaddr &&
		    addr < e->data_const_ro.vmaddr + e->data_const_ro.vmsize) {
			if (offset_out != NULL) {
				*offset_out = addr - e->data_const_ro.vmaddr;
			}
			if (seg_out != NULL) {
				*seg_out = "ro";
			}
			return e->name;
		}
		if (e->data_rw.vmsize != 0 && addr >= e->data_rw.vmaddr &&
		    addr < e->data_rw.vmaddr + e->data_rw.vmsize) {
			if (offset_out != NULL) {
				*offset_out = addr - e->data_rw.vmaddr;
			}
			if (seg_out != NULL) {
				*seg_out = "rw";
			}
			return e->name;
		}
	}
	return NULL;
}

const char *
nami_kext_owner_of_addr(const void *ptr)
{
	if (ptr == NULL) {
		return "unknown";
	}
	const char *name = nami_kext_addr_info((uint64_t)(uintptr_t)ptr, NULL, NULL);
	return name != NULL ? name : "kernel";
}

bool
nami_kext_panic_format_addr(uint64_t addr, char *buf, size_t cap)
{
	if (buf == NULL || cap == 0) {
		return false;
	}
	buf[0] = '\0';
	uint64_t off = 0;
	const char *seg = NULL;
	const char *name = nami_kext_addr_info(addr, &off, &seg);
	if (name == NULL) {
		return false;
	}
	if (seg != NULL && strcmp(seg, "text") != 0) {
		snprintf(buf, cap, "%s(%s)+0x%llx", name, seg, (unsigned long long)off);
	} else {
		snprintf(buf, cap, "%s+0x%llx", name, (unsigned long long)off);
	}
	return true;
}

static int
sysctl_nami_board_kexts SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const char *s = nami_kext_summary_string();
	return SYSCTL_OUT(req, s, strlen(s) + 1);
}

SYSCTL_PROC(_nami_board, OID_AUTO, kexts, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_board_kexts, "A",
    "Bundled drop-in NamiOS kexts and activation status");

#endif /* ARM64_BOARD_CONFIG_NAMI */
