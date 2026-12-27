/*
 * nami_panel_s6e3hc2.c — Samsung S6E3HC2 5.96" 1080x2340 60/90 Hz command-mode
 * OLED panel driver (Pixel 5 / redfin; SYS-26).
 *
 * Extracted from iokit/Kernel/arm/nami/qcom/SweetFramebuffer.cpp so the display
 * controller (qcom/SDE/DPU) and generic AppleCLCD / AppleARMBacklight shell have
 * zero hardcoded S6E3HC2 DCS sequences, refresh-mode commands, TE2 scanlines, or
 * 500-nit AAB/marketing tables.
 *
 * Binds via FDT panel compatible ("google,dsi_s6e3hc2_gamma", "samsung,s6e3hc2",
 * or "qcom,mdss_dsi_s6e3hc2*" node name) or device.toml [display].panel ("s6e3hc2")
 * and communicates exclusively through the thin struct nami_dsi_host callback
 * supplied by the active display controller.
 *
 * Gated by `optional config_nami_drivers` in xnu/src/bsd/conf/files.
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <kern/clock.h>
#ifndef NAMI_BUILD_KEXT
#include <kern/startup.h>
#endif
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/systm.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#include "nami_fdt.h"
#include "nami_panel.h"
#ifdef NAMI_BUILD_KEXT
#include "nami_kext.h"
NAMI_KEXT_META("nami_panel_s6e3hc2", "1.0.0");
#endif

#define S6E3HC2_WIDTH               1080u
#define S6E3HC2_HEIGHT              2340u
#define S6E3HC2_WIDTH_MM            63u
#define S6E3HC2_HEIGHT_MM           137u

#define S6E3HC2_BL_MIN_DEFAULT      0x4u
#define S6E3HC2_BL_MAX_DEFAULT      0x3ffu
#define S6E3HC2_BL_MIN_NITS         2u
#define S6E3HC2_BL_MID_NITS_MILLI   155000u
#define S6E3HC2_BL_MAX_NITS         500u
#define S6E3HC2_BL_CURR_MAX_UA      20000u
#define S6E3HC2_BL_CURR_MID_UA      6200u
#define S6E3HC2_BL_CURR_LIMIT_UA    25000u

/* Default under-display TCS3701 TE2 integration window scan lines (DSP-22). */
#define S6E3HC2_TE2_RISE_90HZ       1915u
#define S6E3HC2_TE2_FALL_90HZ       2155u
#define S6E3HC2_TE2_RISE_60HZ       3100u
#define S6E3HC2_TE2_FALL_60HZ       3340u

/* Panel-local FDT-discovered DBV bounds (initialized to S6E3HC2 defaults). */
static uint32_t s6e3hc2_bl_min = S6E3HC2_BL_MIN_DEFAULT;
static uint32_t s6e3hc2_bl_max = S6E3HC2_BL_MAX_DEFAULT;

/* 101-entry CoreBrightness backlight-marketing-table (16.16 nits, 2..500 nits). */
static const uint32_t s6e3hc2_marketing_table[NAMI_PANEL_MKT_ENTRIES] = {
	0x0020000u, 0x00232c1u, 0x002a4e6u, 0x0034888u, 0x00417c3u, 0x0050eecu, 0x0062b66u, 0x0076b31u,
	0x008ccb2u, 0x00a4e94u, 0x00befb8u, 0x00daf24u, 0x00f8bfdu, 0x0118580u, 0x0139afeu, 0x015cbdcu,
	0x0181788u, 0x01a7d7eu, 0x01cfd47u, 0x01f9670u, 0x0224892u, 0x025134bu, 0x027f63fu, 0x02af118u,
	0x02e0386u, 0x0312d3bu, 0x0346defu, 0x037c55du, 0x03b3344u, 0x03eb765u, 0x0425185u, 0x046016au,
	0x049c6dfu, 0x04da1aeu, 0x05191a5u, 0x0559695u, 0x059b04eu, 0x05ddea4u, 0x062216cu, 0x066787cu,
	0x06ae3abu, 0x06f62d3u, 0x073f5cfu, 0x0789c78u, 0x07d56acu, 0x0822449u, 0x087052du, 0x08bf938u,
	0x091004au, 0x0961a44u, 0x09b4709u, 0x0a0867bu, 0x0a5d87fu, 0x0ab3cf9u, 0x0b0b3cdu, 0x0b63ce1u,
	0x0bbd81du, 0x0c18566u, 0x0c744a4u, 0x0cd15c0u, 0x0d2f8a2u, 0x0d8ed32u, 0x0def35cu, 0x0e50b08u,
	0x0eb3421u, 0x0f16e92u, 0x0f7ba47u, 0x0fe172cu, 0x104852cu, 0x10b0435u, 0x1119432u, 0x1183512u,
	0x11ee6c2u, 0x125a930u, 0x12c7c4bu, 0x1336000u, 0x13a5440u, 0x14158f8u, 0x1486e1au, 0x14f9393u,
	0x156c955u, 0x15e0f50u, 0x1656573u, 0x16ccbb1u, 0x17441fau, 0x17bc840u, 0x1835e73u, 0x18b0486u,
	0x192ba6au, 0x19a8012u, 0x1a25570u, 0x1aa3a77u, 0x1b22f18u, 0x1ba3348u, 0x1c246fau, 0x1ca6a1fu,
	0x1d29cadu, 0x1dade97u, 0x1e32fd0u, 0x1eb904cu, 0x1f40000u,
};

