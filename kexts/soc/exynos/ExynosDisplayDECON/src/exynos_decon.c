/*
 * exynos_decon.c — Portable Samsung Exynos / Google Tensor (GS201) DECON0 /
 * DPP0 / DSIM0 display controller & MIPI DSI host kext (SYS-78).
 *
 * Adapted from hackios-cheetah-27.2 (MIT / APSL-2.0: lynxld.c & backlight.c).
 * Registers core/nami_display.h (`nami_dpu_ops` + `nami_display_caps`) and
 * pairs with any pluggable `nami_panel_ops` kext (e.g. NamiPanelS6E3HC4)
 * via `nami_panel_select()`. Zero dependency on ExynosSoC or Qualcomm code.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

/* GS201 DPP0_DMA register offsets (verified on Pixel 7 Pro hardware: +0x10/+0x18). */
#define DPP_DMA_SRC_SIZE_GS201  0x10u
#define DPP_DMA_IMG_SIZE_GS201  0x18u
#define DPP_DMA_IMG_SIZE        0x20u
#define DPP_DMA_SRC_SIZE        0x24u
#define DPP_DMA_BASE_ADDR       0x40u

/*
 * GS201 DECON0 status, HW/SW TE trigger control, and shadow update request.
 * Verified on Pixel 7 Pro hardware:
 *   +0x04 FRAME_COUNT
 *   +0x30 HW_SW_TRIG_CONTROL: bit 0 = HW_TRIG_EN, bit 4 = HW_TRIG_MASK (0 = unmasked)
 *   +0x50 SHADOW_REG_UPDATE_REQ (self-clearing): bit 31 = GLOBAL, bit 20 = CMP
 */
#define DECON_FRAME_COUNT           0x04u
#define DECON_HW_SW_TRIG_CONTROL    0x30u
#define DECON_HW_TRIG_EN            (1u << 0)
#define DECON_HW_TRIG_MASK          (1u << 4)
#define DECON_SHADOW_UPDATE_REQ     0x50u
#define DECON_SHADOW_UPDATE_GLOBAL  (1u << 31)
#define DECON_SHADOW_UPDATE_CMP     (1u << 20)

/* GS201 DSIM0 (cal_9845) MIPI DSI command registers. */
#define DSIM_LINK_STATUS        0x4cu
#define DSIM_PKTHDR             0x58u
#define DSIM_PAYLOAD            0x5cu
#define DSIM_FIFOCTRL           0x68u
#define DSIM_CMD_CONFIG         0x80u

#define DSIM_LINK_ULPS          (1u << 18)
#define DSIM_TX_EMPTY           ((1u << 10) | (1u << 8))

static struct {
	vm_offset_t decon_va;
	vm_offset_t dsim_va;
	vm_offset_t dpp_va;
	vm_offset_t fb_va;
	uint64_t    fb_pa;
	uint32_t    fb_w;
	uint32_t    fb_h;
	uint32_t    fb_stride;
	uint32_t    refresh_hz;
	const struct nami_panel_ops *panel;
	bool        dsim_ok;
	bool        powered;
	uint64_t    vsync_seq;
	lck_grp_t  *lck_grp;
	lck_mtx_t  *dsim_lock;
	const struct nami_fb_shell_cb *shell_cb;
	void       *shell_ctx;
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

static bool
ed_dsim_wait_empty(uint32_t timeout_us)
{
	for (uint32_t waited = 0; waited < timeout_us; waited += 20u) {
		if ((ed_r32(edisp.dsim_va + DSIM_FIFOCTRL) & DSIM_TX_EMPTY) == DSIM_TX_EMPTY) {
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
			ed_w32(edisp.dsim_va + DSIM_PAYLOAD, word);
		}
		hdr = (uint32_t)dt | ((uint32_t)cmd->len << 8);
	}

	ed_w32(edisp.dsim_va + DSIM_PKTHDR, hdr);
	uint32_t cfg = ed_r32(edisp.dsim_va + DSIM_CMD_CONFIG);
	if (cfg & (1u << 16)) {
		ed_w32(edisp.dsim_va + DSIM_CMD_CONFIG, cfg | (1u << 17));
	}
	return ed_dsim_wait_empty(20000u);
}

static bool
ed_dsi_host_send(__unused void *ctx, const struct nami_dsi_cmd *cmd)
{
	if (edisp.dsim_lock != NULL) {
		lck_mtx_lock(edisp.dsim_lock);
	}
	bool ok = ed_dsim_send_locked(cmd);
	if (edisp.dsim_lock != NULL) {
		lck_mtx_unlock(edisp.dsim_lock);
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

static bool
ed_decon_hw_trig_active(void)
{
	if (edisp.decon_va == 0) {
		return false;
	}
	uint32_t r30 = ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
	return (r30 & (DECON_HW_TRIG_EN | DECON_HW_TRIG_MASK)) == DECON_HW_TRIG_EN;
}

static void
ed_decon_trigger(void)
{
	if (edisp.decon_va == 0) {
		return;
	}
	/* Shadow register update request (GLOBAL | CMP), then unmask & enable HW TE trigger. */
	uint32_t r50 = ed_r32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ);
	ed_w32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ,
	    r50 | DECON_SHADOW_UPDATE_GLOBAL | DECON_SHADOW_UPDATE_CMP);
	nami_kpi_sleep_ms(10u);
	uint32_t r30 = ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
	ed_w32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL,
	    (r30 & ~DECON_HW_TRIG_MASK) | DECON_HW_TRIG_EN);
}

