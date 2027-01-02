#!/usr/bin/env python3
"""Host unit tests for SYS-77 Stage 3B:
  - Standalone portable SM8550 (DPU 9.0 / Adreno 740 / SPMI v7) &
    SM8650 (DPU 10.0 / Adreno 750 / SPMI v7) pure-data profile kexts
  - QcomAdrenoA7xx@2.0.1: HFI v2 init + A7XX_HFI_BW_TABLE packet construction,
    dynamic pwrup_reglist memory-image builder (CP_PROTECT + UBWC NC_MODE),
    wrap-safe circular BR-only PM4 ringbuilder, and GEN1/GEN2/GEN3 hw_program_init
  - Metal ChipInfo <-> kernel gpu.a7xx cross-consistency for A730/A740/A750
  - Standalone kext compilation & --strict prelink against kernel.release.nami
"""
from __future__ import annotations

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
METAL_INC = REPO / "metal" / "include"

SM8450_DIR = REPO / "kexts" / "data" / "qcom" / "QcomSM8450Profile"
SM8450_TOML = SM8450_DIR / "kext.toml"
SM8450_SRC = SM8450_DIR / "src" / "nami_qcom_sm8450_profile.c"

SM8550_DIR = REPO / "kexts" / "data" / "qcom" / "QcomSM8550Profile"
SM8550_TOML = SM8550_DIR / "kext.toml"
SM8550_SRC = SM8550_DIR / "src" / "nami_qcom_sm8550_profile.c"

SM8650_DIR = REPO / "kexts" / "data" / "qcom" / "QcomSM8650Profile"
SM8650_TOML = SM8650_DIR / "kext.toml"
SM8650_SRC = SM8650_DIR / "src" / "nami_qcom_sm8650_profile.c"

A7XX_DIR = REPO / "kexts" / "soc" / "qcom" / "QcomAdrenoA7xx"
A7XX_TOML = A7XX_DIR / "kext.toml"
A7XX_HW_SRC = A7XX_DIR / "src" / "nami_a7xx_hw.c"


def _find_nodrivers_kernel() -> Path | None:
    kdir = Path.home() / "redfin27-build" / "work" / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels"
    for name in ("kernel.release.nami", "kernel.development.nami", "kernel.debug.nami"):
        p = kdir / name
        if p.is_file():
            return p
    return None


HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_mdss_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_a7xx_profile.h"
#include "nami_a7xx_hw.h"

#ifdef __cplusplus
extern "C" {
#endif
void nami_qcom_sm8450_profile_init(void);
void nami_qcom_sm8550_profile_init(void);
void nami_qcom_sm8650_profile_init(void);
#ifdef __cplusplus
}
#endif

struct mock_reg_entry {
	uint32_t reg;
	uint32_t val;
};

struct mock_mmio {
	struct mock_reg_entry gpu[512];
	uint32_t              gpu_n;
	struct mock_reg_entry gmu[64];
	uint32_t              gmu_n;
	struct mock_reg_entry cx[16];
	uint32_t              cx_n;
};