static const struct nami_panel_mode s6e3hc2_modes[2] = {
	{
		.width             = S6E3HC2_WIDTH,
		.height            = S6E3HC2_HEIGHT,
		.refresh_hz        = 60u,
		.nominal_period_ns = 16667000ULL,
		.width_mm          = S6E3HC2_WIDTH_MM,
		.height_mm         = S6E3HC2_HEIGHT_MM,
		.bpc               = 8u,
		.dsc_bpp           = 8u,
		.flags             = 0u,
	},
	{
		.width             = S6E3HC2_WIDTH,
		.height            = S6E3HC2_HEIGHT,
		.refresh_hz        = 90u,
		.nominal_period_ns = 11111111ULL,
		.width_mm          = S6E3HC2_WIDTH_MM,
		.height_mm         = S6E3HC2_HEIGHT_MM,
		.bpc               = 8u,
		.dsc_bpp           = 8u,
		.flags             = 0u,
	},
};

static void
s6e3hc2_sleep_ms(const struct nami_dsi_host *dsi, uint32_t ms)
{
	if (ms == 0) {
		return;
	}
	if (dsi != NULL && dsi->sleep_ms != NULL) {
		dsi->sleep_ms(dsi->ctx, ms);
		return;
	}
#ifdef KERNEL
	delay_for_interval(ms, NSEC_PER_MSEC);
#endif
}

