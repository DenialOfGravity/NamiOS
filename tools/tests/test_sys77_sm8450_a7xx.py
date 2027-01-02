#!/usr/bin/env python3
"""Host unit tests for SYS-77 Stage 3A: SM8450 / Adreno 7xx & SPMI PMIC Arbiter v7.

Verifies (host-only):
  1. SPMI PMIC Arbiter v5 vs v7 geometry & offset math (nami_spmi.h):
     - Exact v5 single-bus offsets (SM7150/SM7250/SM8150/SM8250/SM8350 unchanged).
     - Exact v7 single-bus & dual-bus (spmi0/spmi1) offsets matching Linux
       drivers/spmi/spmi-pmic-arb.c (chnl_tbl=+0x2000, per-bus cnfg owner
       table=+0x0 + 4*(apid - base_apid), obsrvr=0x8000*ee+0x20*apid,
       chnls=0x1000*apid, FEATURES/FEATURES1 split up to 1024 APIDs).
  2. QcomSM8450Profile pure-data profile kext (display.mdss DPU 8.1,
     pmic.qcom arb_gen=7, gpu.a7xx Adreno 730 NAMI_ABI_HEADER schema):
     - Runtime lookup via core/nami_profile.c under C11 & C++20.
     - Pixel 5 / A6xx keys never match gpu.a7xx.
  3. QcomAdrenoA7xx hardware helpers (nami_a7xx_hw.c):
     - Chip ID gating (accepts A730/A740/A750, rejects A6xx & A702).
     - UBWC 4.0 NC_MODE register math (including A7XX GRAS_NC_MODE_CNTL).
     - GMU v3 chipid derivation, AHB fence range, log descriptor.
     - A7xx BR-only CP_ME_INIT & BR submit PM4 packet encoders.
     - Full mock-MMIO hw_program_init + pwrup_reglist snapshot verification.
  4. Registry metadata, --all-devices --check-sync, and standalone kext build +
     --strict prelink verification against kernel.{release,development}.nami.
"""
from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO / "tools"
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
QCOM = SRC / "bsd" / "dev" / "nami" / "qcom"

SM8450_DIR = REPO / "kexts" / "data" / "qcom" / "QcomSM8450Profile"
SM8450_TOML = SM8450_DIR / "kext.toml"
SM8450_SRC = SM8450_DIR / "src" / "nami_qcom_sm8450_profile.c"

A7XX_DIR = REPO / "kexts" / "soc" / "qcom" / "QcomAdrenoA7xx"
A7XX_TOML = A7XX_DIR / "kext.toml"
A7XX_HW_SRC = A7XX_DIR / "src" / "nami_a7xx_hw.c"
A7XX_KEXT_SRC = A7XX_DIR / "src" / "nami_a7xx.c"

QC_SOC_TOML = REPO / "kexts" / "soc" / "qcom" / "QcomSoC" / "kext.toml"


def _find_nodrivers_kernel() -> Path | None:
    kdir = Path.home() / "redfin27-build" / "work" / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels"
    for name in ("kernel.release.nami", "kernel.development.nami", "kernel.debug.nami"):
        p = kdir / name
        if p.is_file():
            return p
    return None


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_spmi.h"
#include "nami_mdss_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_a7xx_profile.h"
#include "nami_a7xx_hw.h"

#ifdef __cplusplus
extern "C" {
#endif
void nami_qcom_sm8450_profile_init(void);
#ifdef __cplusplus
}
#endif

/* ---- Mock MMIO register store for A7xx init & pwrup_reglist verification ---- */
struct mock_reg_entry {
	uint32_t reg;
	uint32_t val;
};

struct mock_a7_mmio {
	struct mock_reg_entry gpu[512];
	uint32_t              gpu_n;
	struct mock_reg_entry gmu[64];
	uint32_t              gmu_n;
	struct mock_reg_entry cx[16];
	uint32_t              cx_n;
};

static uint32_t
mock_find_or_zero(const struct mock_reg_entry *arr, uint32_t n, uint32_t reg, bool *found)
{
	for (uint32_t i = n; i > 0; --i) {
		if (arr[i - 1].reg == reg) {
			if (found) *found = true;
			return arr[i - 1].val;
		}
	}
	if (found) *found = false;
	return 0u;
}

