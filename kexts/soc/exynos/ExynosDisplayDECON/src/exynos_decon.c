/*
 * exynos_decon.c — Portable Samsung Exynos / Google Tensor (GS201) DECON0 /
 * DPP0 / DSIM0 display controller, tear-free hardware page-flip, optional
 * vsync IRQ, and MIPI DSI host kext (SYS-78 / DSP-24 Step 4).
 *
 * Adapted from hackios-cheetah-27.2 (MIT / APSL-2.0: lynxld.c & backlight.c)
 * and Kaydn913/HackiOS-Pixel7Pro (MIT / APSL-2.0: docs/GPU-PLAN.md &
 * MiniIOMobileFramebuffer.cpp DPP0 RDMA_BASEADDR_Y8 + DECON0 shadow-update
 * flip sequencing).
 *
 * Registers core/nami_display.h (`nami_dpu_ops`, `nami_display_caps`, and
 * `nami_fb_hw_ops`) and pairs with any pluggable `nami_panel_ops` kext (e.g.
 * NamiPanelS6E3HC4) via `nami_panel_select()`, plus optional 36-bit->32-bit
 * DMA translation via `core/nami_iommu.h` (`NAMI_IOMMU_DOMAIN_DISPLAY`,
 * ExynosSysMMU v8) so >4 GiB Mali-rendered IOSurfaces can scan out zero-copy
 * through 32-bit GS201 DPP0 RDMA without ever truncating high physical bits.
 *
 * 100% portable KPI ABI v2 pure C (zero peer kext dependencies, zero
 * FROM_MACROS, zero private Apple exports).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_iommu.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

#include "exynos_decon_hw.h"

#define ED_FLIP_IOVA_CACHE_SLOTS 4u

struct ed_flip_iova_ent {
	uint64_t pa;
	uint64_t iova;
	uint64_t len;
};

static struct {
	vm_offset_t decon_va;
	vm_offset_t dsim_va;
	vm_offset_t dpp_va;
	vm_offset_t fb_va;
	uint64_t    fb_pa;
	uint64_t    fb_bytes;
	uint64_t    fb_iova;
	uint32_t    fb_w;
	uint32_t    fb_h;
	uint32_t    fb_stride;
	uint32_t    refresh_hz;

	const struct nami_panel_ops *panel;
	bool        dsim_ok;
	bool        dpp_ok;
	bool        flip_want;
	bool        flip_enabled;
	bool        iommu_want;
	bool        iommu_probed;
	bool        iommu_active;
	bool        powered;
	bool        scanout_active;
	uint64_t    vsync_seq;

	nami_iommu_domain_t *iommu_dom;
	struct ed_flip_iova_ent flip_cache[ED_FLIP_IOVA_CACHE_SLOTS];
	uint32_t    flip_cache_next;

	nami_kpi_mtx_t dsim_lock;
	nami_kpi_mtx_t flip_lock;
	const struct nami_fb_shell_cb *shell_cb;
	void       *shell_ctx;

	struct exynos_decon_flip_hw flip_hw;

	/* Optional DECON0 frame_start hardware vsync IRQ (boot-arg deconvirq=1|2). */
	uint32_t    irq_frame_start;
	uint32_t    irq_frame_done;
	uint32_t    virq_boot_mode;
	bool        virq_avail;
	bool        virq_attached;
	bool        virq_thread_on;
	bool        virq_masked;
	uint32_t    virq_mode;
	uint32_t    virq_saved_int_en;
	volatile uint32_t virq_seq;
	uint64_t    virq_last_abs;
	uint32_t    virq_last_fc;
	volatile uint64_t virq_count;
	volatile uint64_t virq_posted;
	uint64_t    virq_taken;
	uint32_t    virq_irq_ticks;
	uint32_t    virq_fb_ticks;
	uint32_t    virq_masks;
} edisp;

static inline uint32_t
ed_r32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
ed_w32(vm_offset_t addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint32_t
ed_io_decon_rd32(__unused void *ctx, uint32_t off)
{
	return edisp.decon_va != 0 ? ed_r32(edisp.decon_va + off) : 0u;
}

static void
ed_io_decon_wr32(__unused void *ctx, uint32_t off, uint32_t val)
{
	if (edisp.decon_va != 0) {
		ed_w32(edisp.decon_va + off, val);
	}
}

static uint32_t
ed_io_dpp_rd32(__unused void *ctx, uint32_t off)
{
	return edisp.dpp_va != 0 ? ed_r32(edisp.dpp_va + off) : 0u;
}

static void
ed_io_dpp_wr32(__unused void *ctx, uint32_t off, uint32_t val)
{
	if (edisp.dpp_va != 0) {
		ed_w32(edisp.dpp_va + off, val);
	}
}

static void
ed_io_delay_us(__unused void *ctx, uint32_t us)
{
	nami_kpi_delay_us(us);
}

static const struct exynos_decon_io_ops ed_hw_io_ops = {
	.decon_rd32 = ed_io_decon_rd32,
	.decon_wr32 = ed_io_decon_wr32,
	.dpp_rd32   = ed_io_dpp_rd32,
	.dpp_wr32   = ed_io_dpp_wr32,
	.delay_us   = ed_io_delay_us,
};

/* ==========================================================================
 * DSIM0 MIPI DSI host command transport
 * ========================================================================== */

static bool
ed_dsim_wait_empty(uint32_t timeout_us)
{
	for (uint32_t waited = 0; waited < timeout_us; waited += 20u) {
		if ((ed_r32(edisp.dsim_va + EXYNOS_DSIM_FIFOCTRL) & EXYNOS_DSIM_TX_EMPTY) ==
		    EXYNOS_DSIM_TX_EMPTY) {
			return true;
		}
		nami_kpi_delay_us(20u);
	}
	return false;
}

static bool
ed_dsim_send_locked(const struct nami_dsi_cmd *cmd)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0 || cmd == NULL ||
	    cmd->payload == NULL || cmd->len == 0 || cmd->len > 28u) {
		return false;
	}
	if (!ed_dsim_wait_empty(20000u)) {
		return false;
	}

	uint32_t hdr = 0;
	if (cmd->len == 1u) {
		uint8_t dt = cmd->dtype ? cmd->dtype : NAMI_DSI_DCS_SHORT_WRITE;
		hdr = (uint32_t)dt | ((uint32_t)cmd->payload[0] << 8);
	} else if (cmd->len == 2u) {
		uint8_t dt = cmd->dtype ? cmd->dtype : NAMI_DSI_DCS_SHORT_WRITE_PARAM;
		hdr = (uint32_t)dt | ((uint32_t)cmd->payload[0] << 8) | ((uint32_t)cmd->payload[1] << 16);
	} else {
		uint8_t dt = cmd->dtype ? cmd->dtype : NAMI_DSI_DCS_LONG_WRITE;
		for (uint32_t i = 0; i < cmd->len; i += 4u) {
			uint32_t word = 0;
			for (uint32_t j = 0; j < 4u && (i + j) < cmd->len; j++) {
				word |= (uint32_t)cmd->payload[i + j] << (8u * j);
			}
			ed_w32(edisp.dsim_va + EXYNOS_DSIM_PAYLOAD, word);
		}
		hdr = (uint32_t)dt | ((uint32_t)cmd->len << 8);
	}

	ed_w32(edisp.dsim_va + EXYNOS_DSIM_PKTHDR, hdr);
	uint32_t cfg = ed_r32(edisp.dsim_va + EXYNOS_DSIM_CMD_CONFIG);
	if (cfg & (1u << 16)) {
		ed_w32(edisp.dsim_va + EXYNOS_DSIM_CMD_CONFIG, cfg | (1u << 17));
	}
	return ed_dsim_wait_empty(20000u);
}

static bool
ed_dsi_host_send(__unused void *ctx, const struct nami_dsi_cmd *cmd)
{
	if (edisp.dsim_lock != NULL) {
		nami_kpi_mtx_lock(edisp.dsim_lock);
	}
	bool ok = ed_dsim_send_locked(cmd);
	if (edisp.dsim_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.dsim_lock);
	}
	return ok;
}