static bool
s6e3hc2_dcs_short0(const struct nami_dsi_host *dsi, uint8_t opcode)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	const struct nami_dsi_cmd cmd = {
		.dtype   = NAMI_DSI_DCS_SHORT_WRITE,
		.flags   = 0u,
		.len     = 1u,
		.payload = &opcode,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
s6e3hc2_dcs_short1(const struct nami_dsi_host *dsi, uint8_t opcode, uint8_t param)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	const uint8_t payload[2] = { opcode, param };
	const struct nami_dsi_cmd cmd = {
		.dtype   = NAMI_DSI_DCS_SHORT_WRITE_PARAM,
		.flags   = 0u,
		.len     = 2u,
		.payload = payload,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
s6e3hc2_dcs_long(const struct nami_dsi_host *dsi, const uint8_t *payload, uint16_t len)
{
	if (dsi == NULL || dsi->send_cmd == NULL || payload == NULL || len == 0 || len > 28u) {
		return false;
	}
	const struct nami_dsi_cmd cmd = {
		.dtype   = NAMI_DSI_DCS_LONG_WRITE,
		.flags   = 0u,
		.len     = len,
		.payload = payload,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
s6e3hc2_contains(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0) {
		return true;
	}
	for (const char *p = hay; *p != '\0'; p++) {
		if (strncmp(p, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static bool
s6e3hc2_str_matches(const char *s)
{
	if (s == NULL || s[0] == '\0') {
		return false;
	}
	if (strcmp(s, "s6e3hc2") == 0 ||
	    strcmp(s, "samsung,s6e3hc2") == 0 ||
	    strcmp(s, "google,dsi_s6e3hc2_gamma") == 0) {
		return true;
	}
	return s6e3hc2_contains(s, "s6e3hc2");
}

static bool
s6e3hc2_fdt_node_matches(nami_fdt_node_t node)
{
	if (node == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(node)) {
		return false;
	}
	if (nami_fdt_node_is_compatible(node, "google,dsi_s6e3hc2_gamma") ||
	    nami_fdt_node_is_compatible(node, "samsung,s6e3hc2") ||
	    nami_fdt_node_name_has_prefix(node, "qcom,mdss_dsi_s6e3hc2")) {
		return true;
	}
	const char *pname = nami_fdt_get_string(node, "qcom,mdss-dsi-panel-name");
	return s6e3hc2_str_matches(pname);
}

static void
s6e3hc2_read_fdt_bounds(nami_fdt_node_t node)
{
	s6e3hc2_bl_min = S6E3HC2_BL_MIN_DEFAULT;
	s6e3hc2_bl_max = S6E3HC2_BL_MAX_DEFAULT;
	if (node == NAMI_FDT_NODE_INVALID) {
		return;
	}
	uint32_t bl_min = 0, bl_max = 0;
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-min-level", &bl_min) &&
	    bl_min >= 1u && bl_min < 0xfffu) {
		s6e3hc2_bl_min = bl_min;
	}
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-max-level", &bl_max) &&
	    bl_max > s6e3hc2_bl_min && bl_max <= 0xfffu) {
		s6e3hc2_bl_max = bl_max;
	}
}

static nami_fdt_node_t
s6e3hc2_find_fdt_node(bool *explicit_other_bound)
{
	if (explicit_other_bound != NULL) {
		*explicit_other_bound = false;
	}
	if (!nami_fdt_available()) {
		return NAMI_FDT_NODE_INVALID;
	}

	/* First check if qcom,dsi-display-primary explicitly binds a panel phandle. */
	nami_fdt_node_t disp = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,dsi-display-primary");
	if (disp == NAMI_FDT_NODE_INVALID) {
		disp = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,dsi-display");
	}
	if (disp != NAMI_FDT_NODE_INVALID) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32(disp, "qcom,dsi-panel", &ph) && ph != 0) {
			nami_fdt_node_t pnode = nami_fdt_find_phandle(ph);
			if (pnode != NAMI_FDT_NODE_INVALID) {
				if (s6e3hc2_fdt_node_matches(pnode)) {
					return pnode;
				}
				if (explicit_other_bound != NULL) {
					*explicit_other_bound = true;
				}
				return NAMI_FDT_NODE_INVALID;
			}
		}
	}

	/* Otherwise scan enabled panel nodes for S6E3HC2 compatible or DT name. */
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,dsi_s6e3hc2_gamma");
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_find_compatible(n, "google,dsi_s6e3hc2_gamma")) {
		if (nami_fdt_node_enabled(n)) {
			return n;
		}
	}
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,s6e3hc2");
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_find_compatible(n, "samsung,s6e3hc2")) {
		if (nami_fdt_node_enabled(n)) {
			return n;
		}
	}
	for (nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,mdss_dsi_s6e3hc2");
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_find_by_name_prefix(n, "qcom,mdss_dsi_s6e3hc2")) {
		if (nami_fdt_node_enabled(n)) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static bool
s6e3hc2_probe(const struct nami_panel_probe_info *info)
{
	/* Explicit device.toml [display].panel always takes precedence. */
	if (info != NULL && info->board_panel != NULL && info->board_panel[0] != '\0') {
		if (!s6e3hc2_str_matches(info->board_panel)) {
			return false;
		}
		bool other_bound = false;
		nami_fdt_node_t fn = s6e3hc2_find_fdt_node(&other_bound);
		s6e3hc2_read_fdt_bounds(fn);
		return true;
	}

	/* Explicit FDT panel compatible hint. */
	if (info != NULL && info->fdt_compat != NULL && info->fdt_compat[0] != '\0') {
		if (!s6e3hc2_str_matches(info->fdt_compat)) {
			return false;
		}
		bool other_bound = false;
		nami_fdt_node_t fn = s6e3hc2_find_fdt_node(&other_bound);
		s6e3hc2_read_fdt_bounds(fn);
		return true;
	}

	/* Live FDT panel discovery. */
	if (nami_fdt_available()) {
		bool other_bound = false;
		nami_fdt_node_t fn = s6e3hc2_find_fdt_node(&other_bound);
		if (fn != NAMI_FDT_NODE_INVALID) {
			s6e3hc2_read_fdt_bounds(fn);
			return true;
		}
		if (other_bound) {
			return false;
		}
		/* FDT is present but contains no S6E3HC2 panel node: do not match blindly. */
		return false;
	}

	/* Legacy ADT-only fallback (no live FDT hand-off): match Pixel 5 codename only. */
	const char *codename = (info != NULL && info->board_codename != NULL && info->board_codename[0] != '\0') ?
	    info->board_codename :
#ifdef KERNEL
	    nami_board_codename();
#else
	    NULL;
#endif
	if (codename != NULL && strcmp(codename, "redfin") == 0) {
		s6e3hc2_read_fdt_bounds(NAMI_FDT_NODE_INVALID);
		return true;
	}
	return false;
}

static bool
s6e3hc2_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	if (level > s6e3hc2_bl_max) {
		level = s6e3hc2_bl_max;
	}
	/* S6E3HC2 DCS 0x51 takes 10-bit DBV MSB first (google,dsi-bl-cmd-high-byte-offset = 8). */
	const uint8_t cmd[3] = { 0x51u, (uint8_t)(level >> 8), (uint8_t)(level & 0xffu) };
	return s6e3hc2_dcs_long(dsi, cmd, sizeof(cmd));
}

static bool
s6e3hc2_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz)
{
	if (hz != 60u && hz != 90u) {
		return false;
	}
	/* S6E3HC2 WRCTRLD (0x53): 0x28 = 60 Hz, 0x38 = 90 Hz (same DSI clock & porches). */
	const uint8_t param = (hz == 90u) ? 0x38u : 0x28u;
	return s6e3hc2_dcs_short1(dsi, 0x53u, param);
}

static bool
s6e3hc2_set_te2(const struct nami_dsi_host *dsi, uint32_t hz,
    uint32_t rise_override, uint32_t fall_override)
{
	/*
	 * DSP-22: s6e3hc2_te2_update_reg_locked() (android-msm-redbull-4.19):
	 *   F0 5A 5A (level-2 unlock)
	 *   B9 00 ((rise>>8)<<4 | (fall>>8)) (rise&0xff) (fall&0xff)
	 *   B0 2C F2
	 *   F2 01 (short write 1-param: TE2 output enable)
	 *   F0 A5 A5 (level-2 lock)
	 */
	uint32_t rise = (hz == 90u) ? S6E3HC2_TE2_RISE_90HZ : S6E3HC2_TE2_RISE_60HZ;
	uint32_t fall = (hz == 90u) ? S6E3HC2_TE2_FALL_90HZ : S6E3HC2_TE2_FALL_60HZ;
	if (fall_override != 0) {
		rise = rise_override;
		fall = fall_override;
	}
	if (rise > 0xfffu || fall > 0xfffu) {
		return false;
	}
	const uint8_t unlock[3] = { 0xf0u, 0x5au, 0x5au };
	const uint8_t edge[5] = {
		0xb9u,
		0x00u,
		(uint8_t)(((rise >> 8) << 4) | (fall >> 8)),
		(uint8_t)(rise & 0xffu),
		(uint8_t)(fall & 0xffu),
	};
	const uint8_t para[3] = { 0xb0u, 0x2cu, 0xf2u };
	const uint8_t lock[3] = { 0xf0u, 0xa5u, 0xa5u };

	bool ok = s6e3hc2_dcs_long(dsi, unlock, sizeof(unlock));
	ok = ok && s6e3hc2_dcs_long(dsi, edge, sizeof(edge));
	ok = ok && s6e3hc2_dcs_long(dsi, para, sizeof(para));
	ok = ok && s6e3hc2_dcs_short1(dsi, 0xf2u, 0x01u);
	ok = s6e3hc2_dcs_long(dsi, lock, sizeof(lock)) && ok;
	return ok;
}

static bool
s6e3hc2_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_BLANK_DISPLAY_OFF) != 0) {
		/* DCS 0x28 Display Off -> 10 ms (tDISPOFF from dtsi) -> DCS 0x51 0x0000. */
		bool ok_off = s6e3hc2_dcs_short0(dsi, 0x28u);
		s6e3hc2_sleep_ms(dsi, 10u);
		bool ok_bl0 = s6e3hc2_set_brightness(dsi, 0u);
		ok = ok && ok_off && ok_bl0;
	}
	if ((flags & NAMI_PANEL_BLANK_SLEEP_IN) != 0) {
		/* DCS 0x10 Sleep In -> 120 ms (tSLPIN). */
		bool ok_slp = s6e3hc2_dcs_short0(dsi, 0x10u);
		s6e3hc2_sleep_ms(dsi, 120u);
		ok = ok && ok_slp;
	}
	return ok;
}

