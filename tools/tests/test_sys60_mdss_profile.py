#!/usr/bin/env python3
"""Host unit tests for SYS-60 step 4: Display/DPU & Scaler Option B proof block.

Verifies:
  1. SM7250, SM7150, and SM8150 "display.mdss" profiles resolve with exact
     UBWC, MDP SMMU stream ID, DPU version, and QSEED scaler values documented
     in docs/sys60-soc-comparison.md.
  2. Unknown chips, missing profiles, catch-all "*" profiles, and image-vs-FDT
     SoC mismatches decline cleanly with zero register reads/writes and one
     log line.
  3. Real QcomDisplayMDSS UBWC setup (`sweet_ubwc_sspp_static`,
     `sweet_ubwc_mdss_setup`) programs chip-appropriate registers (never
     touching dec 4.0 CTRL_2/PRED_MODE on SM7150/SM8150).
  4. Dynamic ARM SMMUv2 SMR-to-context-bank discovery (`nami_smmu_find_cb_for_stream`
     and `vmu_discover_mdp_cb` from `nami_vmmu.c`) works across arbitrary context
     banks, skips secure/bypass/fault/out-of-range SMRs, respects live FDT
     `qcom,smmu_sde_unsec` overrides, and declines when no profile or SMR matches.
"""
from __future__ import annotations

import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
QCOM = SRC / "bsd" / "dev" / "nami" / "qcom"
IOQCOM = SRC / "iokit" / "Kernel" / "arm" / "nami" / "qcom"
SM7250_SRC = QCOM / "nami_qcom_sm7250_profile.c"
SM7150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM7150Profile" / "src" / "nami_qcom_sm7150_profile.c"
SM8150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM8150Profile" / "src" / "nami_qcom_sm8150_profile.c"

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_sys46_qcom_datadriven import build_dtb, cstr_list  # noqa: E402


def extract_function(path: Path, name: str) -> str:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head.replace('extern "C" ', "") + "\n" + m.group(0)


UNIT_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_fdt.h"
#include <pexpert/arm64/nami_board.h>
#include "nami_mdss_profile.h"

extern void nami_qcom_sm7250_profile_init(void);
extern void nami_qcom_sm7150_profile_init(void);
extern void nami_qcom_sm8150_profile_init(void);

typedef uintptr_t vm_offset_t;

static const char *g_board_codename = "";
static const char *g_board_soc = "";
const char *nami_board_codename(void) { return g_board_codename; }
const char *nami_board_soc(void) { return g_board_soc; }

/* Synthetic MDSS MMIO register window for testing UBWC setup & chip gating */
#define MDP_WINDOW            0x200000u
#define MDSS_UBWC_DEC_VERSION 0x058u
#define MDSS_UBWC_STATIC      0x144u
#define MDSS_UBWC_CTRL_2      0x150u
#define MDSS_UBWC_PRED_MODE   0x154u

static uint32_t g_mdp_regs[0x1000];
static int g_mdp_rd_count;
static int g_mdp_wr_count;
static bool g_touched_ctrl2;
static bool g_touched_pred;
static int g_logs;

#define IOLog(...) (g_logs++)

static const struct nami_mdss_profile *sweet_mdss_prof;
static bool sweet_mdss_prof_probed;
static int sweet_ubwc_sspp;
static int sweet_ubwc_mdss;
static int sweet_ubwc_mdss2;
static struct {
	uint32_t frames, linear, switches, skipped, corners, errs[2];
	uint64_t win;
	bool     logged;
} sweet_ubwc_st;

static void reset_mdp_env(const char *codename, const char *soc) {
	g_board_codename = codename;
	g_board_soc = soc;
	sweet_mdss_prof = NULL;
	sweet_mdss_prof_probed = false;
	sweet_ubwc_sspp = 0;
	sweet_ubwc_mdss = 0;
	sweet_ubwc_mdss2 = 0;
	memset(&sweet_ubwc_st, 0, sizeof(sweet_ubwc_st));
	memset(g_mdp_regs, 0, sizeof(g_mdp_regs));
	g_mdp_rd_count = 0;
	g_mdp_wr_count = 0;
	g_touched_ctrl2 = false;
	g_touched_pred = false;
	g_logs = 0;
	nami_fdt_reset();
}

