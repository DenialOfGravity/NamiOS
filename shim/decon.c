/*
 * Exynos / Google Tensor (GS201) DECON0 + DPP0_DMA warm framebuffer discovery
 * and command-mode scanout trigger, strictly gated on live FDT discovery
 * (`samsung,exynos-decon` and `samsung,exynos-dpp`).
 *
 * Never touches hardware when decon_base == 0 (e.g. Qualcomm, QEMU, or unknown
 * boards). Register sequence adapted from hackios-cheetah-27.2 (MIT).
 */
#include <stdint.h>
#include "decon.h"
#include "log.h"
#include "util.h"

/*
 * GS201 DPU_DMA (DPP0_DMA @ 0x1c0b0000) active geometry registers verified on
 * Pixel 7 Pro hardware: SRC_SIZE at +0x10 and IMG_SIZE at +0x18 (0x0c3005a0 =
 * 3120x1440), BASE_ADDR at +0x40 (0xfac00000). Legacy +0x20/+0x24 kept as
 * fallback for other Exynos DPU revisions.
 */
#define DPP_DMA_SRC_SIZE_GS201	0x10U
#define DPP_DMA_IMG_SIZE_GS201	0x18U
#define DPP_DMA_IMG_SIZE	0x20U
#define DPP_DMA_SRC_SIZE	0x24U
#define DPP_DMA_BASE_ADDR	0x40U

#define DECON_SW_TRIG		0x30U
#define DECON_HW_TRIG		0x50U

struct decon_state decon;

int decon_probe(uintptr_t decon_base, uintptr_t dpp_base)
{
	vzero(&decon, sizeof(decon));
	if (!decon_base) {
		log_printf("decon: absent in FDT, skipped\n");
		return -1;
	}
	decon.decon_base = decon_base;
	decon.dpp_base = dpp_base;

	if (!dpp_base) {
		log_printf("decon: base %lx but no samsung,exynos-dpp in FDT\n",
			   (uint64_t)decon_base);
		return -1;
	}

	for (uint32_t ch = 0; ch < 6U; ch++) {
		uintptr_t dpp = dpp_base + (uintptr_t)ch * 0x1000U;
		uint32_t dma_pa = rd32(dpp + DPP_DMA_BASE_ADDR);
		uint32_t src_sz = rd32(dpp + DPP_DMA_SRC_SIZE_GS201);
		uint32_t img_sz = rd32(dpp + DPP_DMA_IMG_SIZE_GS201);
		uint32_t w = src_sz & 0x3fffU;
		uint32_t h = (src_sz >> 16) & 0x3fffU;
		if (w < 320U || w > 4096U || h < 320U || h > 4096U) {
			w = img_sz & 0x3fffU;
			h = (img_sz >> 16) & 0x3fffU;
		}
		if (w < 320U || w > 4096U || h < 320U || h > 4096U) {
			uint32_t leg_src = rd32(dpp + DPP_DMA_SRC_SIZE);
			uint32_t leg_img = rd32(dpp + DPP_DMA_IMG_SIZE);
			w = leg_src & 0x3fffU;
			h = (leg_src >> 16) & 0x3fffU;
			if (w < 320U || w > 4096U || h < 320U || h > 4096U) {
				w = leg_img & 0x3fffU;
				h = (leg_img >> 16) & 0x3fffU;
			}
		}
		if (ch == 0U || (dma_pa >= 0x80000000U && (dma_pa & 0xfffU) == 0U))
			log_printf("decon: dpp%u=%lx dma_pa=%x src=%x img=%x (%ux%u)\n",
				   ch, (uint64_t)dpp, dma_pa, src_sz, img_sz, w, h);
		if (dma_pa >= 0x80000000U && (dma_pa & 0xfffU) == 0U &&
		    w >= 320U && w <= 4096U && h >= 320U && h <= 4096U) {
			decon.dpp_base = dpp;
			decon.fb_pa = (uintptr_t)dma_pa;
			decon.fb_w = w;
			decon.fb_h = h;
			decon.fb_stride = w * 4U;
			return 0;
		}
	}

	log_printf("decon: no active DPP0..5 DMA found, skipped\n");
	return -1;
}

void decon_trigger(void)
{
	if (!decon.decon_base || !decon.fb_pa)
		return;
	uintptr_t d = decon.decon_base;
	uint32_t r50 = rd32(d + DECON_HW_TRIG);
	wr32(d + DECON_HW_TRIG, r50 | (1U << 31) | (1U << 20));
	delay_ms(10);
	uint32_t r30 = rd32(d + DECON_SW_TRIG);
	wr32(d + DECON_SW_TRIG, (r30 & ~(1U << 4)) | 1U);
	log_printf("decon: scanout triggered (+50 %x->%x +30 %x->%x)\n",
		   r50, rd32(d + DECON_HW_TRIG), r30, rd32(d + DECON_SW_TRIG));
}
