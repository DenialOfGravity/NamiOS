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

/* 101-entry CoreBrightness backlight-marketing-table (16.16 nits, 2..1000 nits). */
static const uint32_t s6e3hc4_marketing_table[NAMI_PANEL_MKT_ENTRIES] = {
	0x0020000u, 0x0026582u, 0x00349ccu, 0x0049110u, 0x0062f86u, 0x0081dd8u, 0x00a56ccu, 0x00cd662u,
	0x00f9964u, 0x0129d28u, 0x015df70u, 0x0195e48u, 0x01d17fau, 0x0210b00u, 0x02535fcu, 0x02997b8u,
	0x02e2f10u, 0x032fafcu, 0x037fa8eu, 0x03d2ce0u, 0x0429124u, 0x0482696u, 0x04dec7eu, 0x053e230u,
	0x05a070cu, 0x0605a76u, 0x066dbdeu, 0x06d8abau, 0x0746688u, 0x07b6ecau, 0x082a30au, 0x08a02d4u,
	0x0918dbeu, 0x099435cu, 0x0a1234au, 0x0a92d2au, 0x0b1609cu, 0x0b9bd48u, 0x0c242d8u, 0x0caf0f8u,
	0x0d3c756u, 0x0dcc5a6u, 0x0e5eb9eu, 0x0ef38f0u, 0x0f8ad58u, 0x1024892u, 0x10c0a5au, 0x115f270u,
	0x1200094u, 0x12a3488u, 0x1348e12u, 0x13f0cf6u, 0x149b0feu, 0x15479f2u, 0x15f679au, 0x16a79c2u,
	0x175b03au, 0x1810accu, 0x18c8948u, 0x1982b80u, 0x1a3f144u, 0x1afda64u, 0x1bbe6b8u, 0x1c81610u,
	0x1d46842u, 0x1e0dd24u, 0x1ed748eu, 0x1fa2e58u, 0x2070a58u, 0x214086au, 0x2212864u, 0x22e6a24u,
	0x23bcd84u, 0x2495260u, 0x256f896u, 0x264c000u, 0x272a880u, 0x280b1f0u, 0x28edc34u, 0x29d2726u,
	0x2ab92aau, 0x2ba1ea0u, 0x2c8cae6u, 0x2d79762u, 0x2e683f4u, 0x2f59080u, 0x304bce6u, 0x314090cu,
	0x32374d4u, 0x3330024u, 0x342aae0u, 0x35274eeu, 0x3625e30u, 0x3726690u, 0x3828df4u, 0x392d43eu,
	0x3a3395au, 0x3b3bd2eu, 0x3c45fa0u, 0x3d52098u, 0x3e80000u,
};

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

	out->aab.valid    = true;
	out->aab.e2       = 600u;
	out->aab.emax     = 5000u;
	out->aab.l0b      = 115u;
	out->aab.l2       = 250u;
	out->aab.lmax     = S6E3HC4_BL_MAX_NITS;
	out->aab.cap_e[0] = 0u;
	out->aab.cap_e[1] = 30u;
	out->aab.cap_e[2] = 1000u;
	out->aab.cap_e[3] = 5000u;
	out->aab.cap_l[0] = 50u;
	out->aab.cap_l[1] = 400u;
	out->aab.cap_l[2] = S6E3HC4_BL_MAX_NITS;
	out->aab.cap_l[3] = 0xffffu;

	out->marketing_table     = s6e3hc4_marketing_table;
	out->marketing_table_len = NAMI_PANEL_MKT_ENTRIES;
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
