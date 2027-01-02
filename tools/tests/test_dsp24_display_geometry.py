#!/usr/bin/env python3
"""Host unit tests for DSP-24 (Steps 1-3): panel-driven scanout slot length,
DPU registration precedence, dynamic GPU row stride, generalized refresh-rate
lists, and vendor-neutral display compression modifier policy.

Compiles real `xnu/src/bsd/dev/nami/core/nami_display.c`, `core/nami_fdt.c`,
and `periph/nami_panel_s6e3hc2.c` natively (C11 with -Wall -Wextra -Werror),
plus extracts and compiles real `sweet_surface_scan_len()` from
`xnu/src/iokit/Kernel/arm/nami/NamiSurface.cpp` (C++17), covering:
  1. Pixel 5 (1080x2340, logical 1125x2436 / 1170x2532):
     - GPU row stride == 4352 (byte-for-byte identical)
     - scanout slot length == 0xc00000 (UBWC) and 0xab8000 (linear-only)
     - refresh-rate list == {60, 90}, periods 16667000/11111111 ns (16667/11111 us, 16/11 ms)
     - fallback DPU registration succeeds when no hardware DPU is present
     - QCOM_UBWC modifier toggle & sweet_ubwc_disp sync intact
  2. Pixel 7 Pro (1440x3120, logical 1440x3120):
     - GPU row stride == 5760 (and alignment-driven rounding for 128/256 B)
     - scanout slot length >= 0x1123800 (exact page-aligned 0x1124000 for LINEAR,
       and > 0x1124000 with superblock metadata headroom for ARM_AFBC)
     - hardware DPU registration (exynos-decon0) is NOT overwritten by a later
       fallback nami_dpu_register_fallback() from AppleCLCD, while a late hardware
       DPU cleanly supersedes an earlier fallback registration
     - refresh-rate list == {60, 120} (from panel modes, DPU caps, or board hint),
       120 Hz period == 8333333 ns (8333 us, 8 ms)
     - LINEAR and ARM_AFBC modifier toggling & policy persistence across caps refreshes
  3. Static source checks ensuring no hardcoded 4352 stride or 60/90-only branches
     remain in NamiFramebuffer.cpp / NamiSurface.cpp.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
PERIPH_DIR = REPO / "xnu/src/bsd/dev/nami/periph"
IOKIT_DIR = REPO / "xnu/src/iokit/Kernel/arm/nami"

NAMI_DISPLAY_C = CORE_DIR / "nami_display.c"
NAMI_FDT_C = CORE_DIR / "nami_fdt.c"
NAMI_S6E3HC2_C = PERIPH_DIR / "nami_panel_s6e3hc2.c"
NAMI_FB_CPP = IOKIT_DIR / "NamiFramebuffer.cpp"
NAMI_SURFACE_CPP = IOKIT_DIR / "NamiSurface.cpp"


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    assert cc is not None, "host C compiler required"
    return cc


def _cxx() -> str:
    cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
    assert cxx is not None, "host C++ compiler required"
    return cxx


def _extract_function(path: Path, name: str) -> str:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    ret_line = text[: m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return ret_line + "\n" + m.group(0)


def _strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


C_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_panel.h"

extern int nami_panel_s6e3hc2_register(void);

struct fake_dpu_ctx {
	const char *name;
	uint32_t    panel_w;
	uint32_t    panel_h;
	uint32_t    log_w;
	uint32_t    log_h;
	uint32_t    max_hz;
	uint32_t    sup_mods;
	uint32_t    en_mods;
	uint64_t    slot_len;
	uint64_t    carve_pa;
	uint32_t    align;
};

static bool
fake_dpu_get_caps(void *ctx, struct nami_display_caps *out)
{
	const struct fake_dpu_ctx *d = (const struct fake_dpu_ctx *)ctx;
	memset(out, 0, sizeof(*out));
	NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
	out->valid = 1u;
	snprintf(out->driver_name, sizeof(out->driver_name), "%s", d->name);
	out->panel_width = d->panel_w;
	out->panel_height = d->panel_h;
	out->logical_width = d->log_w;
	out->logical_height = d->log_h;
	out->max_refresh_hz = d->max_hz;
	out->supported_mods = d->sup_mods;
	out->enabled_mods = d->en_mods;
	out->scanout_slot_len = d->slot_len;
	out->scanout_carve_pa = d->carve_pa;
	out->scanout_align = d->align;
	return true;
}

static void
test_pixel5_invariants(void)
{
	nami_display_reset_for_test();
	nami_fdt_reset();

	/* 1. GPU row stride: 1080x4 = 4320 -> 4352 at 64 B alignment (byte-for-byte identical). */
	assert(nami_display_calc_gpu_rowbytes(1080u, 64u) == 4352u);
	assert(nami_display_calc_gpu_rowbytes(1080u, 0u) == 4352u);

	/* 2. Scanout slot lengths: byte-for-byte identical to pre-DSP-24 Pixel 5 values. */
	uint32_t p5_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC;
	/* Native 1080x2340 + default 1125x2436 logical canvas */
	assert(nami_display_calc_slot_len(1080u, 2340u, 1125u, 2436u, 64u, p5_mods, true) == 0xc00000ULL);
	assert(nami_display_calc_slot_len(1080u, 2340u, 1125u, 2436u, 64u, p5_mods, false) == 0xab8000ULL);
	/* Native 1080x2340 (sweetfb_native=1) */
	assert(nami_display_calc_slot_len(1080u, 2340u, 1080u, 2340u, 64u, p5_mods, true) == 0xc00000ULL);
	assert(nami_display_calc_slot_len(1080u, 2340u, 1080u, 2340u, 64u, p5_mods, false) == 0xab8000ULL);
	/* 390 pt canvas (1170x2532) with UBWC fits exact 0xc00000 carve-out budget */
	assert(nami_display_calc_slot_len(1080u, 2340u, 1170u, 2532u, 64u, p5_mods, true) == 0xc00000ULL);

	/* 3. Refresh-rate list from real S6E3HC2 panel driver: {60, 90}. */
	assert(nami_panel_s6e3hc2_register() == 0);
	struct nami_panel_probe_info pinfo = {
		.board_panel = "s6e3hc2",
		.board_codename = "redfin",
		.panel_width = 1080u,
		.panel_height = 2340u,
	};
	assert(nami_panel_select(&pinfo) != NULL);

	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	uint32_t nmodes = nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES);
	assert(nmodes == 2u);

	struct nami_display_refresh_list rlist;
	nami_display_build_refresh_list(modes, nmodes, 0u, 0u, &rlist);
	assert(rlist.count == 2u);
	assert(rlist.rates[0] == 60u && rlist.rates[1] == 90u);
	assert(nami_display_refresh_list_contains(&rlist, 60u));
	assert(nami_display_refresh_list_contains(&rlist, 90u));
	assert(!nami_display_refresh_list_contains(&rlist, 120u));
	assert(nami_display_refresh_list_max(&rlist) == 90u);
	assert(nami_display_refresh_list_pick(&rlist, 0u, false) == 90u);
	assert(nami_display_refresh_list_pick(&rlist, 90u, true) == 90u);
	assert(nami_display_refresh_list_pick(&rlist, 60u, true) == 60u);
	assert(nami_display_refresh_list_pick(&rlist, 120u, true) == 60u);
	assert(nami_display_refresh_list_period_ns(&rlist, 60u) == 16667000ULL);
	assert(nami_display_refresh_list_period_ns(&rlist, 90u) == 11111111ULL);
	assert(nami_display_hz_to_period_us(60u) == 16667u);
	assert(nami_display_hz_to_period_us(90u) == 11111u);
	assert(nami_display_hz_to_period_ms(60u) == 16u);
	assert(nami_display_hz_to_period_ms(90u) == 11u);

	/* 4. Fallback DPU registration succeeds when no hardware DPU is present (Pixel 5 QcomDisplayMDSS path). */
	struct fake_dpu_ctx p5_shell = {
		.name = "qcom-dpu",
		.panel_w = 1080u, .panel_h = 2340u,
		.log_w = 1125u, .log_h = 2436u,
		.max_hz = 90u,
		.sup_mods = p5_mods,
		.en_mods = NAMI_DISP_MOD_LINEAR,
		.slot_len = 0xc00000ULL,
		.carve_pa = 0xa1400000ULL,
		.align = 64u,
	};
	struct nami_dpu_ops shell_ops = {
		NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
		.name = "qcom-dpu",
		.get_caps = fake_dpu_get_caps,
	};
	assert(!nami_dpu_has_hardware_driver());
	assert(nami_dpu_register_fallback(&shell_ops, &p5_shell) == 0);
	assert(!nami_dpu_is_fallback());
	assert(!nami_dpu_has_hardware_driver());
	assert(strcmp(nami_dpu_driver_name(), "qcom-dpu") == 0);

	/* 5. QCOM_UBWC modifier toggling & sweet_ubwc_disp lockstep. */
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_LINEAR));
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_QCOM_UBWC));
	assert(nami_display_mod_set(NAMI_DISP_MOD_QCOM_UBWC, true) == 0);
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_QCOM_UBWC));
	assert(sweet_ubwc_disp == 1);
	assert(nami_display_mod_set(NAMI_DISP_MOD_ARM_AFBC, true) == ENOTSUP);
	assert(nami_display_mod_set(NAMI_DISP_MOD_LINEAR, false) == EINVAL);
	assert(nami_display_mods_set_mask(NAMI_DISP_MOD_LINEAR) == 0);
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_QCOM_UBWC));
	assert(sweet_ubwc_disp == 0);
	assert(nami_display_mods_set_mask(NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC) == 0);
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_QCOM_UBWC));
	assert(sweet_ubwc_disp == 1);

	printf("PIXEL5_INVARIANTS_OK\n");
}

static void
test_pixel7pro_geometry_precedence_and_modifiers(void)
{
	nami_display_reset_for_test();
	nami_fdt_reset();

	/* 1. Dynamic GPU row stride for 1440-wide panel: 1440*4 = 5760 at 64/128 B, 5888 at 256 B. */
	assert(nami_display_calc_gpu_rowbytes(1440u, 64u) == 5760u);
	assert(nami_display_calc_gpu_rowbytes(1440u, 0u) == 5760u);
	assert(nami_display_calc_gpu_rowbytes(1440u, 128u) == 5760u);
	assert(nami_display_calc_gpu_rowbytes(1440u, 256u) == 5888u);

	/* 2. Scanout slot length for 1440x3120:
	 *    LINEAR: 5760 * 3120 = 0x1123800 -> page-aligned 0x1124000 (even if compress boot-arg is on,
	 *    because LINEAR-only DPU advertises no compressed modifiers).
	 *    ARM_AFBC: includes tile alignment + 16x16 superblock header overhead (> 0x1124000).
	 */
	uint64_t p7_linear = nami_display_calc_slot_len(1440u, 3120u, 1440u, 3120u, 64u,
	    NAMI_DISP_MOD_LINEAR, true);
	assert(p7_linear >= 0x1123800ULL);
	assert(p7_linear == 0x1124000ULL);
	assert((p7_linear & 0x3fffULL) == 0ULL);

	uint64_t p7_afbc = nami_display_calc_slot_len(1440u, 3120u, 1440u, 3120u, 64u,
	    NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC, true);
	assert(p7_afbc > p7_linear);
	assert((p7_afbc & 0x3fffULL) == 0ULL);
	/* 1440x3120 AFBC: 90*195*16 = 280800 B header (~0x45000) + 5888*3120 = 0x1185000 -> 0x11cc000 */
	assert(p7_afbc == 0x11cc000ULL);

	/* 3. DPU registration precedence (DSP-24 16:10 finding):
	 *    ExynosDisplayDECON registers FIRST via nami_dpu_register().
	 *    AppleCLCD later calls nami_dpu_register_fallback() -> MUST return EEXIST and preserve DECON.
	 */
	struct fake_dpu_ctx decon = {
		.name = "exynos-decon0",
		.panel_w = 1440u, .panel_h = 3120u,
		.log_w = 1440u, .log_h = 3120u,
		.max_hz = 120u,
		.sup_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC,
		.en_mods = NAMI_DISP_MOD_LINEAR,
		.slot_len = 0x1123800ULL,
		.carve_pa = 0xfac00000ULL,
		.align = 64u,
	};
	struct nami_dpu_ops decon_ops = {
		NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
		.name = "exynos-decon0",
		.get_caps = fake_dpu_get_caps,
	};
	struct fake_dpu_ctx bad_shell = {
		.name = "nami-fb-dpu",
		.panel_w = 1440u, .panel_h = 3120u,
		.log_w = 1440u, .log_h = 3120u,
		.max_hz = 60u,
		.sup_mods = NAMI_DISP_MOD_LINEAR,
		.en_mods = NAMI_DISP_MOD_LINEAR,
		.slot_len = 0xc00000ULL,
		.carve_pa = 0ULL,
		.align = 64u,
	};
	struct nami_dpu_ops shell_ops = {
		NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
		.name = "nami-fb-dpu",
		.get_caps = fake_dpu_get_caps,
	};

	assert(nami_dpu_register(&decon_ops, &decon) == 0);
	assert(nami_dpu_has_hardware_driver());
	assert(nami_dpu_register_fallback(&shell_ops, &bad_shell) == EEXIST);

	struct nami_display_caps got;
	assert(strcmp(nami_dpu_driver_name(), "exynos-decon0") == 0);
	assert(nami_display_caps_get(&got));
	assert(strcmp(got.driver_name, "exynos-decon0") == 0);
	assert(got.panel_width == 1440u && got.panel_height == 3120u);
	assert(got.max_refresh_hz == 120u);
	assert(got.scanout_slot_len == 0x1123800ULL);
	assert(got.scanout_carve_pa == 0xfac00000ULL);

	/* 4. Vendor-neutral ARM_AFBC modifier toggle + policy persistence across caps refresh. */
	assert(nami_display_supported_mods() == (NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC));
	assert(nami_display_enabled_mods() == NAMI_DISP_MOD_LINEAR);
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));
	assert(nami_display_mod_set(NAMI_DISP_MOD_QCOM_UBWC, true) == ENOTSUP);
	assert(nami_display_mod_set(NAMI_DISP_MOD_ARM_AFBC, true) == 0);
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));
	assert(sweet_ubwc_disp == 0); /* AFBC toggle does not touch legacy QCOM UBWC knob */

	/* nami_dpu_get_caps() reflects toggled modifier policy (not stale raw DPU default). */
	struct nami_display_caps live_caps;
	assert(nami_dpu_get_caps(&live_caps));
	assert((live_caps.enabled_mods & NAMI_DISP_MOD_ARM_AFBC) != 0u);

	/* Re-registering caps preserves user's explicit AFBC policy. */
	assert(nami_display_caps_register(&got) == 0);
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));

	/* Generic bitmask setter toggles AFBC off -> LINEAR only; rejects unknown or unsupported bits. */
	assert(nami_display_mods_set_mask(NAMI_DISP_MOD_LINEAR) == 0);
	assert(!nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_LINEAR));
	assert(nami_display_mods_set_mask(NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC) == 0);
	assert(nami_display_mod_enabled(NAMI_DISP_MOD_ARM_AFBC));
	assert(nami_display_mods_set_mask(NAMI_DISP_MOD_QCOM_UBWC) == ENOTSUP);
	assert(nami_display_mods_set_mask(1u << 30) == EINVAL);
	assert(nami_display_mod_set(1u << 30, true) == EINVAL);

	/* 5. Reverse precedence: fallback first, then late hardware DPU supersedes it cleanly. */
	nami_display_reset_for_test();
	assert(nami_dpu_register_fallback(&shell_ops, &bad_shell) == 0);
	assert(!nami_dpu_has_hardware_driver());
	assert(strcmp(nami_dpu_driver_name(), "nami-fb-dpu") == 0);
	assert(nami_dpu_register(&decon_ops, &decon) == 0);
	assert(nami_dpu_has_hardware_driver());
	assert(strcmp(nami_dpu_driver_name(), "exynos-decon0") == 0);
	assert(nami_display_caps_get(&got));
	assert(got.scanout_slot_len == 0x1123800ULL);

	/* 6. Refresh-rate list for Pixel 7 Pro S6E3HC4 ({60, 120}) and cap/board fallbacks. */
	struct nami_panel_mode p7_modes[2] = {
		{ .width = 1440u, .height = 3120u, .refresh_hz = 120u, .nominal_period_ns = 8333333ULL },
		{ .width = 1440u, .height = 3120u, .refresh_hz = 60u,  .nominal_period_ns = 16666667ULL },
	};
	struct nami_display_refresh_list rlist;
	nami_display_build_refresh_list(p7_modes, 2u, 0u, 0u, &rlist);
	/* Sorted ascending regardless of panel mode declaration order */
	assert(rlist.count == 2u);
	assert(rlist.rates[0] == 60u && rlist.rates[1] == 120u);
	assert(nami_display_refresh_list_max(&rlist) == 120u);
	assert(nami_display_refresh_list_contains(&rlist, 120u));
	assert(!nami_display_refresh_list_contains(&rlist, 90u));
	assert(nami_display_refresh_list_pick(&rlist, 0u, false) == 120u);
	assert(nami_display_refresh_list_pick(&rlist, 120u, true) == 120u);
	assert(nami_display_refresh_list_pick(&rlist, 60u, true) == 60u);
	assert(nami_display_refresh_list_pick(&rlist, 90u, true) == 60u);
	assert(nami_display_refresh_list_period_ns(&rlist, 120u) == 8333333ULL);
	assert(nami_display_hz_to_period_us(120u) == 8333u);
	assert(nami_display_hz_to_period_ms(120u) == 8u);

	/* Multi-rate LTPO list (e.g. 30, 60, 90, 120 Hz) deduplicated and sorted */
	struct nami_panel_mode ltpo[5] = {
		{ .refresh_hz = 120u }, { .refresh_hz = 30u }, { .refresh_hz = 60u },
		{ .refresh_hz = 60u },  { .refresh_hz = 90u },
	};
	nami_display_build_refresh_list(ltpo, 5u, 0u, 0u, &rlist);
	assert(rlist.count == 4u);
	assert(rlist.rates[0] == 30u && rlist.rates[1] == 60u &&
	       rlist.rates[2] == 90u && rlist.rates[3] == 120u);

	/* No panel modes -> falls back to {60, cap_max_hz} or {60, board_hz} or {60}. */
	nami_display_build_refresh_list(NULL, 0u, 120u, 0u, &rlist);
	assert(rlist.count == 2u && rlist.rates[0] == 60u && rlist.rates[1] == 120u);
	nami_display_build_refresh_list(NULL, 0u, 0u, 120u, &rlist);
	assert(rlist.count == 2u && rlist.rates[0] == 60u && rlist.rates[1] == 120u);
	nami_display_build_refresh_list(NULL, 0u, 0u, 0u, &rlist);
	assert(rlist.count == 1u && rlist.rates[0] == 60u);

	printf("PIXEL7PRO_DSP24_OK\n");
}

int
main(void)
{
	test_pixel5_invariants();
	test_pixel7pro_geometry_precedence_and_modifiers();
	return 0;
}
"""