static void
ed_dsi_host_sleep_ms(__unused void *ctx, uint32_t ms)
{
	nami_kpi_sleep_ms(ms);
}

static const struct nami_dsi_host ed_dsi_host = {
	.ctx      = NULL,
	.send_cmd = ed_dsi_host_send,
	.sleep_ms = ed_dsi_host_sleep_ms,
};

/* ==========================================================================
 * DECON0 trigger & SysMMU DPU0 safe handoff
 * ========================================================================== */

static void
ed_decon_trigger(void)
{
	if (edisp.decon_va == 0) {
		return;
	}
	uint32_t r50 = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
	ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, r50 | EXYNOS_DECON_SHD_UP_ALL);
	nami_kpi_sleep_ms(10u);
	exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
}

static void
ed_decon_ensure_triggered(void)
{
	if (edisp.decon_va == 0) {
		return;
	}
	if (!exynos_decon_hw_trig_active(&edisp.flip_hw)) {
		uint32_t r50 = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
		ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, r50 | EXYNOS_DECON_SHD_UP_ALL);
		exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
	}
}

static void
ed_flip_fallback_locked(const char *why)
{
	if (edisp.dpp_ok) {
		exynos_decon_hw_restore_fb(&edisp.flip_hw);
	}
	edisp.flip_hw.degraded = true;
	edisp.flip_enabled = false;
	edisp.scanout_active = false;
	printf("NAMI EXYNOS DECON: hardware flip fallback (%s; base=%#x shadow=%#x rdma_irq=%#x errs=%u miss=%u)\n",
	    why ? why : "error",
	    edisp.dpp_va ? ed_r32(edisp.dpp_va + EXYNOS_RDMA_BASEADDR_Y8) : 0u,
	    edisp.dpp_va ? ed_r32(edisp.dpp_va + EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8) : 0u,
	    edisp.dpp_va ? ed_r32(edisp.dpp_va + EXYNOS_RDMA_IRQ) : 0u,
	    edisp.flip_hw.dma_errors, edisp.flip_hw.flips_missed);
}

/*
 * Safe masked-idle ExynosSysMMU v8 handoff for >4 GiB zero-copy direct scanout.
 *
 * GS201 DPP0 RDMA_BASEADDR_Y8 is 32-bit, while cheetah XNU/Mali DRAM lives above
 * 4 GiB (0x8_8000_0000+). To let NamiFramebuffer map high-DRAM IOSurfaces via
 * `nami_iommu_acquire_surface(NAMI_IOMMU_DOMAIN_DISPLAY)` without faulting the
 * live boot framebuffer (0xfac00000), we:
 *   1. Mask DECON0 HW trigger and wait for IDLE_STATUS + OF_LEVEL == 0.
 *   2. Map `fb_pa` into `NAMI_IOMMU_DOMAIN_DISPLAY` at a safe 32-bit IOVA.
 *   3. Point DPP0 at `fb_iova`, request shadow update, unmask TE trigger, and
 *      verify shadow latch + 0 RDMA errors + 0 SysMMU faults.
 *   4. On ANY failure, cleanly restore `fb_pa` and disable SysMMU (back to
 *      ABL bypass) with zero crash or display hang.
 */
static void
ed_try_enable_iommu_once(void)
{
	if (edisp.iommu_probed) {
		return;
	}
	edisp.iommu_probed = true;

	if (!edisp.flip_enabled || !edisp.iommu_want || !edisp.dpp_ok ||
	    edisp.decon_va == 0 || edisp.fb_pa == 0 || edisp.fb_bytes == 0) {
		return;
	}

	nami_iommu_domain_t *dom = nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
	if (dom == NULL) {
		printf("NAMI EXYNOS DECON: no DISPLAY IOMMU domain; staying in 32-bit bypass mode\n");
		return;
	}

	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}

	exynos_decon_hw_mask_trigger(&edisp.flip_hw);
	bool idle = exynos_decon_hw_wait_idle(&edisp.flip_hw, 25000u);
	if (!idle) {
		exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
		if (edisp.flip_lock != NULL) {
			nami_kpi_mtx_unlock(edisp.flip_lock);
		}
		printf("NAMI EXYNOS DECON: DECON0 not idle before SysMMU handoff; staying in bypass\n");
		return;
	}

	uint64_t fb_iova = 0ULL;
	int rc = nami_iommu_map_phys(dom, edisp.fb_pa, edisp.fb_bytes,
	    EXYNOS_DECON_FB_IOVA_HINT, NAMI_IOMMU_PROT_READ, &fb_iova);
	if (rc != 0) {
		rc = nami_iommu_map_phys(dom, edisp.fb_pa, edisp.fb_bytes,
		    0ULL, NAMI_IOMMU_PROT_READ, &fb_iova);
	}
	uint32_t fb_iova32 = 0u;
	if (rc != 0 || !nami_iommu_active(dom) ||
	    exynos_decon_validate_dma_addr(fb_iova, true, &fb_iova32) != 0) {
		if (fb_iova != 0ULL) {
			(void)nami_iommu_unmap(dom, fb_iova);
		}
		(void)nami_iommu_disable(dom);
		exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
		if (edisp.flip_lock != NULL) {
			nami_kpi_mtx_unlock(edisp.flip_lock);
		}
		printf("NAMI EXYNOS DECON: SysMMU map_phys failed (rc=%d iova=%#llx); staying in bypass\n",
		    rc, (unsigned long long)fb_iova);
		return;
	}

	/* Clear stale RDMA errors and verify a live shadow latch through SysMMU. */
	ed_w32(edisp.dpp_va + EXYNOS_RDMA_IRQ, EXYNOS_RDMA_IRQ_ERRORS);
	uint32_t faults0 = nami_iommu_faults(dom);
	uint32_t fc0 = ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);

	ed_w32(edisp.dpp_va + EXYNOS_RDMA_BASEADDR_Y8, fb_iova32);
	uint32_t shd = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
	ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, shd | EXYNOS_DECON_SHD_UP_ALL);
	exynos_decon_hw_unmask_trigger(&edisp.flip_hw);

	bool latched = false;
	for (uint32_t ms = 0u; ms < 45u; ms++) {
		nami_kpi_sleep_ms(1u);
		uint32_t fc = ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);
		uint32_t shadow = ed_r32(edisp.dpp_va + EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8);
		uint32_t sreq = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
		if ((fc - fc0) >= 1u && shadow == fb_iova32 &&
		    (sreq & (EXYNOS_DECON_SHD_UP_GLOBAL | EXYNOS_DECON_SHD_UP_WIN0)) == 0u) {
			latched = true;
			break;
		}
	}
	/* Let the frame finish DMA readout (~7 ms) before sampling RDMA/SysMMU faults. */
	if (latched) {
		(void)exynos_decon_hw_wait_idle(&edisp.flip_hw, 12000u);
	}
	uint32_t rdma_err = ed_r32(edisp.dpp_va + EXYNOS_RDMA_IRQ) & EXYNOS_RDMA_IRQ_ERRORS;
	uint32_t faults1 = nami_iommu_faults(dom);

	if (!latched || rdma_err != 0u || faults1 != faults0) {
		exynos_decon_hw_mask_trigger(&edisp.flip_hw);
		(void)exynos_decon_hw_wait_idle(&edisp.flip_hw, 25000u);
		if (rdma_err != 0u) {
			ed_w32(edisp.dpp_va + EXYNOS_RDMA_IRQ, rdma_err);
		}
		ed_w32(edisp.dpp_va + EXYNOS_RDMA_BASEADDR_Y8, (uint32_t)edisp.fb_pa);
		(void)nami_iommu_unmap(dom, fb_iova);
		(void)nami_iommu_disable(dom);
		shd = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
		ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, shd | EXYNOS_DECON_SHD_UP_ALL);
		exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
		if (edisp.flip_lock != NULL) {
			nami_kpi_mtx_unlock(edisp.flip_lock);
		}
		printf("NAMI EXYNOS DECON: SysMMU self-test failed (latched=%u rdma_err=%#x faults=%u); reverted to bypass\n",
		    latched ? 1u : 0u, rdma_err, faults1 - faults0);
		return;
	}

	edisp.iommu_dom = dom;
	edisp.fb_iova = fb_iova;
	edisp.iommu_active = true;
	edisp.flip_hw.iommu_active = true;
	edisp.flip_hw.fb_dma_addr = fb_iova32;
	edisp.flip_hw.active_addr = fb_iova32;
	edisp.flip_hw.pending_addr = fb_iova32;
	edisp.flip_hw.flip_pending = false;

	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}

	printf("NAMI EXYNOS DECON: SysMMU DPU0 active (%s): fb %#llx -> iova %#x (0 faults, >4GiB zero-copy ready)\n",
	    nami_iommu_domain_name(dom) ? nami_iommu_domain_name(dom) : "display",
	    (unsigned long long)edisp.fb_pa, fb_iova32);
}

