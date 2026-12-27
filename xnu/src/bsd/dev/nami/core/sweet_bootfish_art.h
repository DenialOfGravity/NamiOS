/*
 * Compatibility wrapper for nami_bootfish_art.h (SYS-28).
 * Preserves legacy Pixel 5 1080x2340 constants/helper while delegating all
 * species definitions, bitmaps, and dynamic layout to nami_bootfish_art.h.
 */
#ifndef _SWEET_BOOTFISH_ART_H_
#define _SWEET_BOOTFISH_ART_H_

#include "nami_bootfish_art.h"

#define BOOTFISH_CELLS  7
#define BOOTFISH_FRAMES NAMI_BOOTFISH_FRAMES
#define BOOTFISH_S      8
#define BOOTFISH_X      ((1080 - BOOTFISH_CELLS * 8 * BOOTFISH_S) / 2)
#define BOOTFISH_Y      1010

static inline void
bootfish_cell(volatile uint32_t *fb, uint32_t stride_px, int i, int from, int to)
{
	const struct nami_bootfish_spec *redfin = &nami_bootfish_catalog[0];
	struct nami_bootfish_layout lay = nami_bootfish_compute_layout(1080, 2340, redfin->len);
	nami_bootfish_draw_cell(fb, stride_px, 1080, 2340, redfin, &lay, i, from, to, 0);
}

#endif /* !_SWEET_BOOTFISH_ART_H_ */
