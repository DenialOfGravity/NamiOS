#pragma once
#include <stdint.h>

struct decon_state {
	uintptr_t decon_base;
	uintptr_t dpp_base;
	uintptr_t fb_pa;
	uint32_t fb_w;
	uint32_t fb_h;
	uint32_t fb_stride;
};

extern struct decon_state decon;

/*
 * Probe an active bootloader framebuffer from Exynos DPP0_DMA + DECON0,
 * strictly gated on FDT discovery (`samsung,exynos-decon` + `samsung,exynos-dpp`).
 * Returns 0 on success with `decon.fb_*` populated, -1 if absent or uninitialized.
 */
int decon_probe(uintptr_t decon_base, uintptr_t dpp_base);

/*
 * Enable continuous command-mode scanout on the active ABL DECON0 link so writes
 * to the bootloader framebuffer appear on screen (adapted from hackios-cheetah-27.2, MIT).
 */
void decon_trigger(void);