/* ==========================================================================
 * Optional DECON0 frame_start hardware vsync IRQ (boot-arg deconvirq=1|2)
 * ========================================================================== */

static bool
ed_virq_snapshot(uint64_t *abs_out, uint32_t *fc_out)
{
	for (uint32_t tries = 0u; tries < 8u; tries++) {
		uint32_t s1 = __atomic_load_n(&edisp.virq_seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1u) != 0u) {
			continue;
		}
		uint64_t t = edisp.virq_last_abs;
		uint32_t fc = edisp.virq_last_fc;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&edisp.virq_seq, __ATOMIC_RELAXED) == s1) {
			if (abs_out != NULL) {
				*abs_out = t;
			}
			if (fc_out != NULL) {
				*fc_out = fc;
			}
			return t != 0ULL;
		}
	}
	return false;
}

static void
ed_virq_handler(__unused void *arg)
{
	uint64_t now = mach_absolute_time();
	uint32_t ev = exynos_decon_hw_handle_irq(&edisp.flip_hw);
	if ((ev & EXYNOS_DECON_IRQ_STORM) != 0u) {
		nami_kpi_irq_set_mask(edisp.irq_frame_start, true);
		edisp.virq_masked = true;
		edisp.virq_mode = 0u;
		return;
	}
	if ((ev & EXYNOS_DECON_IRQ_FRAME_START) == 0u) {
		return;
	}

	uint32_t fc = ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);
	uint32_t seq = __atomic_load_n(&edisp.virq_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&edisp.virq_seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	edisp.virq_last_abs = now;
	edisp.virq_last_fc  = fc;
	__atomic_store_n(&edisp.virq_seq, seq + 2u, __ATOMIC_RELEASE);
	__atomic_add_fetch(&edisp.virq_count, 1ULL, __ATOMIC_RELEASE);

	if (edisp.virq_mode == 1u) {
		__atomic_add_fetch(&edisp.virq_posted, 1ULL, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&edisp.virq_posted);
	}
}

static void
ed_virq_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		assert_wait((event_t)&edisp.virq_posted, THREAD_UNINT);
		if (__atomic_load_n(&edisp.virq_posted, __ATOMIC_ACQUIRE) == edisp.virq_taken) {
			thread_block(THREAD_CONTINUE_NULL);
		} else {
			(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		}
		edisp.virq_taken = __atomic_load_n(&edisp.virq_posted, __ATOMIC_ACQUIRE);
		if (edisp.virq_mode == 1u && edisp.shell_cb != NULL &&
		    edisp.shell_cb->vsync_irq_fire != NULL) {
			edisp.shell_cb->vsync_irq_fire(edisp.shell_ctx);
		}
	}
}

/* ==========================================================================
 * Core DPU backend (`nami_dpu_ops`)
 * ========================================================================== */

static int
ed_dpu_present_surface(__unused void *ctx, const struct nami_dpu_surface *surf)
{
	if (surf == NULL || surf->pixels == NULL || edisp.fb_va == 0) {
		return EINVAL;
	}
	if (surf->modifier != 0u && surf->modifier != NAMI_DISP_MOD_LINEAR) {
		return ENOTSUP;
	}
	uint32_t w = surf->width;
	uint32_t h = surf->height;
	if (surf->dst_x >= edisp.fb_w || surf->dst_y >= edisp.fb_h) {
		return EINVAL;
	}
	if (w > edisp.fb_w - surf->dst_x) {
		w = edisp.fb_w - surf->dst_x;
	}
	if (h > edisp.fb_h - surf->dst_y) {
		h = edisp.fb_h - surf->dst_y;
	}
	uint32_t row_bytes = w * 4u;
	uint32_t src_stride = surf->stride ? surf->stride : row_bytes;
	const uint8_t *src = (const uint8_t *)surf->pixels;
	uint8_t *dst = (uint8_t *)edisp.fb_va + (size_t)surf->dst_y * edisp.fb_stride + (size_t)surf->dst_x * 4u;

	for (uint32_t y = 0; y < h; y++) {
		memcpy(dst + (size_t)y * edisp.fb_stride, src + (size_t)y * src_stride, row_bytes);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ed_decon_ensure_triggered();
	nami_display_notify_frame_presented();
	return 0;
}

static int
ed_dpu_wait_vsync(__unused void *ctx, uint64_t *ts_abs_out, uint64_t *seq_out)
{
	if (edisp.decon_va != 0 && exynos_decon_hw_trig_active(&edisp.flip_hw)) {
		uint32_t fc0 = ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);
		for (uint32_t ms = 0u; ms < 25u; ms++) {
			if (ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT) != fc0) {
				break;
			}
			nami_kpi_sleep_ms(1u);
		}
		uint32_t fc1 = ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);
		edisp.vsync_seq = (fc1 != 0u) ? (uint64_t)fc1 : (edisp.vsync_seq + 1ULL);
	} else {
		uint32_t hz = edisp.refresh_hz ? edisp.refresh_hz : 60u;
		nami_kpi_sleep_ms(hz >= 120u ? 8u : 16u);
		edisp.vsync_seq++;
	}
	if (ts_abs_out != NULL) {
		*ts_abs_out = mach_absolute_time();
	}
	if (seq_out != NULL) {
		*seq_out = edisp.vsync_seq;
	}
	return 0;
}

static int
ed_dpu_set_power(__unused void *ctx, bool on)
{
	if (!edisp.dsim_ok) {
		edisp.powered = on;
		return 0;
	}
	if (on) {
		if (edisp.panel != NULL && edisp.panel->unblank != NULL) {
			(void)edisp.panel->unblank(&ed_dsi_host, edisp.refresh_hz ? edisp.refresh_hz : 60u,
			    NAMI_PANEL_UNBLANK_SLEEP_OUT | NAMI_PANEL_UNBLANK_DISPLAY_ON);
		}
		ed_decon_trigger();
	} else {
		if (edisp.panel != NULL && edisp.panel->blank != NULL) {
			(void)edisp.panel->blank(&ed_dsi_host,
			    NAMI_PANEL_BLANK_DISPLAY_OFF | NAMI_PANEL_BLANK_SLEEP_IN);
		}
	}
	edisp.powered = on;
	return 0;
}

static int
ed_dpu_send_dsi_cmd(__unused void *ctx, const struct nami_dsi_cmd *cmd)
{
	return ed_dsi_host_send(NULL, cmd) ? 0 : EIO;
}