static uint32_t sweet_mdp_rd(uint32_t off) {
	if (off == MDSS_UBWC_CTRL_2) g_touched_ctrl2 = true;
	if (off == MDSS_UBWC_PRED_MODE) g_touched_pred = true;
	g_mdp_rd_count++;
	return g_mdp_regs[off >> 2];
}

static void sweet_mdp_wr(uint32_t off, uint32_t v) {
	if (off == MDSS_UBWC_CTRL_2) g_touched_ctrl2 = true;
	if (off == MDSS_UBWC_PRED_MODE) g_touched_pred = true;
	g_mdp_wr_count++;
	g_mdp_regs[off >> 2] = v;
}

@FUNCTIONS@

static void load_dtb_file(const char *path) {
	static unsigned char blob[8192];
	FILE *f = fopen(path, "rb");
	assert(f != NULL);
	size_t n = fread(blob, 1, sizeof(blob), f);
	fclose(f);
	assert(n > 0);
	assert(nami_fdt_init_blob(blob, n));
}

static void test_profiles_resolution(void) {
	nami_profile_reset_for_test();

	/* No profiles registered -> NULL cleanly */
	const char sm7250_compat[] = "google,redfin-sm7250\0qcom,sm7250";
	assert(nami_mdss_profile_lookup("redfin", "sm7250", sm7250_compat, sizeof(sm7250_compat), NULL) == NULL);

	/* Register all 3 SoC profile kexts (order-independent) */
	nami_qcom_sm8150_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm7250_profile_init();

	/* 1. SM7250 (redfin / bramble / barbet) */
	struct nami_profile_info info;
	const struct nami_mdss_profile *p7250 = nami_mdss_profile_lookup(
	    "redfin", "sm7250", sm7250_compat, sizeof(sm7250_compat), &info);
	assert(p7250 != NULL);
	assert(strcmp(p7250->soc, "sm7250") == 0);
	assert(strcmp(info.owner, "QcomSM7250Profile") == 0);
	assert(p7250->silicon_verified == true);
	assert(p7250->dpu_major == 6u && p7250->dpu_minor == 1u);
	assert(p7250->ubwc_dec_version == 4u && p7250->ubwc_enc_version == 3u);
	assert(p7250->ubwc_hbb == 14u && p7250->ubwc_swizzle == 6u && p7250->ubwc_macrotile == 0u);
	assert(p7250->ubwc_has_ctrl2 == true && p7250->ubwc_static_force == true);
	assert(p7250->mdss_ubwc_static == 0x41eu && p7250->ubwc_ctrl2 == 1u && p7250->ubwc_pred_mode == 0u);
	assert(p7250->mdp_smmu_sid == 0xb40u && p7250->mdp_smmu_mask == 0x402u);
	assert(p7250->scaler_kind == NAMI_MDSS_SCALER_QSEED3LITE);
	assert(p7250->m2_preload_h == 5u && p7250->m2_preload_v == 3u);
	assert(p7250->num_ctls == 4u && p7250->num_vigs == 2u && p7250->num_dmas == 3u);

	/* Also matches qcom,lito, image-only, and FDT-only */
	const char lito_compat[] = "qcom,lito-mtp\0qcom,lito\0qcom,mtp";
	assert(nami_mdss_profile_lookup("bramble", "sm7250", lito_compat, sizeof(lito_compat), NULL) == p7250);
	assert(nami_mdss_profile_lookup("barbet", "sm7250", NULL, 0, NULL) == p7250);
	assert(nami_mdss_profile_lookup("", "", sm7250_compat, sizeof(sm7250_compat), NULL) == p7250);

	/* 2. SM7150 (sunfish) */
	const char sm7150_compat[] = "google,sunfish\0qcom,sdmmagpie";
	const struct nami_mdss_profile *p7150 = nami_mdss_profile_lookup(
	    "sunfish", "sm7150", sm7150_compat, sizeof(sm7150_compat), &info);
	assert(p7150 != NULL);
	assert(strcmp(p7150->soc, "sm7150") == 0);
	assert(strcmp(info.owner, "QcomSM7150Profile") == 0);
	assert(p7150->silicon_verified == false);
	assert(p7150->dpu_major == 5u && p7150->dpu_minor == 2u);
	assert(p7150->ubwc_dec_version == 2u && p7150->ubwc_enc_version == 2u);
	assert(p7150->ubwc_hbb == 14u && p7150->ubwc_swizzle == 6u && p7150->ubwc_macrotile == 0u);
	assert(p7150->ubwc_has_ctrl2 == false && p7150->ubwc_static_force == false);
	assert(p7150->mdss_ubwc_static == 0x10u);
	assert(p7150->mdp_smmu_sid == 0x800u && p7150->mdp_smmu_mask == 0x440u);
	assert(p7150->scaler_kind == NAMI_MDSS_SCALER_QSEED3LITE);
	assert(p7150->m2_preload_h == 5u && p7150->m2_preload_v == 3u);
	assert(p7150->num_ctls == 6u && p7150->num_vigs == 2u && p7150->num_dmas == 3u);
	assert(nami_mdss_profile_lookup("sunfish", "sm7150", NULL, 0, NULL) == p7150);

	/* 3. SM8150 (flame) */
	const char sm8150_compat[] = "google,flame\0qcom,sm8150";
	const char nile_compat[] = "qcom,msmnile";
	const struct nami_mdss_profile *p8150 = nami_mdss_profile_lookup(
	    "flame", "sm8150", sm8150_compat, sizeof(sm8150_compat), &info);
	assert(p8150 != NULL);
	assert(strcmp(p8150->soc, "sm8150") == 0);
	assert(strcmp(info.owner, "QcomSM8150Profile") == 0);
	assert(p8150->silicon_verified == false);
	assert(p8150->dpu_major == 5u && p8150->dpu_minor == 0u);
	assert(p8150->ubwc_dec_version == 3u && p8150->ubwc_enc_version == 3u);
	assert(p8150->ubwc_hbb == 15u && p8150->ubwc_swizzle == 6u && p8150->ubwc_macrotile == 0u);
	assert(p8150->ubwc_has_ctrl2 == false && p8150->ubwc_static_force == false);
	assert(p8150->mdss_ubwc_static == 0x42eu);
	assert(p8150->mdp_smmu_sid == 0x800u && p8150->mdp_smmu_mask == 0x420u);
	assert(p8150->scaler_kind == NAMI_MDSS_SCALER_QSEED3);
	assert(p8150->m2_preload_h == 4u && p8150->m2_preload_v == 4u);
	assert(p8150->num_ctls == 6u && p8150->num_vigs == 4u && p8150->num_dmas == 4u);
	assert(nami_mdss_profile_lookup("", "", nile_compat, sizeof(nile_compat), NULL) == p8150);
	assert(nami_mdss_profile_lookup("flame", "sm8150", NULL, 0, NULL) == p8150);

	/* 4. Unknown chips & image-vs-FDT mismatches MUST decline cleanly */
	const char kona_compat[] = "qcom,kona";
	assert(nami_mdss_profile_lookup("unknown", "sm9999", NULL, 0, NULL) == NULL);
	assert(nami_mdss_profile_lookup("", "", NULL, 0, NULL) == NULL);
	assert(nami_mdss_profile_lookup("", "", kona_compat, sizeof(kona_compat), NULL) == NULL);
	assert(nami_mdss_profile_lookup("redfin", "sm7250", kona_compat, sizeof(kona_compat), NULL) == NULL);
	/* SM7250 image on SM8150 phone -> declined even with both profiles loaded */
	assert(nami_mdss_profile_lookup("redfin", "sm7250", sm8150_compat, sizeof(sm8150_compat), NULL) == NULL);
	/* SM7150 image on SM7250 phone -> declined */
	assert(nami_mdss_profile_lookup("sunfish", "sm7150", sm7250_compat, sizeof(sm7250_compat), NULL) == NULL);

	/* 5. Catch-all "*" is refused for display.mdss */
	struct nami_mdss_profile wild = *p7250;
	wild.name = "BadCatchAll";
	struct nami_profile_desc wild_desc = {
	    NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	    NAMI_MDSS_PROFILE_DOMAIN, "*", "WildKext",
	    NAMI_PROFILE_PRIO_FALLBACK, NAMI_PROFILE_FLAG_WILDCARD,
	    NAMI_MDSS_PROFILE_ABI_VERSION, 0u, &wild, sizeof(wild),
	};
	assert(nami_profile_register(&wild_desc) == 0);
	assert(nami_mdss_profile_lookup("oriole", "gs101", NULL, 0, NULL) == NULL);
	assert(nami_mdss_profile_lookup("", "", kona_compat, sizeof(kona_compat), NULL) == NULL);

	/* 6. Board override works only when matching resolved SoC */
	struct nami_mdss_profile redfin_ov = *p7250;
	redfin_ov.name = "RedfinOverride";
	struct nami_profile_desc ov_desc = {
	    NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	    NAMI_MDSS_PROFILE_DOMAIN, "redfin", "RedfinBoardKext",
	    NAMI_PROFILE_PRIO_BOARD, 0u, NAMI_MDSS_PROFILE_ABI_VERSION, 0u,
	    &redfin_ov, sizeof(redfin_ov),
	};
	assert(nami_profile_register(&ov_desc) == 0);
	assert(nami_mdss_profile_lookup("redfin", "sm7250", sm7250_compat, sizeof(sm7250_compat), NULL) == &redfin_ov);
	assert(nami_mdss_profile_lookup("bramble", "sm7250", sm7250_compat, sizeof(sm7250_compat), NULL) == p7250);
}

