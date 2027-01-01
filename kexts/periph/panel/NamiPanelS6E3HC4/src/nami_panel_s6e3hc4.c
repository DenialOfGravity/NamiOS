/*
 * nami_panel_s6e3hc4.c — Samsung S6E3HC4 6.7" 1440x3120 60/120 Hz LTPO OLED
 * command-mode DSI panel driver (Google Pixel 7 Pro / cheetah; SYS-78).
 *
 * Adapted from NamiPanelS6E3HC2 and hackios-cheetah-27.2 (APSL-2.0: backlight.c
 * 12-bit MSB-first DCS 0x51 DBV 20..2047 + WRCTRLD 0x53 0x28 smooth dimming).
 * Communicates exclusively through core/nami_panel.h (`struct nami_dsi_host`)
 * with zero display-controller or SoC kext dependencies.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/libkern.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

#define S6E3HC4_WIDTH               1440u
#define S6E3HC4_HEIGHT              3120u
#define S6E3HC4_WIDTH_MM            71u
#define S6E3HC4_HEIGHT_MM           155u

/* Verified against hackios-cheetah-27.2 (12-bit MSB-first DBV via DCS 0x51). */
#define S6E3HC4_BL_MIN_LEVEL        20u
#define S6E3HC4_BL_MAX_LEVEL        2047u
#define S6E3HC4_BL_MIN_NITS         2u
#define S6E3HC4_BL_MID_NITS_MILLI   300000u
#define S6E3HC4_BL_MAX_NITS         1000u
#define S6E3HC4_BL_CURR_MAX_UA      24000u
#define S6E3HC4_BL_CURR_MID_UA      7200u
#define S6E3HC4_BL_CURR_LIMIT_UA    30000u

static bool s6e3hc4_wrctrld_sent;

static const struct nami_panel_mode s6e3hc4_modes[2] = {
	{
		.width             = S6E3HC4_WIDTH,
		.height            = S6E3HC4_HEIGHT,
		.refresh_hz        = 60u,
		.nominal_period_ns = 16666667ULL,
		.width_mm          = S6E3HC4_WIDTH_MM,
		.height_mm         = S6E3HC4_HEIGHT_MM,
		.bpc               = 8u,
		.dsc_bpp           = 8u,
		.flags             = 0u,
	},
	{
		.width             = S6E3HC4_WIDTH,
		.height            = S6E3HC4_HEIGHT,
		.refresh_hz        = 120u,
		.nominal_period_ns = 8333333ULL,
		.width_mm          = S6E3HC4_WIDTH_MM,
		.height_mm         = S6E3HC4_HEIGHT_MM,
		.bpc               = 8u,
		.dsc_bpp           = 8u,
		.flags             = 0u,
	},
};

static void
s6e3hc4_sleep_ms(const struct nami_dsi_host *dsi, uint32_t ms)
{
	if (ms == 0) {
		return;
	}
	if (dsi != NULL && dsi->sleep_ms != NULL) {
		dsi->sleep_ms(dsi->ctx, ms);
		return;
	}
	nami_kpi_sleep_ms(ms);
}

static bool
s6e3hc4_dcs_short0(const struct nami_dsi_host *dsi, uint8_t opcode)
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
s6e3hc4_dcs_short1(const struct nami_dsi_host *dsi, uint8_t opcode, uint8_t param)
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
s6e3hc4_dcs_long(const struct nami_dsi_host *dsi, const uint8_t *payload, uint16_t len)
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
s6e3hc4_probe(const struct nami_panel_probe_info *info)
{
	if (info != NULL) {
		if (info->board_panel != NULL &&
		    (strcmp(info->board_panel, "s6e3hc4") == 0 ||
		     strcmp(info->board_panel, "samsung,s6e3hc4") == 0)) {
			return true;
		}
		if (info->fdt_compat != NULL &&
		    (strcmp(info->fdt_compat, "samsung,s6e3hc4") == 0 ||
		     strcmp(info->fdt_compat, "google,s6e3hc4") == 0)) {
			return true;
		}
	}
	if (nami_fdt_available()) {
		if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,s6e3hc4") != NAMI_FDT_NODE_INVALID ||
		    nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,s6e3hc4") != NAMI_FDT_NODE_INVALID) {
			return true;
		}
	}
	return false;
}

