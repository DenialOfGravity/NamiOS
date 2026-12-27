#!/usr/bin/env python3
"""Host unit tests for SYS-26: pluggable display panel (core/nami_panel.h +
periph/nami_panel_s6e3hc2.c) and DPU backend boundary (core/nami_display.{h,c}).

Compiles xnu/src/bsd/dev/nami/core/{nami_fdt.c,nami_display.c} and
xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c natively with -Wall -Wextra -Werror
and verifies:
  1. S6E3HC2 panel matching via device.toml [display].panel, FDT panel phandle,
     FDT compatible/node name, disabled/other-panel negative DTBs, legacy redfin
     fallback, and optional real Pixel 5 merged DTB cross-check.
  2. Wire-level S6E3HC2 DCS byte sequences (brightness 0x51, 60/90 Hz 0x53,
     TE2 unlock/edge/para/enable/lock, blank 0x28+10ms+0x51 0 / 0x10+120ms,
     unblank 0x11+120ms+0x53 / 0x29 / TE2) and backlight/AAB/marketing tables.
  3. Missing-panel warm bootloader fallback (safe defaults, no crashes).
  4. struct nami_dpu_ops backend dispatch + warm linear framebuffer fallback
     (linear clipping/copy, UBWC rejection, vsync, power-off blanking, caps).
"""
from __future__ import annotations

import importlib.util
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
PERIPH_DIR = REPO / "xnu/src/bsd/dev/nami/periph"

NAMI_FDT_C = CORE_DIR / "nami_fdt.c"
NAMI_DISPLAY_C = CORE_DIR / "nami_display.c"
NAMI_S6E3HC2_C = PERIPH_DIR / "nami_panel_s6e3hc2.c"

_SOC_SPEC = importlib.util.spec_from_file_location("test_soc_args", TOOLS / "test_soc_args.py")
_SOC_MOD = importlib.util.module_from_spec(_SOC_SPEC)
assert _SOC_SPEC and _SOC_SPEC.loader
_SOC_SPEC.loader.exec_module(_SOC_MOD)
fdt_pack = _SOC_MOD.fdt
u32 = _SOC_MOD.u32
s = _SOC_MOD.s


HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_fdt.h"
#include "nami_display.h"
#include "nami_panel.h"

extern int nami_panel_s6e3hc2_register(void);

struct rec_cmd {
	uint8_t  dtype;
	uint16_t len;
	uint8_t  data[32];
};

struct mock_dsi {
	struct rec_cmd cmds[32];
	uint32_t       ncmds;
	uint32_t       sleeps[16];
	uint32_t       nsleeps;
	bool           fail_next;
};

static bool
mock_dsi_send(void *ctx, const struct nami_dsi_cmd *cmd)
{
	struct mock_dsi *m = (struct mock_dsi *)ctx;
	assert(m != NULL && cmd != NULL && cmd->payload != NULL);
	assert(cmd->len > 0 && cmd->len <= 28u);
	assert(m->ncmds < 32u);
	if (m->fail_next) {
		m->fail_next = false;
		return false;
	}
	struct rec_cmd *r = &m->cmds[m->ncmds++];
	r->dtype = cmd->dtype;
	r->len = cmd->len;
	memcpy(r->data, cmd->payload, cmd->len);
	return true;
}

static void
mock_dsi_sleep(void *ctx, uint32_t ms)
{
	struct mock_dsi *m = (struct mock_dsi *)ctx;
	assert(m->nsleeps < 16u);
	m->sleeps[m->nsleeps++] = ms;
}

static void
mock_dsi_reset(struct mock_dsi *m)
{
	memset(m, 0, sizeof(*m));
}

static void
load_dtb_file(const char *path)
{
	FILE *fp = fopen(path, "rb");
	assert(fp != NULL);
	fseek(fp, 0, SEEK_END);
	long sz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	assert(sz > 0 && sz < 4 * 1024 * 1024);
	void *buf = malloc((size_t)sz);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
	fclose(fp);
	nami_fdt_reset();
	assert(nami_fdt_init_blob(buf, (size_t)sz));
	/* Keep buf alive for the duration of the test step (short-lived process). */
}

