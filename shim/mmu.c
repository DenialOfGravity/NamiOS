/*
 * EL1 stage-1 MMU with the 16K granule XNU uses (SYS-44: TGran16 probe +
 * dynamic IPS / >64 GiB PA support; SYS-76: bounded Normal-WB DRAM copy
 * ranges with exact L3 boundary splits and clean PoC teardown).
 *
 * When max PA <= 64 GiB:
 *   T0SZ=28 (36-bit VA) starts at level 2: one 16K table of 2048 x 32MB blocks
 *   covers 64GB, identity mapped (VA == PA).
 * When max PA > 64 GiB (e.g. 40-bit or 44-bit DRAM/MMIO on Tensor/Exynos/MTK):
 *   T0SZ=24 (40-bit) or T0SZ=20 (44-bit) starts at level 1: one 16K L1 table
 *   points to up to MMU_MAX_L2 64 GiB L2 tables covering active windows.
 *
 * Qualcomm XPUs fault on speculative reads of protected carve-outs (TZ,
 * hyp, modem...), so nothing is mapped cacheable except explicitly validated
 * DRAM ranges:
 *   - default: Device-nGnRnE, execute-never (same as MMU off)
 *   - the 32MB block(s) holding the shim image get an L3 table: image pages
 *     are Normal write-back (executable at EL1), the rest stays Device
 *   - caller-supplied DRAM copy ranges (`extra_wb`) are clipped inward to
 *     16 KiB boundaries (zero bytes outside `[start, end)` are ever mapped
 *     cacheable): full interior 32 MiB blocks use L2 block descriptors, while
 *     partial boundary blocks split into 16 KiB L3 tables so adjacent carve-outs
 *     remain Device-nGnRnE; all data ranges carry PXN+UXN
 *   - the runtime-discovered framebuffer block(s), if any, are Normal
 *     non-cacheable (write-combining)
 */
#include <stdint.h>
#include "mmu.h"

#ifndef HOST_TEST
#include "log.h"
#endif

#define PG_SHIFT	MMU_PG_SHIFT
#define PG_SIZE		MMU_PG_SIZE
#define BLK_SHIFT	MMU_BLK_SHIFT
#define BLK_SIZE	MMU_BLK_SIZE
#define L1_SHIFT	MMU_L1_SHIFT
#define L1_SIZE		(1ULL << L1_SHIFT)
#define NENT		MMU_NENT
#define MAX_L2		MMU_MAX_L2
#define MAX_L3		MMU_MAX_L3

#define ATTR_DEV	0	/* MAIR attr0 = 0x00 Device-nGnRnE */
#define ATTR_WB		1	/* MAIR attr1 = 0xff Normal WB RW-alloc */
#define ATTR_NC		2	/* MAIR attr2 = 0x44 Normal non-cacheable */
#define MAIR_VAL	0x44ff00UL

#define D_TYPE_MASK	3ULL
#define D_BLOCK		1ULL
#define D_TABLE		3ULL
#define D_PAGE		3ULL
#define D_OA_MASK	0x0000ffffffffc000ULL	/* bits [47:14] for 16 KiB granule */
#define D_ATTR(i)	((uint64_t)(i) << 2)
#define D_SH_OUTER	(2ULL << 8)
#define D_SH_INNER	(3ULL << 8)
#define D_AF		(1ULL << 10)
#define D_PXN		(1ULL << 53)
#define D_UXN		(1ULL << 54)

#define DEV_FLAGS	(D_ATTR(ATTR_DEV) | D_AF | D_PXN | D_UXN)
#define WB_FLAGS	(D_ATTR(ATTR_WB) | D_SH_INNER | D_AF | D_UXN)
#define WB_DATA_FLAGS	(WB_FLAGS | D_PXN)
#define NC_FLAGS	(D_ATTR(ATTR_NC) | D_SH_OUTER | D_AF | D_PXN | D_UXN)

