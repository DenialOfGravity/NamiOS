#!/usr/bin/env python3
"""Host unit tests for SYS-60 Step 4 (Venus Option B + Camera Option A split).

Verifies:
  1. Shared Qualcomm Alpha-PLL helper (`qcom/nami_qcom_alpha_pll.h`) dual-compiles
     in C11 and C++20 and emits exact register maps and enable/disable sequences
     for Lucid (SM7250), Fabia (SM7150), and Trion (SM8150), including lock-timeout
     rollback, FSM-mode refusal, and already-running verification.
  2. `"video.venus"` profiles in `QcomSM7250Profile`, `QcomSM7150Profile`, and
     `QcomSM8150Profile` resolve with exact Linux v6.14 / LOS-msm4.14 data from
     `docs/sys60-soc-comparison.md`.
  3. Unknown chips, missing profiles, catch-all `"*"` profiles, image-vs-FDT SoC
     mismatches, and incomplete non-SM7250 profiles (unconfirmed BCMs / LLCC)
     decline cleanly in real `sweet_venus_init()` with 1 log line and zero MMIO
     reads/writes or registrations.
  4. Real `QcomVenus` power-on / power-off paths bind SM7250 cleanly (Lucid PLL0,
     efuse L-value, 1 GCC AXI, `0x980` XO, 7 VideoCC branches, `0x7d054` TBU vote,
     `cx.lvl`, 6 BCMs) and also execute cleanly for a synthetic complete SM7150
     board override (Fabia PLL0, `0xb01c` GCC AXI, `0x984` XO, 8 branches, `0x7d044` TBU).
  5. `QcomCameraVenus` is cleanly split into `QcomVenus` (2.0.0) and `QcomCamera`
     (2.0.0); `redfin`/`bramble`/`barbet` include both, while `sunfish`/`flame`
     include `QcomVenus` only and omit `QcomCamera` per Option A.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
QCOM = SRC / "bsd" / "dev" / "nami" / "qcom"
SM7250_SRC = QCOM / "nami_qcom_sm7250_profile.c"
SM7150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM7150Profile" / "src" / "nami_qcom_sm7150_profile.c"
SM8150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM8150Profile" / "src" / "nami_qcom_sm8150_profile.c"


def extract_function(path: Path, name: str) -> str:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head.replace('extern "C" ', "") + "\n" + m.group(0)


HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_fdt.h"
#include <pexpert/arm64/nami_board.h>
#include "nami_qcom_alpha_pll.h"
#include "nami_venus_profile.h"

extern void nami_qcom_sm7250_profile_init(void);
extern void nami_qcom_sm7150_profile_init(void);
extern void nami_qcom_sm8150_profile_init(void);

#define __unused __attribute__((unused))

/* ---- Mock PLL register window for testing Lucid / Fabia / Trion directly ---- */
struct mock_pll {
	uint32_t regs[0x400];
	uint32_t writes_off[64];
	uint32_t writes_val[64];
	uint32_t nwrites;
	bool     auto_lock;
};

static uint32_t mock_pll_rd(void *ctx, uint32_t off) {
	struct mock_pll *m = (struct mock_pll *)ctx;
	return m->regs[off >> 2];
}
static int mock_pll_wr(void *ctx, uint32_t off, uint32_t val, const char *why) {
	(void)why;
	struct mock_pll *m = (struct mock_pll *)ctx;
	m->regs[off >> 2] = val;
	if (m->nwrites < 64u) {
		m->writes_off[m->nwrites] = off;
		m->writes_val[m->nwrites] = val;
		m->nwrites++;
	}
	return 0;
}
static int mock_pll_upd(void *ctx, uint32_t off, uint32_t mask, uint32_t val, const char *why) {
	struct mock_pll *m = (struct mock_pll *)ctx;
	uint32_t cur = m->regs[off >> 2];
	return mock_pll_wr(ctx, off, (cur & ~mask) | (val & mask), why);
}
static int mock_pll_poll(void *ctx, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms) {
	(void)ms;
	struct mock_pll *m = (struct mock_pll *)ctx;
	if (m->auto_lock && (mask & NAMI_ALPHA_PLL_LOCK_DET)) {
		m->regs[off >> 2] |= NAMI_ALPHA_PLL_LOCK_DET;
	}
	return ((m->regs[off >> 2] & mask) == want) ? 0 : -ETIMEDOUT;
}

static const struct nami_qcom_alpha_pll_io g_mock_pll_io = {
	.rd   = mock_pll_rd,
	.wr   = mock_pll_wr,
	.upd  = mock_pll_upd,
	.poll = mock_pll_poll,
};

/* ---- Mock environment for extracted nami_venus.c functions ---- */
static const char *g_board_codename = "";
static const char *g_board_soc = "";
const char *nami_board_codename(void) { return g_board_codename; }
const char *nami_board_soc(void) { return g_board_soc; }

static int g_logs;
static int g_registered;
static int g_declines;
static char g_last_decline_why[64];
static int g_bus_votes;
static int g_rail_raises;
static uint32_t g_last_rail_corner;
static int g_tbu_on;
static int g_tbu_off;

#define SV_SAY(...) (g_logs++)
#define SV_DBG(fmt, ...) do { if (0) printf(fmt, ##__VA_ARGS__); } while (0)
#define nami_video_register_ops(o, c) ((void)(o), (void)(c), g_registered++, 0)
#define nami_iface_decline(iface, why) do { g_declines++; snprintf(g_last_decline_why, sizeof(g_last_decline_why), "%s", (why)); } while (0)
static bool PE_parse_boot_argn(const char *k, void *v, int sz) { (void)k; (void)v; (void)sz; return false; }

static uint64_t sv_pa_gcc = 0x00100000ULL;
static uint64_t sv_pa_efuse = 0x00786000ULL;
static uint64_t sv_pa_core = 0x0aa00000ULL;
static uint64_t sv_pa_vcc = 0x0ab00000ULL;
static const struct nami_venus_profile *sv_prof;
static bool sv_prof_probed;
static const char *sv_prof_decline_reason;
static bool sv_initialized;
static int sv_kernel_on = 1;
static const int sv_video_ops;
static void *sv_lock;
static void *nami_kpi_mtx_alloc(const char *name) { (void)name; return (void *)1; }
static void nami_kpi_delay_us(uint32_t us) { (void)us; }
static void sv_register_sysctls(void) {}

static struct {
	uintptr_t efuse;
	bool pas_loaded;
	bool gate_failed;
	int owner, win_cb;
	uint32_t etag_next;
	struct { int slot; } np_saved;
} sv;

#define SV_GCC_PA         sv_pa_gcc
#define SV_GCC_AHB        ((uint32_t)(SV_GCC_PA + sv_prof->gcc_ahb_off))
#define SV_EFUSE_PA       sv_pa_efuse
#define SV_EFUSE_VIDEO    ((uint32_t)(SV_EFUSE_PA + sv_prof->efuse_video_off))
#define SV_CORE_BASE      ((uint32_t)sv_pa_core)
#define SV_WRAP_HW_VER    (SV_CORE_BASE + 0xe0000u)
#define SV_VCC_BASE       ((uint32_t)sv_pa_vcc)
#define SV_IRIS_RCG       (SV_VCC_BASE + sv_prof->iris_rcg_off)
#define SV_IRIS_CFG       (SV_IRIS_RCG + 4u)
#define SV_GDSC_MVSC      (SV_VCC_BASE + sv_prof->gdsc_mvsc_off)
#define SV_GDSC_MVS0      (SV_VCC_BASE + sv_prof->gdsc_mvs0_off)
#define SV_GDSC_MVS1      (SV_VCC_BASE + sv_prof->gdsc_mvs1_off)
#define SV_VIDEO_CC_XO    (SV_VCC_BASE + sv_prof->vcc_xo_off)
#define SV_SW_COLLAPSE    (1u << 0)
#define SV_HW_CONTROL     (1u << 1)
#define SV_PWR_ON         (1u << 31)
#define SV_CBCR_EN        (1u << 0)
#define SV_CLK_OFF        (1u << 31)

/* Synthetic register store keyed by PA */
struct pa_reg { uint32_t pa; uint32_t val; };
static struct pa_reg g_pa_regs[256];
static uint32_t g_n_pa_regs;
static uint32_t g_rd_count, g_wr_count;

static uint32_t *pa_slot(uint32_t pa) {
	for (uint32_t i = 0; i < g_n_pa_regs; i++) {
		if (g_pa_regs[i].pa == pa) return &g_pa_regs[i].val;
	}
	assert(g_n_pa_regs < 256u);
	g_pa_regs[g_n_pa_regs].pa = pa;
	g_pa_regs[g_n_pa_regs].val = 0u;
	return &g_pa_regs[g_n_pa_regs++].val;
}

static uint32_t sv_rd32(uint64_t pa) { g_rd_count++; return *pa_slot((uint32_t)pa); }
static void sv_wr32(uint64_t pa, uint32_t v) { g_wr_count++; *pa_slot((uint32_t)pa) = v; }
static uint32_t sv_vrd(uint32_t pa) { return sv_rd32(pa); }
static int sv_wr(uint32_t pa, uint32_t v, const char *why) { (void)why; sv_wr32(pa, v); return 0; }
static int sv_upd(uint32_t pa, uint32_t mask, uint32_t val, const char *why) {
	(void)why;
	uint32_t cur = sv_rd32(pa);
	sv_wr32(pa, (cur & ~mask) | (val & mask));
	return 0;
}
static int sv_poll_reg(uint32_t pa, uint32_t mask, uint32_t want, uint32_t ms) {
	(void)ms;
	uint32_t *s = pa_slot(pa);
	*s = (*s & ~mask) | (want & mask);
	return 0;
}
static bool sv_ahb_on(void) { return (sv_rd32(SV_GCC_AHB) & SV_CLK_OFF) == 0u; }
static int sv_bus_vote_kbps(uint64_t kbps) { g_bus_votes += (kbps ? 1 : -1); return 0; }
static int sv_rails_raise_cx(uint32_t c) { g_rail_raises++; g_last_rail_corner = c; return 0; }
static void sv_rails_restore_cx(void) {}
static int sv_tbu_vote_on(void) { g_tbu_on++; return 0; }
static void sv_tbu_vote_off(void) { g_tbu_off++; }
static void sv_ahb_hwctl_clear(void) {}
static void sv_ahb_hwctl_restore(void) {}
static int sv_gcc_on(uint32_t pa, const char *name) {
	(void)name;
	sv_wr32(pa, SV_CBCR_EN);
	return 0;
}
static int sv_rcg_set(uint32_t src, uint32_t divf, const char *why) {
	(void)why;
	sv_wr32(SV_IRIS_CFG, (src << 8) | divf);
	return 0;
}
static void delay(int us) { (void)us; }

@FUNCTIONS@

static void reset_env(const char *codename, const char *soc) {
	g_board_codename = codename;
	g_board_soc = soc;
	sv_prof = NULL;
	sv_prof_probed = false;
	sv_prof_decline_reason = NULL;
	sv_initialized = false;
	sv_kernel_on = 1;
	memset(&sv, 0, sizeof(sv));
	sv.efuse = 1;
	g_logs = g_registered = g_declines = 0;
	g_last_decline_why[0] = '\0';
	g_bus_votes = g_rail_raises = g_tbu_on = g_tbu_off = 0;
	g_last_rail_corner = 0;
	g_n_pa_regs = g_rd_count = g_wr_count = 0;
	nami_fdt_reset();
}

static void test_alpha_pll_families(void) {
	/* 1. Verify register map differences across Lucid, Fabia, Trion */
	struct nami_qcom_alpha_pll_regmap r;
	assert(!nami_qcom_alpha_pll_regs(NAMI_ALPHA_PLL_NONE, &r));
	assert(!nami_qcom_alpha_pll_regs(99u, &r));

	assert(nami_qcom_alpha_pll_regs(NAMI_ALPHA_PLL_FABIA, &r));
	assert(!r.has_cal_l && !r.has_u1);
	assert(r.config_ctl == 0x14u && r.config_ctl_u == 0x18u);
	assert(r.test_ctl == 0x1cu && r.test_ctl_u == 0x20u);
	assert(r.opmode == 0x2cu && r.frac == 0x38u);

	assert(nami_qcom_alpha_pll_regs(NAMI_ALPHA_PLL_LUCID, &r));
	assert(r.has_cal_l && r.has_u1);
	assert(r.cal_l == 0x08u && r.config_ctl == 0x18u && r.config_ctl_u1 == 0x20u);
	assert(r.test_ctl_u1 == 0x2cu && r.opmode == 0x38u && r.frac == 0x40u);

	assert(nami_qcom_alpha_pll_regs(NAMI_ALPHA_PLL_TRION, &r));
	assert(r.has_cal_l && r.has_u1 && r.opmode == 0x38u && r.frac == 0x40u);

	/* 2. Lucid enable (with efuse L=0x14 override) + already-running + disable */
	nami_profile_reset_for_test();
	nami_qcom_sm7250_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm8150_profile_init();

	const struct nami_venus_profile *p7250 = nami_venus_profile_lookup("redfin", "sm7250", NULL, 0, NULL);
	const struct nami_venus_profile *p7150 = nami_venus_profile_lookup("sunfish", "sm7150", NULL, 0, NULL);
	const struct nami_venus_profile *p8150 = nami_venus_profile_lookup("flame", "sm8150", NULL, 0, NULL);
	assert(p7250 && p7150 && p8150);

	struct mock_pll mp;
	memset(&mp, 0, sizeof(mp));
	mp.auto_lock = true;
	assert(nami_qcom_alpha_pll_enable(&p7250->pll0, &g_mock_pll_io, &mp, 0x14u, 0u, false, 100u) == 0);
	assert(mp.regs[(0x42cu + 0x04u) >> 2] == 0x14u);
	assert(mp.regs[(0x42cu + 0x08u) >> 2] == 0x44u);
	assert(mp.regs[(0x42cu + 0x18u) >> 2] == 0x20485699u);
	assert(mp.regs[(0x42cu + 0x1cu) >> 2] == 0x00002261u);
	assert(mp.regs[(0x42cu + 0x20u) >> 2] == 0x329a699cu);
	assert(mp.regs[(0x42cu + 0x2cu) >> 2] == 0x01800000u);
	assert((mp.regs[(0x42cu + 0x0cu) >> 2] & 7u) == 7u);
	assert((mp.regs[(0x42cu + 0x00u) >> 2] & (NAMI_ALPHA_PLL_OUTCTRL | NAMI_ALPHA_PLL_LOCK_DET | NAMI_ALPHA_PLL_RESET_N)) ==
	    (NAMI_ALPHA_PLL_OUTCTRL | NAMI_ALPHA_PLL_LOCK_DET | NAMI_ALPHA_PLL_RESET_N));
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == NAMI_ALPHA_PLL_OPMODE_RUN);
	/* Already running at matching L succeeds; mismatched L fails */
	assert(nami_qcom_alpha_pll_enable(&p7250->pll0, &g_mock_pll_io, &mp, 0x14u, 0u, false, 100u) == 0);
	assert(nami_qcom_alpha_pll_enable(&p7250->pll0, &g_mock_pll_io, &mp, 0x19u, 0u, false, 100u) == -EIO);
	/* Disable returns to STANDBY */
	assert(nami_qcom_alpha_pll_disable(&p7250->pll0, &g_mock_pll_io, &mp) == 0);
	assert((mp.regs[(0x42cu + 0x00u) >> 2] & NAMI_ALPHA_PLL_OUTCTRL) == 0u);
	assert((mp.regs[(0x42cu + 0x0cu) >> 2] & 7u) == 0u);
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == NAMI_ALPHA_PLL_OPMODE_STANDBY);

	/* 3. Fabia (SM7150) enable & disable: never writes CAL_L (+0x08) or Trion OPMODE (+0x38) */
	memset(&mp, 0, sizeof(mp));
	mp.auto_lock = true;
	assert(nami_qcom_alpha_pll_enable(&p7150->pll0, &g_mock_pll_io, &mp, 0u, 0u, false, 100u) == 0);
	assert(mp.regs[(0x42cu + 0x04u) >> 2] == 0x19u);
	assert(mp.regs[(0x42cu + 0x08u) >> 2] == 0u); /* Fabia has no CAL_L */
	assert(mp.regs[(0x42cu + 0x14u) >> 2] == 0x20485699u);
	assert(mp.regs[(0x42cu + 0x18u) >> 2] == 0x00002067u);
	assert(mp.regs[(0x42cu + 0x10u) >> 2] == 0x00004805u);
	assert(mp.regs[(0x42cu + 0x20u) >> 2] == 0x40000000u);
	assert(mp.regs[(0x42cu + 0x2cu) >> 2] == NAMI_ALPHA_PLL_OPMODE_RUN);
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == 0u); /* FRAC stays 0 */
	assert(nami_qcom_alpha_pll_disable(&p7150->pll0, &g_mock_pll_io, &mp) == 0);
	assert(mp.regs[(0x42cu + 0x2cu) >> 2] == NAMI_ALPHA_PLL_OPMODE_STANDBY);

	/* 4. Trion (SM8150) enable & disable: writes L=0x14, FRAC=0xd555, CAL_L=0x44, USER_U1=0xd0 */
	memset(&mp, 0, sizeof(mp));
	mp.auto_lock = true;
	assert(nami_qcom_alpha_pll_enable(&p8150->pll0, &g_mock_pll_io, &mp, 0u, 0u, false, 100u) == 0);
	assert(mp.regs[(0x42cu + 0x04u) >> 2] == 0x14u);
	assert(mp.regs[(0x42cu + 0x08u) >> 2] == 0x44u);
	assert(mp.regs[(0x42cu + 0x14u) >> 2] == 0x000000d0u);
	assert(mp.regs[(0x42cu + 0x1cu) >> 2] == 0x00002267u);
	assert(mp.regs[(0x42cu + 0x20u) >> 2] == 0x00000024u);
	assert(mp.regs[(0x42cu + 0x2cu) >> 2] == 0x00000020u);
	assert(mp.regs[(0x42cu + 0x40u) >> 2] == 0xd555u);
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == NAMI_ALPHA_PLL_OPMODE_RUN);
	assert(nami_qcom_alpha_pll_disable(&p8150->pll0, &g_mock_pll_io, &mp) == 0);
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == NAMI_ALPHA_PLL_OPMODE_STANDBY);
	assert((mp.regs[(0x42cu + 0x00u) >> 2] & NAMI_ALPHA_PLL_RESET_N) != 0u);

	/* 5. Lock timeout rolls back to STANDBY; FSM vote mode refused */
	memset(&mp, 0, sizeof(mp));
	mp.auto_lock = false;
	assert(nami_qcom_alpha_pll_enable(&p7250->pll0, &g_mock_pll_io, &mp, 0u, 0u, false, 10u) == -ETIMEDOUT);
	assert(mp.regs[(0x42cu + 0x38u) >> 2] == NAMI_ALPHA_PLL_OPMODE_STANDBY);

	memset(&mp, 0, sizeof(mp));
	mp.regs[0x42cu >> 2] = NAMI_ALPHA_PLL_VOTE_FSM_ENA;
	assert(nami_qcom_alpha_pll_in_fsm_mode(&p7250->pll0, &g_mock_pll_io, &mp));
	assert(nami_qcom_alpha_pll_enable(&p7250->pll0, &g_mock_pll_io, &mp, 0u, 0u, false, 10u) == -EIO);
}

static void test_profiles_and_venus_init(void) {
	nami_profile_reset_for_test();

	/* 1. No profiles loaded -> sweet_venus_init declines cleanly with 1 log line, 0 MMIO */
	reset_env("redfin", "sm7250");
	sweet_venus_init();
	assert(sv_kernel_on == 0 && g_registered == 0 && g_declines == 1 && g_logs == 1);
	assert(strcmp(g_last_decline_why, "no-profile") == 0);
	assert(g_rd_count == 0 && g_wr_count == 0);

	/* Register all 3 SoC profile kexts */
	nami_qcom_sm8150_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm7250_profile_init();

	/* 2. SM7250 profile data & readiness */
	const char sm7250_compat[] = "google,redfin-sm7250\0qcom,sm7250";
	const char lito_compat[] = "qcom,lito-mtp\0qcom,lito";
	struct nami_profile_info info;
	const struct nami_venus_profile *p7250 = nami_venus_profile_lookup(
	    "redfin", "sm7250", sm7250_compat, sizeof(sm7250_compat), &info);
	assert(p7250 != NULL && strcmp(info.owner, "QcomSM7250Profile") == 0);
	assert(p7250->silicon_verified == true && p7250->hfi_version == 4u && p7250->pas_id == 9u);
	assert(p7250->pll0.type == NAMI_ALPHA_PLL_LUCID && p7250->pll0.l == 0x19u);
	assert(p7250->gcc_ahb_off == 0xb004u && p7250->gcc_axi_count == 1u && p7250->gcc_axi_offs[0] == 0xb080u);
	assert(p7250->gcc_tbu_vote_off == 0x7d054u && p7250->vcc_xo_off == 0x980u);
	assert(p7250->branch_count == 7u && p7250->bcm_count == 6u && p7250->smmu_ns_sid_count == 5u);
	assert(nami_venus_profile_pll_l(p7250, 0u) == 0x19u);
	assert(nami_venus_profile_pll_l(p7250, 1u << 21) == 0x14u);
	assert(nami_venus_profile_pll_l(p7250, 1u << 27) == 0x14u);
	const char *why = NULL;
	assert(nami_venus_profile_runtime_ready(p7250, &why) && why == NULL);
	assert(nami_venus_profile_lookup("bramble", "sm7250", lito_compat, sizeof(lito_compat), NULL) == p7250);

	/* 3. SM7150 profile resolves exact Linux v6.14 data, declines safely due to unconfirmed BCMs */
	const char sm7150_compat[] = "google,sunfish\0qcom,sdmmagpie";
	const struct nami_venus_profile *p7150 = nami_venus_profile_lookup(
	    "sunfish", "sm7150", sm7150_compat, sizeof(sm7150_compat), &info);
	assert(p7150 != NULL && strcmp(info.owner, "QcomSM7150Profile") == 0);
	assert(p7150->silicon_verified == false && p7150->pll0.type == NAMI_ALPHA_PLL_FABIA);
	assert(p7150->gcc_axi_count == 1u && p7150->gcc_axi_offs[0] == 0xb01cu && p7150->gcc_tbu_vote_off == 0x7d044u);
	assert(p7150->vcc_xo_off == 0x984u && p7150->branch_count == 8u);
	assert(p7150->smmu_ns_sid_count == 4u && p7150->smmu_ns_sids[0].sid == 0x1080u && p7150->smmu_np_sid.sid == 0x1084u);
	assert(!nami_venus_profile_runtime_ready(p7150, &why) && strcmp(why, "unconfirmed-bcm") == 0);

	reset_env("sunfish", "sm7150");
	sweet_venus_init();
	assert(sv_kernel_on == 0 && g_registered == 0 && g_declines == 1 && g_logs == 1);
	assert(strcmp(g_last_decline_why, "profile-incomplete") == 0);
	assert(g_rd_count == 0 && g_wr_count == 0);

	/* 4. SM8150 profile resolves exact Linux v6.14 data, declines safely due to unconfirmed BCMs */
	const char sm8150_compat[] = "google,flame\0qcom,sm8150";
	const struct nami_venus_profile *p8150 = nami_venus_profile_lookup(
	    "flame", "sm8150", sm8150_compat, sizeof(sm8150_compat), &info);
	assert(p8150 != NULL && strcmp(info.owner, "QcomSM8150Profile") == 0);
	assert(p8150->silicon_verified == false && p8150->pll0.type == NAMI_ALPHA_PLL_TRION);
	assert(p8150->gcc_axi_count == 3u && p8150->gcc_axi_offs[0] == 0xb024u && p8150->gcc_axi_offs[2] == 0xb02cu);
	assert(p8150->gcc_tbu_vote_off == 0x7d054u && p8150->vcc_xo_off == 0x984u && p8150->branch_count == 4u);
	assert(strcmp(p8150->rpmh_rail, "mmcx.lvl") == 0 && p8150->needs_llcc_slices == true);
	assert(p8150->smmu_ns_sid_count == 4u && p8150->smmu_ns_sids[0].sid == 0x1300u);
	assert(!nami_venus_profile_runtime_ready(p8150, &why) && strcmp(why, "unconfirmed-bcm") == 0);

	reset_env("flame", "sm8150");
	sweet_venus_init();
	assert(sv_kernel_on == 0 && g_registered == 0 && g_declines == 1 && g_logs == 1);
	assert(strcmp(g_last_decline_why, "profile-incomplete") == 0);
	assert(g_rd_count == 0 && g_wr_count == 0);

	/* 5. Unknown chips, image-vs-FDT mismatch, and catch-all "*" refused */
	const char kona_compat[] = "qcom,kona";
	assert(nami_venus_profile_lookup("redfin", "sm7250", sm8150_compat, sizeof(sm8150_compat), NULL) == NULL);
	assert(nami_venus_profile_lookup("sunfish", "sm7150", sm7250_compat, sizeof(sm7250_compat), NULL) == NULL);
	assert(nami_venus_profile_lookup("oriole", "gs101", NULL, 0, NULL) == NULL);
	assert(nami_venus_profile_lookup("", "", kona_compat, sizeof(kona_compat), NULL) == NULL);

	struct nami_venus_profile wild = *p7250;
	struct nami_profile_desc wild_desc = {
	    NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	    NAMI_VENUS_PROFILE_DOMAIN, "*", "WildVenusKext",
	    NAMI_PROFILE_PRIO_FALLBACK, NAMI_PROFILE_FLAG_WILDCARD,
	    NAMI_VENUS_PROFILE_ABI_VERSION, 0u, &wild, sizeof(wild),
	};
	assert(nami_profile_register(&wild_desc) == 0);
	assert(nami_venus_profile_lookup("oriole", "gs101", NULL, 0, NULL) == NULL);

	/* 6. SM7250 binds cleanly & powers on/off using profile offsets */
	reset_env("redfin", "sm7250");
	sweet_venus_init();
	assert(sv_kernel_on == 1 && g_registered == 1 && g_declines == 0);
	assert(sv_hw_power_on() == 0);
	assert(g_bus_votes == 1 && g_rail_raises == 1 && g_last_rail_corner == 64u && g_tbu_on == 1);
	assert((*pa_slot((uint32_t)(sv_pa_gcc + 0xb080u)) & SV_CBCR_EN) != 0u);
	assert((*pa_slot((uint32_t)(sv_pa_vcc + 0x980u)) & SV_CBCR_EN) == 0u ||
	    (*pa_slot((uint32_t)(sv_pa_vcc + 0x980u)) & SV_CLK_OFF) == 0u);
	assert((*pa_slot((uint32_t)(sv_pa_vcc + 0x9ccu)) & SV_CBCR_EN) != 0u);
	assert((*pa_slot((uint32_t)(sv_pa_vcc + 0xa6cu)) & SV_CBCR_EN) != 0u);
	assert(sv_hw_power_off(false) == 0);
	assert(g_bus_votes == 0 && g_tbu_off == 1);
	assert((*pa_slot((uint32_t)(sv_pa_gcc + 0xb080u)) & SV_CBCR_EN) == 0u);

	/* 7. Synthetic complete SM7150 board override runs Fabia PLL + SM7150 clocks cleanly */
	static const struct nami_venus_bcm fake_7150_bcms[] = {
	    { "MM3", 32u, 1u, NAMI_VENUS_BCM_SCALED },
	};
	static struct nami_venus_profile sunfish_ov;
	sunfish_ov = *p7150;
	sunfish_ov.bcms = fake_7150_bcms;
	sunfish_ov.bcm_count = 1u;
	struct nami_profile_desc sunfish_ov_desc = {
	    NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	    NAMI_VENUS_PROFILE_DOMAIN, "sunfish", "TestSunfishOverride",
	    NAMI_PROFILE_PRIO_BOARD, 0u, NAMI_VENUS_PROFILE_ABI_VERSION, 0u,
	    &sunfish_ov, sizeof(sunfish_ov),
	};
	assert(nami_profile_register(&sunfish_ov_desc) == 0);
	reset_env("sunfish", "sm7150");
	sweet_venus_init();
	assert(sv_kernel_on == 1 && g_registered == 1 && g_declines == 0);
	assert(sv_hw_power_on() == 0);
	assert((*pa_slot((uint32_t)(sv_pa_gcc + 0xb01cu)) & SV_CBCR_EN) != 0u);
	assert((*pa_slot((uint32_t)(sv_pa_vcc + 0x8f4u)) & SV_CBCR_EN) != 0u);
	assert(*pa_slot((uint32_t)(sv_pa_vcc + 0x42cu + 0x2cu)) == NAMI_ALPHA_PLL_OPMODE_RUN);
	assert(sv_hw_power_off(false) == 0);
	assert((*pa_slot((uint32_t)(sv_pa_gcc + 0xb01cu)) & SV_CBCR_EN) == 0u);
}

int main(void) {
	test_alpha_pll_families();
	test_profiles_and_venus_init();
	printf("SYS-60 Step 4 video.venus profile & Alpha-PLL tests PASS\n");
	return 0;
}
"""


@unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
class TestSys60VenusProfile(unittest.TestCase):
    def test_alpha_pll_profiles_and_venus_runtime(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        cxx = shutil.which("clang++") or shutil.which("c++")
        venus_c = QCOM / "nami_venus.c"
        funcs = "\n".join([
            extract_function(venus_c, "sv_venus_profile"),
            extract_function(venus_c, "sv_core_ok"),
            extract_function(venus_c, "sv_pll_io_rd"),
            extract_function(venus_c, "sv_pll_io_wr"),
            extract_function(venus_c, "sv_pll_io_upd"),
            extract_function(venus_c, "sv_pll_io_poll"),
            "static const struct nami_qcom_alpha_pll_io sv_pll_io = {\n"
            "\t.rd = sv_pll_io_rd, .wr = sv_pll_io_wr, .upd = sv_pll_io_upd, .poll = sv_pll_io_poll,\n"
            "};\n",
            extract_function(venus_c, "sv_branch_on"),
            extract_function(venus_c, "sv_branch_off"),
            extract_function(venus_c, "sv_gdsc_on"),
            extract_function(venus_c, "sv_gdsc_off"),
            extract_function(venus_c, "sv_pll_on"),
            extract_function(venus_c, "sv_pll_off"),
            extract_function(venus_c, "sv_hw_power_off"),
            extract_function(venus_c, "sv_hw_power_on"),
            extract_function(venus_c, "sweet_venus_init"),
        ])
        src = HARNESS_C.replace("@FUNCTIONS@", funcs)

        with tempfile.TemporaryDirectory(prefix="nami-sys60-venus-") as td:
            d = Path(td)
            (d / "test_venus.c").write_text(src, encoding="utf-8")
            exe = d / "test_venus"
            r = subprocess.run(
                [
                    cc,
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-unused-function",
                    f"-I{CORE}",
                    f"-I{QCOM}",
                    f"-I{SRC / 'pexpert'}",
                    str(d / "test_venus.c"),
                    str(CORE / "nami_profile.c"),
                    str(CORE / "nami_fdt.c"),
                    str(SM7250_SRC),
                    str(SM7150_SRC),
                    str(SM8150_SRC),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("SYS-60 Step 4 video.venus profile & Alpha-PLL tests PASS", run.stdout)

            # Also verify C++20 dual-compile of both headers
            if cxx:
                cpp_src = d / "dual.cpp"
                cpp_src.write_text(
                    '#include "nami_qcom_alpha_pll.h"\n'
                    '#include "nami_venus_profile.h"\n'
                    'int main() {\n'
                    '  nami_qcom_alpha_pll_regmap rm{};\n'
                    '  return nami_qcom_alpha_pll_regs(NAMI_ALPHA_PLL_TRION, &rm) ? 0 : 1;\n'
                    '}\n',
                    encoding="utf-8",
                )
                rcpp = subprocess.run(
                    [
                        cxx,
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        f"-I{CORE}",
                        f"-I{QCOM}",
                        f"-I{SRC / 'pexpert'}",
                        str(cpp_src),
                        "-c",
                        "-o",
                        str(d / "dual.o"),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(rcpp.returncode, 0, rcpp.stderr)

    def test_kext_split_and_device_pack_selection(self) -> None:
        self.assertFalse((REPO / "kexts" / "soc" / "qcom" / "QcomCameraVenus").exists())

        venus_toml = tomllib.loads((REPO / "kexts" / "soc" / "qcom" / "QcomVenus" / "kext.toml").read_text())["kext"]
        self.assertEqual(venus_toml["name"], "QcomVenus")
        self.assertEqual(venus_toml["version"], "2.0.1")
        self.assertEqual(venus_toml["kpi_abi_version"], 2)
        self.assertEqual(venus_toml["provides"], ["nami_video_ops"])
        self.assertEqual(venus_toml["sources"], ["xnu/src/bsd/dev/nami/qcom/nami_venus.c"])

        cam_toml = tomllib.loads((REPO / "kexts" / "soc" / "qcom" / "QcomCamera" / "kext.toml").read_text())["kext"]
        self.assertEqual(cam_toml["name"], "QcomCamera")
        self.assertEqual(cam_toml["version"], "2.0.1")
        self.assertEqual(cam_toml["kpi_abi_version"], 2)
        self.assertEqual(sorted(cam_toml["provides"]), ["nami_camera_isp_ops", "nami_camera_ops"])
        self.assertEqual(
            sorted(cam_toml["sources"]),
            [
                "xnu/src/bsd/dev/nami/qcom/nami_cam.c",
                "xnu/src/bsd/dev/nami/qcom/nami_icp.c",
                "xnu/src/bsd/dev/nami/qcom/nami_ife.c",
            ],
        )

        # SM7250 packs carry BOTH QcomVenus and QcomCamera; sunfish/flame carry QcomVenus ONLY (Option A)
        for dev in ("redfin", "bramble", "barbet"):
            pack = tomllib.loads((REPO / "devices" / dev / "kexts.toml").read_text())["pack"]
            self.assertIn("QcomVenus", pack["kexts"], dev)
            self.assertIn("QcomCamera", pack["kexts"], dev)
            self.assertNotIn("QcomCameraVenus", pack["kexts"], dev)

        for dev in ("sunfish", "flame"):
            cfg = tomllib.loads((REPO / "devices" / dev / "kexts.toml").read_text())
            pack = cfg["pack"]
            self.assertIn("QcomVenus", pack["kexts"], dev)
            self.assertNotIn("QcomCamera", pack["kexts"], dev)
            self.assertNotIn("QcomCameraVenus", pack["kexts"], dev)
            missing_cats = {m["category"] for m in cfg.get("missing", [])}
            self.assertIn("soc/camera", missing_cats, dev)

    def test_no_hardcoded_sm7250_venus_constants(self) -> None:
        venus_txt = (QCOM / "nami_venus.c").read_text(encoding="utf-8")
        self.assertNotIn("nami_qcom_chip_is_sm7250", venus_txt)
        self.assertIn("nami_venus_profile.h", venus_txt)
        self.assertIn("nami_qcom_alpha_pll_enable", venus_txt)
        self.assertIn("nami_qcom_alpha_pll_disable", venus_txt)
        for tok in ("#define SV_NSID", "0x0007d054", "0x0000b080", "0x980u", "sv_branches["):
            self.assertNotIn(tok, venus_txt, f"found leftover SM7250 constant {tok} in nami_venus.c")


if __name__ == "__main__":
    unittest.main()
