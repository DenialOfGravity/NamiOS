#pragma once
/*
 * Pure DTB relocation & DRAM overlap planning helpers for shim/loader.c (SYS-55).
 * Dual-compiles in bare-metal shim and host unit tests.
 */
#include <stdint.h>
#include "fdt.h"

static inline int
loader_ranges_overlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)
{
	return a0 < a1 && b0 < b1 && a0 < b1 && b0 < a1;
}

/*
 * Verify that `phys_base` falls inside at least one live FDT `/memory` region
 * (when `/memory` is populated). Returns 1 if valid or no `/memory` regions
 * were advertised, 0 if `phys_base` is outside all reported DRAM banks.
 */
static inline int
loader_validate_phys_in_dram(uint64_t phys_base, uint64_t mem_size,
    const struct fdt_mem_region *mem, int nmem)
{
	if (mem_size == 0)
		return 0;
	if (nmem <= 0 || mem == 0)
		return 1;
	for (int i = 0; i < nmem; i++) {
		uint64_t r0 = mem[i].base;
		uint64_t r1 = r0 + mem[i].size;
		if (r1 < r0)
			continue;
		if (phys_base >= r0 && phys_base < r1)
			return 1;
	}
	return 0;
}

/*
 * Plan safe temporary relocation of a live DTB [dtb, dtb + fdt_size) BEFORE
 * kernel segments are copied into [phys_base, dest_top).
 *
 * Returns:
 *   0 = no overlap (no relocation needed)
 *   1 = overlap detected; copy DTB to *out_reloc_pa before segment copies
 *  -1 = overlap detected and no safe non-overlapping scratch slot fits
 */
static inline int
loader_plan_dtb_reloc(uint64_t dtb, uint32_t fdt_size,
    uint64_t phys_base, uint64_t mem_size, uint64_t dest_top,
    uint64_t rd_start, uint64_t rd_end, uint64_t *out_reloc_pa)
{
	if (fdt_size == 0)
		return 0;
	uint64_t dtb_end = dtb + (uint64_t)fdt_size;
	if (dtb_end < dtb)
		return -1;
	if (!loader_ranges_overlap(dtb, dtb_end, phys_base, dest_top))
		return 0;

	const uint64_t align = 0x4000ULL; /* PAGE_16K */
	uint64_t need = ((uint64_t)fdt_size + align - 1ULL) & ~(align - 1ULL);
	uint64_t mem_end = phys_base + mem_size;
	if (mem_end < phys_base || dest_top >= mem_end || mem_end - dest_top < need)
		return -1;

	/* Candidate 1: high end of kernel DRAM window (well above dest_top). */
	uint64_t cand = (mem_end - need) & ~(align - 1ULL);
	if (cand >= dest_top &&
	    !loader_ranges_overlap(cand, cand + need, dtb, dtb_end) &&
	    !loader_ranges_overlap(cand, cand + need, rd_start, rd_end)) {
		*out_reloc_pa = cand;
		return 1;
	}

	/* Candidate 2: just above dest_top (and past dtb_end if needed). */
	cand = (dest_top + align - 1ULL) & ~(align - 1ULL);
	if (loader_ranges_overlap(cand, cand + need, dtb, dtb_end))
		cand = (dtb_end + align - 1ULL) & ~(align - 1ULL);
	if (cand + need <= mem_end &&
	    !loader_ranges_overlap(cand, cand + need, dtb, dtb_end) &&
	    !loader_ranges_overlap(cand, cand + need, rd_start, rd_end)) {
		*out_reloc_pa = cand;
		return 1;
	}
	return -1;
}

/*
 * Parse a whitespace-delimited boolean boot-arg (`key=0` or `key=1`) from
 * `cmdline` (bounded by `max_len`). Last matching occurrence wins; returns
 * `default_val` if absent or malformed.
 */
static inline int
loader_cmdline_bool(const char *cmdline, uint32_t max_len, const char *key, int default_val)
{
	if (!cmdline || !key || !key[0])
		return default_val;
	uint32_t klen = 0;
	while (key[klen])
		klen++;
	int val = default_val;
	for (uint32_t i = 0; i < max_len && cmdline[i]; i++) {
		if (i > 0 && cmdline[i - 1] != ' ' && cmdline[i - 1] != '\t')
			continue;
		if (i + klen + 2U > max_len)
			break;
		uint32_t j = 0;
		while (j < klen && cmdline[i + j] == key[j])
			j++;
		if (j != klen || cmdline[i + klen] != '=')
			continue;
		char v = cmdline[i + klen + 1U];
		uint32_t end_idx = i + klen + 2U;
		char after = (end_idx < max_len) ? cmdline[end_idx] : '\0';
		if ((v == '0' || v == '1') && (after == '\0' || after == ' ' || after == '\t'))
			val = (v == '1') ? 1 : 0;
	}
	return val;
}