/* TCR base: IRGN0/ORGN0=WBWA, SH0=inner, TG0=16K, EPD1=1, TG1=16K. */
#define TCR_MAKE(t0sz, ips_enc) \
	((uint64_t)(t0sz) | (1UL << 8) | (1UL << 10) | (3UL << 12) | (2UL << 14) | \
	 ((uint64_t)(t0sz) << 16) | (1UL << 23) | (1UL << 30) | ((uint64_t)(ips_enc) << 32))

#define SCTLR_M		(1UL << 0)
#define SCTLR_A		(1UL << 1)
#define SCTLR_C		(1UL << 2)
#define SCTLR_I		(1UL << 12)
#define SCTLR_WXN	(1UL << 19)

/*
 * Check ID_AA64MMFR0_EL1.TGran16 [23:20]:
 *   0x1 = 16 KiB granule supported
 *   0x2 = 16 KiB granule + 52-bit OA (FEAT_LPA2) supported
 *   0x0 / 0xf = not supported
 */
int mmu_tgran16_supported(uint64_t mmfr0)
{
	uint32_t tg16 = (uint32_t)((mmfr0 >> 20) & 0xfU);
	return (tg16 == 1U || tg16 == 2U) ? 1 : 0;
}

static uint32_t parange_to_bits(uint32_t parange)
{
	switch (parange) {
	case 0U: return 32U;
	case 1U: return 36U;
	case 2U: return 40U;
	case 3U: return 42U;
	case 4U: return 44U;
	case 5U: return 48U;
	case 6U: return 52U;
	default: return 36U;
	}
}

/*
 * Choose TCR_EL1.{T0SZ, IPS} from ID_AA64MMFR0_EL1.PARange and required `max_pa`.
 * Returns 0 on success, -3 if `max_pa` exceeds the CPU's physical address range.
 */
int mmu_select_tcr_params(uint64_t mmfr0, uint64_t max_pa,
			  uint32_t *out_t0sz, uint32_t *out_ips_enc, uint32_t *out_pa_bits)
{
	uint32_t parange = (uint32_t)(mmfr0 & 0xfU);
	uint32_t hw_bits = parange_to_bits(parange);
	uint32_t t0sz, ips_enc, pa_bits;

	if (max_pa <= (1ULL << 36)) {
		t0sz = 28U;	/* 36-bit VA (starts at L2) */
		if (parange == 0U) {
			if (max_pa > (1ULL << 32))
				return -3;
			ips_enc = 0U;
			pa_bits = 32U;
		} else {
			ips_enc = 1U;
			pa_bits = 36U;
		}
	} else if (max_pa <= (1ULL << 40)) {
		if (hw_bits < 40U)
			return -3;
		t0sz = 24U;	/* 40-bit VA (starts at L1) */
		ips_enc = 2U;
		pa_bits = 40U;
	} else if (max_pa <= (1ULL << 42)) {
		if (hw_bits < 42U)
			return -3;
		t0sz = 22U;	/* 42-bit VA (starts at L1) */
		ips_enc = 3U;
		pa_bits = 42U;
	} else if (max_pa <= (1ULL << 44)) {
		if (hw_bits < 44U)
			return -3;
		t0sz = 20U;	/* 44-bit VA (starts at L1) */
		ips_enc = 4U;
		pa_bits = 44U;
	} else if (max_pa <= (1ULL << 47)) {
		if (hw_bits < 48U)
			return -3;
		t0sz = 17U;	/* 47-bit VA (128 TiB, max 16 KiB granule L1-rooted walk; T0SZ=16 starts at L0) */
		ips_enc = 5U;
		pa_bits = 48U;
	} else {
		return -3;
	}

	if (out_t0sz)
		*out_t0sz = t0sz;
	if (out_ips_enc)
		*out_ips_enc = ips_enc;
	if (out_pa_bits)
		*out_pa_bits = pa_bits;
	return 0;
}