static uint32_t
mock_find(const struct mock_reg_entry *arr, uint32_t n, uint32_t reg, bool *found)
{
	for (uint32_t i = n; i > 0u; --i) {
		if (arr[i - 1u].reg == reg) {
			if (found) *found = true;
			return arr[i - 1u].val;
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

static uint32_t m_gpu_rd(void *c, uint32_t r) { struct mock_mmio *m = (struct mock_mmio *)c; return mock_find(m->gpu, m->gpu_n, r, NULL); }
static void     m_gpu_wr(void *c, uint32_t r, uint32_t v) { struct mock_mmio *m = (struct mock_mmio *)c; mock_put(m->gpu, &m->gpu_n, 512u, r, v); }
static uint32_t m_gmu_rd(void *c, uint32_t r) { struct mock_mmio *m = (struct mock_mmio *)c; return mock_find(m->gmu, m->gmu_n, r, NULL); }
static void     m_gmu_wr(void *c, uint32_t r, uint32_t v) { struct mock_mmio *m = (struct mock_mmio *)c; mock_put(m->gmu, &m->gmu_n, 64u, r, v); }
static uint32_t m_cx_rd(void *c, uint32_t r)  { struct mock_mmio *m = (struct mock_mmio *)c; return mock_find(m->cx, m->cx_n, r, NULL); }
static void     m_cx_wr(void *c, uint32_t r, uint32_t v)  { struct mock_mmio *m = (struct mock_mmio *)c; mock_put(m->cx, &m->cx_n, 16u, r, v); }
static void     m_delay(void *c, uint32_t us) { (void)c; (void)us; }

static const struct nami_a7xx_io_ops k_io = {
	.gpu_rd32 = m_gpu_rd,
	.gpu_wr32 = m_gpu_wr,
	.gmu_rd32 = m_gmu_rd,
	.gmu_wr32 = m_gmu_wr,
	.cx_rd32  = m_cx_rd,
	.cx_wr32  = m_cx_wr,
	.delay_us = m_delay,
};

static void
test_sm8550_and_sm8650_profiles(void)
{
	nami_profile_reset_for_test();
	nami_qcom_sm8450_profile_init();
	nami_qcom_sm8550_profile_init();
	nami_qcom_sm8650_profile_init();

	struct nami_profile_info pinfo;

	/* ---- SM8550 display.mdss (DPU 9.0) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	static const char sm8550_compat[] = "qcom,sm8550\0qcom,kalama";
	const struct nami_mdss_profile *mdss8550 = nami_mdss_profile_lookup(
	    NULL, "sm8550", sm8550_compat, (uint32_t)sizeof(sm8550_compat), &pinfo);
	assert(mdss8550 != NULL);
	assert(strcmp(pinfo.owner, "QcomSM8550Profile") == 0);
	assert(mdss8550->dpu_major == 9u && mdss8550->dpu_minor == 0u);
	assert(mdss8550->ubwc_dec_version == 4u && mdss8550->ubwc_enc_version == 4u);
	assert(mdss8550->ubwc_ctrl2 == 3u && mdss8550->ubwc_hbb == 16u && mdss8550->ubwc_macrotile == 1u);
	assert(mdss8550->mdp_smmu_sid == 0x1c00u && mdss8550->mdp_smmu_mask == 0x2u);
	assert(mdss8550->max_scaler_linewidth == 5120u && mdss8550->num_dmas == 6u);
	assert(nami_mdss_intf_mdss_off(mdss8550, 1u) == 0x36000u);
	assert(nami_mdss_intf_tear_intr_mdss_off(mdss8550, 1u) == 0x36800u);
	static const char kalama_compat[] = "qcom,kalama";
	assert(nami_mdss_profile_lookup(NULL, NULL, kalama_compat, (uint32_t)sizeof(kalama_compat), NULL) == mdss8550);

	/* ---- SM8550 pmic.qcom (SPMI v7 dual-bus) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *pmic8550 = nami_qcom_pmic_profile_lookup(NULL, "sm8550", &pinfo);
	assert(pmic8550 != NULL && strcmp(pinfo.owner, "QcomSM8550Profile") == 0);
	assert(pmic8550->arb_gen == 7u && pmic8550->pon_gen == 3u && pmic8550->pon_base == 0x1300u);
	assert(pmic8550->flash_sid == 1u && pmic8550->flash_base == 0xee00u);

	/* ---- SM8550 gpu.a7xx (Adreno 740 / GEN2) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_a7xx_profile *a740 = nami_a7xx_profile_lookup("0x43050a01", &pinfo);
	assert(a740 != NULL && nami_a7xx_profile_valid(a740) && nami_a7xx_profile_has_ext(a740));
	assert(strcmp(pinfo.owner, "QcomSM8550Profile") == 0);
	assert(a740->chip_id == 0x43050a01u && a740->gmu_chipid == 0x07020100u);
	assert(a740->gen7_family == NAMI_A7XX_GEN2 && a740->gmem_size == 0x300000u);
	assert(a740->gmem_base == 0x01000000ull);
	assert(a740->ubwc_enc_version == 4u && a740->ubwc_dec_version == 43u);
	assert(strcmp(a740->sqe_fw, "a740_sqe.fw") == 0);
	assert(strcmp(a740->gmu_fw, "gmu_gen70200.bin") == 0);
	assert(strcmp(a740->zap_fw, "a740_zap.mdt") == 0);
	assert(a740->hwcg_count == 54u && a740->protect_count == 48u && a740->pwrup_reglist_count == 17u);
	assert(a740->gcc.ddrss_gpu_axi == 0x71154u && a740->gpucc.cx_gdscr == 0x9108u);
	assert(a740->acv_perfmode_bit == (1u << 3) && a740->acv_perfmode_bw_kbps == 16500000u);
	assert(nami_a7xx_profile_lookup("Adreno 740", NULL) == a740);
	assert(nami_a7xx_profile_lookup("sm8550", NULL) == a740);

	/* ---- SM8650 display.mdss (DPU 10.0) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	static const char sm8650_compat[] = "qcom,sm8650\0qcom,pineapple";
	const struct nami_mdss_profile *mdss8650 = nami_mdss_profile_lookup(
	    NULL, "sm8650", sm8650_compat, (uint32_t)sizeof(sm8650_compat), &pinfo);
	assert(mdss8650 != NULL && strcmp(pinfo.owner, "QcomSM8650Profile") == 0);
	assert(mdss8650->dpu_major == 10u && mdss8650->dpu_minor == 0u);
	assert(mdss8650->ubwc_dec_version == 4u && mdss8650->ubwc_ctrl2 == 3u);
	assert(mdss8650->max_scaler_linewidth == 8192u && mdss8650->num_dmas == 6u);
	static const char pine_compat[] = "qcom,pineapple";
	assert(nami_mdss_profile_lookup(NULL, NULL, pine_compat, (uint32_t)sizeof(pine_compat), NULL) == mdss8650);

	/* ---- SM8650 pmic.qcom (SPMI v7 dual-bus) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *pmic8650 = nami_qcom_pmic_profile_lookup(NULL, "sm8650", &pinfo);
	assert(pmic8650 != NULL && strcmp(pinfo.owner, "QcomSM8650Profile") == 0);
	assert(pmic8650->arb_gen == 7u && pmic8650->pon_base == 0x1300u);

	/* ---- SM8650 gpu.a7xx (Adreno 750 / GEN3) ---- */
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_a7xx_profile *a750 = nami_a7xx_profile_lookup("0x43051401", &pinfo);
	assert(a750 != NULL && nami_a7xx_profile_valid(a750) && nami_a7xx_profile_has_ext(a750));
	assert(strcmp(pinfo.owner, "QcomSM8650Profile") == 0);
	assert(a750->chip_id == 0x43051401u && a750->gmu_chipid == 0x07090100u);
	assert(a750->gen7_family == NAMI_A7XX_GEN3 && a750->gmem_size == 0x300000u);
	assert(a750->ubwc_enc_version == 43u && a750->ubwc_dec_version == 43u);
	assert(strcmp(a750->sqe_fw, "gen70900_sqe.fw") == 0);
	assert(strcmp(a750->gmu_fw, "gmu_gen70900.bin") == 0);
	assert(strcmp(a750->zap_fw, "gen70900_zap.mbn") == 0);
	assert(a750->hwcg_regs == NULL && a750->hwcg_count == 0u);
	assert(a750->rb_cmp_dbg_eco_set == (1u << 19) && a750->tpl1_dbg_eco_cntl1 == 0x000c0700u);
	assert(a750->acv_perfmode_bit == (1u << 2) && a750->acv_perfmode_bw_kbps == 10687500u);
	assert(nami_a7xx_profile_lookup("Adreno 750", NULL) == a750);
	assert(nami_a7xx_profile_lookup("sm8650", NULL) == a750);

	/* Backwards-compat check: a Stage 3A v1-sized profile (struct_size == V1_MIN_SIZE) still validates. */
	struct nami_a7xx_profile legacy = *a740;
	legacy.struct_size = (uint32_t)NAMI_A7XX_PROFILE_V1_MIN_SIZE;
	assert(nami_a7xx_profile_valid(&legacy));
	assert(!nami_a7xx_profile_has_ext(&legacy));
}

static void
test_hfi_v2_packets(void)
{
	const struct nami_a7xx_profile *a730 = nami_a7xx_profile_lookup("0x07030001", NULL);
	const struct nami_a7xx_profile *a740 = nami_a7xx_profile_lookup("0x43050a01", NULL);
	const struct nami_a7xx_profile *a750 = nami_a7xx_profile_lookup("0x43051401", NULL);
	assert(a730 && a740 && a750);

	/* 1. HFI_H2F_MSG_INIT + distinct gmu_chipid */
	struct nami_a7xx_hfi_gmu_init_cmd init_cmd;
	uint32_t gmu_cid = 0u;
	assert(nami_a7xx_hfi_build_gmu_init(a730, 0x60400000u, 28672u, A7_HFI_BOOT_COLD, 1u, &init_cmd, &gmu_cid));
	assert(gmu_cid == 0x07030100u);
	assert(init_cmd.header == nami_a7xx_hfi_header(A7_HFI_H2F_MSG_INIT, 5u, 1u));
	assert(init_cmd.dbg_buffer_addr == 0x60400000u && init_cmd.dbg_buffer_size == 28672u && init_cmd.boot_state == 1u);

	assert(nami_a7xx_hfi_build_gmu_init(a740, 0x60400000u, 28672u, A7_HFI_BOOT_WARM, 2u, &init_cmd, &gmu_cid));
	assert(gmu_cid == 0x07020100u && init_cmd.boot_state == A7_HFI_BOOT_WARM);

	assert(nami_a7xx_hfi_build_gmu_init(a750, 0x60400000u, 28672u, A7_HFI_BOOT_COLD, 3u, &init_cmd, &gmu_cid));
	assert(gmu_cid == 0x07090100u);

	/* Invalid boot_state rejected */
	assert(!nami_a7xx_hfi_build_gmu_init(a750, 0x60400000u, 28672u, 99u, 4u, &init_cmd, &gmu_cid));

	/* 2. HFI_H2F_MSG_BW_TABLE static paths (A730 12-level vs A740/A750 single-off) */
	const struct nami_a7xx_bcm_addrs addrs = { .sh0 = 0x30000u, .mc0 = 0x30004u, .acv = 0x30008u, .cn0 = 0x3000cu };
	struct nami_a7xx_hfi_bw_table_msg bw;
	assert(sizeof(bw) == 640u); /* 160 dwords */

	assert(nami_a7xx_hfi_build_bw_table(a730, &addrs, NULL, 0u, NULL, NULL, 5u, &bw));
	assert(bw.header == nami_a7xx_hfi_header(A7_HFI_H2F_MSG_BW_TABLE, 160u, 5u));
	assert(bw.bw_level_num == 12u && bw.ddr_cmds_num == 3u && bw.ddr_wait_bitmask == 0x7u);
	assert(bw.ddr_cmds_addrs[0] == 0x30000u && bw.ddr_cmds_addrs[1] == 0x30004u && bw.ddr_cmds_addrs[2] == 0x30008u);
	assert(bw.ddr_cmds_data[0][0] == 0x40000000u && bw.ddr_cmds_data[11][1] == 0x60003fe5u);
	assert(bw.cnoc_cmds_num == 1u && bw.cnoc_wait_bitmask == 0x1u);
	assert(bw.cnoc_cmds_data[0][0] == 0x40000000u && bw.cnoc_cmds_data[1][0] == 0x60000001u);

	assert(nami_a7xx_hfi_build_bw_table(a740, &addrs, NULL, 0u, NULL, NULL, 6u, &bw));
	assert(bw.bw_level_num == 1u && bw.ddr_cmds_data[0][0] == 0x40000000u);

	/* 3. Dynamic A7xx BW table: verifies A7xx x+y voting and ACV perfmode threshold on A740 & A750 */
	const uint32_t bws[] = { 0u, 6074218u, 10687500u, 16500000u };
	const struct nami_a7xx_bcm_aux sh_aux = { .unit = 1000000u, .width = 16u, .vcd = 0u, .reserved = 0u };
	const struct nami_a7xx_bcm_aux mc_aux = { .unit = 1000000u, .width = 4u, .vcd = 1u, .reserved = 0u };

	/* A740: ACV perfmode BIT(3) only triggers at >= 16500000 kB/s (level 3) */
	assert(nami_a7xx_hfi_build_bw_table(a740, &addrs, bws, 4u, &sh_aux, &mc_aux, 7u, &bw));
	assert(bw.bw_level_num == 4u && bw.ddr_wait_bitmask == 0x7u);
	assert(bw.ddr_cmds_data[0][0] == 0x40000000u);
	/* Level 1: bw=6074218 -> peak=6074 -> both x and y = 6074 */
	assert(bw.ddr_cmds_data[1][0] == nami_a7xx_bcm_tcs_cmd(true, true, 6074u, 6074u));
	assert(bw.ddr_cmds_data[1][1] == nami_a7xx_bcm_tcs_cmd(true, true, 6074u, 6074u));
	assert(bw.ddr_cmds_data[1][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, 0u));
	assert(bw.ddr_cmds_data[2][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, 0u));
	assert(bw.ddr_cmds_data[3][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, (1u << 3)));

	/* A750: ACV perfmode BIT(2) triggers at >= 10687500 kB/s (levels 2 & 3) */
	assert(nami_a7xx_hfi_build_bw_table(a750, &addrs, bws, 4u, &sh_aux, &mc_aux, 8u, &bw));
	assert(bw.ddr_cmds_data[1][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, 0u));
	assert(bw.ddr_cmds_data[2][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, (1u << 2)));
	assert(bw.ddr_cmds_data[3][2] == nami_a7xx_bcm_tcs_cmd(true, true, 0u, (1u << 2)));

	/* Overflow level count (> 16) rejected */
	assert(!nami_a7xx_hfi_build_bw_table(a750, &addrs, bws, 17u, &sh_aux, &mc_aux, 9u, &bw));

	/* 4. GX_BW_PERF_VOTE with AB vote */
	struct nami_a7xx_hfi_gx_bw_perf_vote_cmd vote;
	assert(nami_a7xx_hfi_build_gx_bw_perf_vote(3u, 2u, 0x1234u, 10u, &vote));
	assert(vote.header == nami_a7xx_hfi_header(A7_HFI_H2F_MSG_GX_BW_PERF_VOTE, 4u, 10u));
	assert(vote.ack_type == A7_HFI_MSG_ACK && vote.freq == 3u);
	assert(vote.bw == (2u | (1u << 8) | (0x1234u << 16)));
}

static void
test_hw_init_and_dynamic_pwrup_image(void)
{
	const struct nami_a7xx_profile *a740 = nami_a7xx_profile_lookup("0x43050a01", NULL);
	const struct nami_a7xx_profile *a750 = nami_a7xx_profile_lookup("0x43051401", NULL);
	assert(a740 && a750);

	/* 1. A740 hw_program_init: 54 hwcg regs, GMEM range 16M..19M-1, GMU_GENERAL_10=0x7020100 */
	struct mock_mmio m740;
	memset(&m740, 0, sizeof(m740));
	assert(nami_a7xx_hw_program_init(a740, &k_io, &m740,
	    0x10000000ull, 0x20000000ull, 0x20010000ull, 0x20010008ull, 16384u) == 0);
	bool found = false;
	assert(mock_find(m740.gmu, m740.gmu_n, A7_REG_GMU_GENERAL_10, &found) == 0x07020100u && found);
	assert(mock_find(m740.gmu, m740.gmu_n, A7_REG_GMU_AO_CGC_MODE_CNTL, &found) == 0x00020202u && found);
	assert(mock_find(m740.gpu, m740.gpu_n, A7_REG_UCHE_GMEM_RANGE_MIN, &found) == 0x01000000u && found);
	assert(mock_find(m740.gpu, m740.gpu_n, A7_REG_UCHE_GMEM_RANGE_MAX, &found) == 0x012fffffu && found);
	assert(mock_find(m740.gpu, m740.gpu_n, 0x010cu, &found) == 0x00222222u && found); /* RBBM_CLOCK_CNTL2_UCHE */

	/* 2. A750 hw_program_init: global CGC path, BIT(19) RB_CMP_DBG_ECO, TPL1_DBG_ECO_CNTL1=0xc0700 */
	struct mock_mmio m750;
	memset(&m750, 0, sizeof(m750));
	assert(nami_a7xx_hw_program_init(a750, &k_io, &m750,
	    0x10000000ull, 0x20000000ull, 0x20010000ull, 0x20010008ull, 16384u) == 0);
	assert(mock_find(m750.gmu, m750.gmu_n, A7_REG_GMU_GENERAL_10, &found) == 0x07090100u && found);
	assert(mock_find(m750.gpu, m750.gpu_n, A7_REG_RBBM_CLOCK_CNTL_GLOBAL, &found) == 0u && found);
	assert(mock_find(m750.gpu, m750.gpu_n, A7_REG_RBBM_CGC_P2S_TRIG_CMD, &found) == 1u && found);
	assert(mock_find(m750.gpu, m750.gpu_n, A7_REG_RB_CMP_DBG_ECO_CNTL, &found) == (1u << 19) && found);
	assert(mock_find(m750.gpu, m750.gpu_n, A7_REG_TPL1_DBG_ECO_CNTL1, &found) == 0x000c0700u && found);

	/* 3. Dynamic pwrup_reglist image builder (CP_PROTECT + deduplicated UBWC NC_MODE) */
	uint8_t page[4096];
	uint32_t pairs = nami_a7xx_build_pwrup_image(a750, &k_io, &m750,
	    A7_PWRUP_F_INCLUDE_PROTECT | A7_PWRUP_F_INCLUDE_UBWC_NC, page, sizeof(page));
	/* 1 (CP_PROTECT_CNTL) + 46 (48 slots minus 2 skipped) = 47 IFPC pairs;
	 * 17 (pwrup_reglist) + 3 (TPL1_NC, SP_NC, RBBM_NC not already in pwrup_reglist) = 20 preemption pairs. */
	assert(pairs == 67u);
	struct nami_a7xx_pwrup_hdr hdr;
	memcpy(&hdr, page, sizeof(hdr));
	assert(hdr.ifpc_list_len == 47u);
	assert(hdr.preemption_list_len == 20u);
	assert(hdr.dynamic_list_len == 0u);

	const uint32_t *p32 = (const uint32_t *)(page + sizeof(hdr));
	assert(p32[0] == A7_REG_CP_PROTECT_CNTL && p32[1] == A7_CP_PROTECT_CNTL_ENABLE);
	assert(p32[46 * 2] == A7_REG_CP_PROTECT(47u) && p32[46 * 2 + 1] == A7_PROT_NORDWR(0x1f8c0u, 0x0000u));
	/* Last 3 entries in preemption_list are the deduplicated non-cached UBWC registers */
	assert(p32[(47 + 17) * 2] == A7_REG_TPL1_NC_MODE_CNTL && p32[(47 + 17) * 2 + 1] == (3u << 1));
	assert(p32[(47 + 18) * 2] == A7_REG_SP_NC_MODE_CNTL && p32[(47 + 18) * 2 + 1] == ((2u << 4) | (3u << 1)));
	assert(p32[(47 + 19) * 2] == A7_REG_RBBM_NC_MODE_CNTL && p32[(47 + 19) * 2 + 1] == 1u);

	/* Offline mode (io == NULL) still computes exact CP_PROTECT + UBWC NC + A750 TPL1 ECO */
	uint8_t page2[4096];
	uint32_t pairs2 = nami_a7xx_build_pwrup_image(a750, NULL, NULL,
	    A7_PWRUP_F_INCLUDE_PROTECT | A7_PWRUP_F_INCLUDE_UBWC_NC, page2, sizeof(page2));
	assert(pairs2 == 67u);
	const uint32_t *q32 = (const uint32_t *)(page2 + sizeof(hdr));
	assert(q32[(47 + 16) * 2] == A7_REG_TPL1_DBG_ECO_CNTL1 && q32[(47 + 16) * 2 + 1] == 0x000c0700u);

	/* Undersized buffer must cleanly fail (0 pairs, zero out-of-bounds write under ASan) */
	uint8_t tiny[64];
	assert(nami_a7xx_build_pwrup_image(a750, &k_io, &m750,
	    A7_PWRUP_F_INCLUDE_PROTECT | A7_PWRUP_F_INCLUDE_UBWC_NC, tiny, sizeof(tiny)) == 0u);
}

static void
test_circular_br_ringbuilder(void)
{
	uint32_t buf[64];
	memset(buf, 0, sizeof(buf));
	struct nami_a7xx_ring r;

	/* Non-power-of-2 or too-small rings rejected */
	assert(!nami_a7xx_ring_init(&r, buf, 48u));
	assert(!nami_a7xx_ring_init(&r, buf, 32u));
	assert(nami_a7xx_ring_init(&r, buf, 64u));
	assert(nami_a7xx_ring_free_dwords(&r, 0u) == 63u);

	/* Emit CP_ME_INIT (10 dwords) */
	uint32_t n = nami_a7xx_ring_emit_cp_init(&r, 0u, 0x0000000180001000ull);
	assert(n == 10u && r.wptr == 10u && nami_a7xx_ring_free_dwords(&r, 0u) == 53u);
	assert(buf[0] == nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u));
	assert(buf[9] == (1u << 31));

	/* Multi-IB submit with CP_EVENT_WRITE7(CACHE_FLUSH_TS) */
	const uint64_t ibs[2] = { 0x100010000ull, 0x100020000ull };
	const uint32_t dws[2] = { 32u, 16u };
	n = nami_a7xx_ring_emit_br_submit(&r, 0u, ibs, dws, 2u, 0x100090000ull, 77u, true);
	/* 2 (THREAD_CTRL) + 8 (2 IBs) + 1 (WFI) + 5 (EVENT_WRITE7) = 16 dwords */
	assert(n == 16u && r.wptr == 26u);
	assert(buf[10] == nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u));
	assert(buf[21] == nami_a7xx_pm4_type7(A7_PM4_CP_EVENT_WRITE7, 4u));
	assert(buf[22] == (A7_EVENT_CACHE_FLUSH_TS | A7_EV7_WRITE_ENABLED));
	assert(buf[25] == 77u);

	/* Advance rptr and test exact wrap-around across index 63 -> 0 (ASan/UBSan verified) */
	uint32_t rptr = 26u;
	for (uint32_t iter = 0u; iter < 5u; ++iter) {
		uint32_t prev_w = r.wptr;
		uint32_t emitted = nami_a7xx_ring_emit_br_submit(&r, rptr, ibs, dws, 1u,
		    0x100090000ull, 100u + iter, false);
		assert(emitted == 11u);
		assert(r.wptr == ((prev_w + 11u) & 63u));
		/* Verify wrapped fence_seq at (prev_w + 10) & 63 */
		assert(buf[(prev_w + 10u) & 63u] == 100u + iter);
		rptr = r.wptr;
	}

	/* Fill ring until full; overflow must cleanly return 0 without mutating wptr */
	uint32_t saved_rptr = rptr;
	while (nami_a7xx_ring_free_dwords(&r, saved_rptr) >= 11u) {
		assert(nami_a7xx_ring_emit_br_submit(&r, saved_rptr, ibs, dws, 1u, 0x1000ull, 1u, false) == 11u);
	}
	uint32_t full_wptr = r.wptr;
	assert(nami_a7xx_ring_emit_br_submit(&r, saved_rptr, ibs, dws, 1u, 0x1000ull, 2u, false) == 0u);
	assert(r.wptr == full_wptr);
}

int
main(void)
{
	test_sm8550_and_sm8650_profiles();
	test_hfi_v2_packets();
	test_hw_init_and_dynamic_pwrup_image();
	test_circular_br_ringbuilder();
	printf("sys77-stage3b-a7xx-harness: PASS\n");
	return 0;
}
"""

METAL_A7XX_CROSSCHECK_CPP = r"""
#include <cassert>
#include <cstdio>

#include "hakios-metal/a6xx.hpp"
#include "nami_profile.h"
#include "nami_a7xx_profile.h"

extern "C" {
void nami_qcom_sm8450_profile_init(void);
void nami_qcom_sm8550_profile_init(void);
void nami_qcom_sm8650_profile_init(void);
}

int main() {
    using namespace hakios::metal::a6xx;

    nami_profile_reset_for_test();
    nami_qcom_sm8450_profile_init();
    nami_qcom_sm8550_profile_init();
    nami_qcom_sm8650_profile_init();

    const uint32_t ids[] = { 0x07030001u, 0x43050a01u, 0x43051401u };
    for (uint32_t id : ids) {
        char key[16];
        std::snprintf(key, sizeof(key), "0x%08x", id);
        const struct nami_a7xx_profile *kp = nami_a7xx_profile_lookup(key, nullptr);
        const ChipInfo *mp = chipFor(id);
        assert(kp != nullptr && mp != nullptr);
        assert(mp->chipGen == 7u && isA7xx(*mp));
        assert(mp->gen == kp->gen7_family);
        assert(mp->gmemBytes == kp->gmem_size);
        assert(mp->highestBankBit == kp->highest_bank_bit);
        assert(mp->ubwcSwizzle == kp->ubwc_swizzle);
        assert(mp->macrotileMode == kp->macrotile_mode);
    }

    std::printf("Metal + kernel A7xx cross-check OK (A730, A740, A750)\n");
    return 0;
}
"""


class TestSys77Sm8550Sm8650A7xx(unittest.TestCase):
    def test_host_asan_ubsan_c11_and_cpp20(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        cxx = shutil.which("clang++") or shutil.which("c++")
        self.assertIsNotNone(cc, "C compiler required")
        with tempfile.TemporaryDirectory(prefix="sys77-stage3b-") as td:
            tdir = Path(td)
            h_c = tdir / "harness.c"
            h_c.write_text(HARNESS_C, encoding="utf-8")
            incs = [f"-I{CORE}", f"-I{QCOM}", f"-I{A7XX_DIR / 'src'}"]
            san = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]

            # 1. C11 + ASan + UBSan
            bin_c = tdir / "harness_c"
            r = subprocess.run(
                [
                    cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    *san, *incs,
                    str(h_c),
                    str(CORE / "nami_profile.c"),
                    str(SM8450_SRC),
                    str(SM8550_SRC),
                    str(SM8650_SRC),
                    str(A7XX_HW_SRC),
                    "-o", str(bin_c),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, f"C11 ASan/UBSan compile failed:\n{r.stderr}")
            run_c = subprocess.run([str(bin_c)], capture_output=True, text=True, check=False)
            self.assertEqual(run_c.returncode, 0, f"C11 ASan/UBSan harness failed:\n{run_c.stderr}")
            self.assertIn("PASS", run_c.stdout)

            # 2. C++20 Metal <-> kernel A7xx cross-consistency check
            if cxx:
                objs = []
                for idx, src in enumerate((CORE / "nami_profile.c", SM8450_SRC, SM8550_SRC, SM8650_SRC)):
                    obj = tdir / f"p{idx}.o"
                    rc = subprocess.run(
                        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *incs, "-c", str(src), "-o", str(obj)],
                        capture_output=True, text=True, check=False,
                    )
                    self.assertEqual(rc.returncode, 0, rc.stderr)
                    objs.append(str(obj))
                x_cpp = tdir / "metal_a7xx.cpp"
                x_cpp.write_text(METAL_A7XX_CROSSCHECK_CPP, encoding="utf-8")
                bin_x = tdir / "metal_a7xx"
                rx = subprocess.run(
                    [
                        cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        f"-I{METAL_INC}", *incs,
                        str(x_cpp), *objs, "-o", str(bin_x),
                    ],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(rx.returncode, 0, f"Metal/kernel A7xx C++20 compile failed:\n{rx.stderr}")
                run_x = subprocess.run([str(bin_x)], capture_output=True, text=True, check=False)
                self.assertEqual(run_x.returncode, 0, run_x.stderr)
                self.assertIn("A730, A740, A750", run_x.stdout)

    def test_kext_manifests_and_sync(self) -> None:
        for name, toml_path in (
            ("QcomSM8550Profile", SM8550_TOML),
            ("QcomSM8650Profile", SM8650_TOML),
        ):
            kd = tomllib.loads(toml_path.read_text(encoding="utf-8"))["kext"]
            self.assertEqual(kd["name"], name)
            self.assertEqual(kd["version"], "2.0.0")
            self.assertEqual(kd["kpi_abi_version"], 2)
            self.assertEqual(kd["class"], "portable")
            self.assertEqual(kd["depends"], [])
            self.assertFalse(kd["in_tree"])

        a7 = tomllib.loads(A7XX_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertEqual(a7["name"], "QcomAdrenoA7xx")
        self.assertEqual(a7["version"], "2.0.1")
        self.assertEqual(a7["kpi_abi_version"], 2)
        self.assertEqual(a7["class"], "portable")
        self.assertEqual(a7["depends"], ["QcomSoC"])
        self.assertFalse(a7["in_tree"])

    def test_standalone_kext_build_and_strict_prelink(self) -> None:
        kernel = _find_nodrivers_kernel()
        if kernel is None:
            self.skipTest("no cached xnu-nodrivers kernel present on host")
        with tempfile.TemporaryDirectory(prefix="sys77-stage3b-prelink-") as td:
            tdir = Path(td)
            kcopy = tdir / kernel.name
            shutil.copyfile(kernel, kcopy)

            cmds = [
                [sys.executable, str(TOOLS_DIR / "build-device-kexts.py"),
                 "--device", "redfin", "--only", "QcomSoC", "--out", str(tdir), "--kernel", str(kcopy)],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(SM8450_TOML), "--kernel", str(kcopy),
                 "-o", str(tdir / "QcomSM8450Profile.kext")],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(SM8550_TOML), "--kernel", str(kcopy),
                 "-o", str(tdir / "QcomSM8550Profile.kext")],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(SM8650_TOML), "--kernel", str(kcopy),
                 "-o", str(tdir / "QcomSM8650Profile.kext")],
                [sys.executable, str(TOOLS_DIR / "mk-nami-kext.py"),
                 "--kext-toml", str(A7XX_TOML), "--dep-kext", str(tdir / "QcomSoC.kext"),
                 "--kernel", str(kcopy), "-o", str(tdir / "QcomAdrenoA7xx.kext")],
                [sys.executable, str(TOOLS_DIR / "nami-kext-link.py"), "check",
                 "--kernel", str(kcopy), "--strict",
                 str(tdir / "QcomSoC.kext"),
                 str(tdir / "QcomSM8450Profile.kext"),
                 str(tdir / "QcomSM8550Profile.kext"),
                 str(tdir / "QcomSM8650Profile.kext"),
                 str(tdir / "QcomAdrenoA7xx.kext")],
            ]
            for cmd in cmds:
                r = subprocess.run(cmd, cwd=str(REPO), capture_output=True, text=True, check=False)
                self.assertEqual(r.returncode, 0, f"cmd failed: {cmd}\n{r.stdout}\n{r.stderr}")


if __name__ == "__main__":
    unittest.main()