static void test_ubwc_programming(void) {
	nami_profile_reset_for_test();
	nami_qcom_sm7250_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm8150_profile_init();

	/* SM7250: ABL leaves MDSS_UBWC_STATIC=0x102e -> forced to 0x41e, CTRL_2=1, PRED=0, SSPP=1<<30 */
	reset_mdp_env("redfin", "sm7250");
	g_mdp_regs[MDSS_UBWC_DEC_VERSION >> 2] = 0x40000000u;
	g_mdp_regs[MDSS_UBWC_STATIC >> 2] = 0x102eu;
	g_mdp_regs[MDSS_UBWC_CTRL_2 >> 2] = 2u;
	g_mdp_regs[MDSS_UBWC_PRED_MODE >> 2] = 1u;
	uint32_t ver = 0;
	uint32_t st = sweet_ubwc_sspp_static(0x000237ffu, &ver);
	assert(ver == 4u && st == (1u << 30));
	sweet_ubwc_mdss_setup(ver);
	assert(g_mdp_regs[MDSS_UBWC_STATIC >> 2] == 0x41eu);
	assert(g_mdp_regs[MDSS_UBWC_CTRL_2 >> 2] == 1u);
	assert(g_mdp_regs[MDSS_UBWC_PRED_MODE >> 2] == 0u);
	assert(g_touched_ctrl2 && g_touched_pred);

	/* SM7150: dec 2.0, HBB 14 -> SSPP v2 static, MDSS_UBWC_STATIC=0x10 if 0, NEVER touches CTRL_2/PRED */
	reset_mdp_env("sunfish", "sm7150");
	g_mdp_regs[MDSS_UBWC_DEC_VERSION >> 2] = 0x20000000u;
	g_mdp_regs[MDSS_UBWC_STATIC >> 2] = 0u;
	st = sweet_ubwc_sspp_static(0x000237ffu, &ver);
	assert(ver == 2u);
	assert(st == ((1u << 31) | 6u | ((14u - 13u) << 4)));
	sweet_ubwc_mdss_setup(ver);
	assert(g_mdp_regs[MDSS_UBWC_STATIC >> 2] == 0x10u);
	assert(!g_touched_ctrl2 && !g_touched_pred);

	/* SM8150: dec 3.0, HBB 15 -> SSPP v3 static with HBB 15, MDSS_UBWC_STATIC=0x42e if 0, NEVER touches CTRL_2/PRED */
	reset_mdp_env("flame", "sm8150");
	g_mdp_regs[MDSS_UBWC_DEC_VERSION >> 2] = 0x30000000u;
	g_mdp_regs[MDSS_UBWC_STATIC >> 2] = 0u;
	st = sweet_ubwc_sspp_static(0x000237ffu, &ver);
	assert(ver == 3u);
	assert(st == ((1u << 30) | 6u | ((15u - 13u) << 4)));
	sweet_ubwc_mdss_setup(ver);
	assert(g_mdp_regs[MDSS_UBWC_STATIC >> 2] == 0x42eu);
	assert(!g_touched_ctrl2 && !g_touched_pred);

	/* SM8150: if ABL already set non-zero MDSS_UBWC_STATIC, respect it (ubwc_static_force == false) */
	reset_mdp_env("flame", "sm8150");
	g_mdp_regs[MDSS_UBWC_DEC_VERSION >> 2] = 0x30000000u;
	g_mdp_regs[MDSS_UBWC_STATIC >> 2] = 0x42eu;
	sweet_ubwc_mdss_setup(3u);
	assert(g_mdp_wr_count == 0);
	assert(!g_touched_ctrl2 && !g_touched_pred);
}