/* Decode D-cache minimum line size in bytes from CTR_EL0.DminLine [19:16]. */
uint64_t mmu_dcache_line_size(uint64_t ctr_el0)
{
	uint32_t dmin = (uint32_t)((ctr_el0 >> 16) & 0xfU);
	if (dmin > 10U)
		dmin = 10U;
	return 4ULL << dmin;
}

/*
 * Align [start, end) outward to cache-line boundaries for `dc ivac` / `dc civac`.
 * Returns number of cache lines covered (0 if empty or invalid line size).
 */
uint64_t mmu_align_cache_range(uint64_t start, uint64_t end, uint64_t line,
			       uint64_t *out_lo, uint64_t *out_hi)
{
	if (end <= start || line == 0ULL || (line & (line - 1ULL)) != 0ULL) {
		if (out_lo) *out_lo = 0ULL;
		if (out_hi) *out_hi = 0ULL;
		return 0ULL;
	}
	uint64_t mask = line - 1ULL;
	uint64_t lo = start & ~mask;
	uint64_t hi = (end > ~mask) ? (~mask) : ((end + mask) & ~mask);
	if (hi <= lo) {
		if (out_lo) *out_lo = 0ULL;
		if (out_hi) *out_hi = 0ULL;
		return 0ULL;
	}
	if (out_lo) *out_lo = lo;
	if (out_hi) *out_hi = hi;
	return (hi - lo) / line;
}

/*
 * Clip a caller DRAM range [start, end) strictly INWARD to 16 KiB page boundaries
 * so no adjacent byte outside [start, end) is ever mapped Normal-Cacheable.
 * Returns 1 if a non-empty 16 KiB-aligned interior exists, 0 otherwise.
 */
int mmu_clip_wb_range(uint64_t start, uint64_t end, uint64_t *out_lo, uint64_t *out_hi)
{
	if (end <= start || end - start < PG_SIZE)
		return 0;
	uint64_t mask = PG_SIZE - 1ULL;
	if (start > ~mask)
		return 0;
	uint64_t lo = (start + mask) & ~mask;
	uint64_t hi = end & ~mask;
	if (hi <= lo)
		return 0;
	if (out_lo) *out_lo = lo;
	if (out_hi) *out_hi = hi;
	return 1;
}

static void zero_table(uint64_t *t)
{
	for (uint32_t i = 0; i < NENT; i++)
		t[i] = 0;
}

static void fill_l2_window(uint64_t *l2, uint64_t win_idx, uint64_t max_blk_in_win)
{
	uint64_t base = win_idx << L1_SHIFT;
	if (max_blk_in_win > NENT)
		max_blk_in_win = NENT;
	zero_table(l2);
	for (uint64_t i = 0; i < max_blk_in_win; i++)
		l2[i] = (base + (i << BLK_SHIFT)) | DEV_FLAGS | D_BLOCK;
}

static uint64_t *l1_get_or_alloc_l2(uint64_t *l1, uint64_t win_idx, uint64_t *pool_base,
				    size_t pool_pages, size_t *next_page, int *n_l2,
				    uint64_t max_blk_in_win)
{
	if (win_idx >= NENT)
		return (uint64_t *)0;
	if ((l1[win_idx] & D_TYPE_MASK) == D_TABLE)
		return (uint64_t *)(uintptr_t)(l1[win_idx] & D_OA_MASK);
	if (*n_l2 >= MAX_L2 || *next_page >= pool_pages)
		return (uint64_t *)0;
	uint64_t *l2 = pool_base + (*next_page) * NENT;
	(*next_page)++;
	(*n_l2)++;
	fill_l2_window(l2, win_idx, max_blk_in_win);
	l1[win_idx] = (uint64_t)(uintptr_t)l2 | D_TABLE;
	return l2;
}

/*
 * Map a 16 KiB-aligned physical span `[lo, hi)` with attribute `flags`:
 *   - Full interior 32 MiB blocks (when not already split to L3) use a compact L2 D_BLOCK.
 *   - Partial boundary blocks (or blocks already split to L3) use a 16 KiB L3 table so
 *     all surrounding pages keep their prior attributes (Device-nGnRnE or NC).
 */