static void
test_no_panel_warm_fallback(void)
{
	nami_display_reset_for_test();
	nami_fdt_reset();

	assert(nami_panel_registered_count() == 0);
	assert(nami_panel_select(NULL) == NULL);
	assert(nami_panel_active() == NULL);

	struct mock_dsi m;
	mock_dsi_reset(&m);
	struct nami_dsi_host host = { .ctx = &m, .send_cmd = mock_dsi_send, .sleep_ms = mock_dsi_sleep };

	assert(!nami_panel_set_brightness(&host, 500));
	assert(!nami_panel_set_refresh_hz(&host, 90));
	assert(!nami_panel_blank(&host, NAMI_PANEL_BLANK_DISPLAY_OFF));
	assert(!nami_panel_unblank(&host, 90, NAMI_PANEL_UNBLANK_DISPLAY_ON));
	assert(!nami_panel_set_te2(&host, 90, 0, 0));
	assert(m.ncmds == 0 && m.nsleeps == 0);

	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	assert(nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES) == 0);

	struct nami_panel_backlight_caps bc;
	assert(!nami_panel_get_backlight_caps(&bc));
	assert(bc.min_level == 4u && bc.max_level == 1023u && bc.max_nits == 500u);
	assert(bc.marketing_table == NULL && !bc.aab.valid);

	char fmt[256];
	nami_panel_format(fmt, sizeof(fmt));
	assert(strstr(fmt, "panel=none(warm)") != NULL);
	printf("warm-no-panel: ok (%s)\n", fmt);
}