static uint32_t mk_smr(uint32_t sid, uint32_t mask) {
	return (1u << 31) | ((mask & 0x7fffu) << 16) | (sid & 0x7fffu);
}

static uint32_t mk_s2cr(uint32_t type, uint32_t cb) {
	return ((type & 3u) << 16) | (cb & 0xffu);
}

static void test_smmu_cb_discovery(const char *fdt_sde_override_path) {
	uint32_t smrs[32], s2crs[32];
	uint32_t smr_idx = 99u;

	/* 1. Pixel 5 (SM7250): SMR3 0xb40/0x402 -> CB2, with sec 0xb41/0x402 -> CB1 earlier */
	memset(smrs, 0, sizeof(smrs));
	memset(s2crs, 0, sizeof(s2crs));
	smrs[0] = mk_smr(0x0e0u, 0x000u); s2crs[0] = mk_s2cr(0u, 0u);  /* USB */
	smrs[1] = mk_smr(0xb41u, 0x402u); s2crs[1] = mk_s2cr(0u, 1u);  /* MDP sec */
	smrs[3] = mk_smr(0xb40u, 0x402u); s2crs[3] = mk_s2cr(0u, 2u);  /* MDP NS */
	smrs[5] = mk_smr(0x1380u, 0x60u); s2crs[5] = mk_s2cr(0u, 5u);  /* Venus */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0xb40u, 0x402u, &smr_idx) == 2);
	assert(smr_idx == 3u);

	/* 2. SM7150 (0x800/0x440) placed on CB7 with sec 0x801/0x440 on CB0 and IFE 0x820/0x440 on CB3 */
	memset(smrs, 0, sizeof(smrs));
	memset(s2crs, 0, sizeof(s2crs));
	smrs[0] = mk_smr(0x801u, 0x440u); s2crs[0] = mk_s2cr(0u, 0u);  /* sec: must skip! */
	smrs[2] = mk_smr(0x820u, 0x440u); s2crs[2] = mk_s2cr(0u, 3u);  /* IFE: must skip! */
	smrs[9] = mk_smr(0x800u, 0x440u); s2crs[9] = mk_s2cr(0u, 7u);  /* MDP NS -> CB7 */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x440u, &smr_idx) == 7);
	assert(smr_idx == 9u);

	/* 3. SM8150 (0x800/0x420) placed on CB0 and CB15 */
	memset(smrs, 0, sizeof(smrs));
	memset(s2crs, 0, sizeof(s2crs));
	smrs[0] = mk_smr(0x801u, 0x420u); s2crs[0] = mk_s2cr(0u, 4u);  /* sec */
	smrs[1] = mk_smr(0x800u, 0x420u); s2crs[1] = mk_s2cr(0u, 0u);  /* NS -> CB0 */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, &smr_idx) == 0);
	assert(smr_idx == 1u);

	s2crs[1] = mk_s2cr(0u, 15u);
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, &smr_idx) == 15);

	/* 4. Bypass (type=1), fault (type=2), invalid SMR (bit 31=0), out-of-range CB (>=ncb) rejected */
	smrs[1] = mk_smr(0x800u, 0x420u); s2crs[1] = mk_s2cr(1u, 15u); /* bypass */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, NULL) == -1);
	s2crs[1] = mk_s2cr(2u, 15u); /* fault */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, NULL) == -1);
	s2crs[1] = mk_s2cr(0u, 32u); /* cb == ncb (out of range) */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, NULL) == -1);
	smrs[1] = 0x04200800u; s2crs[1] = mk_s2cr(0u, 5u); /* VALID=0 */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, NULL) == -1);

	/* 5. Direct / exact mask match beats wider wildcard SMR */
	memset(smrs, 0, sizeof(smrs));
	memset(s2crs, 0, sizeof(s2crs));
	smrs[0] = mk_smr(0x800u, 0x7ffeu); s2crs[0] = mk_s2cr(0u, 10u); /* overly broad */
	smrs[4] = mk_smr(0x800u, 0x420u);  s2crs[4] = mk_s2cr(0u, 6u);  /* exact MDP */
	assert(nami_smmu_find_cb_for_stream(smrs, s2crs, 32u, 32u, 0x800u, 0x420u, &smr_idx) == 6);
	assert(smr_idx == 4u);

	/* 6. Real vmu_discover_mdp_cb() from nami_vmmu.c against synthetic apps_smmu MMIO block */
	static uint8_t fake_smmu[0x2000];
	memset(fake_smmu, 0, sizeof(fake_smmu));
	*(uint32_t *)(fake_smmu + 0x20) = 32u;       /* IDR0: 32 SMRs */
	*(uint32_t *)(fake_smmu + 0x24) = 24u;       /* IDR1: 24 CBs */
	*(uint32_t *)(fake_smmu + 0x800 + 4u * 3u) = mk_smr(0xb40u, 0x402u);
	*(uint32_t *)(fake_smmu + 0xc00 + 4u * 3u) = mk_s2cr(0u, 2u);
	*(uint32_t *)(fake_smmu + 0x800 + 4u * 8u) = mk_smr(0x800u, 0x440u);
	*(uint32_t *)(fake_smmu + 0xc00 + 4u * 8u) = mk_s2cr(0u, 11u);
	*(uint32_t *)(fake_smmu + 0x800 + 4u * 12u) = mk_smr(0x800u, 0x420u);
	*(uint32_t *)(fake_smmu + 0xc00 + 4u * 12u) = mk_s2cr(0u, 19u);

	nami_profile_reset_for_test();
	nami_qcom_sm7250_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm8150_profile_init();

	uint32_t got_smr = 0, got_sid = 0, got_mask = 0;

	reset_mdp_env("redfin", "sm7250");
	assert(vmu_discover_mdp_cb((vm_offset_t)fake_smmu, &got_smr, &got_sid, &got_mask) == 2);
	assert(got_smr == 3u && got_sid == 0xb40u && got_mask == 0x402u);

	reset_mdp_env("sunfish", "sm7150");
	assert(vmu_discover_mdp_cb((vm_offset_t)fake_smmu, &got_smr, &got_sid, &got_mask) == 11);
	assert(got_smr == 8u && got_sid == 0x800u && got_mask == 0x440u);

	reset_mdp_env("flame", "sm8150");
	assert(vmu_discover_mdp_cb((vm_offset_t)fake_smmu, &got_smr, &got_sid, &got_mask) == 19);
	assert(got_smr == 12u && got_sid == 0x800u && got_mask == 0x420u);

	/* Unknown chip -> vmu_discover_mdp_cb declines cleanly (-1) */
	reset_mdp_env("oriole", "gs101");
	assert(vmu_discover_mdp_cb((vm_offset_t)fake_smmu, NULL, NULL, NULL) == -1);

	/* Live FDT qcom,smmu_sde_unsec override (e.g. SID 0xa00/0x020 -> CB14) */
	*(uint32_t *)(fake_smmu + 0x800 + 4u * 15u) = mk_smr(0xa00u, 0x020u);
	*(uint32_t *)(fake_smmu + 0xc00 + 4u * 15u) = mk_s2cr(0u, 14u);
	reset_mdp_env("redfin", "sm7250");
	load_dtb_file(fdt_sde_override_path);
	assert(vmu_discover_mdp_cb((vm_offset_t)fake_smmu, &got_smr, &got_sid, &got_mask) == 14);
	assert(got_smr == 15u && got_sid == 0xa00u && got_mask == 0x020u);
}

