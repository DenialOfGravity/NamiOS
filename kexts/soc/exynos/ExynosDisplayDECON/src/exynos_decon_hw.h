/*
 * exynos_decon_hw.h — Pure-C11/C++20 hardware register map, DMA address &
 * stride validation, tear-free DPP0/DECON0 shadow page-flip state machine,
 * and DECON0 vsync/frame-done IRQ helpers for Samsung Exynos / Google Tensor
 * (GS101/GS201, cal_9845/cal_9855) display controllers (SYS-78 / DSP-24 Step 4).
 *
 * Grounded in:
 *   - Google Tensor / Exynos CAL (`cal_9845` / `cal_9855` regs-decon.h,
 *     regs-dpp.h, dpp_reg.c, decon_reg.c)
 *   - Kaydn913/HackiOS-Pixel7Pro (`docs/GPU-PLAN.md` [MIT] &
 *     `MiniIOMobileFramebuffer.cpp` [APSL-2.0]) Pixel 7 Pro hardware-verified
 *     DPP0 RDMA (+0x40 base, +0x440 shadow, +0x04 IRQ) & DECON0 (+0x04 fc,
 *     +0x20 global_con, +0x30 trig_con, +0x50 shd_up_req, +0x60/+0x70 int,
 *     +0x2b0 of_level) sequences
 *   - Pixel 7 Pro (`cheetah` / GS201) merged FDT (`drmdecon@1C240000`,
 *     `drmdpp@1C0B0000`, `drmdsim@1C2C0000`, `sysmmu@1C100000`)
 *
 * 32-bit vs >4 GiB PA safety:
 *   GS201 DPP0 RDMA (`RDMA_BASEADDR_Y8` at +0x0040) is a strictly 32-bit DMA
 *   address register with NO upper-address (`_H`/`_MSB`) extension register.
 *   Raw physical addresses above 4 GiB (e.g. GS201 high DRAM 0x8_8000_0000+)
 *   MUST NEVER be truncated to 32 bits; they require 32-bit IOVA translation
 *   via `NAMI_IOMMU_DOMAIN_DISPLAY` (ExynosSysMMU v8) or must be rejected
 *   with ERANGE in bypass mode.
 *
 * Dual-compiled in ExynosDisplayDECON.kext (KERNEL) and standalone host
 * C11 ASan/UBSan + C++20 unit tests (!KERNEL).
 */
#ifndef _EXYNOS_DECON_HW_H_
#define _EXYNOS_DECON_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#include "nami_display.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * GS201 DECON0 register map (cal_9845 / cal_9855 regs-decon.h)
 * ========================================================================== */

#define EXYNOS_DECON_FRAME_COUNT        0x0004u /* increments at each TE frame start */
#define EXYNOS_DECON_GLOBAL_CON         0x0020u
#define EXYNOS_DECON_IDLE_STATUS        (1u << 5) /* 1 = idle, 0 = active transfer */

#define EXYNOS_DECON_TRIG_CON           0x0030u /* HW_SW_TRIG_CONTROL */
#define EXYNOS_DECON_HW_TRIG_EN         (1u << 0)
#define EXYNOS_DECON_HW_TRIG_MASK       (1u << 4) /* 0 = unmasked, 1 = masked */
#define EXYNOS_DECON_SW_TRIG_CMD        (1u << 8)
#define EXYNOS_DECON_HW_TE_CNT          0x0038u /* panel TE pulse counter */

#define EXYNOS_DECON_SHD_UP_REQ         0x0050u /* SHADOW_REG_UPDATE_REQ (self-clearing at TE) */
#define EXYNOS_DECON_SHD_UP_WIN0        (1u << 0)
#define EXYNOS_DECON_SHD_UP_WINDOWS     0x0000003fu /* WIN0..WIN5 shadow latch bits */
#define EXYNOS_DECON_SHD_UP_CMP         (1u << 20)
#define EXYNOS_DECON_SHD_UP_GLOBAL      (1u << 31)
#define EXYNOS_DECON_SHD_UP_ALL         (EXYNOS_DECON_SHD_UP_GLOBAL | \
                                         EXYNOS_DECON_SHD_UP_CMP    | \
                                         EXYNOS_DECON_SHD_UP_WINDOWS)