static bool
ed_dpu_get_caps(__unused void *ctx, struct nami_display_caps *out)
{
	if (out == NULL || edisp.fb_w == 0 || edisp.fb_h == 0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
	out->valid            = 1u;
	strlcpy(out->driver_name, "exynos-decon0", sizeof(out->driver_name));
	out->panel_width      = edisp.fb_w;
	out->panel_height     = edisp.fb_h;
	out->logical_width    = edisp.fb_w;
	out->logical_height   = edisp.fb_h;
	out->max_refresh_hz   = edisp.refresh_hz ? edisp.refresh_hz : 60u;
	out->supported_mods   = NAMI_DISP_MOD_LINEAR;
	out->enabled_mods     = NAMI_DISP_MOD_LINEAR;
	out->scanout_max_pa   = edisp.iommu_active ? 0ULL : (1ULL << 32);
	out->scanout_carve_pa = 0u; /* keep active boot FB dedicated to linear scanout */
	/*
	 * CoreAnimation / Metal aligns BGRA IOSurface bytesPerRow up to 256 B
	 * (e.g. 1440 * 4 = 5760 -> 5888 -> 18,382,848 B at 3120 lines), so size
	 * each scanout slot from the 256 B-aligned row pitch (rounded to 16 KiB).
	 */
	uint32_t slot_stride = (edisp.fb_stride + 255u) & ~255u;
	out->scanout_slot_len = ((uint64_t)slot_stride * edisp.fb_h + 0x3fffULL) & ~0x3fffULL;
	out->scanout_align    = EXYNOS_DECON_STRIDE_ALIGN;
	return true;
}

static const struct nami_dpu_ops exynos_decon_dpu_ops = {
	NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
	.name            = "exynos-decon0",
	.present_surface = ed_dpu_present_surface,
	.wait_vsync      = ed_dpu_wait_vsync,
	.set_power       = ed_dpu_set_power,
	.send_dsi_cmd    = ed_dpu_send_dsi_cmd,
	.get_caps        = ed_dpu_get_caps,
};

/* ==========================================================================
 * AppleCLCD hardware framebuffer/DPU backend (`nami_fb_hw_ops`)
 * ========================================================================== */

static int
ed_fb_hw_probe(__unused void *ctx, struct nami_fb_hw_info *out)
{
	if (edisp.decon_va == 0 || edisp.fb_pa == 0 || edisp.fb_w == 0 || edisp.fb_h == 0) {
		return ENODEV;
	}

	/*
	 * Probe/enable DISPLAY SysMMU here (post NAMI_PHASE_IOMMU, pre
	 * nami_surface_scan_reserve) and refresh core nami_display_caps so
	 * NamiSurface sees the true scanout_max_pa (0 when IOMMU active, 4 GiB
	 * when in bypass).
	 */
	ed_try_enable_iommu_once();
	struct nami_display_caps caps;
	if (ed_dpu_get_caps(NULL, &caps)) {
		(void)nami_display_caps_register(&caps);
	}

	if (out != NULL) {
		memset(out, 0, sizeof(*out));
		out->max_scaler_linewidth = edisp.fb_w;
		out->scanout_align        = EXYNOS_DECON_STRIDE_ALIGN;
		out->scanout_max_pa       = edisp.iommu_active ? 0ULL : (1ULL << 32);
		out->scanout_carve_pa     = 0u; /* keep active boot FB dedicated to linear scanout */
		out->splash_pa            = edisp.fb_pa;
		out->caps_mods            = NAMI_DISP_MOD_LINEAR;
		out->has_dest_scaler      = false;
		out->has_dsi_cmd          = edisp.dsim_ok;
		out->has_vsync_irq        = edisp.virq_avail;
		strlcpy(out->driver_name, "exynos-decon0", sizeof(out->driver_name));
	}
	return 0;
}

static void
ed_fb_hw_bind_shell(__unused void *ctx, const struct nami_fb_shell_cb *cb, void *shell)
{
	edisp.shell_cb  = cb;
	edisp.shell_ctx = shell;
}

static bool
ed_fb_hw_has_flip(__unused void *ctx)
{
	return edisp.flip_enabled && edisp.dpp_ok && !edisp.flip_hw.degraded;
}

static uint32_t
ed_fb_hw_get_layers_mask(__unused void *ctx)
{
	/*
	 * Bit 3 (8u): 1-layer 1:1 BGRA via NAMI_FB_PIPE_DMA0.
	 * When SysMMU DPU0 is active, NamiFramebuffer's sweet_scan_prep_layer()
	 * maps each >4 GiB scanout surface through nami_iommu_acquire_surface()
	 * and hands ExynosDisplayDECON a safe 32-bit IOVA in frame->ly[0].iova.
	 * In bypass mode (no SysMMU), returning 0 restricts scanout to <4 GiB
	 * legacy slots so 36-bit PAs can never be truncated.
	 */
	if (!ed_fb_hw_has_flip(NULL)) {
		return 0u;
	}
	return edisp.iommu_active ? 8u : 0u;
}

static bool
ed_fb_hw_dsi_init(__unused void *ctx, uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0) {
		return false;
	}
	if (ctrl_out != NULL) {
		*ctrl_out = ed_r32(edisp.dsim_va + EXYNOS_DSIM_CMD_CONFIG);
	}
	if (status_out != NULL) {
		*status_out = ed_r32(edisp.dsim_va + EXYNOS_DSIM_LINK_STATUS);
	}
	if (trig_out != NULL) {
		*trig_out = ed_r32(edisp.dsim_va + EXYNOS_DSIM_FIFOCTRL);
	}
	return true;
}

static bool
ed_fb_hw_dsi_send(__unused void *ctx, const uint8_t *pkt, uint32_t size)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0 || pkt == NULL || size < 4u) {
		return false;
	}
	uint8_t dtype = pkt[2];
	uint8_t short_buf[2];
	struct nami_dsi_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.dtype = dtype;

	if (dtype == NAMI_DSI_DCS_SHORT_WRITE) {
		short_buf[0] = pkt[0];
		cmd.payload  = short_buf;
		cmd.len      = 1u;
	} else if (dtype == NAMI_DSI_DCS_SHORT_WRITE_PARAM) {
		short_buf[0] = pkt[0];
		short_buf[1] = pkt[1];
		cmd.payload  = short_buf;
		cmd.len      = 2u;
	} else if (dtype == NAMI_DSI_DCS_LONG_WRITE || dtype == 0x29u) {
		uint16_t len = (uint16_t)((uint16_t)pkt[0] | ((uint16_t)pkt[1] << 8));
		if (len == 0u || len > 28u || (uint32_t)len + 4u > size) {
			return false;
		}
		cmd.payload = pkt + 4u;
		cmd.len     = len;
	} else {
		return false;
	}
	return ed_dsi_host_send(NULL, &cmd);
}

static void
ed_fb_hw_dsi_status(__unused void *ctx, uint32_t *ctrl_out, uint32_t *status_out)
{
	if (edisp.dsim_va == 0) {
		return;
	}
	if (ctrl_out != NULL) {
		*ctrl_out = ed_r32(edisp.dsim_va + EXYNOS_DSIM_CMD_CONFIG);
	}
	if (status_out != NULL) {
		*status_out = ed_r32(edisp.dsim_va + EXYNOS_DSIM_LINK_STATUS);
	}
}

static bool
ed_fb_hw_dsi_busy(__unused void *ctx)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0) {
		return false;
	}
	return (ed_r32(edisp.dsim_va + EXYNOS_DSIM_FIFOCTRL) & EXYNOS_DSIM_TX_EMPTY) !=
	       EXYNOS_DSIM_TX_EMPTY;
}

static uint32_t
ed_fb_hw_frame_count(__unused void *ctx)
{
	if (edisp.decon_va == 0) {
		return 0u;
	}
	return ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT);
}

static uint32_t
ed_fb_hw_autorefresh_get(__unused void *ctx)
{
	if (edisp.decon_va == 0) {
		return 0u;
	}
	uint32_t r30 = ed_r32(edisp.decon_va + EXYNOS_DECON_TRIG_CON);
	bool active = (r30 & (EXYNOS_DECON_HW_TRIG_EN | EXYNOS_DECON_HW_TRIG_MASK)) ==
	              EXYNOS_DECON_HW_TRIG_EN;
	return (active ? (1u << 31) : 0u) | (r30 & 0x7fffffffu);
}

static void
ed_fb_hw_autorefresh_set(__unused void *ctx, bool pause, uint32_t *saved_val)
{
	if (edisp.decon_va == 0) {
		return;
	}
	if (pause) {
		uint32_t r30 = ed_r32(edisp.decon_va + EXYNOS_DECON_TRIG_CON);
		if (saved_val != NULL) {
			*saved_val = r30;
		}
		ed_w32(edisp.decon_va + EXYNOS_DECON_TRIG_CON,
		    (r30 | EXYNOS_DECON_HW_TRIG_MASK) & ~EXYNOS_DECON_HW_TRIG_EN);
	} else {
		uint32_t r50 = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
		ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, r50 | EXYNOS_DECON_SHD_UP_ALL);
		uint32_t r30 = (saved_val != NULL && *saved_val != 0u)
		    ? *saved_val : ed_r32(edisp.decon_va + EXYNOS_DECON_TRIG_CON);
		ed_w32(edisp.decon_va + EXYNOS_DECON_TRIG_CON,
		    (r30 & ~EXYNOS_DECON_HW_TRIG_MASK) | EXYNOS_DECON_HW_TRIG_EN);
	}
}

