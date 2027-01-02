/*
 * NamiPanelS6E3FC3 — Samsung S6E3FC3 / EA8079B 120 Hz OLED DSI panel drop-in kext.
 *
 * Implements NamiOS core/nami_panel.h (struct nami_panel_ops, ABI v1):
 *   - Supports both Galaxy S20 FE (r8q) OLED panel variants:
 *       * ss_dsi_panel_S6E3FC3_AMS646YD01_FHD
 *       * ss_dsi_panel_EA8079B_AMS646YB01_FHD
 *   - Discovers active panel and DBV backlight bounds from live FDT.
 *   - Backlight: MIPI DCS 0x53 (WRCTRLD) + 0x51 (2-byte big-endian DBV).
 *   - Refresh rate: 60 Hz and 120 Hz VRR DCS switching.
 *   - Blank / unblank: MIPI DCS 0x28/0x10 (Display Off / Sleep In) and 0x11/0x29.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "nami_kpi.h"
#include "nami_fdt.h"
#include "nami_panel.h"
#include "nami_kext.h"

extern int printf(const char *fmt, ...);

#define S6E3FC3_BL_MIN_DEFAULT      0x001u
#define S6E3FC3_BL_MAX_DEFAULT      0x3ffu
#define S6E3FC3_BL_MIN_NITS         2u
#define S6E3FC3_BL_MID_NITS_MILLI   160000u
#define S6E3FC3_BL_MAX_NITS         500u
#define S6E3FC3_BL_CURR_MAX_UA      20000u
#define S6E3FC3_BL_CURR_MID_UA      6200u
#define S6E3FC3_BL_CURR_LIMIT_UA    25000u

static bool panel_is_ea8079b;
static uint32_t panel_bl_min = S6E3FC3_BL_MIN_DEFAULT;
static uint32_t panel_bl_max = S6E3FC3_BL_MAX_DEFAULT;
static bool panel_wrctrld_sent;

/* 101-entry CoreBrightness backlight-marketing-table (16.16 nits, 2..500 nits). */
static const uint32_t s6e3fc3_marketing_table[NAMI_PANEL_MKT_ENTRIES] = {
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
	0x192ba7cu, 0x19a8048u, 0x1a255dfu, 0x1aa3b31u, 0x1b23035u, 0x1ba34e1u, 0x1c24927u, 0x1ca6cfcu,
	0x1d2a055u, 0x1dae327u, 0x1e33567u, 0x1eb970bu, 0x1f40000u,
};

static const struct nami_panel_mode s6e3fc3_modes[] = {
	{ .width = 1080u, .height = 2400u, .refresh_hz = 60u,  .nominal_period_ns = 16666667ull, .width_mm = 67u, .height_mm = 150u, .bpc = 8u, .dsc_bpp = 8u },
	{ .width = 1080u, .height = 2400u, .refresh_hz = 120u, .nominal_period_ns = 8333333ull,  .width_mm = 67u, .height_mm = 150u, .bpc = 8u, .dsc_bpp = 8u },
};

static bool
dcs_send(const struct nami_dsi_host *dsi, uint8_t dtype, const uint8_t *buf, uint16_t len)
{
	if (dsi == NULL || dsi->send_cmd == NULL) return false;
	struct nami_dsi_cmd c = { .dtype = dtype, .flags = 0, .len = len, .payload = buf };
	return dsi->send_cmd(dsi->ctx, &c);
}

static bool
dcs_short0(const struct nami_dsi_host *dsi, uint8_t cmd)
{
	return dcs_send(dsi, NAMI_DSI_DCS_SHORT_WRITE, &cmd, 1u);
}

static bool
dcs_short1(const struct nami_dsi_host *dsi, uint8_t cmd, uint8_t val)
{
	const uint8_t buf[2] = { cmd, val };
	return dcs_send(dsi, NAMI_DSI_DCS_SHORT_WRITE_PARAM, buf, 2u);
}

static bool
dcs_long(const struct nami_dsi_host *dsi, const uint8_t *buf, uint32_t len)
{
	return dcs_send(dsi, NAMI_DSI_DCS_LONG_WRITE, buf, (uint16_t)len);
}

static void
panel_sleep_ms(const struct nami_dsi_host *dsi, uint32_t ms)
{
	if (dsi != NULL && dsi->sleep_ms != NULL) {
		dsi->sleep_ms(dsi->ctx, ms);
	}
}