static void
test_s6e3hc2_dcs_and_tables(void)
{
	nami_display_reset_for_test();
	nami_fdt_reset();

	assert(nami_panel_s6e3hc2_register() == 0);
	assert(nami_panel_s6e3hc2_register() == EEXIST);
	assert(nami_panel_registered_count() == 1u);

	struct nami_panel_probe_info info = {
		.board_panel = "s6e3hc2",
		.board_codename = "redfin",
		.panel_width = 1080u,
		.panel_height = 2340u,
	};
	const struct nami_panel_ops *ops = nami_panel_select(&info);
	assert(ops != NULL && strcmp(ops->name, "s6e3hc2") == 0);
	assert(nami_panel_active() == ops);

	struct mock_dsi m;
	struct nami_dsi_host host = { .ctx = &m, .send_cmd = mock_dsi_send, .sleep_ms = mock_dsi_sleep };

	/* 1. Brightness DCS 0x51 (10-bit MSB first, clamped at 0x3ff) */
	mock_dsi_reset(&m);
	assert(nami_panel_set_brightness(&host, 0x275u));
	assert(nami_panel_set_brightness(&host, 0x1234u));
	assert(m.ncmds == 2u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[0].len == 3u);
	assert(m.cmds[0].data[0] == 0x51u && m.cmds[0].data[1] == 0x02u && m.cmds[0].data[2] == 0x75u);
	assert(m.cmds[1].data[0] == 0x51u && m.cmds[1].data[1] == 0x03u && m.cmds[1].data[2] == 0xffu);

	/* 2. Refresh rate DCS 0x53 (0x28 = 60 Hz, 0x38 = 90 Hz, others rejected) */
	mock_dsi_reset(&m);
	assert(nami_panel_set_refresh_hz(&host, 90u));
	assert(nami_panel_set_refresh_hz(&host, 60u));
	assert(!nami_panel_set_refresh_hz(&host, 120u));
	assert(m.ncmds == 2u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_SHORT_WRITE_PARAM && m.cmds[0].len == 2u);
	assert(m.cmds[0].data[0] == 0x53u && m.cmds[0].data[1] == 0x38u);
	assert(m.cmds[1].data[0] == 0x53u && m.cmds[1].data[1] == 0x28u);

	/* 3. TE2 window: 90 Hz default (1915..2155), 60 Hz default (3100..3340), custom override */
	mock_dsi_reset(&m);
	assert(nami_panel_set_te2(&host, 90u, 0u, 0u));
	assert(m.ncmds == 5u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[0].len == 3u &&
	    m.cmds[0].data[0] == 0xf0u && m.cmds[0].data[1] == 0x5au && m.cmds[0].data[2] == 0x5au);
	assert(m.cmds[1].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[1].len == 5u &&
	    m.cmds[1].data[0] == 0xb9u && m.cmds[1].data[1] == 0x00u &&
	    m.cmds[1].data[2] == 0x78u && m.cmds[1].data[3] == 0x7bu && m.cmds[1].data[4] == 0x6bu);
	assert(m.cmds[2].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[2].len == 3u &&
	    m.cmds[2].data[0] == 0xb0u && m.cmds[2].data[1] == 0x2cu && m.cmds[2].data[2] == 0xf2u);
	assert(m.cmds[3].dtype == NAMI_DSI_DCS_SHORT_WRITE_PARAM && m.cmds[3].len == 2u &&
	    m.cmds[3].data[0] == 0xf2u && m.cmds[3].data[1] == 0x01u);
	assert(m.cmds[4].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[4].len == 3u &&
	    m.cmds[4].data[0] == 0xf0u && m.cmds[4].data[1] == 0xa5u && m.cmds[4].data[2] == 0xa5u);

	mock_dsi_reset(&m);
	assert(nami_panel_set_te2(&host, 60u, 0u, 0u));
	assert(m.cmds[1].data[2] == 0xcdu && m.cmds[1].data[3] == 0x1cu && m.cmds[1].data[4] == 0x0cu);
	assert(!nami_panel_set_te2(&host, 90u, 0x1000u, 0x100u));

	/* 4. Blank DISPLAY_OFF -> 0x28, 10 ms, 0x51 0x00 0x00; SLEEP_IN -> 0x10, 120 ms */
	mock_dsi_reset(&m);
	assert(nami_panel_blank(&host, NAMI_PANEL_BLANK_DISPLAY_OFF));
	assert(m.ncmds == 2u && m.nsleeps == 1u && m.sleeps[0] == 10u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_SHORT_WRITE && m.cmds[0].data[0] == 0x28u);
	assert(m.cmds[1].dtype == NAMI_DSI_DCS_LONG_WRITE && m.cmds[1].data[0] == 0x51u &&
	    m.cmds[1].data[1] == 0x00u && m.cmds[1].data[2] == 0x00u);

	mock_dsi_reset(&m);
	assert(nami_panel_blank(&host, NAMI_PANEL_BLANK_SLEEP_IN));
	assert(m.ncmds == 1u && m.nsleeps == 1u && m.sleeps[0] == 120u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_SHORT_WRITE && m.cmds[0].data[0] == 0x10u);

	/* 5. Unblank SLEEP_OUT (90 Hz) -> 0x11, 120 ms, 0x53 0x38; DISPLAY_ON -> 0x29 */
	mock_dsi_reset(&m);
	assert(nami_panel_unblank(&host, 90u, NAMI_PANEL_UNBLANK_SLEEP_OUT));
	assert(m.ncmds == 2u && m.nsleeps == 1u && m.sleeps[0] == 120u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_SHORT_WRITE && m.cmds[0].data[0] == 0x11u);
	assert(m.cmds[1].dtype == NAMI_DSI_DCS_SHORT_WRITE_PARAM &&
	    m.cmds[1].data[0] == 0x53u && m.cmds[1].data[1] == 0x38u);

	mock_dsi_reset(&m);
	assert(nami_panel_unblank(&host, 90u, NAMI_PANEL_UNBLANK_DISPLAY_ON | NAMI_PANEL_UNBLANK_POST_TE2));
	assert(m.ncmds == 6u);
	assert(m.cmds[0].dtype == NAMI_DSI_DCS_SHORT_WRITE && m.cmds[0].data[0] == 0x29u);
	assert(m.cmds[1].data[0] == 0xf0u && m.cmds[5].data[0] == 0xf0u);

	/* 6. Modes & backlight/AAB/marketing caps */
	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	assert(nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES) == 2u);
	assert(modes[0].width == 1080u && modes[0].height == 2340u && modes[0].refresh_hz == 60u);
	assert(modes[1].width == 1080u && modes[1].height == 2340u && modes[1].refresh_hz == 90u);
	assert(modes[1].bpc == 8u && modes[1].dsc_bpp == 8u);

	struct nami_panel_backlight_caps bc;
	assert(nami_panel_get_backlight_caps(&bc));
	assert(bc.min_level == 4u && bc.max_level == 1023u);
	assert(bc.min_nits == 2u && bc.mid_nits_milli == 155000u && bc.max_nits == 500u);
	assert(bc.current_max_ua == 20000u && bc.current_mid_ua == 6200u && bc.current_hw_limit_ua == 25000u);
	assert(bc.aab.valid && bc.aab.e2 == 600u && bc.aab.emax == 5000u && bc.aab.lmax == 500u);
	assert(bc.aab.cap_e[3] == 5000u && bc.aab.cap_l[2] == 500u && bc.aab.cap_l[3] == 0xffffu);
	assert(bc.marketing_table != NULL && bc.marketing_table_len == 101u);
	assert(bc.marketing_table[0] == 0x0020000u && bc.marketing_table[100] == 0x1f40000u);
	for (uint32_t i = 1; i < bc.marketing_table_len; i++) {
		assert(bc.marketing_table[i] > bc.marketing_table[i - 1]);
	}

	/* 7. Generic nits <-> DBV conversion & clamping */
	assert(nami_panel_nits_to_level(&bc, 0ULL, 0u) == 0u);
	assert(nami_panel_nits_to_level(&bc, 500ULL << 16, 0u) == 1023u);
	assert(nami_panel_nits_to_level(&bc, 600ULL << 16, 0u) == 1023u);
	assert(nami_panel_nits_to_level(&bc, 250ULL << 16, 0u) == 513u);
	assert(nami_panel_clamp_level(&bc, 1u, 4u) == 4u);
	assert(nami_panel_clamp_level(&bc, 10u, 20u) == 20u);
	assert(nami_panel_clamp_level(&bc, 2000u, 4u) == 1023u);

	char fmt[256];
	nami_panel_format(fmt, sizeof(fmt));
	assert(strstr(fmt, "panel=s6e3hc2") != NULL);
	assert(strstr(fmt, "modes=60,90Hz") != NULL);
	assert(strstr(fmt, "bl=4..1023(2..500nits)") != NULL);
	printf("s6e3hc2-dcs: ok (%s)\n", fmt);
}