static int
ed_fb_hw_vsync_irq_set_mode(__unused void *ctx, int mode)
{
	if (mode < 0 || mode > 2) {
		return EINVAL;
	}
	if (edisp.decon_va == 0 || !edisp.virq_avail || edisp.irq_frame_start == 0u) {
		return ENODEV;
	}
	if (mode != 0 && !edisp.virq_attached) {
		uint32_t en = ed_r32(edisp.decon_va + EXYNOS_DECON_INT_EN);
		edisp.virq_saved_int_en = en;
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_EN, en & ~EXYNOS_DECON_INT_EN_GLOBAL);
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_PEND,
		    EXYNOS_DECON_INT_FRAME_START | EXYNOS_DECON_INT_FRAME_DONE);
		if (nami_kpi_irq_attach(edisp.irq_frame_start, NAMI_IRQ_LEVEL_HIGH,
		    ed_virq_handler, NULL) != 0) {
			printf("NAMI EXYNOS DECON: failed to attach frame_start IRQ INTID %u\n",
			    edisp.irq_frame_start);
			return EIO;
		}
		edisp.virq_attached = true;
	}
	if (mode == 1 && !edisp.virq_thread_on) {
		thread_t th = THREAD_NULL;
		if (nami_kpi_kernel_thread_start_priority(ed_virq_thread, NULL, 93, &th) != KERN_SUCCESS) {
			return ENOMEM;
		}
		thread_set_thread_name(th, "exynos_decon_virq");
		thread_deallocate(th);
		edisp.virq_thread_on = true;
	}

	if (mode != 0) {
		edisp.flip_hw.irq_empty_run = 0u;
		edisp.virq_masked = false;
		edisp.virq_last_abs = 0ULL;
		edisp.virq_mode = (uint32_t)mode;
		/* Enable ONLY FRAME_START + GLOBAL so separate frame_done SPI stays quiet. */
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_PEND,
		    EXYNOS_DECON_INT_FRAME_START | EXYNOS_DECON_INT_FRAME_DONE);
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_EN,
		    EXYNOS_DECON_INT_EN_GLOBAL | EXYNOS_DECON_INT_FRAME_START);
		nami_kpi_irq_set_mask(edisp.irq_frame_start, false);
	} else {
		edisp.virq_mode = 0u;
		if (edisp.virq_attached) {
			nami_kpi_irq_set_mask(edisp.irq_frame_start, true);
		}
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_EN,
		    edisp.virq_saved_int_en & ~EXYNOS_DECON_INT_EN_GLOBAL);
		ed_w32(edisp.decon_va + EXYNOS_DECON_INT_PEND,
		    EXYNOS_DECON_INT_FRAME_START | EXYNOS_DECON_INT_FRAME_DONE);
	}
	printf("NAMI EXYNOS DECON: vsync IRQ mode=%d intid=%u fc=%u\n",
	    mode, edisp.irq_frame_start, ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT));
	return 0;
}

static void
ed_fb_hw_vsync_irq_mask(__unused void *ctx, bool mask, bool clear_stale)
{
	if (!edisp.virq_attached || edisp.irq_frame_start == 0u) {
		return;
	}
	if (mask) {
		nami_kpi_irq_set_mask(edisp.irq_frame_start, true);
		edisp.virq_masked = true;
		edisp.virq_masks++;
	} else {
		edisp.virq_masked = false;
		if (clear_stale && edisp.decon_va != 0) {
			ed_w32(edisp.decon_va + EXYNOS_DECON_INT_PEND,
			    EXYNOS_DECON_INT_FRAME_START | EXYNOS_DECON_INT_FRAME_DONE);
			edisp.virq_last_abs = 0ULL;
		}
		nami_kpi_irq_set_mask(edisp.irq_frame_start, false);
	}
}

static bool
ed_fb_hw_vsync_irq_get_state(__unused void *ctx, struct nami_fb_vsync_irq_state *out)
{
	if (out == NULL || !edisp.virq_avail) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	(void)ed_virq_snapshot(&out->last_abs, &out->last_fc);
	out->count        = __atomic_load_n(&edisp.virq_count, __ATOMIC_ACQUIRE);
	out->mode         = edisp.virq_mode;
	out->masked       = edisp.virq_masked;
	out->latch_irq_en = (edisp.virq_mode == 1u && !edisp.virq_masked);
	return true;
}

static void
ed_fb_hw_vsync_irq_note_tick(__unused void *ctx, __unused uint64_t now,
    __unused uint64_t period, bool panel_on, bool in_irq)
{
	if (edisp.virq_mode != 1u) {
		return;
	}
	if (in_irq) {
		edisp.virq_irq_ticks++;
	} else {
		edisp.virq_fb_ticks++;
		if (panel_on && edisp.virq_masked) {
			ed_fb_hw_vsync_irq_mask(NULL, false, true);
		}
	}
}

static void
ed_fb_hw_vsync_irq_5s_line(__unused void *ctx, bool power_off, uint64_t chords)
{
	if (edisp.virq_mode == 0u) {
		return;
	}
	printf("NAMI EXYNOS DECON: virq 5s mode=%u off=%u irqs=%llu irq_ticks=%u fb_ticks=%u masks=%u empty=%u chords=%llu\n",
	    edisp.virq_mode, power_off ? 1u : 0u,
	    (unsigned long long)__atomic_load_n(&edisp.virq_count, __ATOMIC_RELAXED),
	    edisp.virq_irq_ticks, edisp.virq_fb_ticks, edisp.virq_masks,
	    edisp.flip_hw.irq_empty_total, (unsigned long long)chords);
	edisp.virq_irq_ticks = 0u;
	edisp.virq_fb_ticks = 0u;
}