#define EXYNOS_DECON_INT_EN             0x0060u
#define EXYNOS_DECON_INT_PEND           0x0070u /* W1C */
#define EXYNOS_DECON_INT_EN_GLOBAL      (1u << 0)
#define EXYNOS_DECON_INT_FRAME_START    (1u << 12) /* 0x1000 */
#define EXYNOS_DECON_INT_FRAME_DONE     (1u << 13) /* 0x2000 */

#define EXYNOS_DECON_OF_LEVEL           0x02b0u /* [15:0] output FIFO occupancy */
#define EXYNOS_DECON_OF_LEVEL_MASK      0x0000ffffu

/* ==========================================================================
 * GS201 DPP0 RDMA register map (cal_9845 / cal_9855 regs-dpp.h)
 * ========================================================================== */

#define EXYNOS_RDMA_ENABLE              0x0000u
#define EXYNOS_RDMA_IRQ                 0x0004u /* W1C */
#define EXYNOS_RDMA_IRQ_FRAME_DONE      (1u << 16)
#define EXYNOS_RDMA_IRQ_ERRORS          ((1u << 26) | (1u << 25) | (1u << 24) | \
                                         (1u << 21) | (1u << 19) | (1u << 17))

#define EXYNOS_RDMA_IN_CTRL_0           0x0008u
#define EXYNOS_RDMA_SRC_SIZE            0x0010u /* GS201: (height << 16) | src_stride_px */
#define EXYNOS_RDMA_SRC_OFFSET          0x0014u /* GS201: (y << 16) | x */
#define EXYNOS_RDMA_IMG_SIZE            0x0018u /* GS201: (height << 16) | img_width_px */
#define EXYNOS_RDMA_IMG_SIZE_LEGACY     0x0020u /* pre-GS201 probe fallback */
#define EXYNOS_RDMA_SRC_SIZE_LEGACY     0x0024u /* pre-GS201 probe fallback */

#define EXYNOS_RDMA_BASEADDR_Y8         0x0040u /* 32-bit DMA base address (PA<4GiB or IOVA) */
#define EXYNOS_RDMA_BASEADDR_C8         0x0044u
#define EXYNOS_RDMA_BASEADDR_Y2         0x0048u
#define EXYNOS_RDMA_BASEADDR_C2         0x004cu
#define EXYNOS_RDMA_SHADOW_OFF          0x0400u /* shadow mirror (+0x440 = live BASEADDR_Y8) */

/* ==========================================================================
 * GS201 DSIM0 (cal_9845 / cal_9855) MIPI DSI command registers
 * ========================================================================== */

#define EXYNOS_DSIM_LINK_STATUS         0x004cu
#define EXYNOS_DSIM_PKTHDR              0x0058u
#define EXYNOS_DSIM_PAYLOAD             0x005cu
#define EXYNOS_DSIM_FIFOCTRL            0x0068u
#define EXYNOS_DSIM_CMD_CONFIG          0x0080u

#define EXYNOS_DSIM_LINK_ULPS           (1u << 18)
#define EXYNOS_DSIM_TX_EMPTY            ((1u << 10) | (1u << 8))

/* ==========================================================================
 * Alignment, geometry, and DMA bounds
 * ========================================================================== */

#define EXYNOS_DECON_ADDR_ALIGN         64u     /* 64-byte AXI burst alignment */
#define EXYNOS_DECON_STRIDE_ALIGN       64u     /* 64-byte row alignment (16 BGRA pixels) */
#define EXYNOS_DECON_MIN_DIM            320u
#define EXYNOS_DECON_MAX_DIM            4096u
#define EXYNOS_DECON_MAX_SRC_PX         0x3fffu /* 14-bit width/height field in RDMA_SRC_SIZE */

#define EXYNOS_DECON_BYPASS_MIN_PA      0x80000000ULL /* low DRAM window start */
#define EXYNOS_DECON_DMA_MAX_32         0xFFFFFFFFULL /* 32-bit RDMA_BASEADDR_Y8 limit */
#define EXYNOS_DECON_IOVA_MIN           0x01000000ULL /* matches ExynosSysMMU IOVA floor */
#define EXYNOS_DECON_IOVA_MAX           0xF0000000ULL /* matches ExynosSysMMU IOVA ceiling */
#define EXYNOS_DECON_FB_IOVA_HINT       0x80000000ULL /* above DYN (0x10..0x40) & SLOT (0x40..0x80) */