static void
ed_decon_ensure_triggered(void)
{
	if (edisp.decon_va == 0) {
		return;
	}
	if (!ed_decon_hw_trig_active()) {
		uint32_t r50 = ed_r32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ);
		ed_w32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ,
		    r50 | DECON_SHADOW_UPDATE_GLOBAL | DECON_SHADOW_UPDATE_CMP);
		uint32_t r30 = ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
		ed_w32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL,
		    (r30 & ~DECON_HW_TRIG_MASK) | DECON_HW_TRIG_EN);
	}
}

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
	uint32_t hz = edisp.refresh_hz ? edisp.refresh_hz : 60u;
	nami_kpi_sleep_ms(hz >= 120u ? 8u : 16u);
	edisp.vsync_seq++;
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
	out->scanout_carve_pa = 0u; /* keep active boot FB dedicated to linear scanout (never alias as scanout slot 0) */
	out->scanout_slot_len = (uint64_t)edisp.fb_stride * edisp.fb_h;
	out->scanout_align    = 64u;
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

/* --- AppleCLCD hardware framebuffer/DPU backend (`nami_fb_hw_ops`) --- */

static int
ed_fb_hw_probe(__unused void *ctx, struct nami_fb_hw_info *out)
{
	if (edisp.decon_va == 0 || edisp.fb_pa == 0 || edisp.fb_w == 0 || edisp.fb_h == 0) {
		return ENODEV;
	}
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
		out->max_scaler_linewidth = edisp.fb_w;
		out->scanout_align        = 64u;
		out->scanout_max_pa       = 1ULL << 32;
		out->scanout_carve_pa     = 0u; /* keep active boot FB dedicated to linear scanout */
		out->splash_pa            = edisp.fb_pa;
		out->caps_mods            = NAMI_DISP_MOD_LINEAR;
		out->has_dest_scaler      = false;
		out->has_dsi_cmd          = edisp.dsim_ok;
		out->has_vsync_irq        = false;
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
	return false;
}

static bool
ed_fb_hw_dsi_init(__unused void *ctx, uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0) {
		return false;
	}
	if (ctrl_out != NULL) {
		*ctrl_out = ed_r32(edisp.dsim_va + DSIM_CMD_CONFIG);
	}
	if (status_out != NULL) {
		*status_out = ed_r32(edisp.dsim_va + DSIM_LINK_STATUS);
	}
	if (trig_out != NULL) {
		*trig_out = ed_r32(edisp.dsim_va + DSIM_FIFOCTRL);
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
		*ctrl_out = ed_r32(edisp.dsim_va + DSIM_CMD_CONFIG);
	}
	if (status_out != NULL) {
		*status_out = ed_r32(edisp.dsim_va + DSIM_LINK_STATUS);
	}
}