static void
mock_put(struct mock_reg_entry *arr, uint32_t *n, uint32_t cap, uint32_t reg, uint32_t val)
{
	assert(*n < cap);
	arr[*n].reg = reg;
	arr[*n].val = val;
	(*n)++;
}

static uint32_t mock_gpu_rd(void *ctx, uint32_t reg)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	return mock_find_or_zero(m->gpu, m->gpu_n, reg, NULL);
}

static void mock_gpu_wr(void *ctx, uint32_t reg, uint32_t val)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	mock_put(m->gpu, &m->gpu_n, 512u, reg, val);
}

static uint32_t mock_gmu_rd(void *ctx, uint32_t reg)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	return mock_find_or_zero(m->gmu, m->gmu_n, reg, NULL);
}

static void mock_gmu_wr(void *ctx, uint32_t reg, uint32_t val)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	mock_put(m->gmu, &m->gmu_n, 64u, reg, val);
}

static uint32_t mock_cx_rd(void *ctx, uint32_t reg)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	return mock_find_or_zero(m->cx, m->cx_n, reg, NULL);
}

static void mock_cx_wr(void *ctx, uint32_t reg, uint32_t val)
{
	struct mock_a7_mmio *m = (struct mock_a7_mmio *)ctx;
	mock_put(m->cx, &m->cx_n, 16u, reg, val);
}

static void mock_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static void
test_spmi_v5_vs_v7(void)
{
	struct nami_spmi_arb_geom g5, g7, g_bad;

	/* Unsupported hardware versions must be rejected */
	assert(!nami_spmi_arb_select(0x20010000u, 0u, &g_bad));
	assert(!nami_spmi_arb_select(0x30000000u, 5u, &g_bad));
	assert(!nami_spmi_arb_select(0u, 0u, &g_bad));
	assert(!nami_spmi_arb_select(0x50000000u, 5u, NULL));

	/* v5 geometry (SM7150/SM7250/SM8150/SM8250/SM8350 - Pixel 5 unchanged) */
	assert(nami_spmi_arb_select(0x50000000u, 5u, &g5));
	assert(g5.arb_gen == 5u);
	assert(g5.max_buses == 1u);
	assert(g5.max_apids == 512u);
	assert(g5.chnl_tbl_off == 0x900u);
	assert(g5.owner_tbl_off == 0x700u);
	assert(g5.obs_ee_stride == 0x10000u);
	assert(g5.obs_apid_stride == 0x80u);
	assert(g5.chnl_apid_stride == 0x10000u);

	uint16_t base = 0u, cnt = 0u;
	assert(nami_spmi_arb_init_bus_apids(&g5, 256u, 0u, 0u, &base, &cnt));
	assert(base == 0u && cnt == 256u);
	assert(!nami_spmi_arb_init_bus_apids(&g5, 256u, 64u, 1u, &base, &cnt)); /* v5 single bus only */
	assert(!nami_spmi_arb_init_bus_apids(&g5, 513u, 0u, 0u, &base, &cnt)); /* > 512 rejected */

	/* Pixel 5 v5 exact offsets (EE 0, APID 0x42) */
	assert(nami_spmi_arb_chnl_map_off(&g5, 0x42u) == 0x900u + 4u * 0x42u);
	assert(nami_spmi_arb_owner_off(&g5, 0u, 0x42u) == 0x700u + 4u * 0x42u);
	assert(nami_spmi_arb_obs_off(&g5, 0u, 0x42u) == 0x80u * 0x42u);
	assert(nami_spmi_arb_obs_off(&g5, 2u, 0x42u) == 0x20000u + 0x80u * 0x42u);
	assert(nami_spmi_arb_rw_off(&g5, 0x42u) == 0x420000ull);
	assert(nami_spmi_arb_irq_acc_en_off(&g5, 0x42u) == 0x420100ull);
	assert(nami_spmi_arb_irq_status_off(&g5, 0x42u) == 0x420104ull);
	assert(nami_spmi_arb_irq_clear_off(&g5, 0x42u) == 0x420108ull);

	/* v7 geometry (SM8450 / SM8550 / X1E80100) */
	assert(nami_spmi_arb_select(0x70000000u, 7u, &g7));
	assert(g7.arb_gen == 7u);
	assert(g7.max_buses == 2u);
	assert(g7.max_apids == 1024u);
	assert(g7.chnl_tbl_off == 0x2000u);
	assert(g7.owner_tbl_off == 0x0u);
	assert(g7.obs_ee_stride == 0x8000u);
	assert(g7.obs_apid_stride == 0x20u);
	assert(g7.chnl_apid_stride == 0x1000u);

	/* Profile-driven offline select (hw_version == 0) */
	struct nami_spmi_arb_geom gp7;
	assert(nami_spmi_arb_select(0u, 7u, &gp7));
	assert(gp7.arb_gen == 7u && gp7.owner_tbl_off == 0x0u && gp7.chnl_tbl_off == 0x2000u);

	/* v7 dual-bus APID partitioning: bus 0 = 300 APIDs [0..299], bus 1 = 200 APIDs [300..499] */
	uint16_t b0_base = 0u, b0_cnt = 0u, b1_base = 0u, b1_cnt = 0u;
	assert(nami_spmi_arb_init_bus_apids(&g7, 300u, 200u, 0u, &b0_base, &b0_cnt));
	assert(b0_base == 0u && b0_cnt == 300u);
	assert(nami_spmi_arb_init_bus_apids(&g7, 300u, 200u, 1u, &b1_base, &b1_cnt));
	assert(b1_base == 300u && b1_cnt == 200u);
	/* Bus 1 overflow (> 1024) and bus 2 rejected */
	assert(!nami_spmi_arb_init_bus_apids(&g7, 600u, 500u, 1u, &b1_base, &b1_cnt));
	assert(!nami_spmi_arb_init_bus_apids(&g7, 300u, 200u, 2u, &b1_base, &b1_cnt));

	/* v7 exact offsets for bus 0 (APID 0x10) and bus 1 (APID 305, base 300) */
	assert(nami_spmi_arb_chnl_map_off(&g7, 0x10u) == 0x2040u);
	assert(nami_spmi_arb_owner_off(&g7, 0u, 0x10u) == 0x40u);
	assert(nami_spmi_arb_chnl_map_off(&g7, 305u) == 0x2000u + 4u * 305u);
	/* Per-bus independent owner table indexing in Linux pmic_arb_apid_owner_v7 */
	assert(nami_spmi_arb_owner_off(&g7, 300u, 305u) == 4u * 5u);
	assert(nami_spmi_arb_obs_off(&g7, 1u, 305u) == 0x8000u + 0x20u * 305u);
	assert(nami_spmi_arb_rw_off(&g7, 305u) == 0x131000ull);
	assert(nami_spmi_arb_irq_acc_en_off(&g7, 305u) == 0x131100ull);
	assert(nami_spmi_arb_irq_status_off(&g7, 305u) == 0x131104ull);
	assert(nami_spmi_arb_irq_clear_off(&g7, 305u) == 0x131108ull);
}