#define EXYNOS_DECON_MAX_DMA_ERRORS     3u
#define EXYNOS_DECON_MAX_MISSED_FLIPS   3u
#define EXYNOS_DECON_IRQ_STORM_LIMIT    256u

#define EXYNOS_DECON_IRQ_NONE           0u
#define EXYNOS_DECON_IRQ_FRAME_START    1u
#define EXYNOS_DECON_IRQ_FRAME_DONE     2u
#define EXYNOS_DECON_IRQ_STORM          0x80000000u

/* ==========================================================================
 * Pure address, stride, and frame validation helpers
 * ========================================================================== */

/*
 * Validate a 64-bit DMA address for 32-bit GS201 RDMA_BASEADDR_Y8.
 * Returns 0 and writes *addr32_out on success, or:
 *   EINVAL — zero, misaligned (< 64 B), or outside valid bypass/IOVA range
 *   ERANGE — exceeds 32-bit DMA space (> 0xFFFFFFFFULL; refuses silent truncation!)
 */
static inline int
exynos_decon_validate_dma_addr(uint64_t addr, bool iommu_active, uint32_t *addr32_out)
{
	if (addr == 0ULL || (addr & (EXYNOS_DECON_ADDR_ALIGN - 1ULL)) != 0ULL) {
		return EINVAL;
	}
	if (addr > EXYNOS_DECON_DMA_MAX_32) {
		return ERANGE;
	}
	if (iommu_active) {
		if (addr < EXYNOS_DECON_IOVA_MIN || addr > EXYNOS_DECON_IOVA_MAX) {
			return EINVAL;
		}
	} else {
		if (addr < EXYNOS_DECON_BYPASS_MIN_PA) {
			return EINVAL;
		}
	}
	if (addr32_out != NULL) {
		*addr32_out = (uint32_t)addr;
	}
	return 0;
}

/*
 * Validate 32-bpp BGRA geometry and encode GS201 RDMA_SRC_SIZE / RDMA_IMG_SIZE.
 * For 1440x3120 BGRA with stride 5760 (90 * 64):
 *   src_size = (3120 << 16) | 1440, img_size = (3120 << 16) | 1440.
 * For padded 64B/256B strides (e.g. stride 5888 -> 1472 px):
 *   src_size = (3120 << 16) | 1472, img_size = (3120 << 16) | 1440.
 */
static inline int
exynos_decon_validate_stride(uint32_t width, uint32_t height, uint32_t stride_bytes,
    uint32_t *src_size_out, uint32_t *img_size_out)
{
	if (width < EXYNOS_DECON_MIN_DIM || width > EXYNOS_DECON_MAX_DIM ||
	    height < EXYNOS_DECON_MIN_DIM || height > EXYNOS_DECON_MAX_DIM) {
		return EINVAL;
	}
	uint32_t min_stride = width * 4u;
	if (stride_bytes < min_stride || (stride_bytes & (EXYNOS_DECON_STRIDE_ALIGN - 1u)) != 0u) {
		return EINVAL;
	}
	uint32_t src_px = stride_bytes / 4u;
	if (src_px < width || src_px > EXYNOS_DECON_MAX_SRC_PX || height > EXYNOS_DECON_MAX_SRC_PX) {
		return EINVAL;
	}
	if (src_size_out != NULL) {
		*src_size_out = (height << 16) | src_px;
	}
	if (img_size_out != NULL) {
		*img_size_out = (height << 16) | width;
	}
	return 0;
}

/*
 * Validate an AppleCLCD `nami_fb_hw_frame` for single-pipe 1:1 BGRA DPP0 scanout.
 *   - nl == 1: uses `ly[0].iova` (32-bit SysMMU IOVA or <4 GiB bypass PA),
 *     requires linear BGRA, full-panel 1:1 rect, zero offset, 64 B aligned stride.
 *   - nl == 0: legacy single-surface bypass path ONLY (`!iommu_active`),
 *     uses `legacy_pa` (<4 GiB), linear BGRA, exact panel dimensions.
 */