static bool
s6e3hc2_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_UNBLANK_SLEEP_OUT) != 0) {
		/* DCS 0x11 Sleep Out -> 120 ms (tSLPOUT) -> restore WRCTRLD refresh rate. */
		bool ok_out = s6e3hc2_dcs_short0(dsi, 0x11u);
		s6e3hc2_sleep_ms(dsi, 120u);
		(void)s6e3hc2_set_refresh_hz(dsi, hz == 90u ? 90u : 60u);
		ok = ok && ok_out;
	}
	if ((flags & NAMI_PANEL_UNBLANK_DISPLAY_ON) != 0) {
		/* DCS 0x29 Display On. */
		ok = s6e3hc2_dcs_short0(dsi, 0x29u) && ok;
	}
	if ((flags & NAMI_PANEL_UNBLANK_POST_TE2) != 0) {
		/* Vendor TE2 registers do not outlive Sleep In. */
		(void)s6e3hc2_set_te2(dsi, hz == 90u ? 90u : 60u, 0u, 0u);
	}
	return ok;
}

static uint32_t
s6e3hc2_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	if (modes == NULL || max_modes == 0) {
		return 0;
	}
	uint32_t count = (uint32_t)(sizeof(s6e3hc2_modes) / sizeof(s6e3hc2_modes[0]));
	if (count > max_modes) {
		count = max_modes;
	}
	for (uint32_t i = 0; i < count; i++) {
		modes[i] = s6e3hc2_modes[i];
	}
	return count;
}