static void
test_sm8450_profile_and_a7xx_hw(void)
{
	nami_profile_reset_for_test();
	nami_qcom_sm8450_profile_init();

	/* 1. display.mdss DPU 8.1 profile lookup */
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	static const char sm8450_compat[] = "qcom,sm8450\0qcom,waipio";
	const struct nami_mdss_profile *mdss = nami_mdss_profile_lookup(
	    NULL, "sm8450", sm8450_compat, (uint32_t)sizeof(sm8450_compat), &pinfo);
	assert(mdss != NULL);
	assert(strcmp(pinfo.owner, "QcomSM8450Profile") == 0);
	assert(mdss->dpu_major == 8u && mdss->dpu_minor == 1u);
	assert(mdss->intf_base_off == 0x34000u);
	assert(mdss->intf_stride == 0x1000u);
	assert(mdss->dsc_base_off == 0x80000u);
	assert(mdss->dsc_stride == 0x1000u);
	assert(mdss->intf_tear_in_intf == true);
	assert(mdss->ubwc_dec_version == 4u && mdss->ubwc_enc_version == 4u);
	assert(mdss->ubwc_hbb == 16u && mdss->ubwc_macrotile == 1u);
	assert(mdss->mdp_smmu_sid == 0x2800u);
	assert(nami_mdss_intf_off(mdss, 0u) == 0x34000u);           /* INTF_0 MDP-rel */
	assert(nami_mdss_intf_off(mdss, 1u) == 0x35000u);           /* INTF_1 DSI0 MDP-rel */
	assert(nami_mdss_intf_mdss_off(mdss, 0u) == 0x35000u);      /* INTF_0 MDSS-rel */
	assert(nami_mdss_intf_mdss_off(mdss, 1u) == 0x36000u);      /* INTF_1 DSI0 MDSS-rel */
	assert(nami_mdss_intf_tear_intr_off(mdss, 1u) == 0x35800u); /* INTF_1 TEAR MDP-rel */
	assert(nami_mdss_intf_tear_intr_mdss_off(mdss, 1u) == 0x36800u);
	assert(nami_mdss_dsc_off(mdss, 0u) == 0x80000u);
	assert(nami_mdss_dsc_mdss_off(mdss, 0u) == 0x81000u);
	assert(nami_mdss_dsc_mdss_off(mdss, 1u) == 0x82000u);
	static const char waipio_compat[] = "qcom,waipio";
	assert(nami_mdss_profile_lookup(NULL, NULL, waipio_compat, (uint32_t)sizeof(waipio_compat), NULL) == mdss);

	/* 2. pmic.qcom profile lookup (SPMI v7) */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *pmic = nami_qcom_pmic_profile_lookup(NULL, "sm8450", &pinfo);
	assert(pmic != NULL);
	assert(strcmp(pinfo.owner, "QcomSM8450Profile") == 0);
	assert(pmic->arb_gen == 7u);
	assert(pmic->pon_gen == 3u && pmic->pon_base == 0x1300u);
	assert(pmic->rtc_rw_base == 0x6100u && pmic->flash_base == 0xee00u);

	/* 3. gpu.a7xx Adreno 730 profile lookup + NAMI_ABI_HEADER validation */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_a7xx_profile *a7 = nami_a7xx_profile_lookup("0x07030001", &pinfo);
	assert(a7 != NULL);
	assert(nami_a7xx_profile_valid(a7));
	assert(a7->abi_version == NAMI_A7XX_PROFILE_ABI_VERSION);
	assert(a7->struct_size == sizeof(struct nami_a7xx_profile));
	assert(strcmp(pinfo.owner, "QcomSM8450Profile") == 0);
	assert(a7->chip_id == 0x07030001u);
	assert(a7->gen7_family == NAMI_A7XX_GEN1);
	assert(a7->gmem_size == 0x200000u);
	assert(strcmp(a7->sqe_fw, "a730_sqe.fw") == 0);
	assert(strcmp(a7->gmu_fw, "gmu_gen70000.bin") == 0);
	assert(a7->pdc_in_aop == true);
	assert(a7->has_cached_coherent == true);
	assert(a7->ubwc_enc_version == 4u && a7->ubwc_dec_version == 4u);
	assert(a7->highest_bank_bit == 16u && a7->macrotile_mode == 1u);
	assert(a7->hwcg_count == 53u);
	assert(a7->protect_count == 48u && a7->protect_slots == 48u);
	assert(a7->pwrup_reglist_count == 17u);
	assert(a7->gpucc.cx_gdscr == 0x9108u && a7->gpucc.gx_gdscr == 0x905cu);
	assert(a7->gcc.ddrss_gpu_axi == 0x81154u && a7->gcc.memnoc_gfx == 0x81010u);

	/* Alternate keys & negative A6xx/Pixel 5 gating */
	assert(nami_a7xx_profile_lookup("Adreno 730", NULL) == a7);
	assert(nami_a7xx_profile_lookup("sm8450", NULL) == a7);
	assert(nami_a7xx_profile_lookup("0x06020000", NULL) == NULL);
	assert(nami_a7xx_profile_lookup("Adreno 620", NULL) == NULL);
	assert(nami_a7xx_profile_lookup("sm7250", NULL) == NULL);

	/* 4. Chip ID gating (A730/A740/A750 accepted; A6xx & A702 rejected) */
	assert(nami_a7xx_chip_id_supported(0x07030001u));
	assert(nami_a7xx_chip_id_supported(0x43050a01u));
	assert(nami_a7xx_chip_id_supported(0x43051401u));
	assert(!nami_a7xx_chip_id_supported(0x07000200u)); /* A702 is A6xx gen1 */
	assert(!nami_a7xx_chip_id_supported(0x06020000u)); /* A620 Pixel 5 */
	assert(!nami_a7xx_chip_id_supported(0x06050002u)); /* A650 SM8250 */
	assert(!nami_a7xx_chip_id_supported(0x06060001u)); /* A660 SM8350 */
	assert(!nami_a7xx_chip_id_supported(0u));

	/* 5. GMU v3 chipid, AHB fence range, log descriptor, and UBWC NC_MODE math */
	assert(nami_a7xx_derive_gmu_chipid(a7) == 0x07030100u);
	assert(nami_a7xx_encode_ahb_fence_range(0x32u, 0x8a0u) ==
	    ((1u << 31) | (0x32u << 18) | 0x8a0u));
	assert(nami_a7xx_encode_gmu_log_desc(0x60001000u, 16384u) == 0x60001003u);

	struct nami_a7xx_ubwc_regs ubwc;
	assert(nami_a7xx_calc_ubwc_regs(a7, &ubwc));
	assert(ubwc.rb_nc_mode_cntl == ((1u << 11) | (1u << 4) | (3u << 1)));
	assert(ubwc.tpl1_nc_mode_cntl == (3u << 1));
	assert(ubwc.sp_nc_mode_cntl == ((2u << 4) | (3u << 1)));
	assert(ubwc.gras_nc_mode_cntl == (3u << 5));
	assert(ubwc.uche_mode_cntl == (3u << 21));
	assert(ubwc.rbbm_nc_mode_cntl == 1u);

	/* 6. PM4 CP_ME_INIT & BR-only submit packet framing */
	uint32_t pkts[16];
	uint32_t n = nami_a7xx_emit_cp_init(pkts, 16u, 0x0000000123456000ull);
	assert(n == 10u);
	assert(pkts[0] == nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u));
	assert(pkts[1] == A7_CP_THREAD_CONCURRENT_BIN_DISABLE);
	assert(pkts[2] == nami_a7xx_pm4_type7(A7_PM4_CP_ME_INIT, 7u));
	assert(pkts[3] == ((1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8)));
	assert(pkts[7] == 0x23456000u);
	assert(pkts[8] == 0x00000001u);
	assert(pkts[9] == (1u << 31));
	assert(nami_a7xx_emit_cp_init(pkts, 9u, 0x1000ull) == 0u);

	n = nami_a7xx_emit_br_submit(pkts, 16u, 0x100010000ull, 64u, 0x100020000ull, 42u);
	assert(n == 11u);
	assert(pkts[0] == nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u));
	assert(pkts[1] == (A7_CP_THREAD_SYNC_THREADS | A7_CP_THREAD_BR));
	assert(pkts[2] == nami_a7xx_pm4_type7(A7_PM4_CP_INDIRECT_BUFFER, 3u));
	assert(pkts[5] == 64u);
	assert(pkts[6] == nami_a7xx_pm4_type7(A7_PM4_CP_WAIT_FOR_IDLE, 0u));
	assert(pkts[7] == nami_a7xx_pm4_type7(A7_PM4_CP_MEM_WRITE, 3u));
	assert(pkts[10] == 42u);

	/* 7. Full mock-MMIO A7xx hw_program_init + pwrup_reglist snapshot */
	struct mock_a7_mmio mmio;
	memset(&mmio, 0, sizeof(mmio));
	const struct nami_a7xx_io_ops io = {
		.gpu_rd32 = mock_gpu_rd,
		.gpu_wr32 = mock_gpu_wr,
		.gmu_rd32 = mock_gmu_rd,
		.gmu_wr32 = mock_gmu_wr,
		.cx_rd32  = mock_cx_rd,
		.cx_wr32  = mock_cx_wr,
		.delay_us = mock_delay,
	};
	assert(nami_a7xx_hw_program_init(a7, &io, &mmio,
	    0x10000000ull, 0x20000000ull, 0x20010000ull, 0x20010008ull, 16384u) == 0);

	bool found = false;
	assert(mock_find_or_zero(mmio.cx, mmio.cx_n, A7_REG_CX_MISC_TCM_RET_CNTL, &found) == 1u && found);
	assert(mock_find_or_zero(mmio.gmu, mmio.gmu_n, A7_REG_GMU_GENERAL_10, &found) == 0x07030100u && found);
	assert(mock_find_or_zero(mmio.gmu, mmio.gmu_n, A7_REG_GMU_GENERAL_8, &found) == 0x60001003u && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_GRAS_NC_MODE_CNTL, &found) == 0x60u && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_UCHE_CMDQ_CONFIG, &found) == 0x6690eu && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_UCHE_GBIF_GX_CONFIG, &found) == 0x10240e0u && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_RBBM_INTERFACE_HANG_INT_CNTL, &found) ==
	    ((1u << 30) | 0xcfffffu) && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_APRIV_CNTL, &found) == A7_CP_BR_APRIV_MASK && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_BV_APRIV_CNTL, &found) == A7_CP_APRIV_MASK && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_LPAC_APRIV_CNTL, &found) == A7_CP_APRIV_MASK && found);
	/* Slots 45 & 46 intentionally untouched; slot 47 programmed */
	(void)mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_PROTECT(45u), &found);
	assert(!found);
	(void)mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_PROTECT(46u), &found);
	assert(!found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_PROTECT(47u), &found) ==
	    A7_PROT_NORDWR(0x1f8c0u, 0x0000u) && found);
	assert(mock_find_or_zero(mmio.gpu, mmio.gpu_n, A7_REG_CP_SQE_CNTL, &found) == 1u && found);

	/* Build pwrup_reglist from live mock GPU register state and verify snapshot */
	struct nami_a7xx_cpu_gpu_lock pwrup;
	uint32_t pairs = nami_a7xx_build_pwrup_reglist(a7, &io, &mmio, &pwrup);
	assert(pairs == 17u);
	assert(pwrup.ifpc_list_len == 0u);
	assert(pwrup.preemption_list_len == 17u);
	assert(pwrup.dynamic_list_len == 0u);
	const uint32_t *r32 = (const uint32_t *)&pwrup.regs[0];
	/* Entry 12 is A7_REG_GRAS_NC_MODE_CNTL (0x8602) == 0x60 */
	assert(r32[12 * 2] == A7_REG_GRAS_NC_MODE_CNTL);
	assert(r32[12 * 2 + 1] == 0x60u);
	/* Entry 14 is A7_REG_UCHE_GBIF_GX_CONFIG (0x0e3a) == 0x10240e0 */
	assert(r32[14 * 2] == A7_REG_UCHE_GBIF_GX_CONFIG);
	assert(r32[14 * 2 + 1] == 0x10240e0u);
}