struct mock_dpu_state {
	uint32_t presents;
	uint32_t vsyncs;
	uint32_t dsi_cmds;
	int      last_power;
};

static int
mock_dpu_present(void *ctx, const struct nami_dpu_surface *surf)
{
	struct mock_dpu_state *st = (struct mock_dpu_state *)ctx;
	if (surf == NULL || surf->width == 0) {
		return EINVAL;
	}
	st->presents++;
	return 0;
}

static int
mock_dpu_wait_vsync(void *ctx, uint64_t *ts, uint64_t *seq)
{
	struct mock_dpu_state *st = (struct mock_dpu_state *)ctx;
	st->vsyncs++;
	if (ts != NULL) {
		*ts = 11111111ULL * st->vsyncs;
	}
	if (seq != NULL) {
		*seq = st->vsyncs;
	}
	return 0;
}

static int
mock_dpu_set_power(void *ctx, bool on)
{
	struct mock_dpu_state *st = (struct mock_dpu_state *)ctx;
	st->last_power = on ? 1 : 0;
	return 0;
}

static int
mock_dpu_send_dsi(void *ctx, const struct nami_dsi_cmd *cmd)
{
	struct mock_dpu_state *st = (struct mock_dpu_state *)ctx;
	(void)cmd;
	st->dsi_cmds++;
	return 0;
}

static bool
mock_dpu_get_caps(void *ctx, struct nami_display_caps *out)
{
	(void)ctx;
	memset(out, 0, sizeof(*out));
	NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
	strcpy(out->driver_name, "mock-afbc-dpu");
	out->panel_width    = 1440u;
	out->panel_height   = 3120u;
	out->logical_width  = 1170u;
	out->logical_height = 2532u;
	out->max_refresh_hz = 120u;
	out->supported_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC;
	out->enabled_mods   = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC;
	return true;
}

static const struct nami_dpu_ops mock_dpu_ops = {
	NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
	.name            = "mock-afbc-dpu",
	.present_surface = mock_dpu_present,
	.wait_vsync      = mock_dpu_wait_vsync,
	.set_power       = mock_dpu_set_power,
	.send_dsi_cmd    = mock_dpu_send_dsi,
	.get_caps        = mock_dpu_get_caps,
};