static inline int
exynos_decon_validate_scanout_frame(const struct nami_fb_hw_frame *frame,
    uint32_t panel_w, uint32_t panel_h, bool iommu_active,
    uint32_t *dma_addr_out, uint32_t *stride_out)
{
	if (frame == NULL || panel_w == 0u || panel_h == 0u) {
		return EINVAL;
	}

	uint64_t raw_addr = 0ULL;
	uint32_t stride = 0u;

	if (frame->nl == 1u) {
		const struct nami_fb_hw_layer *ly = &frame->ly[0];
		if (ly->fmt_kind != NAMI_FB_LY_FMT_BGRA || ly->ubwc_live != 0u || ly->offset != 0u) {
			return ENOTSUP;
		}
		if (ly->sx != 0u || ly->sy != 0u || ly->dx != 0u || ly->dy != 0u ||
		    ly->sw != panel_w || ly->sh != panel_h ||
		    ly->dw != panel_w || ly->dh != panel_h) {
			return EINVAL;
		}
		if (ly->surf_w != 0u && (ly->surf_w < panel_w || ly->surf_h < panel_h)) {
			return EINVAL;
		}
		raw_addr = (uint64_t)ly->iova;
		stride = ly->bytes_per_row;
	} else if (frame->nl == 0u) {
		if (iommu_active) {
			/* Refusing raw legacy_pa when SysMMU translation is active prevents PA/IOVA aliasing. */
			return EINVAL;
		}
		if (frame->legacy_ubwc_live != 0u) {
			return ENOTSUP;
		}
		if (frame->legacy_w != panel_w || frame->legacy_h != panel_h) {
			return EINVAL;
		}
		raw_addr = (uint64_t)frame->legacy_pa;
		stride = frame->legacy_stride;
	} else {
		return ENOTSUP;
	}

	int rc = exynos_decon_validate_stride(panel_w, panel_h, stride, NULL, NULL);
	if (rc != 0) {
		return rc;
	}
	uint32_t addr32 = 0u;
	rc = exynos_decon_validate_dma_addr(raw_addr, iommu_active, &addr32);
	if (rc != 0) {
		return rc;
	}
	if (dma_addr_out != NULL) {
		*dma_addr_out = addr32;
	}
	if (stride_out != NULL) {
		*stride_out = stride;
	}
	return 0;
}

/* ==========================================================================
 * Dual-compiled DECON0 + DPP0 hardware register I/O & flip state machine
 * ========================================================================== */

struct exynos_decon_io_ops {
	uint32_t (*decon_rd32)(void *ctx, uint32_t off);
	void     (*decon_wr32)(void *ctx, uint32_t off, uint32_t val);
	uint32_t (*dpp_rd32)(void *ctx, uint32_t off);
	void     (*dpp_wr32)(void *ctx, uint32_t off, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t us);
};

struct exynos_decon_flip_hw {
	const struct exynos_decon_io_ops *io;
	void                             *io_ctx;

	bool     dpp_ready;
	bool     iommu_active;
	bool     degraded;

	uint32_t panel_w;
	uint32_t panel_h;
	uint32_t boot_stride;
	uint32_t cur_stride;
	uint32_t boot_src_size;
	uint32_t fb_dma_addr;    /* active boot FB DMA address (PA<4GiB or mapped IOVA) */

	uint32_t active_addr;    /* last hardware-verified shadowed address */
	uint32_t pending_addr;   /* address programmed for next TE latch */
	uint32_t pending_fc;     /* DECON_FRAME_COUNT captured at flip arm */
	bool     flip_pending;

	/* Telemetry & error guards */
	uint32_t flips_armed;
	uint32_t flips_verified;
	uint32_t flips_missed;
	uint32_t consecutive_misses;
	uint32_t dma_errors;
	uint32_t dma_error_mask;
	uint32_t irq_empty_run;
	uint32_t irq_empty_total;
};

static inline uint32_t
exynos_decon_rd(const struct exynos_decon_flip_hw *hw, uint32_t off)
{
	return hw->io->decon_rd32(hw->io_ctx, off);
}