static bool
s6e3hc4_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	if (!s6e3hc4_wrctrld_sent) {
		/* Enable Samsung DDIC smooth dimming (WRCTRLD 0x53 = 0x28: BCTRL | DD). */
		(void)s6e3hc4_dcs_short1(dsi, 0x53u, 0x28u);
		s6e3hc4_wrctrld_sent = true;
	}
	if (level > S6E3HC4_BL_MAX_LEVEL) {
		level = S6E3HC4_BL_MAX_LEVEL;
	}
	if (level > 0u && level < S6E3HC4_BL_MIN_LEVEL) {
		level = S6E3HC4_BL_MIN_LEVEL;
	}
	const uint8_t dbv[3] = {
		0x51u,
		(uint8_t)((level >> 8) & 0x0fu),
		(uint8_t)(level & 0xffu),
	};
	return s6e3hc4_dcs_long(dsi, dbv, sizeof(dbv));
}

static bool
s6e3hc4_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	bool ok = true;
	if (flags & NAMI_PANEL_BLANK_DISPLAY_OFF) {
		ok = s6e3hc4_dcs_short0(dsi, 0x28u) && ok;
		s6e3hc4_sleep_ms(dsi, 20u);
	}
	if (flags & NAMI_PANEL_BLANK_SLEEP_IN) {
		ok = s6e3hc4_dcs_short0(dsi, 0x10u) && ok;
		s6e3hc4_sleep_ms(dsi, 120u);
		s6e3hc4_wrctrld_sent = false;
	}
	return ok;
}

static bool
s6e3hc4_unblank(const struct nami_dsi_host *dsi, __unused uint32_t hz, uint32_t flags)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	bool ok = true;
	if (flags & NAMI_PANEL_UNBLANK_SLEEP_OUT) {
		ok = s6e3hc4_dcs_short0(dsi, 0x11u) && ok;
		s6e3hc4_sleep_ms(dsi, 120u);
	}
	if (flags & NAMI_PANEL_UNBLANK_DISPLAY_ON) {
		ok = s6e3hc4_dcs_short0(dsi, 0x29u) && ok;
		s6e3hc4_sleep_ms(dsi, 20u);
	}
	return ok;
}

static uint32_t
s6e3hc4_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	if (modes == NULL || max_modes == 0) {
		return 0;
	}
	uint32_t n = (max_modes < 2u) ? max_modes : 2u;
	memcpy(modes, s6e3hc4_modes, (size_t)n * sizeof(s6e3hc4_modes[0]));
	return n;
}

static bool
s6e3hc4_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->min_level           = S6E3HC4_BL_MIN_LEVEL;
	out->max_level           = S6E3HC4_BL_MAX_LEVEL;
	out->min_nits            = S6E3HC4_BL_MIN_NITS;
	out->mid_nits_milli      = S6E3HC4_BL_MID_NITS_MILLI;
	out->max_nits            = S6E3HC4_BL_MAX_NITS;
	out->current_max_ua      = S6E3HC4_BL_CURR_MAX_UA;
	out->current_mid_ua      = S6E3HC4_BL_CURR_MID_UA;
	out->current_hw_limit_ua = S6E3HC4_BL_CURR_LIMIT_UA;
	return true;
}

static const struct nami_panel_ops nami_panel_s6e3hc4_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name               = "s6e3hc4",
	.compatible         = "samsung,s6e3hc4",
	.probe              = s6e3hc4_probe,
	.set_brightness     = s6e3hc4_set_brightness,
	.set_refresh_hz     = NULL,
	.blank              = s6e3hc4_blank,
	.unblank            = s6e3hc4_unblank,
	.set_te2            = NULL,
	.get_modes          = s6e3hc4_get_modes,
	.get_backlight_caps = s6e3hc4_get_backlight_caps,
};

static void
nami_panel_s6e3hc4_register_early(void)
{
	(void)nami_panel_register_ops(&nami_panel_s6e3hc4_ops);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "panel-s6e3hc4", nami_panel_s6e3hc4_register_early);