static void
test_dpu_and_warm_linear_fallback(void)
{
	nami_display_reset_for_test();

	/* 1. No DPU, no warm FB -> clean ENODEV / fallback */
	assert(nami_dpu_is_fallback());
	assert(strcmp(nami_dpu_driver_name(), "none") == 0);
	struct nami_display_caps caps;
	assert(!nami_dpu_get_caps(&caps));
	uint8_t dummy_cmd_b[1] = { 0x29u };
	struct nami_dsi_cmd dummy_cmd = {
		.dtype = NAMI_DSI_DCS_SHORT_WRITE, .len = 1u, .payload = dummy_cmd_b
	};
	assert(nami_dpu_send_dsi_cmd(&dummy_cmd) == ENODEV);
	assert(nami_dpu_wait_vsync(NULL, NULL) == ENODEV);

	/* 2. Warm linear FB fallback (4x4 BGRA) */
	uint32_t fb_mem[4 * 4];
	memset(fb_mem, 0x11, sizeof(fb_mem));
	nami_dpu_warm_fb_configure(fb_mem, 0xa0000000ULL, 4u, 4u, 16u);
	assert(nami_dpu_is_fallback());
	assert(strcmp(nami_dpu_driver_name(), "warm-linear-fb") == 0);
	assert(nami_dpu_get_caps(&caps));
	assert(strcmp(caps.driver_name, "warm-linear-fb") == 0);
	assert(caps.panel_width == 4u && caps.panel_height == 4u);
	assert(caps.supported_mods == NAMI_DISP_MOD_LINEAR && caps.enabled_mods == NAMI_DISP_MOD_LINEAR);

	/* Compressed UBWC surface rejected on warm linear FB */
	uint32_t src_px[2 * 2] = { 0xdeadbeefu, 0xcafebabeu, 0x12345678u, 0x87654321u };
	struct nami_dpu_surface surf = {
		.pixels = src_px, .width = 2u, .height = 2u, .stride = 8u,
		.pixel_format = 0x42475241u, .modifier = NAMI_DISP_MOD_QCOM_UBWC,
		.dst_x = 1u, .dst_y = 1u,
	};
	assert(nami_dpu_present_surface(&surf) == ENOTSUP);

	/* Linear surface copies cleanly at (1, 1) */
	surf.modifier = NAMI_DISP_MOD_LINEAR;
	assert(nami_dpu_present_surface(&surf) == 0);
	assert(fb_mem[0] == 0x11111111u);
	assert(fb_mem[1 * 4 + 1] == 0xdeadbeefu);
	assert(fb_mem[1 * 4 + 2] == 0xcafebabeu);
	assert(fb_mem[2 * 4 + 1] == 0x12345678u);
	assert(fb_mem[2 * 4 + 2] == 0x87654321u);

	/* Clipping past bottom-right corner does not overflow */
	surf.dst_x = 3u;
	surf.dst_y = 3u;
	assert(nami_dpu_present_surface(&surf) == 0);
	assert(fb_mem[3 * 4 + 3] == 0xdeadbeefu);

	/* Warm FB wait_vsync and set_power(false) */
	uint64_t ts = 0, seq = 0;
	assert(nami_dpu_wait_vsync(&ts, &seq) == 0 && seq == 1u && ts != 0);
	assert(nami_dpu_set_power(false) == 0 && sweet_display_off == 1);
	assert(fb_mem[1 * 4 + 1] == 0u && fb_mem[3 * 4 + 3] == 0u);
	assert(nami_dpu_set_power(true) == 0 && sweet_display_off == 0);

	/* 3. Pluggable hardware DPU backend (non-Qualcomm AFBC) */
	struct mock_dpu_state dst = { 0, 0, 0, -1 };
	nami_dpu_register(&mock_dpu_ops, &dst);
	assert(!nami_dpu_is_fallback());
	assert(strcmp(nami_dpu_driver_name(), "mock-afbc-dpu") == 0);
	assert(nami_dpu_get_caps(&caps));
	assert(caps.max_refresh_hz == 120u);
	assert(caps.supported_mods == (NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC));
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_QCOM_UBWC));
	assert(nami_display_mod_set(NAMI_DISP_MOD_QCOM_UBWC, true) == ENOTSUP);
	assert(nami_display_mod_set(NAMI_DISP_MOD_LINEAR, false) == EINVAL);
	assert(nami_display_mod_set(NAMI_DISP_MOD_ARM_AFBC, false) == 0);
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));

	assert(nami_dpu_present_surface(&surf) == 0 && dst.presents == 1u);
	assert(nami_dpu_wait_vsync(&ts, &seq) == 0 && seq == 1u && ts == 11111111ULL);
	assert(nami_dpu_set_power(false) == 0 && dst.last_power == 0);
	assert(nami_dpu_send_dsi_cmd(&dummy_cmd) == 0 && dst.dsi_cmds == 1u);

	uint32_t lw = 0, lh = 0;
	nami_display_logical_size(&lw, &lh);
	assert(lw == 1170u && lh == 2532u);

	printf("dpu-and-warm-fb: ok\n");
}