static void
ed_fb_hw_panel_stride(__unused void *ctx, uint32_t stride)
{
	if (!ed_fb_hw_has_flip(NULL)) {
		return;
	}
	uint32_t src_reg = 0u;
	if (exynos_decon_validate_stride(edisp.fb_w, edisp.fb_h, stride, &src_reg, NULL) != 0) {
		return;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	if (stride != edisp.flip_hw.cur_stride) {
		ed_w32(edisp.dpp_va + EXYNOS_RDMA_SRC_SIZE, src_reg);
		edisp.flip_hw.cur_stride = stride;
		uint32_t shd = ed_r32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ);
		ed_w32(edisp.decon_va + EXYNOS_DECON_SHD_UP_REQ, shd | EXYNOS_DECON_SHD_UP_ALL);
		exynos_decon_hw_unmask_trigger(&edisp.flip_hw);
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
}

static void
ed_fb_hw_panel_reset_front(__unused void *ctx)
{
	if (!edisp.dpp_ok || edisp.decon_va == 0) {
		return;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	exynos_decon_hw_restore_fb(&edisp.flip_hw);
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
}

/* Resolve a physical address (including >4 GiB when SysMMU is active) to a 32-bit DMA address. */
static bool
ed_resolve_flip_pa_locked(uint64_t pa, uint32_t *dma_addr32_out)
{
	if (pa == edisp.fb_pa) {
		*dma_addr32_out = edisp.flip_hw.fb_dma_addr;
		return (*dma_addr32_out != 0u);
	}
	if (!edisp.iommu_active) {
		/* Bypass mode: strictly <4 GiB; NEVER truncate >4 GiB PAs. */
		return exynos_decon_validate_dma_addr(pa, false, dma_addr32_out) == 0;
	}
	if (edisp.iommu_dom == NULL || edisp.fb_bytes == 0ULL) {
		return false;
	}
	for (uint32_t i = 0u; i < ED_FLIP_IOVA_CACHE_SLOTS; i++) {
		if (edisp.flip_cache[i].pa == pa && edisp.flip_cache[i].iova != 0ULL) {
			return exynos_decon_validate_dma_addr(edisp.flip_cache[i].iova, true, dma_addr32_out) == 0;
		}
	}
	uint64_t iova = 0ULL;
	int rc = nami_iommu_map_phys(edisp.iommu_dom, pa, edisp.fb_bytes, 0ULL,
	    NAMI_IOMMU_PROT_READ, &iova);
	if (rc != 0 || exynos_decon_validate_dma_addr(iova, true, dma_addr32_out) != 0) {
		if (iova != 0ULL) {
			(void)nami_iommu_unmap(edisp.iommu_dom, iova);
		}
		return false;
	}
	uint32_t slot = edisp.flip_cache_next % ED_FLIP_IOVA_CACHE_SLOTS;
	edisp.flip_cache_next++;
	if (edisp.flip_cache[slot].iova != 0ULL) {
		(void)nami_iommu_unmap(edisp.iommu_dom, edisp.flip_cache[slot].iova);
	}
	edisp.flip_cache[slot].pa = pa;
	edisp.flip_cache[slot].iova = iova;
	edisp.flip_cache[slot].len = edisp.fb_bytes;
	return true;
}

static bool
ed_fb_hw_flip(__unused void *ctx, __unused uint64_t from_pa, uint64_t to_pa)
{
	if (!ed_fb_hw_has_flip(NULL) || edisp.scanout_active) {
		return false;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	uint32_t dma_addr32 = 0u;
	bool ok = false;
	if (ed_resolve_flip_pa_locked(to_pa, &dma_addr32)) {
		int rc = exynos_decon_hw_arm_flip(&edisp.flip_hw, dma_addr32, edisp.flip_hw.cur_stride, NULL);
		if (rc == 0) {
			ok = true;
		} else if (edisp.flip_hw.degraded) {
			ed_flip_fallback_locked("DMA errors on GPU flip");
		}
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
	return ok;
}

static int
ed_fb_hw_flip_state(__unused void *ctx)
{
	if (!ed_fb_hw_has_flip(NULL)) {
		return NAMI_DISPLAY_FLIP_LATCHED;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	int st = exynos_decon_hw_flip_state(&edisp.flip_hw);
	if (edisp.flip_hw.degraded) {
		ed_flip_fallback_locked("flip latch degraded");
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
	return st;
}

static bool
ed_fb_hw_scanout_enter(__unused void *ctx, const struct nami_fb_hw_frame *frame,
    struct nami_fb_hw_flip_out *out)
{
	if (!ed_fb_hw_has_flip(NULL) || frame == NULL) {
		return false;
	}
	uint32_t dma_addr32 = 0u, stride = 0u;
	if (exynos_decon_validate_scanout_frame(frame, edisp.fb_w, edisp.fb_h,
	    edisp.iommu_active, &dma_addr32, &stride) != 0) {
		return false;
	}

	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}

	uint32_t fc0 = 0u;
	uint32_t faults0 = (edisp.iommu_active && edisp.iommu_dom != NULL)
	    ? nami_iommu_faults(edisp.iommu_dom) : 0u;
	int rc = exynos_decon_hw_arm_flip(&edisp.flip_hw, dma_addr32, stride, &fc0);
	if (rc != 0) {
		if (edisp.flip_hw.degraded) {
			ed_flip_fallback_locked("scanout_enter arm failed");
		}
		if (edisp.flip_lock != NULL) {
			nami_kpi_mtx_unlock(edisp.flip_lock);
		}
		return false;
	}

	/* Verify the initial direct-scanout frame actually latches cleanly on hardware. */
	bool latched = false, bits_clear = false;
	uint32_t frames = 0u;
	for (uint32_t ms = 0u; ms < 40u; ms++) {
		nami_kpi_sleep_ms(1u);
		if (exynos_decon_hw_check_latch(&edisp.flip_hw, fc0, false, &frames, &bits_clear)) {
			latched = bits_clear;
			break;
		}
	}
	uint32_t faults1 = (edisp.iommu_active && edisp.iommu_dom != NULL)
	    ? nami_iommu_faults(edisp.iommu_dom) : 0u;
	if (!latched || edisp.flip_hw.degraded || faults1 != faults0) {
		ed_flip_fallback_locked(faults1 != faults0 ? "SysMMU fault on scanout_enter" :
		    "initial scanout latch failed");
		if (edisp.flip_lock != NULL) {
			nami_kpi_mtx_unlock(edisp.flip_lock);
		}
		return false;
	}

	edisp.scanout_active = true;
	if (out != NULL) {
		out->flush_mask  = EXYNOS_DECON_SHD_UP_ALL;
		out->frame_count = fc0;
		out->virq_n      = __atomic_load_n(&edisp.virq_count, __ATOMIC_ACQUIRE);
		out->dma_cnt     = 1u;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
	printf("NAMI EXYNOS DECON: direct scanout ENTER dma=%#x stride=%u (%ux%u, iommu=%u)\n",
	    dma_addr32, stride, edisp.fb_w, edisp.fb_h, edisp.iommu_active ? 1u : 0u);
	return true;
}

static void
ed_fb_hw_scanout_flip(__unused void *ctx, const struct nami_fb_hw_frame *frame,
    struct nami_fb_hw_flip_out *out)
{
	if (!ed_fb_hw_has_flip(NULL) || frame == NULL) {
		return;
	}
	uint32_t dma_addr32 = 0u, stride = 0u;
	if (exynos_decon_validate_scanout_frame(frame, edisp.fb_w, edisp.fb_h,
	    edisp.iommu_active, &dma_addr32, &stride) != 0) {
		return;
	}

	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	uint32_t fc = 0u;
	uint64_t vn = __atomic_load_n(&edisp.virq_count, __ATOMIC_ACQUIRE);
	int rc = exynos_decon_hw_arm_flip(&edisp.flip_hw, dma_addr32, stride, &fc);
	if (rc != 0 && edisp.flip_hw.degraded) {
		ed_flip_fallback_locked("DMA errors on scanout_flip");
	}
	if (out != NULL) {
		out->flush_mask  = EXYNOS_DECON_SHD_UP_ALL;
		out->frame_count = fc;
		out->virq_n      = vn;
		out->dma_cnt     = 1u;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
}

static bool
ed_fb_hw_scanout_check_latch(__unused void *ctx, uint32_t flip_frame,
    __unused uint32_t flush_mask, uint64_t flip_virq_n,
    uint32_t *frames_out, bool *bits_clear_out)
{
	if (!edisp.dpp_ok || edisp.decon_va == 0) {
		if (frames_out != NULL) {
			*frames_out = 0u;
		}
		if (bits_clear_out != NULL) {
			*bits_clear_out = true;
		}
		return true;
	}

	bool virq_passed = (edisp.virq_mode != 0u &&
	    __atomic_load_n(&edisp.virq_count, __ATOMIC_ACQUIRE) != flip_virq_n);

	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	bool done = exynos_decon_hw_check_latch(&edisp.flip_hw, flip_frame, virq_passed,
	    frames_out, bits_clear_out);
	if (edisp.flip_hw.degraded && edisp.flip_enabled) {
		ed_flip_fallback_locked("DMA errors or missed shadow flips");
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
	return done;
}

static void
ed_fb_hw_scanout_leave(__unused void *ctx, const char *why, bool was_geom)
{
	if (!edisp.dpp_ok || edisp.decon_va == 0) {
		return;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_lock(edisp.flip_lock);
	}
	if (was_geom || edisp.scanout_active) {
		exynos_decon_hw_restore_fb(&edisp.flip_hw);
		edisp.scanout_active = false;
	}
	if (edisp.flip_lock != NULL) {
		nami_kpi_mtx_unlock(edisp.flip_lock);
	}
	if (was_geom) {
		printf("NAMI EXYNOS DECON: direct scanout LEAVE (%s; restored fb dma=%#x)\n",
		    why ? why : "unspecified", edisp.flip_hw.fb_dma_addr);
	}
}

static void
ed_fb_hw_get_diag_state(__unused void *ctx, bool *active_out, bool *scan_out,
    uint32_t *intf_fc_out, uint32_t *ctl0_flush_out)
{
	if (active_out != NULL) {
		*active_out = (edisp.decon_va != 0 && edisp.powered);
	}
	if (scan_out != NULL) {
		*scan_out = edisp.scanout_active || exynos_decon_hw_trig_active(&edisp.flip_hw);
	}
	if (intf_fc_out != NULL) {
		*intf_fc_out = ed_fb_hw_frame_count(NULL);
	}
	if (ctl0_flush_out != NULL) {
		*ctl0_flush_out = (edisp.decon_va != 0)
		    ? ed_r32(edisp.decon_va + EXYNOS_DECON_TRIG_CON) : 0u;
	}
}

static void
ed_fb_hw_notify_frame(__unused void *ctx)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	ed_decon_ensure_triggered();
}

static const struct nami_fb_hw_ops exynos_decon_fb_hw_ops = {
	NAMI_OPS_INIT(NAMI_FB_HW_OPS_ABI_VERSION, struct nami_fb_hw_ops),
	.name                = "exynos-decon0",
	.probe               = ed_fb_hw_probe,
	.bind_shell          = ed_fb_hw_bind_shell,
	.has_flip            = ed_fb_hw_has_flip,
	.get_layers_mask     = ed_fb_hw_get_layers_mask,
	.dsi_init            = ed_fb_hw_dsi_init,
	.dsi_send            = ed_fb_hw_dsi_send,
	.dsi_status          = ed_fb_hw_dsi_status,
	.dsi_busy            = ed_fb_hw_dsi_busy,
	.frame_count         = ed_fb_hw_frame_count,
	.autorefresh_get     = ed_fb_hw_autorefresh_get,
	.autorefresh_set     = ed_fb_hw_autorefresh_set,
	.vsync_irq_set_mode  = ed_fb_hw_vsync_irq_set_mode,
	.vsync_irq_mask      = ed_fb_hw_vsync_irq_mask,
	.vsync_irq_get_state = ed_fb_hw_vsync_irq_get_state,
	.vsync_irq_note_tick = ed_fb_hw_vsync_irq_note_tick,
	.vsync_irq_5s_line   = ed_fb_hw_vsync_irq_5s_line,
	.panel_stride        = ed_fb_hw_panel_stride,
	.panel_reset_front   = ed_fb_hw_panel_reset_front,
	.flip                = ed_fb_hw_flip,
	.flip_state          = ed_fb_hw_flip_state,
	.scanout_enter       = ed_fb_hw_scanout_enter,
	.scanout_flip        = ed_fb_hw_scanout_flip,
	.scanout_check_latch = ed_fb_hw_scanout_check_latch,
	.scanout_leave       = ed_fb_hw_scanout_leave,
	.get_diag_state      = ed_fb_hw_get_diag_state,
	.notify_frame        = ed_fb_hw_notify_frame,
};

/* ==========================================================================
 * Portable diagnostic sysctl (`nami.display.exynos_decon`)
 * ========================================================================== */

static int
ed_sysctl_status(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[256];
	uint32_t base = edisp.dpp_va ? ed_r32(edisp.dpp_va + EXYNOS_RDMA_BASEADDR_Y8) : 0u;
	uint32_t shd  = edisp.dpp_va ? ed_r32(edisp.dpp_va + EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8) : 0u;
	uint32_t fc   = edisp.decon_va ? ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT) : 0u;
	snprintf(buf, sizeof(buf),
	    "flip=%u iommu=%u scan=%u degraded=%u fb_pa=%#llx dma=%#x base=%#x shd=%#x "
	    "armed=%u ok=%u miss=%u dma_err=%u fc=%u virq=%u/%llu",
	    ed_fb_hw_has_flip(NULL) ? 1u : 0u,
	    edisp.iommu_active ? 1u : 0u,
	    edisp.scanout_active ? 1u : 0u,
	    edisp.flip_hw.degraded ? 1u : 0u,
	    (unsigned long long)edisp.fb_pa,
	    edisp.flip_hw.fb_dma_addr, base, shd,
	    edisp.flip_hw.flips_armed, edisp.flip_hw.flips_verified,
	    edisp.flip_hw.flips_missed, edisp.flip_hw.dma_errors,
	    fc, edisp.virq_mode,
	    (unsigned long long)__atomic_load_n(&edisp.virq_count, __ATOMIC_RELAXED));
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 1, NULL);
}

/* ==========================================================================
 * Pre-root startup initialization (Rank 2, after rank-1 panel profiles)
 * ========================================================================== */

static void
exynos_decon_init(void)
{
	uint64_t decon_pa = 0, dsim_pa = 0, dpp_pa = 0;
	uint32_t irq_fs = 0u, irq_fd = 0u;

	if (nami_fdt_available()) {
		nami_fdt_node_t dn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-decon");
		if (dn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(dn)) {
			(void)nami_fdt_get_reg(dn, 0, &decon_pa, NULL);
			if (!nami_fdt_get_irq_by_name(dn, "frame_start", &irq_fs)) {
				(void)nami_fdt_get_irq(dn, 0, &irq_fs);
			}
			if (!nami_fdt_get_irq_by_name(dn, "frame_done", &irq_fd)) {
				(void)nami_fdt_get_irq(dn, 1, &irq_fd);
			}
		}
		nami_fdt_node_t sn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-dsim");
		if (sn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(sn)) {
			(void)nami_fdt_get_reg(sn, 0, &dsim_pa, NULL);
		}
		nami_fdt_node_t pn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-dpp");
		if (pn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pn)) {
			if (!nami_fdt_get_reg_by_name(pn, "dma", &dpp_pa, NULL)) {
				(void)nami_fdt_get_reg(pn, 0, &dpp_pa, NULL);
			}
		}
	}
	if (decon_pa == 0) {
		(void)nami_board_prop_u64("decon0", &decon_pa);
	}
	if (dsim_pa == 0) {
		(void)nami_board_prop_u64("dsim0", &dsim_pa);
	}
	if (dpp_pa == 0) {
		(void)nami_board_prop_u64("dpp0_dma", &dpp_pa);
	}
	if (irq_fs == 0u) {
		(void)nami_board_prop_u32("decon0", &irq_fs);
	}
	if (decon_pa == 0) {
		printf("NAMI EXYNOS DECON: absent in FDT/board, skipping\n");
		nami_iface_decline("nami_fb_hw_ops", "no-exynos-decon");
		return;
	}

	uint32_t flip_arg = 1u;
	uint32_t iommu_arg = 1u;
	uint32_t virq_arg = 0u;
	(void)PE_parse_boot_argn("deconflip", &flip_arg, sizeof(flip_arg));
	(void)PE_parse_boot_argn("deconiommu", &iommu_arg, sizeof(iommu_arg));
	(void)PE_parse_boot_argn("deconvirq", &virq_arg, sizeof(virq_arg));

	edisp.flip_want       = (flip_arg != 0u);
	edisp.iommu_want      = (iommu_arg != 0u);
	edisp.irq_frame_start = irq_fs;
	edisp.irq_frame_done  = irq_fd;
	edisp.virq_boot_mode  = virq_arg <= 2u ? virq_arg : 0u;
	edisp.virq_avail      = (edisp.virq_boot_mode != 0u && irq_fs >= 32u);

	edisp.decon_va = nami_kpi_io_map(decon_pa, 0x6000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (dsim_pa != 0) {
		edisp.dsim_va = nami_kpi_io_map(dsim_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	if (dpp_pa != 0) {
		edisp.dpp_va = nami_kpi_io_map(dpp_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}

	edisp.dsim_lock = nami_kpi_mtx_alloc("exynos_decon_dsim");
	edisp.flip_lock = nami_kpi_mtx_alloc("exynos_decon_flip");

	/* Discover active framebuffer from DPP0_DMA, falling back to board boot_video. */
	(void)nami_board_boot_video(&edisp.fb_pa, &edisp.fb_w, &edisp.fb_h, &edisp.fb_stride);
	uint32_t dpp_src_reg = 0u;
	if (edisp.dpp_va != 0) {
		uint32_t dma_pa = ed_r32(edisp.dpp_va + EXYNOS_RDMA_BASEADDR_Y8);
		uint32_t shd_pa = ed_r32(edisp.dpp_va + EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8);
		uint32_t src_sz = ed_r32(edisp.dpp_va + EXYNOS_RDMA_SRC_SIZE);
		uint32_t img_sz = ed_r32(edisp.dpp_va + EXYNOS_RDMA_IMG_SIZE);
		uint32_t w = src_sz & 0x3fffu;
		uint32_t h = (src_sz >> 16) & 0x3fffu;
		bool gs201_layout = (w >= EXYNOS_DECON_MIN_DIM && w <= EXYNOS_DECON_MAX_DIM &&
		                     h >= EXYNOS_DECON_MIN_DIM && h <= EXYNOS_DECON_MAX_DIM);
		if (!gs201_layout) {
			w = img_sz & 0x3fffu;
			h = (img_sz >> 16) & 0x3fffu;
			gs201_layout = (w >= EXYNOS_DECON_MIN_DIM && w <= EXYNOS_DECON_MAX_DIM &&
			                h >= EXYNOS_DECON_MIN_DIM && h <= EXYNOS_DECON_MAX_DIM);
		}
		if (!gs201_layout) {
			uint32_t leg_src = ed_r32(edisp.dpp_va + EXYNOS_RDMA_SRC_SIZE_LEGACY);
			uint32_t leg_img = ed_r32(edisp.dpp_va + EXYNOS_RDMA_IMG_SIZE_LEGACY);
			w = leg_src & 0x3fffu;
			h = (leg_src >> 16) & 0x3fffu;
			if (w < EXYNOS_DECON_MIN_DIM || w > EXYNOS_DECON_MAX_DIM ||
			    h < EXYNOS_DECON_MIN_DIM || h > EXYNOS_DECON_MAX_DIM) {
				w = leg_img & 0x3fffu;
				h = (leg_img >> 16) & 0x3fffu;
			}
		}
		if (dma_pa >= (uint32_t)EXYNOS_DECON_BYPASS_MIN_PA && (dma_pa & 0xfffu) == 0u) {
			edisp.fb_pa = (uint64_t)dma_pa;
			dpp_src_reg = src_sz;
			edisp.dpp_ok = gs201_layout &&
			    (shd_pa == 0u || shd_pa == dma_pa || shd_pa >= (uint32_t)EXYNOS_DECON_BYPASS_MIN_PA);
			/* Clear any stale boot-time RDMA error status bits. */
			ed_w32(edisp.dpp_va + EXYNOS_RDMA_IRQ, EXYNOS_RDMA_IRQ_ERRORS);
		}
		if (w >= EXYNOS_DECON_MIN_DIM && w <= EXYNOS_DECON_MAX_DIM &&
		    h >= EXYNOS_DECON_MIN_DIM && h <= EXYNOS_DECON_MAX_DIM) {
			edisp.fb_w = w;
			edisp.fb_h = h;
			edisp.fb_stride = w * 4u;
		}
	}

	if (edisp.fb_pa != 0 && edisp.fb_w != 0 && edisp.fb_h != 0) {
		if (edisp.fb_stride == 0) {
			edisp.fb_stride = edisp.fb_w * 4u;
		}
		vm_size_t fb_bytes = ((vm_size_t)edisp.fb_stride * edisp.fb_h + 0x3fffu) & ~(vm_size_t)0x3fffu;
		edisp.fb_bytes = (uint64_t)fb_bytes;
		edisp.fb_va = nami_kpi_io_map(edisp.fb_pa, fb_bytes, NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT);
		if (edisp.fb_va != 0) {
			nami_dpu_warm_fb_configure((void *)edisp.fb_va, edisp.fb_pa,
			    edisp.fb_w, edisp.fb_h, edisp.fb_stride);
		}
	}

	/* Initialize dual-compiled DPP0/DECON0 flip state machine. */
	memset(&edisp.flip_hw, 0, sizeof(edisp.flip_hw));
	edisp.flip_hw.io            = &ed_hw_io_ops;
	edisp.flip_hw.io_ctx        = NULL;
	edisp.flip_hw.dpp_ready     = edisp.dpp_ok;
	edisp.flip_hw.iommu_active  = false;
	edisp.flip_hw.panel_w       = edisp.fb_w;
	edisp.flip_hw.panel_h       = edisp.fb_h;
	edisp.flip_hw.boot_stride   = edisp.fb_stride;
	edisp.flip_hw.cur_stride    = edisp.fb_stride;
	edisp.flip_hw.boot_src_size = dpp_src_reg;
	if (edisp.fb_pa <= EXYNOS_DECON_DMA_MAX_32) {
		edisp.flip_hw.fb_dma_addr = (uint32_t)edisp.fb_pa;
		edisp.flip_hw.active_addr = (uint32_t)edisp.fb_pa;
		edisp.flip_hw.pending_addr = (uint32_t)edisp.fb_pa;
	}
	edisp.flip_enabled = edisp.dpp_ok && edisp.flip_want &&
	    (edisp.fb_pa != 0ULL && edisp.fb_pa <= EXYNOS_DECON_DMA_MAX_32);

	if (edisp.dsim_va != 0) {
		uint32_t link = ed_r32(edisp.dsim_va + EXYNOS_DSIM_LINK_STATUS);
		edisp.dsim_ok = ((link & EXYNOS_DSIM_LINK_ULPS) == 0u);
		printf("NAMI EXYNOS DSIM0: pa=%#llx link=%#x fifo=%#x (%s)\n",
		    (unsigned long long)dsim_pa, link, ed_r32(edisp.dsim_va + EXYNOS_DSIM_FIFOCTRL),
		    edisp.dsim_ok ? "active" : "ULPS");
	}

	char panel_name[48] = { 0 };
	(void)nami_board_prop_str("panel", panel_name, sizeof(panel_name));
	struct nami_panel_probe_info pinfo = {
		.board_panel    = panel_name[0] ? panel_name : NULL,
		.board_codename = nami_board_codename(),
		.fdt_compat     = NULL,
		.panel_width    = edisp.fb_w,
		.panel_height   = edisp.fb_h,
	};
	const struct nami_panel_ops *panel = nami_panel_select(&pinfo);
	edisp.panel = panel;
	edisp.refresh_hz = 60u;
	if (panel != NULL && panel->get_modes != NULL) {
		struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
		uint32_t nmodes = panel->get_modes(modes, NAMI_PANEL_MAX_MODES);
		for (uint32_t i = 0; i < nmodes; i++) {
			if (modes[i].refresh_hz > edisp.refresh_hz) {
				edisp.refresh_hz = modes[i].refresh_hz;
			}
		}
	}

	ed_decon_trigger();
	edisp.powered = true;

	struct nami_display_caps caps;
	if (ed_dpu_get_caps(NULL, &caps)) {
		(void)nami_display_caps_register(&caps);
	}
	(void)nami_dpu_register(&exynos_decon_dpu_ops, NULL);
	(void)nami_fb_hw_register(&exynos_decon_fb_hw_ops, NULL);
	(void)nami_kpi_sysctl_add_proc("display", "exynos_decon", NAMI_SYSCTL_RD, "A",
	    NULL, 0, ed_sysctl_status, "Exynos DECON0/DPP0 page-flip and SysMMU status");

	printf("NAMI EXYNOS DECON: ready fb=%#llx %ux%u stride=%u panel=%s max_hz=%u "
	    "dpp=%u flip=%u iommu_want=%u virq=%u(intid=%u/%u) trig=%#x fc=%u\n",
	    (unsigned long long)edisp.fb_pa, edisp.fb_w, edisp.fb_h, edisp.fb_stride,
	    panel ? panel->name : "(none)", edisp.refresh_hz,
	    edisp.dpp_ok ? 1u : 0u, edisp.flip_enabled ? 1u : 0u,
	    edisp.iommu_want ? 1u : 0u, edisp.virq_boot_mode,
	    edisp.irq_frame_start, edisp.irq_frame_done,
	    ed_r32(edisp.decon_va + EXYNOS_DECON_TRIG_CON),
	    ed_r32(edisp.decon_va + EXYNOS_DECON_FRAME_COUNT));
}

/* Rank 2: runs during early boot right after rank-1 panel profiles register. */
NAMI_STARTUP_ENTRY(2u, "exynos-decon", exynos_decon_init);