static bool
str_contains(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL || needle[0] == '\0') return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p != '\0'; p++) {
		if (strncmp(p, needle, nlen) == 0) return true;
	}
	return false;
}

static bool
panel_str_matches(const char *s)
{
	if (s == NULL) return false;
	if (str_contains(s, "EA8079B") || str_contains(s, "ea8079b") || str_contains(s, "AMS646YB01")) {
		panel_is_ea8079b = true;
		return true;
	}
	if (str_contains(s, "S6E3FC3") || str_contains(s, "s6e3fc3") || str_contains(s, "AMS646YD01")) {
		panel_is_ea8079b = false;
		return true;
	}
	return false;
}

static void
read_fdt_bounds(nami_fdt_node_t node)
{
	if (node == NAMI_FDT_NODE_INVALID) return;
	uint32_t bl_min = 0, bl_max = 0;
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-min-level", &bl_min) && bl_min >= 1u && bl_min < 0xfffu) {
		panel_bl_min = bl_min;
	}
	/* Samsung OLED DCS 0x51 uses 10-bit DBV (0x3ff); prefer 0x3ff if FDT reports 0x1e6 or 0x3ff */
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-max-level", &bl_max) && bl_max > panel_bl_min && bl_max <= 0xfffu) {
		panel_bl_max = (bl_max < 0x3ffu) ? 0x3ffu : bl_max;
	}
}

static bool
s6e3fc3_probe(const struct nami_panel_probe_info *info)
{
	/* 1. Check live FDT chosen/bootargs first to distinguish EA8079B vs S6E3FC3 accurately */
	if (nami_fdt_available()) {
		nami_fdt_node_t chosen = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "chosen");
		if (chosen != NAMI_FDT_NODE_INVALID) {
			const char *ba = nami_fdt_get_string(chosen, "bootargs");
			if (ba != NULL && panel_str_matches(ba)) {
				const char *prefix = panel_is_ea8079b ?
				    "ss_dsi_panel_EA8079B" : "ss_dsi_panel_S6E3FC3";
				nami_fdt_node_t pn = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, prefix);
				read_fdt_bounds(pn);
				printf("NAMI PANEL: matched %s from FDT bootargs (bl %u..%u)\n",
				    panel_is_ea8079b ? "EA8079B" : "S6E3FC3", panel_bl_min, panel_bl_max);
				return true;
			}
		}
	}

	/* 2. Check board_panel / fdt_compat hints */
	if (info != NULL && info->board_panel != NULL && panel_str_matches(info->board_panel)) {
		return true;
	}
	if (info != NULL && info->fdt_compat != NULL && panel_str_matches(info->fdt_compat)) {
		return true;
	}

	/* 3. Fallback: scan FDT for either Samsung r8q panel node */
	if (nami_fdt_available()) {
		nami_fdt_node_t pn = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "ss_dsi_panel_S6E3FC3");
		if (pn != NAMI_FDT_NODE_INVALID) {
			panel_is_ea8079b = false;
			read_fdt_bounds(pn);
			return true;
		}
		pn = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "ss_dsi_panel_EA8079B");
		if (pn != NAMI_FDT_NODE_INVALID) {
			panel_is_ea8079b = true;
			read_fdt_bounds(pn);
			return true;
		}
	}
	return false;
}

static bool
s6e3fc3_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	if (level > panel_bl_max) level = panel_bl_max;
	if (!panel_wrctrld_sent) {
		(void)dcs_short1(dsi, 0x53u, 0x20u);
		panel_wrctrld_sent = true;
	}
	const uint8_t cmd[3] = {
		0x51u,
		(uint8_t)((level >> 8) & 0x0fu),
		(uint8_t)(level & 0xffu),
	};
	return dcs_long(dsi, cmd, sizeof(cmd));
}

static bool
s6e3fc3_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz)
{
	if (hz != 60u && hz != 120u) {
		return false;
	}
	const uint8_t unlock[3] = { 0xf0u, 0x5au, 0x5au };
	const uint8_t lock[3]   = { 0xf0u, 0xa5u, 0xa5u };
	bool ok = dcs_long(dsi, unlock, sizeof(unlock));
	if (panel_is_ea8079b) {
		const uint8_t rate[2] = { 0x60u, (hz == 120u) ? 0x10u : 0x00u };
		ok = ok && dcs_long(dsi, rate, sizeof(rate));
	} else {
		const uint8_t rate[3] = { 0x60u, (hz == 120u) ? 0x00u : 0x08u, 0x00u };
		const uint8_t upd[2]  = { 0xf7u, 0x0fu };
		ok = ok && dcs_long(dsi, rate, sizeof(rate));
		ok = ok && dcs_long(dsi, upd, sizeof(upd));
	}
	ok = dcs_long(dsi, lock, sizeof(lock)) && ok;
	return ok;
}