static int map_range_16k(uint64_t *root, uint32_t t0sz, uint64_t *pool_base,
			 size_t pool_pages, size_t *next_page, int *n_l2, int *n_l3,
			 uint64_t lo, uint64_t hi, uint64_t flags, int force_l3)
{
	if (hi <= lo)
		return 0;
	uint64_t b0 = lo >> BLK_SHIFT;
	uint64_t b1 = (hi - 1ULL) >> BLK_SHIFT;

	for (uint64_t blk = b0; blk <= b1; blk++) {
		uint64_t *l2;
		uint64_t idx;
		if (t0sz == 28U) {
			if (blk >= NENT)
				return -4;
			l2 = root;
			idx = blk;
		} else {
			l2 = l1_get_or_alloc_l2(root, blk / NENT, pool_base, pool_pages,
						next_page, n_l2, NENT);
			if (!l2)
				return -4;
			idx = blk % NENT;
		}

		uint64_t blk_lo = blk << BLK_SHIFT;
		uint64_t blk_hi = blk_lo + BLK_SIZE;
		uint64_t p_lo = lo > blk_lo ? lo : blk_lo;
		uint64_t p_hi = hi < blk_hi ? hi : blk_hi;
		int full_blk = (!force_l3 && p_lo == blk_lo && p_hi == blk_hi);

		if (full_blk && (l2[idx] & D_TYPE_MASK) != D_TABLE) {
			l2[idx] = blk_lo | flags | D_BLOCK;
			continue;
		}

		uint64_t *l3;
		if ((l2[idx] & D_TYPE_MASK) == D_TABLE) {
			l3 = (uint64_t *)(uintptr_t)(l2[idx] & D_OA_MASK);
		} else {
			if (*n_l3 >= MAX_L3 || *next_page >= pool_pages)
				return -1;
			l3 = pool_base + (*next_page) * NENT;
			(*next_page)++;
			(*n_l3)++;
			uint64_t old_attrs = ((l2[idx] & D_TYPE_MASK) == D_BLOCK)
				? (l2[idx] & ~(D_OA_MASK | D_TYPE_MASK))
				: DEV_FLAGS;
			for (uint32_t i = 0; i < NENT; i++)
				l3[i] = (blk_lo + ((uint64_t)i << PG_SHIFT)) | old_attrs | D_PAGE;
			l2[idx] = (uint64_t)(uintptr_t)l3 | D_TABLE;
		}

		uint32_t i0 = (uint32_t)((p_lo - blk_lo) >> PG_SHIFT);
		uint32_t i1 = (uint32_t)((p_hi - blk_lo) >> PG_SHIFT);
		for (uint32_t i = i0; i < i1; i++)
			l3[i] = (blk_lo + ((uint64_t)i << PG_SHIFT)) | flags | D_PAGE;
	}
	return 0;
}