int
main(void)
{
	test_spmi_v5_vs_v7();
	test_sm8450_profile_and_a7xx_hw();
	printf("sys77-sm8450-a7xx-harness: PASS\n");
	return 0;
}
"""


class TestSys77Sm8450A7xx(unittest.TestCase):
    def test_host_c11_and_cpp20_harness(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        cxx = shutil.which("clang++") or shutil.which("c++")
        self.assertIsNotNone(cc, "C compiler required")
        with tempfile.TemporaryDirectory(prefix="sys77-a7xx-") as td:
            tdir = Path(td)
            h_c = tdir / "harness.c"
            h_c.write_text(HARNESS_C, encoding="utf-8")
            incs = [
                f"-I{CORE}",
                f"-I{QCOM}",
                f"-I{A7XX_DIR / 'src'}",
            ]
            # 1. C11 compile + run
            bin_c = tdir / "harness_c"
            res = subprocess.run(
                [
                    cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                    *incs,
                    str(h_c),
                    str(CORE / "nami_profile.c"),
                    str(SM8450_SRC),
                    str(A7XX_HW_SRC),
                    "-o", str(bin_c),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, f"C11 compile failed:\n{res.stderr}")
            run_c = subprocess.run([str(bin_c)], capture_output=True, text=True, check=False)
            self.assertEqual(run_c.returncode, 0, f"C11 harness failed:\n{run_c.stderr}")
            self.assertIn("PASS", run_c.stdout)

            # 2. C++20 header compatibility check
            if cxx:
                obj_prof = tdir / "profile.o"
                obj_sm = tdir / "sm8450.o"
                obj_hw = tdir / "a7xx_hw.o"
                for src, obj in (
                    (CORE / "nami_profile.c", obj_prof),
                    (SM8450_SRC, obj_sm),
                    (A7XX_HW_SRC, obj_hw),
                ):
                    r = subprocess.run([cc, "-std=c11", "-c", *incs, str(src), "-o", str(obj)],
                                       capture_output=True, text=True, check=False)
                    self.assertEqual(r.returncode, 0, r.stderr)
                h_cpp = tdir / "harness.cpp"
                h_cpp.write_text(HARNESS_C, encoding="utf-8")
                bin_cpp = tdir / "harness_cpp"
                r2 = subprocess.run(
                    [cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", *incs,
                     str(h_cpp), str(obj_prof), str(obj_sm), str(obj_hw), "-o", str(bin_cpp)],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(r2.returncode, 0, f"C++20 compile failed:\n{r2.stderr}")
                run_cpp = subprocess.run([str(bin_cpp)], capture_output=True, text=True, check=False)
                self.assertEqual(run_cpp.returncode, 0, f"C++20 harness failed:\n{run_cpp.stderr}")
                self.assertIn("PASS", run_cpp.stdout)

    def test_kext_manifests_and_sync(self) -> None:
        sm = tomllib.loads(SM8450_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertEqual(sm["name"], "QcomSM8450Profile")
        self.assertEqual(sm["version"], "2.0.0")
        self.assertEqual(sm["kpi_abi_version"], 2)
        self.assertEqual(sm["class"], "portable")
        self.assertEqual(sm["depends"], [])
        self.assertFalse(sm["in_tree"])

        a7 = tomllib.loads(A7XX_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertEqual(a7["name"], "QcomAdrenoA7xx")
        self.assertEqual(a7["version"], "2.0.1")
        self.assertEqual(a7["kpi_abi_version"], 2)
        self.assertEqual(a7["class"], "portable")
        self.assertEqual(a7["depends"], ["QcomSoC"])
        self.assertFalse(a7["in_tree"])
        self.assertIn("nami_gpu_accel_ops", a7["provides"])
        self.assertIn("nami_gpu_caps", a7["provides"])
        self.assertIn("nami_gpu_surface_ops", a7["provides"])

        soc = tomllib.loads(QC_SOC_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertEqual(soc["version"], "2.1.2")

        res = subprocess.run(
            [sys.executable, str(TOOLS_DIR / "build-device-kexts.py"), "--all-devices", "--check-sync"],
            cwd=str(REPO), capture_output=True, text=True, check=False,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_standalone_kext_build_and_strict_prelink(self) -> None:
        kernel = _find_nodrivers_kernel()
        if kernel is None:
            self.skipTest("no cached xnu-nodrivers kernel present on host")
        with tempfile.TemporaryDirectory(prefix="sys77-prelink-") as td:
            tdir = Path(td)
            # Snapshot kernel so sibling builds cannot race with us.
            kcopy = tdir / kernel.name
            shutil.copyfile(kernel, kcopy)

            # Build QcomSoC, QcomSM8450Profile, QcomAdrenoA7xx
            cmds = [
                [sys.executable, str(TOOLS_DIR / "build-device-kexts.py"),
                 "--device", "redfin", "--only", "QcomSoC", "--out", str(tdir), "--kernel", str(kcopy)],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(SM8450_TOML), "--kernel", str(kcopy),
                 "-o", str(tdir / "QcomSM8450Profile.kext")],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(A7XX_TOML), "--dep-kext", str(tdir / "QcomSoC.kext"),
                 "--kernel", str(kcopy), "-o", str(tdir / "QcomAdrenoA7xx.kext")],
                [sys.executable, str(TOOLS_DIR / "nami-kext-link.py"), "check",
                 "--kernel", str(kcopy), "--strict",
                 str(tdir / "QcomSoC.kext"),
                 str(tdir / "QcomSM8450Profile.kext"),
                 str(tdir / "QcomAdrenoA7xx.kext")],
            ]
            for cmd in cmds:
                r = subprocess.run(cmd, cwd=str(REPO), capture_output=True, text=True, check=False)
                self.assertEqual(r.returncode, 0, f"cmd failed: {cmd}\n{r.stdout}\n{r.stderr}")


if __name__ == "__main__":
    unittest.main()
