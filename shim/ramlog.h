#pragma once
#include <stdint.h>
#include "fdt.h"

/*
 * Configure RAM log stash addresses from FDT /memory and optional XNU payload
 * DRAM bounds. Returns 1 if a safe stash region exists, 0 if disabled.
 */
int ramlog_init(const struct fdt_mem_region *mem, int n_mem,
		uint64_t xnu_base, uint64_t xnu_size);

/* Rescue the previous kernel's console ring from RAM (before loading a new one). */
void ramlog_rescue(void);
/* Tell the next boot where this kernel's console ring is. */
void ramlog_arm(uint64_t ring_pa, uint64_t total_pa);
