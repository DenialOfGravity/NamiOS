#pragma once
#include <stddef.h>
#include <stdint.h>

#define MMU_PG_SHIFT		14U
#define MMU_PG_SIZE		(1ULL << MMU_PG_SHIFT)	/* 16 KiB */
#define MMU_BLK_SHIFT		25U
#define MMU_BLK_SIZE		(1ULL << MMU_BLK_SHIFT)	/* 32 MiB L2 block */
#define MMU_L1_SHIFT		36U			/* 64 GiB L1 window */
#define MMU_NENT		2048U
#define MMU_MAX_L2		8
#define MMU_MAX_L3		12
#define MMU_MAX_WB_RANGES	6

/* Total 16 KiB page-table pages needed for worst-case L1 + MAX_L2 + MAX_L3. */
#define MMU_POOL_PAGES		(1 + MMU_MAX_L2 + MMU_MAX_L3)

struct mmu_wb_range {
	uint64_t start;		/* inclusive physical address */
	uint64_t end;		/* exclusive physical address */
};

struct mmu_info {
	uint64_t img_lo, img_hi, ttbr;
	uint64_t sctlr_before, sctlr_after;
	uint64_t mmfr0, tcr;
	uint32_t pa_bits, t0sz, ips_enc;
	int tgran16_ok;
	int n_l2, n_l3;
	struct mmu_wb_range wb_ranges[MMU_MAX_WB_RANGES];
	int n_wb;
};

/* Pure ID_AA64MMFR0_EL1, range-clipping, cache-line, and page-table helpers (host-testable). */
int mmu_tgran16_supported(uint64_t mmfr0);
int mmu_select_tcr_params(uint64_t mmfr0, uint64_t max_pa,
			  uint32_t *out_t0sz, uint32_t *out_ips_enc, uint32_t *out_pa_bits);
uint64_t mmu_dcache_line_size(uint64_t ctr_el0);
uint64_t mmu_align_cache_range(uint64_t start, uint64_t end, uint64_t line,
			       uint64_t *out_lo, uint64_t *out_hi);
int mmu_clip_wb_range(uint64_t start, uint64_t end, uint64_t *out_lo, uint64_t *out_hi);

/*
 * Build 16 KiB-granule identity page tables into `pool_base` (`pool_pages` x 16 KiB,
 * 16 KiB-aligned). Default mapping is Device-nGnRnE XN; `[img_lo, img_hi)` is Normal WB
 * executable at EL1; `extra_wb[0..n_extra_wb-1]` (clipped inward to 16 KiB boundaries)
 * are mapped Normal WB PXN+UXN; optional `[fb_base, fb_base + fb_size)` is Normal NC.
 * Returns 0 on success, negative error code on failure.
 */
int mmu_build_tables(uint64_t *pool_base, size_t pool_pages, uint64_t mmfr0,
		     uint64_t img_lo, uint64_t img_hi,
		     uint64_t fb_base, uint64_t fb_size,
		     const struct mmu_wb_range *extra_wb, int n_extra_wb,
		     uint64_t max_pa, struct mmu_info *info);

/* Enable EL1 stage-1 MMU with optional Normal-WB DRAM ranges and Normal-NC framebuffer. */
int mmu_enable_ranges(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size,
		      const struct mmu_wb_range *extra_wb, int n_extra_wb, uint64_t max_pa);
int mmu_enable_ex(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size, uint64_t max_pa);
int mmu_enable(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size);

/*
 * Disable MMU/D-cache cleanly (restoring `sctlr_restore` with M and C forced off),
 * clean+invalidate (`dc civac`) the shim image and every mapped Normal-WB DRAM range
 * to PoC, and drop I-cache (`ic iallu`) and TLB (`tlbi vmalle1`) with full barriers.
 */
void mmu_disable(const struct mmu_info *info, uint64_t sctlr_restore);

uint64_t mmu_probe(uintptr_t va);