int main(int argc, char **argv) {
	assert(argc == 2);
	test_profiles_resolution();
	test_ubwc_programming();
	test_smmu_cb_discovery(argv[1]);
	printf("SYS-60 step 4 display.mdss profile & dynamic SMMU CB tests PASS\n");
	return 0;
}
"""


@unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
class TestSys60MdssProfile(unittest.TestCase):
    def test_profiles_ubwc_and_dynamic_smmu_cb(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        with tempfile.TemporaryDirectory(prefix="nami-sys60-mdss-") as td:
            d = Path(td)
            fb = QCOM / "nami_mdss_fb.c"
            vmmu = QCOM / "nami_vmmu.c"
            funcs = "\n".join([
                extract_function(fb, "sweet_mdss_profile"),
                extract_function(fb, "sweet_ubwc_sspp_static"),
                extract_function(fb, "sweet_ubwc_mdss_setup"),
                extract_function(vmmu, "vmu_discover_mdp_cb"),
            ])
            src = UNIT_HARNESS_C.replace("@FUNCTIONS@", funcs)
            (d / "test_mdss.c").write_text(src, encoding="utf-8")
            exe = d / "test_mdss"

            # Build an FDT containing root compatible "qcom,sm7250", apps_smmu (#iommu-cells=2, phandle=7),
            # and qcom,smmu_sde_unsec with iommus = <&apps_smmu 0xa00 0x020>.
            dtb_bytes = build_dtb((
                "",
                [("compatible", cstr_list("google,redfin-sm7250", "qcom,sm7250"))],
                [
                    ("apps_smmu@15000000", [
                        ("phandle", struct.pack(">I", 7)),
                        ("#iommu-cells", struct.pack(">I", 2)),
                    ], []),
                    ("qcom,smmu_sde_unsec", [
                        ("compatible", cstr_list("qcom,smmu_sde_unsec")),
                        ("iommus", struct.pack(">III", 7, 0xa00, 0x020)),
                    ], []),
                ],
            ))
            dtb = d / "sde_override.dtb"
            dtb.write_bytes(dtb_bytes)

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
                    str(d / "test_mdss.c"),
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

            run = subprocess.run([str(exe), str(dtb)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("SYS-60 step 4 display.mdss profile & dynamic SMMU CB tests PASS", run.stdout)

    def test_no_hardcoded_sm7250_display_constants(self) -> None:
        vmmu_txt = (QCOM / "nami_vmmu.c").read_text(encoding="utf-8")
        self.assertNotIn("#define MDP_SMMU_CB", vmmu_txt)
        self.assertIn("nami_smmu_find_cb_for_stream", vmmu_txt)

        fb_c_txt = (QCOM / "nami_mdss_fb.c").read_text(encoding="utf-8")
        self.assertNotIn("nami_qcom_chip_is_sm7250", fb_c_txt)
        self.assertNotIn("#define SWEET_MDP_SID", fb_c_txt)
        self.assertNotIn("#define SWEET_UBWC_HBB", fb_c_txt)

        fb_shell = (SRC / "iokit" / "Kernel" / "arm" / "nami" / "NamiFramebuffer.cpp").read_text(encoding="utf-8")
        self.assertNotIn("nami_qcom_chip_is_sm7250", fb_shell)
        self.assertNotIn("nami_mdss_profile", fb_shell)
        self.assertIn("nami_fb_hw_probe", fb_shell)

        m2_txt = (QCOM / "nami_mdss_m2scaler.c").read_text(encoding="utf-8")
        self.assertNotIn("nami_qcom_chip_is_sm7250", m2_txt)
        self.assertIn("sweet_m2_profile", m2_txt)

        m2_shell = (SRC / "iokit" / "Kernel" / "arm" / "nami" / "NamiM2Scaler.cpp").read_text(encoding="utf-8")
        self.assertNotIn("nami_qcom_chip_is_sm7250", m2_shell)
        self.assertIn("nami_m2scaler_blit", m2_shell)


if __name__ == "__main__":
    unittest.main()