static bool
s6e3fc3_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_BLANK_DISPLAY_OFF) != 0) {
		bool ok_off = dcs_short0(dsi, 0x28u);
		panel_sleep_ms(dsi, 20u);
		bool ok_bl0 = s6e3fc3_set_brightness(dsi, 0u);
		ok = ok && ok_off && ok_bl0;
	}
	if ((flags & NAMI_PANEL_BLANK_SLEEP_IN) != 0) {
		bool ok_slp = dcs_short0(dsi, 0x10u);
		panel_sleep_ms(dsi, 120u);
		ok = ok && ok_slp;
		panel_wrctrld_sent = false;
	}
	return ok;
}

static bool
s6e3fc3_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_UNBLANK_SLEEP_OUT) != 0) {
		bool ok_out = dcs_short0(dsi, 0x11u);
		panel_sleep_ms(dsi, 120u);
		if (hz == 60u || hz == 120u) {
			(void)s6e3fc3_set_refresh_hz(dsi, hz);
		}
		ok = ok && ok_out;
	}
	if ((flags & NAMI_PANEL_UNBLANK_DISPLAY_ON) != 0) {
		ok = dcs_short0(dsi, 0x29u) && ok;
	}
	return ok;
}

static uint32_t
s6e3fc3_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	if (modes == NULL || max_modes == 0) return 0;
	uint32_t count = (uint32_t)(sizeof(s6e3fc3_modes) / sizeof(s6e3fc3_modes[0]));
	if (count > max_modes) count = max_modes;
	for (uint32_t i = 0; i < count; i++) {
		modes[i] = s6e3fc3_modes[i];
	}
	return count;
}

static bool
s6e3fc3_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) return false;
	memset(out, 0, sizeof(*out));
	out->min_level           = panel_bl_min;
	out->max_level           = panel_bl_max;
	out->min_nits            = S6E3FC3_BL_MIN_NITS;
	out->mid_nits_milli      = S6E3FC3_BL_MID_NITS_MILLI;
	out->max_nits            = S6E3FC3_BL_MAX_NITS;
	out->current_max_ua      = S6E3FC3_BL_CURR_MAX_UA;
	out->current_mid_ua      = S6E3FC3_BL_CURR_MID_UA;
	out->current_hw_limit_ua = S6E3FC3_BL_CURR_LIMIT_UA;

	out->aab.valid    = true;
	out->aab.e2       = 600u;
	out->aab.emax     = 5000u;
	out->aab.l0b      = 115u;
	out->aab.l2       = 180u;
	out->aab.lmax     = S6E3FC3_BL_MAX_NITS;
	out->aab.cap_e[0] = 0u;
	out->aab.cap_e[1] = 30u;
	out->aab.cap_e[2] = 1000u;
	out->aab.cap_e[3] = 5000u;
	out->aab.cap_l[0] = 50u;
	out->aab.cap_l[1] = 300u;
	out->aab.cap_l[2] = S6E3FC3_BL_MAX_NITS;
	out->aab.cap_l[3] = 0xffffu;

	out->marketing_table     = s6e3fc3_marketing_table;
	out->marketing_table_len = NAMI_PANEL_MKT_ENTRIES;
	return true;
}

static const struct nami_panel_ops nami_panel_s6e3fc3_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name               = "s6e3fc3",
	.compatible         = "samsung,s6e3fc3",
	.probe              = s6e3fc3_probe,
	.set_brightness     = s6e3fc3_set_brightness,
	.set_refresh_hz     = s6e3fc3_set_refresh_hz,
	.blank              = s6e3fc3_blank,
	.unblank            = s6e3fc3_unblank,
	.set_te2            = NULL,
	.get_modes          = s6e3fc3_get_modes,
	.get_backlight_caps = s6e3fc3_get_backlight_caps,
};

__attribute__((constructor))
static void
nami_panel_s6e3fc3_register_early(void)
{
	(void)nami_panel_register_ops(&nami_panel_s6e3fc3_ops);
}

NAMI_KEXT_META("NamiPanelS6E3FC3", "2.0.0");