static void
test_probe_dtb(const char *dtb_path, const char *board_panel, const char *codename, int expect_match,
    uint32_t expect_min, uint32_t expect_max)
{
	nami_display_reset_for_test();
	nami_fdt_reset();
	if (dtb_path != NULL && dtb_path[0] != '\0') {
		load_dtb_file(dtb_path);
	}
	assert(nami_panel_s6e3hc2_register() == 0);
	struct nami_panel_probe_info info = {
		.board_panel    = (board_panel != NULL && board_panel[0] != '\0') ? board_panel : NULL,
		.board_codename = (codename != NULL && codename[0] != '\0') ? codename : NULL,
		.panel_width    = 1080u,
		.panel_height   = 2340u,
	};
	const struct nami_panel_ops *ops = nami_panel_select(&info);
	if (expect_match) {
		assert(ops != NULL && strcmp(ops->name, "s6e3hc2") == 0);
		struct nami_panel_backlight_caps bc;
		assert(nami_panel_get_backlight_caps(&bc));
		if (expect_min != 0) {
			assert(bc.min_level == expect_min);
		}
		if (expect_max != 0) {
			assert(bc.max_level == expect_max);
		}
		printf("probe(%s): MATCHED bl=%u..%u\n", dtb_path ? dtb_path : "no-fdt", bc.min_level, bc.max_level);
	} else {
		assert(ops == NULL);
		printf("probe(%s): DECLINED\n", dtb_path ? dtb_path : "no-fdt");
	}
}