static bool
s6e3hc2_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->min_level           = s6e3hc2_bl_min;
	out->max_level           = s6e3hc2_bl_max;
	out->min_nits            = S6E3HC2_BL_MIN_NITS;
	out->mid_nits_milli      = S6E3HC2_BL_MID_NITS_MILLI;
	out->max_nits            = S6E3HC2_BL_MAX_NITS;
	out->current_max_ua      = S6E3HC2_BL_CURR_MAX_UA;
	out->current_mid_ua      = S6E3HC2_BL_CURR_MID_UA;
	out->current_hw_limit_ua = S6E3HC2_BL_CURR_LIMIT_UA;

	/* DSP-20: D421AP /backlight AAB constraints & caps scaled to 500-nit S6E3HC2. */
	out->aab.valid    = true;
	out->aab.e2       = 600u;
	out->aab.emax     = 5000u;
	out->aab.l0b      = 115u;
	out->aab.l2       = 180u;
	out->aab.lmax     = S6E3HC2_BL_MAX_NITS;
	out->aab.cap_e[0] = 0u;
	out->aab.cap_e[1] = 30u;
	out->aab.cap_e[2] = 1000u;
	out->aab.cap_e[3] = 5000u;
	out->aab.cap_l[0] = 50u;
	out->aab.cap_l[1] = 300u;
	out->aab.cap_l[2] = S6E3HC2_BL_MAX_NITS;
	out->aab.cap_l[3] = 0xffffu;

	out->marketing_table     = s6e3hc2_marketing_table;
	out->marketing_table_len = NAMI_PANEL_MKT_ENTRIES;
	return true;
}

static const struct nami_panel_ops nami_panel_s6e3hc2_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name               = "s6e3hc2",
	.compatible         = "google,dsi_s6e3hc2_gamma",
	.probe              = s6e3hc2_probe,
	.set_brightness     = s6e3hc2_set_brightness,
	.set_refresh_hz     = s6e3hc2_set_refresh_hz,
	.blank              = s6e3hc2_blank,
	.unblank            = s6e3hc2_unblank,
	.set_te2            = s6e3hc2_set_te2,
	.get_modes          = s6e3hc2_get_modes,
	.get_backlight_caps = s6e3hc2_get_backlight_caps,
};

int
nami_panel_s6e3hc2_register(void)
{
	return nami_panel_register_ops(&nami_panel_s6e3hc2_ops);
}

#ifdef KERNEL
#ifdef NAMI_BUILD_KEXT
__attribute__((constructor))
static void
nami_panel_s6e3hc2_register_early(void)
{
	(void)nami_panel_s6e3hc2_register();
}
#else
static void
nami_panel_s6e3hc2_register_early(void)
{
	(void)nami_panel_s6e3hc2_register();
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, nami_panel_s6e3hc2_register_early);
#endif
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