static inline void
exynos_decon_wr(const struct exynos_decon_flip_hw *hw, uint32_t off, uint32_t val)
{
	hw->io->decon_wr32(hw->io_ctx, off, val);
}

static inline uint32_t
exynos_dpp_rd(const struct exynos_decon_flip_hw *hw, uint32_t off)
{
	return hw->io->dpp_rd32(hw->io_ctx, off);
}

static inline void
exynos_dpp_wr(const struct exynos_decon_flip_hw *hw, uint32_t off, uint32_t val)
{
	hw->io->dpp_wr32(hw->io_ctx, off, val);
}

static inline bool
exynos_decon_hw_trig_active(const struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->decon_rd32 == NULL) {
		return false;
	}
	uint32_t r30 = exynos_decon_rd(hw, EXYNOS_DECON_TRIG_CON);
	return (r30 & (EXYNOS_DECON_HW_TRIG_EN | EXYNOS_DECON_HW_TRIG_MASK)) ==
	       EXYNOS_DECON_HW_TRIG_EN;
}

static inline void
exynos_decon_hw_mask_trigger(const struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL) {
		return;
	}
	uint32_t r30 = exynos_decon_rd(hw, EXYNOS_DECON_TRIG_CON);
	exynos_decon_wr(hw, EXYNOS_DECON_TRIG_CON, r30 | EXYNOS_DECON_HW_TRIG_MASK);
}

static inline void
exynos_decon_hw_unmask_trigger(const struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL) {
		return;
	}
	uint32_t r30 = exynos_decon_rd(hw, EXYNOS_DECON_TRIG_CON);
	exynos_decon_wr(hw, EXYNOS_DECON_TRIG_CON,
	    (r30 & ~EXYNOS_DECON_HW_TRIG_MASK) | EXYNOS_DECON_HW_TRIG_EN);
}

/* Wait until DECON0 reports IDLE_STATUS and output FIFO occupancy is 0. */
static inline bool
exynos_decon_hw_wait_idle(const struct exynos_decon_flip_hw *hw, uint32_t timeout_us)
{
	if (hw == NULL || hw->io == NULL || hw->io->decon_rd32 == NULL) {
		return false;
	}
	const uint32_t step_us = 20u;
	for (uint32_t waited = 0u; waited <= timeout_us; waited += step_us) {
		uint32_t gcon = exynos_decon_rd(hw, EXYNOS_DECON_GLOBAL_CON);
		uint32_t ofl  = exynos_decon_rd(hw, EXYNOS_DECON_OF_LEVEL) & EXYNOS_DECON_OF_LEVEL_MASK;
		if ((gcon & EXYNOS_DECON_IDLE_STATUS) != 0u && ofl == 0u) {
			return true;
		}
		if (hw->io->delay_us != NULL && waited < timeout_us) {
			hw->io->delay_us(hw->io_ctx, step_us);
		}
	}
	return false;
}

/* Poll & clear any pending RDMA error bits; returns true if hw became degraded. */
static inline bool
exynos_decon_hw_poll_rdma_errors(struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL || !hw->dpp_ready) {
		return false;
	}
	uint32_t irq = exynos_dpp_rd(hw, EXYNOS_RDMA_IRQ);
	uint32_t err = irq & EXYNOS_RDMA_IRQ_ERRORS;
	if (err != 0u) {
		hw->dma_errors++;
		hw->dma_error_mask |= err;
		exynos_dpp_wr(hw, EXYNOS_RDMA_IRQ, err); /* W1C */
		if (hw->dma_errors >= EXYNOS_DECON_MAX_DMA_ERRORS) {
			hw->degraded = true;
		}
	}
	return hw->degraded;
}

/*
 * Program DPP0 RDMA_BASEADDR_Y8 (+ RDMA_SRC_SIZE if stride changed), request
 * DECON0 shadow update (GLOBAL | CMP | WINDOWS), and ensure HW TE trigger is
 * unmasked and enabled so the new buffer latches atomically on the next TE edge.
 */
