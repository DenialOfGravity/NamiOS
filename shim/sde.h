#pragma once
#include <stdint.h>

struct sde_state {
	uintptr_t mdp_base;
	uintptr_t ctl, pipe, intf;	/* active CTL, first fetching pipe, active INTF */
	int pipe_index;
	int intf_index;
	uint32_t tear_en;
	uintptr_t fb_pa;
	uint32_t fb_w, fb_h, fb_stride;
};

extern struct sde_state sde;

/* Return 1 if MDSS_HW_VERSION (`hw`) is a supported DPU major (5.x or 6.x), 0 otherwise. */
int sde_hw_supported(uint32_t hw);

/* Probe Qualcomm MDSS/SDE at `mdp_base` (from FDT). Returns 0 if active pipe found, -1 otherwise. */
int sde_probe(uintptr_t mdp_base);
void sde_sample(const char *what, int n, unsigned ms);
void sde_kick(void);
void sde_autorefresh(int frames);
