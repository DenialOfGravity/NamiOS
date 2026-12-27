#pragma once
#include <stdint.h>

/* Return FDT header totalsize if `fdt` has valid magic and size <= max_size, else 0. */
uint32_t fdt_totalsize(uintptr_t fdt, uint32_t max_size);

/* Read a u32/u64 (cell-size agnostic) property of /chosen. Returns 0 if absent. */
int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