static inline int
exynos_decon_hw_arm_flip(struct exynos_decon_flip_hw *hw, uint32_t dma_addr32,
    uint32_t stride_bytes, uint32_t *fc_out)
{
	if (hw == NULL || hw->io == NULL || !hw->dpp_ready || hw->degraded) {
		return ENODEV;
	}
	int rc = exynos_decon_validate_dma_addr((uint64_t)dma_addr32, hw->iommu_active, NULL);
	if (rc != 0) {
		return rc;
	}
	uint32_t want_stride = stride_bytes != 0u ? stride_bytes : hw->boot_stride;
	uint32_t src_reg = 0u;
	rc = exynos_decon_validate_stride(hw->panel_w, hw->panel_h, want_stride, &src_reg, NULL);
	if (rc != 0) {
		return rc;
	}

	if (exynos_decon_hw_poll_rdma_errors(hw)) {
		return EIO;
	}

	if (want_stride != hw->cur_stride) {
		exynos_dpp_wr(hw, EXYNOS_RDMA_SRC_SIZE, src_reg);
		hw->cur_stride = want_stride;
	}
	exynos_dpp_wr(hw, EXYNOS_RDMA_BASEADDR_Y8, dma_addr32);

	uint32_t fc = exynos_decon_rd(hw, EXYNOS_DECON_FRAME_COUNT);
	uint32_t shd = exynos_decon_rd(hw, EXYNOS_DECON_SHD_UP_REQ);
	exynos_decon_wr(hw, EXYNOS_DECON_SHD_UP_REQ, shd | EXYNOS_DECON_SHD_UP_ALL);
	exynos_decon_hw_unmask_trigger(hw);

	hw->pending_addr = dma_addr32;
	hw->pending_fc   = fc;
	hw->flip_pending = true;
	hw->flips_armed++;

	if (fc_out != NULL) {
		*fc_out = fc;
	}
	return 0;
}

/*
 * Check whether the pending DPP0/DECON0 flip has latched onto the live scanout
 * shadow registers at a TE edge.
 *
 * Returns true when:
 *   - Hardware verified: (fc_delta >= 1 || virq_passed) && shadow update bits
 *     cleared && RDMA_SHADOW_BASEADDR_Y8 == pending_addr
 *   - Fallback timeout: fc_delta >= 2 (counts miss; >= 3 consecutive misses
 *     degrades cleanly to single-buffer fallback while returning true so the
 *     caller never deadlocks)
 */
static inline bool
exynos_decon_hw_check_latch(struct exynos_decon_flip_hw *hw, uint32_t flip_frame,
    bool virq_passed, uint32_t *frames_out, bool *bits_clear_out)
{
	if (hw == NULL || hw->io == NULL || !hw->dpp_ready) {
		if (frames_out != NULL) {
			*frames_out = 0u;
		}
		if (bits_clear_out != NULL) {
			*bits_clear_out = true;
		}
		return true;
	}

	(void)exynos_decon_hw_poll_rdma_errors(hw);

	uint32_t cur_fc = exynos_decon_rd(hw, EXYNOS_DECON_FRAME_COUNT);
	uint32_t frames = cur_fc - flip_frame;
	uint32_t shd = exynos_decon_rd(hw, EXYNOS_DECON_SHD_UP_REQ);
	bool shd_clear = (shd & (EXYNOS_DECON_SHD_UP_GLOBAL | EXYNOS_DECON_SHD_UP_WIN0)) == 0u;
	uint32_t shadow_addr = exynos_dpp_rd(hw, EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8);
	bool shadow_match = (!hw->flip_pending) || (shadow_addr == hw->pending_addr);

	if (frames_out != NULL) {
		*frames_out = frames;
	}
	if (bits_clear_out != NULL) {
		*bits_clear_out = shd_clear && shadow_match;
	}

	if ((frames >= 1u || virq_passed) && shd_clear && shadow_match) {
		if (hw->flip_pending) {
			hw->active_addr = shadow_addr;
			hw->flip_pending = false;
			hw->flips_verified++;
			hw->consecutive_misses = 0u;
		}
		return true;
	}

	if (frames >= 2u) {
		if (hw->flip_pending) {
			if (shadow_match) {
				hw->active_addr = shadow_addr;
				hw->flips_verified++;
				hw->consecutive_misses = 0u;
			} else {
				hw->flips_missed++;
				hw->consecutive_misses++;
				if (hw->consecutive_misses >= EXYNOS_DECON_MAX_MISSED_FLIPS) {
					hw->degraded = true;
				}
			}
			hw->flip_pending = false;
		}
		return true;
	}

	return false;
}