int mmu_build_tables(uint64_t *pool_base, size_t pool_pages, uint64_t mmfr0,
		     uint64_t img_lo, uint64_t img_hi,
		     uint64_t fb_base, uint64_t fb_size,
		     const struct mmu_wb_range *extra_wb, int n_extra_wb,
		     uint64_t max_pa, struct mmu_info *info)
{
	if (!pool_base || pool_pages < 2 || !info || (((uintptr_t)pool_base) & (PG_SIZE - 1ULL)))
		return -1;
	if (img_hi <= img_lo || (img_lo & (PG_SIZE - 1ULL)) || (img_hi & (PG_SIZE - 1ULL)))
		return -1;

	uint32_t t0sz = 28U, ips_enc = 1U, pa_bits = 36U;
	int n_l2 = 0, n_l3 = 0;

	info->img_lo = img_lo;
	info->img_hi = img_hi;
	info->ttbr = (uint64_t)(uintptr_t)pool_base;
	info->mmfr0 = mmfr0;
	info->tgran16_ok = mmu_tgran16_supported(mmfr0);
	info->n_l2 = 0;
	info->n_l3 = 0;
	info->n_wb = 0;

	if (!info->tgran16_ok)
		return -2;

	/* Clip extra DRAM ranges strictly inward to 16 KiB boundaries. */
	if (n_extra_wb < 0)
		n_extra_wb = 0;
	for (int i = 0; i < n_extra_wb && info->n_wb < MMU_MAX_WB_RANGES; i++) {
		uint64_t lo = 0, hi = 0;
		if (mmu_clip_wb_range(extra_wb[i].start, extra_wb[i].end, &lo, &hi)) {
			info->wb_ranges[info->n_wb].start = lo;
			info->wb_ranges[info->n_wb].end = hi;
			info->n_wb++;
		}
	}

	/* Determine required identity-map ceiling (at least 8 GiB for low MMIO + RAM). */
	uint64_t req_max = (8ULL << 30);
	if (max_pa > req_max)
		req_max = max_pa;
	if (img_hi > req_max)
		req_max = img_hi;
	if (fb_base && fb_size && fb_base + fb_size > fb_base && fb_base + fb_size > req_max)
		req_max = fb_base + fb_size;
	for (int i = 0; i < info->n_wb; i++) {
		if (info->wb_ranges[i].end > req_max)
			req_max = info->wb_ranges[i].end;
	}

	if (mmu_select_tcr_params(mmfr0, req_max, &t0sz, &ips_enc, &pa_bits) != 0)
		return -3;

	uint64_t tcr_val = TCR_MAKE(t0sz, ips_enc);
	info->tcr = tcr_val;
	info->pa_bits = pa_bits;
	info->t0sz = t0sz;
	info->ips_enc = ips_enc;

	size_t next_page = 1;
	uint64_t *root = pool_base;

	if (t0sz == 28U) {
		/* <= 64 GiB: walk starts at L2 (one 16 KiB L2 table). */
		uint64_t max_blk = (req_max + BLK_SIZE - 1ULL) >> BLK_SHIFT;
		if (max_blk > NENT)
			max_blk = NENT;
		fill_l2_window(root, 0, max_blk);
		n_l2 = 1;

		if (fb_base && fb_size) {
			uint64_t b0 = fb_base >> BLK_SHIFT;
			uint64_t b1 = (fb_base + fb_size - 1ULL) >> BLK_SHIFT;
			for (uint64_t b = b0; b <= b1 && b < NENT; b++)
				root[b] = (b << BLK_SHIFT) | NC_FLAGS | D_BLOCK;
		}
	} else {
		/* > 64 GiB: walk starts at L1; populate L2 tables for active 64 GiB windows. */
		zero_table(root);
		uint64_t top_win = (req_max - 1ULL) >> L1_SHIFT;
		if (!l1_get_or_alloc_l2(root, 0, pool_base, pool_pages, &next_page, &n_l2, NENT))
			return -4;
		if (top_win > 0 && top_win < MAX_L2) {
			for (uint64_t w = 1; w <= top_win; w++) {
				uint64_t blks = (w == top_win)
					? (((req_max - (w << L1_SHIFT)) + BLK_SIZE - 1ULL) >> BLK_SHIFT)
					: NENT;
				if (!l1_get_or_alloc_l2(root, w, pool_base, pool_pages, &next_page, &n_l2, blks))
					return -4;
			}
		} else if (top_win >= MAX_L2) {
			if (!l1_get_or_alloc_l2(root, top_win, pool_base, pool_pages, &next_page, &n_l2, NENT))
				return -4;
		}

		if (fb_base && fb_size) {
			uint64_t b0 = fb_base >> BLK_SHIFT;
			uint64_t b1 = (fb_base + fb_size - 1ULL) >> BLK_SHIFT;
			for (uint64_t b = b0; b <= b1; b++) {
				uint64_t w = b / NENT;
				uint64_t idx = b % NENT;
				uint64_t *l2 = l1_get_or_alloc_l2(root, w, pool_base, pool_pages,
								  &next_page, &n_l2, NENT);
				if (!l2)
					return -4;
				l2[idx] = (b << BLK_SHIFT) | NC_FLAGS | D_BLOCK;
			}
		}
	}

	/* Map extra DRAM copy ranges first as Normal WB data-only (PXN+UXN). */
	for (int i = 0; i < info->n_wb; i++) {
		int rc = map_range_16k(root, t0sz, pool_base, pool_pages, &next_page,
				       &n_l2, &n_l3,
				       info->wb_ranges[i].start, info->wb_ranges[i].end,
				       WB_DATA_FLAGS, 0);
		if (rc != 0)
			return rc;
	}

	/* Map shim image last at 16 KiB L3 granularity (executable at EL1, PXN=0). */
	int rc = map_range_16k(root, t0sz, pool_base, pool_pages, &next_page,
			       &n_l2, &n_l3, img_lo, img_hi, WB_FLAGS, 1);
	if (rc != 0)
		return rc;

	info->n_l2 = n_l2;
	info->n_l3 = n_l3;
	return 0;
}