int
main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--unit") == 0) {
		test_no_panel_warm_fallback();
		test_s6e3hc2_dcs_and_tables();
		test_dpu_and_warm_linear_fallback();
		return 0;
	}
	if (argc == 7 && strcmp(argv[1], "--probe") == 0) {
		test_probe_dtb(argv[2], argv[3], argv[4], atoi(argv[5]),
		    (uint32_t)strtoul(argv[6], NULL, 0) & 0xffffu,
		    (uint32_t)(strtoul(argv[6], NULL, 0) >> 16));
		return 0;
	}
	fprintf(stderr, "usage: %s --unit | --probe <dtb> <board_panel> <codename> <expect> <min|(max<<16)>\n", argv[0]);
	return 2;
}
"""


def build_s6e3hc2_bound_dtb(bl_min: int = 4, bl_max: int = 1023, disabled: bool = False) -> bytes:
    panel = (
        "qcom,mdss_dsi_s6e3hc2_dvt_dsc_1080p_cmd",
        [
            ("compatible", s("google,dsi_s6e3hc2_gamma", "google,dsi_binned_lp")),
            ("qcom,mdss-dsi-panel-name", s("s6e3hc2 amoled 5.96 cmd mode panel")),
            ("qcom,mdss-dsi-bl-min-level", u32(bl_min)),
            ("qcom,mdss-dsi-bl-max-level", u32(bl_max)),
            ("phandle", u32(0xB8)),
            ("status", s("disabled" if disabled else "okay")),
        ],
        [],
    )
    disp = (
        "qcom,dsi-display-primary",
        [
            ("compatible", s("qcom,dsi-display")),
            ("qcom,dsi-panel", u32(0xB8)),
        ],
        [],
    )
    soc = ("soc", [], [panel, disp])
    return fdt_pack(("", [("model", s("Pixel 5 S6E3HC2 test"))], [soc]))


def build_other_panel_bound_dtb() -> bytes:
    s6 = (
        "qcom,mdss_dsi_s6e3hc2_dvt_dsc_1080p_cmd",
        [
            ("compatible", s("google,dsi_s6e3hc2_gamma")),
            ("phandle", u32(0xB8)),
        ],
        [],
    )
    other = (
        "qcom,mdss_dsi_sw43404_amoled_wqhd_cmd",
        [
            ("compatible", s("boe,sw43404")),
            ("qcom,mdss-dsi-panel-name", s("sw43404 amoled cmd mode")),
            ("phandle", u32(0x83)),
        ],
        [],
    )
    disp = (
        "qcom,dsi-display-primary",
        [
            ("compatible", s("qcom,dsi-display")),
            ("qcom,dsi-panel", u32(0x83)),
        ],
        [],
    )
    soc = ("soc", [], [s6, other, disp])
    return fdt_pack(("", [("model", s("Other panel bound test"))], [soc]))


def build_empty_dtb() -> bytes:
    return fdt_pack(("", [("model", s("Generic board without panel"))], [("soc", [], [])]))


class Sys26PanelDpuTest(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory[str]
    _bin: Path

    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            raise unittest.SkipTest("no host C compiler available")
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="sys26_test_")
        td = Path(cls._tmpdir.name)
        harness = td / "harness.c"
        harness.write_text(HARNESS_C)
        cls._bin = td / "sys26_harness"
        cmd = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
            f"-I{CORE_DIR}",
            str(NAMI_FDT_C), str(NAMI_DISPLAY_C), str(NAMI_S6E3HC2_C), str(harness),
            "-o", str(cls._bin),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f"compile failed:\n{res.stdout}\n{res.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _run_probe(self, dtb: bytes | None, name: str, board_panel: str, codename: str,
                   expect_match: bool, bl_min: int = 0, bl_max: int = 0) -> None:
        dtb_arg = ""
        if dtb is not None:
            p = Path(self._tmpdir.name) / f"{name}.dtb"
            p.write_bytes(dtb)
            dtb_arg = str(p)
        bounds = (bl_max << 16) | bl_min
        res = subprocess.run(
            [str(self._bin), "--probe", dtb_arg, board_panel, codename,
             "1" if expect_match else "0", str(bounds)],
            capture_output=True, text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_unit_dcs_tables_and_dpu(self) -> None:
        res = subprocess.run([str(self._bin), "--unit"], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("warm-no-panel: ok", res.stdout)
        self.assertIn("s6e3hc2-dcs: ok", res.stdout)
        self.assertIn("dpu-and-warm-fb: ok", res.stdout)

    def test_probe_fdt_and_board_precedence(self) -> None:
        # 1. Bound S6E3HC2 in FDT matches and reads FDT bl bounds
        self._run_probe(build_s6e3hc2_bound_dtb(bl_min=8, bl_max=1020), "s6_bound", "", "", True, 8, 1020)
        # 2. Explicit non-S6E3HC2 board_panel overrides even when FDT has S6E3HC2
        self._run_probe(build_s6e3hc2_bound_dtb(), "s6_override", "sofef00", "redfin", False)
        # 3. Bound non-S6E3HC2 panel in qcom,dsi-display-primary declines S6E3HC2
        self._run_probe(build_other_panel_bound_dtb(), "other_bound", "", "redfin", False)
        # 4. Disabled S6E3HC2 node in FDT declines
        self._run_probe(build_s6e3hc2_bound_dtb(disabled=True), "s6_disabled", "", "redfin", False)
        # 5. Empty FDT declines even on redfin codename (FDT is authoritative when present)
        self._run_probe(build_empty_dtb(), "empty_fdt", "", "redfin", False)
        # 6. Legacy ADT-only (no FDT): redfin matches, other codename declines
        self._run_probe(None, "nofdt_redfin", "", "redfin", True, 4, 1023)
        self._run_probe(None, "nofdt_sunfish", "", "sunfish", False)

    def test_real_pixel5_dtb_if_present(self) -> None:
        base_dts = Path.home() / "redfin27-work/re/ife/vboot_0.dts"
        ovl_dts = Path.home() / "redfin27-work/re/ife/redfin.dts"
        dtc = shutil.which("dtc")
        fdtoverlay = shutil.which("fdtoverlay")
        if not (base_dts.is_file() and ovl_dts.is_file() and dtc and fdtoverlay):
            self.skipTest("local Pixel 5 DTS or dtc/fdtoverlay not present")
        td = Path(self._tmpdir.name)
        b_dtb = td / "real_vboot.dtb"
        o_dtb = td / "real_ovl.dtb"
        m_dtb = td / "real_redfin.dtb"
        subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-@", "-o", str(b_dtb), str(base_dts)], check=True)
        subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-@", "-o", str(o_dtb), str(ovl_dts)], check=True)
        subprocess.run([fdtoverlay, "-i", str(b_dtb), "-o", str(m_dtb), str(o_dtb)], check=True)
        res = subprocess.run(
            [str(self._bin), "--probe", str(m_dtb), "", "", "1", str((1023 << 16) | 4)],
            capture_output=True, text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("MATCHED bl=4..1023", res.stdout)


if __name__ == "__main__":
    unittest.main()
