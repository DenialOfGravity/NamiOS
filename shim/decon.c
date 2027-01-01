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

	uint32_t dma_pa = rd32(dpp_base + DPP_DMA_BASE_ADDR);
	uint32_t img_sz = rd32(dpp_base + DPP_DMA_IMG_SIZE);
	uint32_t src_sz = rd32(dpp_base + DPP_DMA_SRC_SIZE);
	uint32_t w = src_sz & 0x3fffU;
	uint32_t h = (src_sz >> 16) & 0x3fffU;
	if (w < 320U || w > 4096U || h < 320U || h > 4096U) {
		w = img_sz & 0x3fffU;
		h = (img_sz >> 16) & 0x3fffU;
	}
	log_printf("decon: base=%lx dpp=%lx dma_pa=%x img=%x src=%x (%ux%u)\n",
		   (uint64_t)decon_base, (uint64_t)dpp_base, dma_pa, img_sz, src_sz, w, h);

	if (dma_pa < 0x80000000U || (dma_pa & 0xfffU) != 0U ||
	    w < 320U || w > 4096U || h < 320U || h > 4096U) {
		log_printf("decon: DPP0 DMA inactive or out of range, skipped\n");
		return -1;
	}

	decon.fb_pa = (uintptr_t)dma_pa;
	decon.fb_w = w;
	decon.fb_h = h;
	decon.fb_stride = w * 4U;
	return 0;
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