#ifndef HOST_TEST

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))

extern char _head[], _end[];

/* 1 L1 + MAX_L2 L2 + MAX_L3 L3 tables, plus 1 page slack to align to 16 KiB at runtime. */
static uint64_t pt_pool[(MMU_POOL_PAGES + 1) * NENT] __attribute__((aligned(4096)));

static void dcache_inval_range(uint64_t start, uint64_t end, uint64_t line)
{
	uint64_t lo = 0, hi = 0;
	if (!mmu_align_cache_range(start, end, line, &lo, &hi))
		return;
	for (uint64_t a = lo; a < hi; a += line)
		__asm__ volatile("dc ivac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void dcache_clean_inval_range(uint64_t start, uint64_t end, uint64_t line)
{
	uint64_t lo = 0, hi = 0;
	if (!mmu_align_cache_range(start, end, line, &lo, &hi))
		return;
	for (uint64_t a = lo; a < hi; a += line)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

int mmu_enable_ranges(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size,
		      const struct mmu_wb_range *extra_wb, int n_extra_wb, uint64_t max_pa)
{
	uint64_t img_lo = (uint64_t)(uintptr_t)_head & ~(PG_SIZE - 1ULL);
	uint64_t img_hi = ((uint64_t)(uintptr_t)_end + PG_SIZE - 1ULL) & ~(PG_SIZE - 1ULL);
	uintptr_t pool_addr = ((uintptr_t)pt_pool + (uintptr_t)PG_SIZE - 1UL) & ~((uintptr_t)PG_SIZE - 1UL);
	uint64_t mmfr0 = rsr("id_aa64mmfr0_el1");

	int rc = mmu_build_tables((uint64_t *)pool_addr, MMU_POOL_PAGES, mmfr0,
				  img_lo, img_hi, (uint64_t)fb_base, fb_size,
				  extra_wb, n_extra_wb, max_pa, info);
	if (rc != 0) {
		if (rc == -2) {
			log_printf("mmu: ERROR: CPU lacks 16 KiB granule (ID_AA64MMFR0_EL1=%lx TGran16=%lx)\n",
				   mmfr0, (mmfr0 >> 20) & 0xfUL);
		} else if (rc == -3) {
			log_printf("mmu: ERROR: max_pa %lx exceeds CPU PARange (mmfr0=%lx)\n",
				   max_pa, mmfr0);
		}
		return rc;
	}

	/*
	 * Drop any stale cache lines left by the bootloader before enabling C=1.
	 * Since we ran with C=0 since entry, DRAM holds the authoritative image,
	 * stack, page tables, ramdisk, and DTB.
	 */
	uint64_t line = mmu_dcache_line_size(rsr("ctr_el0"));
	dcache_inval_range(img_lo, img_hi, line);
	for (int i = 0; i < info->n_wb; i++)
		dcache_inval_range(info->wb_ranges[i].start, info->wb_ranges[i].end, line);
	__asm__ volatile("ic iallu; dsb sy; isb" ::: "memory");

	wsr("mair_el1", MAIR_VAL);
	wsr("tcr_el1", info->tcr);
	wsr("ttbr0_el1", info->ttbr);
	__asm__ volatile("isb; tlbi vmalle1; dsb nsh; isb" ::: "memory");

	uint64_t sctlr = rsr("sctlr_el1");
	info->sctlr_before = sctlr;
	sctlr &= ~(SCTLR_A | SCTLR_WXN);
	sctlr |= SCTLR_M | SCTLR_C | SCTLR_I;
	wsr("sctlr_el1", sctlr);
	__asm__ volatile("isb" ::: "memory");
	info->sctlr_after = rsr("sctlr_el1");
	return 0;
}

int mmu_enable_ex(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size, uint64_t max_pa)
{
	return mmu_enable_ranges(info, fb_base, fb_size, (const struct mmu_wb_range *)0, 0, max_pa);
}

int mmu_enable(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size)
{
	return mmu_enable_ex(info, fb_base, fb_size, 0);
}

/*
 * Cleanly turn off EL1 MMU and D-cache with zero dirty lines left behind:
 *   1. Using register-only inline assembly (zero stack accesses after M/C clear),
 *      clear SCTLR_EL1.{M,C} + ISB so no new D-cache allocations can occur, then
 *      `dc civac` the entire shim image [img_lo, img_hi) (including current stack
 *      frame, log_buf, and globals) to PoC and invalidate it.
 *   2. Now that C=0 and the stack/globals are coherent in DRAM, `dc civac` every
 *      mapped Normal-WB DRAM copy range (kernel segments, ADT, FDT, ramdisk, DTB)
 *      to PoC (which is at or beyond PoU, guaranteeing instruction and data visibility
 *      to MMU-off XNU and non-coherent DMA).
 *   3. Drop I-cache (`ic iallu`) and TLB (`tlbi vmalle1`) with full barriers.
 */
void mmu_disable(const struct mmu_info *info, uint64_t sctlr_restore)
{
	if (!info)
		return;
	uint64_t line = mmu_dcache_line_size(rsr("ctr_el0"));
	uint64_t sctlr_off = sctlr_restore & ~(SCTLR_M | SCTLR_C);
	uint64_t img_lo = 0, img_hi = 0;
	mmu_align_cache_range(info->img_lo, info->img_hi, line, &img_lo, &img_hi);

	/* Step 1: disable M/C and flush+invalidate [img_lo, img_hi) without touching stack. */
	uint64_t cur = img_lo;
	__asm__ volatile(
		"dsb sy\n"
		"msr sctlr_el1, %[sctlr]\n"
		"isb\n"
		"1:\n"
		"cmp %[cur], %[hi]\n"
		"b.hs 2f\n"
		"dc civac, %[cur]\n"
		"add %[cur], %[cur], %[line]\n"
		"b 1b\n"
		"2:\n"
		"dsb sy\n"
		: [cur] "+r"(cur)
		: [sctlr] "r"(sctlr_off), [hi] "r"(img_hi), [line] "r"(line)
		: "memory", "cc"
	);

	/* Step 2: clean+invalidate all extra Normal-WB ranges to PoC while C=0. */
	for (int i = 0; i < info->n_wb; i++)
		dcache_clean_inval_range(info->wb_ranges[i].start, info->wb_ranges[i].end, line);

	/* Step 3: invalidate I-cache and stage-1 TLB completely. */
	__asm__ volatile(
		"dsb sy\n"
		"ic iallu\n"
		"dsb sy\n"
		"isb\n"
		"tlbi vmalle1\n"
		"dsb sy\n"
		"isb\n"
		::: "memory"
	);
}

/* Translate a VA with AT S1E1R; returns PAR_EL1. */
uint64_t mmu_probe(uintptr_t va)
{
	__asm__ volatile("at s1e1r, %0; isb" : : "r"(va) : "memory");
	return rsr("par_el1");
}

#endif /* !HOST_TEST */