static bool
ed_fb_hw_dsi_busy(__unused void *ctx)
{
	if (!edisp.dsim_ok || edisp.dsim_va == 0) {
		return false;
	}
	return (ed_r32(edisp.dsim_va + DSIM_FIFOCTRL) & DSIM_TX_EMPTY) != DSIM_TX_EMPTY;
}

static uint32_t
ed_fb_hw_frame_count(__unused void *ctx)
{
	if (edisp.decon_va == 0) {
		return 0u;
	}
	return ed_r32(edisp.decon_va + DECON_FRAME_COUNT);
}

static uint32_t
ed_fb_hw_autorefresh_get(__unused void *ctx)
{
	if (edisp.decon_va == 0) {
		return 0u;
	}
	/*
	 * AppleCLCD checks bit 31 to know whether HW autorefresh / TE scanout is active
	 * before calibrating refresh period against frame_count(). DECON0 +0x50
	 * (SHADOW_REG_UPDATE_REQ) self-clears after latch, so report real TE trigger
	 * state from +0x30 (HW_SW_TRIG_CONTROL: HW_TRIG_EN=1, HW_TRIG_MASK=0).
	 */
	uint32_t r30 = ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
	bool active = (r30 & (DECON_HW_TRIG_EN | DECON_HW_TRIG_MASK)) == DECON_HW_TRIG_EN;
	return (active ? (1u << 31) : 0u) | (r30 & 0x7fffffffu);
}

static void
ed_fb_hw_autorefresh_set(__unused void *ctx, bool pause, uint32_t *saved_val)
{
	if (edisp.decon_va == 0) {
		return;
	}
	if (pause) {
		uint32_t r30 = ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
		if (saved_val != NULL) {
			*saved_val = r30;
		}
		ed_w32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL,
		    (r30 | DECON_HW_TRIG_MASK) & ~DECON_HW_TRIG_EN);
	} else {
		uint32_t r50 = ed_r32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ);
		ed_w32(edisp.decon_va + DECON_SHADOW_UPDATE_REQ,
		    r50 | DECON_SHADOW_UPDATE_GLOBAL | DECON_SHADOW_UPDATE_CMP);
		uint32_t r30 = (saved_val != NULL && *saved_val != 0u)
		    ? *saved_val : ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL);
		ed_w32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL,
		    (r30 & ~DECON_HW_TRIG_MASK) | DECON_HW_TRIG_EN);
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
		*scan_out = ed_decon_hw_trig_active();
	}
	if (intf_fc_out != NULL) {
		*intf_fc_out = ed_fb_hw_frame_count(NULL);
	}
	if (ctl0_flush_out != NULL) {
		*ctl0_flush_out = (edisp.decon_va != 0)
		    ? ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL) : 0u;
	}
}

static void
ed_fb_hw_notify_frame(__unused void *ctx)
{
	/* Drain write-combining stores into the linear scanout FB before next TE scanout. */
	__asm__ volatile ("dsb sy" ::: "memory");
	ed_decon_ensure_triggered();
}

static const struct nami_fb_hw_ops exynos_decon_fb_hw_ops = {
	NAMI_OPS_INIT(NAMI_FB_HW_OPS_ABI_VERSION, struct nami_fb_hw_ops),
	.name            = "exynos-decon0",
	.probe           = ed_fb_hw_probe,
	.bind_shell      = ed_fb_hw_bind_shell,
	.has_flip        = ed_fb_hw_has_flip,
	.dsi_init        = ed_fb_hw_dsi_init,
	.dsi_send        = ed_fb_hw_dsi_send,
	.dsi_status      = ed_fb_hw_dsi_status,
	.dsi_busy        = ed_fb_hw_dsi_busy,
	.frame_count     = ed_fb_hw_frame_count,
	.autorefresh_get = ed_fb_hw_autorefresh_get,
	.autorefresh_set = ed_fb_hw_autorefresh_set,
	.get_diag_state  = ed_fb_hw_get_diag_state,
	.notify_frame    = ed_fb_hw_notify_frame,
};