SCAN_LEN_CXX_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_display.h"

#define SWEET_SCAN_SLOT_LEN       0xab8000ULL
#define SWEET_SCAN_SLOT_LEN_UBWC  0xc00000ULL

static uint32_t g_ubwc_boot = 2u;
static uint32_t sweet_surface_ubwc_boot(void) { return g_ubwc_boot; }

@SCAN_LEN_FN@

int
main(void)
{
	nami_display_reset_for_test();

	/* 0. No caps registered yet: legacy boot-arg baseline */
	g_ubwc_boot = 2u;
	assert(sweet_surface_scan_len() == 0xc00000ULL);
	g_ubwc_boot = 0u;
	assert(sweet_surface_scan_len() == 0xab8000ULL);

	/* 1. Pixel 5 (1080x2340 / logical 1125x2436, QCOM_UBWC): exact 0xc00000 / 0xab8000 */
	struct nami_display_caps p5;
	memset(&p5, 0, sizeof(p5));
	NAMI_ABI_SET(&p5, NAMI_DISPLAY_CAPS_ABI_VERSION);
	p5.valid = 1u;
	snprintf(p5.driver_name, sizeof(p5.driver_name), "qcom-dpu");
	p5.panel_width = 1080u;
	p5.panel_height = 2340u;
	p5.logical_width = 1125u;
	p5.logical_height = 2436u;
	p5.max_refresh_hz = 90u;
	p5.supported_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC;
	p5.enabled_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC;
	p5.scanout_align = 64u;
	p5.scanout_slot_len = 0xc00000ULL;
	assert(nami_display_caps_register(&p5) == 0);
	g_ubwc_boot = 2u;
	assert(sweet_surface_scan_len() == 0xc00000ULL);

	p5.scanout_slot_len = 0xab8000ULL;
	assert(nami_display_caps_register(&p5) == 0);
	g_ubwc_boot = 0u;
	assert(sweet_surface_scan_len() == 0xab8000ULL);

	/* 2. Pixel 7 Pro (1440x3120, LINEAR, ExynosDisplayDECON scanout_slot_len=0x1123800) */
	struct nami_display_caps p7;
	memset(&p7, 0, sizeof(p7));
	NAMI_ABI_SET(&p7, NAMI_DISPLAY_CAPS_ABI_VERSION);
	p7.valid = 1u;
	snprintf(p7.driver_name, sizeof(p7.driver_name), "exynos-decon0");
	p7.panel_width = 1440u;
	p7.panel_height = 3120u;
	p7.logical_width = 1440u;
	p7.logical_height = 3120u;
	p7.max_refresh_hz = 120u;
	p7.supported_mods = NAMI_DISP_MOD_LINEAR;
	p7.enabled_mods = NAMI_DISP_MOD_LINEAR;
	p7.scanout_align = 64u;
	p7.scanout_slot_len = 0x1123800ULL;
	assert(nami_display_caps_register(&p7) == 0);
	g_ubwc_boot = 2u;
	assert(sweet_surface_scan_len() == 0x1124000ULL);

	/* Even if a stale caller reports 0xc00000 for 1440x3120, geometry floor guarantees >= 0x1124000 */
	p7.scanout_slot_len = 0xc00000ULL;
	assert(nami_display_caps_register(&p7) == 0);
	assert(sweet_surface_scan_len() == 0x1124000ULL);

	/* With ARM_AFBC supported and compression enabled, slot grows for AFBC header + tiled payload */
	p7.supported_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC;
	p7.scanout_slot_len = 0x1123800ULL;
	assert(nami_display_caps_register(&p7) == 0);
	g_ubwc_boot = 2u;
	assert(sweet_surface_scan_len() == 0x11cc000ULL);
	g_ubwc_boot = 0u;
	assert(sweet_surface_scan_len() == 0x1124000ULL);

	printf("SCAN_LEN_CXX_OK\n");
	return 0;
}
"""


class TestDsp24DisplayGeometry(unittest.TestCase):
    def test_core_geometry_precedence_refresh_and_modifiers_c11(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dsp24-c-") as td:
            p = Path(td)
            src = p / "dsp24_test.c"
            exe = p / "dsp24_test"
            src.write_text(C_HARNESS, encoding="utf-8")
            subprocess.run(
                [
                    _cc(),
                    "-std=c11",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{CORE_DIR}",
                    str(src),
                    str(NAMI_DISPLAY_C),
                    str(NAMI_FDT_C),
                    str(NAMI_S6E3HC2_C),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PIXEL5_INVARIANTS_OK", r.stdout)
            self.assertIn("PIXEL7PRO_DSP24_OK", r.stdout)

    def test_real_sweet_surface_scan_len_cpp17(self) -> None:
        scan_fn = _extract_function(NAMI_SURFACE_CPP, "sweet_surface_scan_len")
        with tempfile.TemporaryDirectory(prefix="dsp24-cxx-") as td:
            p = Path(td)
            disp_o = p / "nami_display.o"
            cxx_src = p / "scan_len_test.cpp"
            exe = p / "scan_len_test"
            cxx_src.write_text(
                SCAN_LEN_CXX_HARNESS.replace("@SCAN_LEN_FN@", scan_fn),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    _cc(),
                    "-std=c11",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{CORE_DIR}",
                    "-c",
                    str(NAMI_DISPLAY_C),
                    "-o",
                    str(disp_o),
                ],
                check=True,
            )
            subprocess.run(
                [
                    _cxx(),
                    "-std=c++17",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{CORE_DIR}",
                    str(cxx_src),
                    str(disp_o),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("SCAN_LEN_CXX_OK", r.stdout)

    def test_namiframebuffer_has_no_hardcoded_stride_or_60_90_branches(self) -> None:
        clean_fb = _strip_comments(NAMI_FB_CPP.read_text(encoding="utf-8"))
        self.assertNotIn("SWEET_FB_GPU_ROWBYTES", clean_fb)
        self.assertNotRegex(clean_fb, r"\b4352\b")
        self.assertNotRegex(clean_fb, r"\bfHz\s*==\s*90\b")
        self.assertNotRegex(clean_fb, r"\bhz\s*==\s*90\b")
        self.assertNotRegex(clean_fb, r"\bnami_dpu_register\s*\(")
        for required in (
            "nami_dpu_register_fallback",
            "nami_display_calc_gpu_rowbytes",
            "nami_display_calc_slot_len",
            "nami_display_build_refresh_list",
            "nami_display_refresh_list_pick",
            "nami_display_refresh_list_contains",
            "nami_display_refresh_list_period_ns",
            "nami_display_hz_to_period_ms",
        ):
            self.assertIn(required, clean_fb, f"NamiFramebuffer.cpp missing {required}")

        clean_surf = _strip_comments(NAMI_SURFACE_CPP.read_text(encoding="utf-8"))
        self.assertIn("nami_display_calc_slot_len", clean_surf)


if __name__ == "__main__":
    unittest.main(verbosity=2)