/* Query NAMI_DISPLAY_FLIP_* state for nami_fb_hw_ops.flip_state(). */
static inline int
exynos_decon_hw_flip_state(struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || !hw->dpp_ready || !hw->flip_pending) {
		return NAMI_DISPLAY_FLIP_LATCHED;
	}
	uint32_t frames = 0u;
	bool clear = false;
	if (!exynos_decon_hw_check_latch(hw, hw->pending_fc, false, &frames, &clear)) {
		return NAMI_DISPLAY_FLIP_PENDING;
	}
	return clear ? NAMI_DISPLAY_FLIP_LATCHED : NAMI_DISPLAY_FLIP_LATE;
}

/* Restore DPP0 RDMA to the boot framebuffer DMA address and boot stride. */
static inline void
exynos_decon_hw_restore_fb(struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL || !hw->dpp_ready || hw->fb_dma_addr == 0u) {
		return;
	}
	if (hw->boot_src_size != 0u && hw->cur_stride != hw->boot_stride) {
		exynos_dpp_wr(hw, EXYNOS_RDMA_SRC_SIZE, hw->boot_src_size);
		hw->cur_stride = hw->boot_stride;
	}
	exynos_dpp_wr(hw, EXYNOS_RDMA_BASEADDR_Y8, hw->fb_dma_addr);
	uint32_t shd = exynos_decon_rd(hw, EXYNOS_DECON_SHD_UP_REQ);
	exynos_decon_wr(hw, EXYNOS_DECON_SHD_UP_REQ, shd | EXYNOS_DECON_SHD_UP_ALL);
	exynos_decon_hw_unmask_trigger(hw);
	hw->pending_addr = hw->fb_dma_addr;
	hw->pending_fc   = exynos_decon_rd(hw, EXYNOS_DECON_FRAME_COUNT);
	hw->flip_pending = false;
}

/*
 * Service DECON0 interrupt pending status (W1C) with storm guard.
 * Returns bitmask of EXYNOS_DECON_IRQ_{FRAME_START,FRAME_DONE,STORM}.
 */
static inline uint32_t
exynos_decon_hw_handle_irq(struct exynos_decon_flip_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->decon_rd32 == NULL) {
		return EXYNOS_DECON_IRQ_NONE;
	}
	uint32_t en = exynos_decon_rd(hw, EXYNOS_DECON_INT_EN);
	uint32_t pend = exynos_decon_rd(hw, EXYNOS_DECON_INT_PEND);
	uint32_t active = pend & en & (EXYNOS_DECON_INT_FRAME_START | EXYNOS_DECON_INT_FRAME_DONE);
	if (active == 0u) {
		hw->irq_empty_total++;
		if (++hw->irq_empty_run > EXYNOS_DECON_IRQ_STORM_LIMIT) {
			exynos_decon_wr(hw, EXYNOS_DECON_INT_EN, en & ~EXYNOS_DECON_INT_EN_GLOBAL);
			if (pend != 0u) {
				exynos_decon_wr(hw, EXYNOS_DECON_INT_PEND, pend);
			}
			return EXYNOS_DECON_IRQ_STORM;
		}
		return EXYNOS_DECON_IRQ_NONE;
	}
	hw->irq_empty_run = 0u;
	exynos_decon_wr(hw, EXYNOS_DECON_INT_PEND, active); /* W1C */

	uint32_t ev = EXYNOS_DECON_IRQ_NONE;
	if ((active & EXYNOS_DECON_INT_FRAME_START) != 0u) {
		ev |= EXYNOS_DECON_IRQ_FRAME_START;
	}
	if ((active & EXYNOS_DECON_INT_FRAME_DONE) != 0u) {
		ev |= EXYNOS_DECON_IRQ_FRAME_DONE;
	}
	return ev;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_DECON_HW_H_ */