static void
exynos_decon_init(void)
{
	uint64_t decon_pa = 0, dsim_pa = 0, dpp_pa = 0;

	if (nami_fdt_available()) {
		nami_fdt_node_t dn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-decon");
		if (dn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(dn)) {
			(void)nami_fdt_get_reg(dn, 0, &decon_pa, NULL);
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
	if (decon_pa == 0) {
		printf("NAMI EXYNOS DECON: absent in FDT/board, skipping\n");
		nami_iface_decline("nami_fb_hw_ops", "no-exynos-decon");
		return;
	}

	edisp.decon_va = nami_kpi_io_map(decon_pa, 0x6000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (dsim_pa != 0) {
		edisp.dsim_va = nami_kpi_io_map(dsim_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	if (dpp_pa != 0) {
		edisp.dpp_va = nami_kpi_io_map(dpp_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}

	edisp.lck_grp = lck_grp_alloc_init("exynos_decon", LCK_GRP_ATTR_NULL);
	if (edisp.lck_grp != NULL) {
		edisp.dsim_lock = lck_mtx_alloc_init(edisp.lck_grp, LCK_ATTR_NULL);
	}

	/* Discover active framebuffer from DPP0_DMA, falling back to board boot_video. */
	(void)nami_board_boot_video(&edisp.fb_pa, &edisp.fb_w, &edisp.fb_h, &edisp.fb_stride);
	if (edisp.dpp_va != 0) {
		uint32_t dma_pa = ed_r32(edisp.dpp_va + DPP_DMA_BASE_ADDR);
		uint32_t src_sz = ed_r32(edisp.dpp_va + DPP_DMA_SRC_SIZE_GS201);
		uint32_t img_sz = ed_r32(edisp.dpp_va + DPP_DMA_IMG_SIZE_GS201);
		uint32_t w = src_sz & 0x3fffu;
		uint32_t h = (src_sz >> 16) & 0x3fffu;
		if (w < 320u || w > 4096u || h < 320u || h > 4096u) {
			w = img_sz & 0x3fffu;
			h = (img_sz >> 16) & 0x3fffu;
		}
		if (w < 320u || w > 4096u || h < 320u || h > 4096u) {
			uint32_t leg_src = ed_r32(edisp.dpp_va + DPP_DMA_SRC_SIZE);
			uint32_t leg_img = ed_r32(edisp.dpp_va + DPP_DMA_IMG_SIZE);
			w = leg_src & 0x3fffu;
			h = (leg_src >> 16) & 0x3fffu;
			if (w < 320u || w > 4096u || h < 320u || h > 4096u) {
				w = leg_img & 0x3fffu;
				h = (leg_img >> 16) & 0x3fffu;
			}
		}
		if (dma_pa >= 0x80000000u && (dma_pa & 0xfffu) == 0u) {
			edisp.fb_pa = (uint64_t)dma_pa;
		}
		if (w >= 320u && w <= 4096u && h >= 320u && h <= 4096u) {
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
		edisp.fb_va = nami_kpi_io_map(edisp.fb_pa, fb_bytes, NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT);
		if (edisp.fb_va != 0) {
			nami_dpu_warm_fb_configure((void *)edisp.fb_va, edisp.fb_pa,
			    edisp.fb_w, edisp.fb_h, edisp.fb_stride);
		}
	}

	if (edisp.dsim_va != 0) {
		uint32_t link = ed_r32(edisp.dsim_va + DSIM_LINK_STATUS);
		edisp.dsim_ok = ((link & DSIM_LINK_ULPS) == 0u);
		printf("NAMI EXYNOS DSIM0: pa=%#llx link=%#x fifo=%#x (%s)\n",
		    (unsigned long long)dsim_pa, link, ed_r32(edisp.dsim_va + DSIM_FIFOCTRL),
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
	printf("NAMI EXYNOS DECON: ready fb=%#llx %ux%u stride=%u panel=%s max_hz=%u trig=%#x fc=%u\n",
	    (unsigned long long)edisp.fb_pa, edisp.fb_w, edisp.fb_h, edisp.fb_stride,
	    panel ? panel->name : "(none)", edisp.refresh_hz,
	    ed_r32(edisp.decon_va + DECON_HW_SW_TRIG_CONTROL),
	    ed_r32(edisp.decon_va + DECON_FRAME_COUNT));
}

/* Rank 2: runs during early boot right after rank-1 panel profiles register. */
NAMI_STARTUP_ENTRY(2u, "exynos-decon", exynos_decon_init);
