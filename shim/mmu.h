#pragma once
#include <stdint.h>

struct mmu_info {
	uint64_t img_lo, img_hi, ttbr;
	uint64_t sctlr_before, sctlr_after;
	int n_l3;
};

/* Enable EL1 stage-1 MMU; optionally maps [fb_base, fb_base + fb_size) as Normal NC. */
int mmu_enable(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size);
uint64_t mmu_probe(uintptr_t va);
