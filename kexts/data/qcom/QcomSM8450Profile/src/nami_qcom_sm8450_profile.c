/*
 * nami_qcom_sm8450_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM8450 (Snapdragon 8 Gen 1 / waipio) (SYS-77 Stage 3A).
 *
 * Out-of-tree (`in_tree = false`), portable class, zero QcomSoC dependency.
 * Experimental / unverified on NamiOS silicon; all register offsets and tables
 * are grounded in upstream Linux v6.14+:
 *   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_1_sm8450.h
 *   - drivers/soc/qcom/ubwc_config.c (`sm8350_data`, shared by `qcom,sm8450`)
 *   - drivers/gpu/drm/msm/adreno/a6xx_catalog.c (`0x07030001`, `a730_hwcg`,
 *     `a730_protect_regs`, `a7xx_pwrup_reglist_regs`)
 *   - drivers/gpu/drm/msm/adreno/a6xx_gpu.c & a6xx_gmu.c (A7xx GMU v3 / UBWC / CMDQ)
 *   - drivers/clk/qcom/gpucc-sm8450.c, drivers/clk/qcom/gcc-sm8450.c
 *   - arch/arm64/boot/dts/qcom/{sm8450,pmk8350,pm8350,pm8350b,pm8350c,pm8450}.dtsi
 */
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a7xx_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_mdss_profile.h"

/* ---- Adreno 730 (SM8450 / waipio) structural hardware tables ---- */

/* Adreno 730 hardware clock gating (Linux a6xx_catalog.c a730_hwcg, 53 entries). */
static const struct nami_a7xx_reg_val sm8450_a730_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, /* RBBM_CLOCK_CNTL_SP0 */
	{ 0x00b4u, 0x02022222u }, /* RBBM_CLOCK_CNTL2_SP0 */
	{ 0x00bcu, 0x0000f3cfu }, /* RBBM_CLOCK_HYST_SP0 */
	{ 0x00b8u, 0x00000080u }, /* RBBM_CLOCK_DELAY_SP0 */
	{ 0x00c0u, 0x22222220u }, /* RBBM_CLOCK_CNTL_TP0 */
	{ 0x00c4u, 0x22222222u }, /* RBBM_CLOCK_CNTL2_TP0 */
	{ 0x00c8u, 0x22220222u }, /* RBBM_CLOCK_CNTL3_TP0 */
	{ 0x00ccu, 0x00222222u }, /* RBBM_CLOCK_CNTL4_TP0 */
	{ 0x00e0u, 0x77777777u }, /* RBBM_CLOCK_HYST_TP0 */
	{ 0x00e4u, 0x77777777u }, /* RBBM_CLOCK_HYST2_TP0 */
	{ 0x00e8u, 0x77777777u }, /* RBBM_CLOCK_HYST3_TP0 */
	{ 0x00ecu, 0x00077777u }, /* RBBM_CLOCK_HYST4_TP0 */
	{ 0x00d0u, 0x11111111u }, /* RBBM_CLOCK_DELAY_TP0 */
	{ 0x00d4u, 0x11111111u }, /* RBBM_CLOCK_DELAY2_TP0 */
	{ 0x00d8u, 0x11111111u }, /* RBBM_CLOCK_DELAY3_TP0 */
	{ 0x00dcu, 0x00011111u }, /* RBBM_CLOCK_DELAY4_TP0 */
	{ 0x010bu, 0x22222222u }, /* RBBM_CLOCK_CNTL_UCHE */
	{ 0x0110u, 0x00000004u }, /* RBBM_CLOCK_HYST_UCHE */
	{ 0x010fu, 0x00000002u }, /* RBBM_CLOCK_DELAY_UCHE */
	{ 0x00f0u, 0x22222222u }, /* RBBM_CLOCK_CNTL_RB0 */
	{ 0x00f4u, 0x01002222u }, /* RBBM_CLOCK_CNTL2_RB0 */
	{ 0x00f8u, 0x00002220u }, /* RBBM_CLOCK_CNTL_CCU0 */
	{ 0x0100u, 0x44000f00u }, /* RBBM_CLOCK_HYST_RB_CCU0 */
	{ 0x0104u, 0x25222022u }, /* RBBM_CLOCK_CNTL_RAC */
	{ 0x0105u, 0x00555555u }, /* RBBM_CLOCK_CNTL2_RAC */
	{ 0x0106u, 0x00000011u }, /* RBBM_CLOCK_DELAY_RAC */
	{ 0x0107u, 0x00440044u }, /* RBBM_CLOCK_HYST_RAC */
	{ 0x0108u, 0x04222222u }, /* RBBM_CLOCK_CNTL_TSE_RAS_RBBM */
	{ 0x0286u, 0x00000222u }, /* A7XX_RBBM_CLOCK_MODE2_GRAS */
	{ 0x0285u, 0x00222222u }, /* A7XX_RBBM_CLOCK_MODE_BV_GRAS */
	{ 0x0114u, 0x02222223u }, /* RBBM_CLOCK_MODE_GPC */
	{ 0x0111u, 0x00002222u }, /* RBBM_CLOCK_MODE_VFD */
	{ 0x0288u, 0x00222222u }, /* A7XX_RBBM_CLOCK_MODE_BV_GPC */
	{ 0x0287u, 0x00002222u }, /* A7XX_RBBM_CLOCK_MODE_BV_VFD */
	{ 0x010au, 0x00000000u }, /* RBBM_CLOCK_HYST_TSE_RAS_RBBM */
	{ 0x0116u, 0x04104004u }, /* RBBM_CLOCK_HYST_GPC */
	{ 0x0113u, 0x00000000u }, /* RBBM_CLOCK_HYST_VFD */
	{ 0x0109u, 0x00004000u }, /* RBBM_CLOCK_DELAY_TSE_RAS_RBBM */
	{ 0x0115u, 0x00000200u }, /* RBBM_CLOCK_DELAY_GPC */
	{ 0x0112u, 0x00002222u }, /* RBBM_CLOCK_DELAY_VFD */
	{ 0x011bu, 0x00002222u }, /* RBBM_CLOCK_MODE_HLSQ */
	{ 0x011cu, 0x00000000u }, /* RBBM_CLOCK_DELAY_HLSQ */
	{ 0x011du, 0x00000000u }, /* RBBM_CLOCK_HYST_HLSQ */
	{ 0x0117u, 0x00000002u }, /* RBBM_CLOCK_DELAY_HLSQ_2 */
	{ 0x0284u, 0x55555552u }, /* A7XX_RBBM_CLOCK_MODE_BV_LRZ */
	{ 0x0260u, 0x00000223u }, /* A7XX_RBBM_CLOCK_MODE_CP */
	{ 0x00aeu, 0x8aa8aa82u }, /* RBBM_CLOCK_CNTL */
	{ 0x0533u, 0x00000182u }, /* RBBM_ISDB_CNT */
	{ 0x0044u, 0x00000000u }, /* RBBM_RAC_THRESHOLD_CNT */
	{ 0x0042u, 0x00000000u }, /* RBBM_SP_HYST_CNT */
	{ 0x0118u, 0x00000222u }, /* RBBM_CLOCK_CNTL_GMU_GX */
	{ 0x0119u, 0x00000111u }, /* RBBM_CLOCK_DELAY_GMU_GX */
	{ 0x011au, 0x00000555u }, /* RBBM_CLOCK_HYST_GMU_GX */
};

/* Adreno 730 CP_PROTECT (Linux a6xx_catalog.c a730_protect_regs, 48 slots). */
static const uint32_t sm8450_a730_protect_regs[] = {
	A7_PROT_RDONLY(0x00000u, 0x04ffu), A7_PROT_RDONLY(0x0050bu, 0x0058u),
	A7_PROT_NORDWR(0x0050eu, 0x0000u), A7_PROT_NORDWR(0x00510u, 0x0000u),
	A7_PROT_NORDWR(0x00534u, 0x0000u), A7_PROT_RDONLY(0x005fbu, 0x009du),
	A7_PROT_NORDWR(0x00699u, 0x01e9u), A7_PROT_NORDWR(0x008a0u, 0x0008u),
	A7_PROT_NORDWR(0x008abu, 0x0024u), A7_PROT_NORDWR(0x008deu, 0x0001u),
	A7_PROT_RDONLY(0x008e7u, 0x014bu), A7_PROT_NORDWR(0x00900u, 0x004du),
	A7_PROT_NORDWR(0x0098du, 0x00b2u), A7_PROT_NORDWR(0x00a41u, 0x01beu),
	A7_PROT_NORDWR(0x00df0u, 0x0001u), A7_PROT_NORDWR(0x00e01u, 0x0000u),
	A7_PROT_NORDWR(0x00e07u, 0x0008u), A7_PROT_NORDWR(0x03c00u, 0x00c3u),
	A7_PROT_RDONLY(0x03cc4u, 0x1fffu), A7_PROT_NORDWR(0x08630u, 0x01cfu),
	A7_PROT_NORDWR(0x08e00u, 0x0000u), A7_PROT_NORDWR(0x08e08u, 0x0000u),
	A7_PROT_NORDWR(0x08e50u, 0x001fu), A7_PROT_NORDWR(0x08e80u, 0x0280u),
	A7_PROT_NORDWR(0x09624u, 0x01dbu), A7_PROT_NORDWR(0x09e40u, 0x0000u),
	A7_PROT_NORDWR(0x09e64u, 0x000du), A7_PROT_NORDWR(0x09e78u, 0x0187u),
	A7_PROT_NORDWR(0x0a630u, 0x01cfu), A7_PROT_NORDWR(0x0ae02u, 0x0000u),
	A7_PROT_NORDWR(0x0ae50u, 0x000fu), A7_PROT_NORDWR(0x0ae66u, 0x0003u),
	A7_PROT_NORDWR(0x0ae6fu, 0x0003u), A7_PROT_NORDWR(0x0b604u, 0x0003u),
	A7_PROT_NORDWR(0x0ec00u, 0x0fffu), A7_PROT_RDONLY(0x0fc00u, 0x1fffu),
	A7_PROT_NORDWR(0x18400u, 0x0053u), A7_PROT_RDONLY(0x18454u, 0x0004u),
	A7_PROT_NORDWR(0x18459u, 0x1fffu), A7_PROT_NORDWR(0x1a459u, 0x1fffu),
	A7_PROT_NORDWR(0x1c459u, 0x1fffu), A7_PROT_NORDWR(0x1f400u, 0x0443u),
	A7_PROT_RDONLY(0x1f844u, 0x007bu), A7_PROT_NORDWR(0x1f860u, 0x0000u),
	A7_PROT_NORDWR(0x1f878u, 0x002au),
	0u, /* CP_PROTECT_REG[45] intentionally skipped */
	0u, /* CP_PROTECT_REG[46] intentionally skipped */
	A7_PROT_NORDWR(0x1f8c0u, 0x0000u),
};

/* Adreno 7xx GMU/IFPC power-up register list (Linux a6xx_catalog.c a7xx_pwrup_reglist_regs, 17 regs). */
static const uint32_t sm8450_a7xx_pwrup_reglist_regs[] = {
	0x0e09u, /* UCHE_TRAP_BASE lo */
	0x0e0au, /* UCHE_TRAP_BASE hi */
	0x0e07u, /* UCHE_WRITE_THRU_BASE lo */
	0x0e08u, /* UCHE_WRITE_THRU_BASE hi */
	0x0e0bu, /* UCHE_GMEM_RANGE_MIN lo */
	0x0e0cu, /* UCHE_GMEM_RANGE_MIN hi */
	0x0e0du, /* UCHE_GMEM_RANGE_MAX lo */
	0x0e0eu, /* UCHE_GMEM_RANGE_MAX hi */
	0x0e17u, /* UCHE_CACHE_WAYS */
	0x0e01u, /* UCHE_MODE_CNTL */
	0x8e08u, /* RB_NC_MODE_CNTL */
	0x8e28u, /* RB_CMP_DBG_ECO_CNTL */
	0x8602u, /* A7XX_GRAS_NC_MODE_CNTL */
	0x8e50u, /* RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE */
	0x0e3au, /* UCHE_GBIF_GX_CONFIG */
	0x0e19u, /* UCHE_CLIENT_PF */
	0xb602u, /* TPL1_DBG_ECO_CNTL1 */
};

/* SM8450 GPU OPPs (Linux sm8450.dtsi gpu_opp_table, ascending Hz -> kHz). */
static const uint32_t sm8450_a730_fallback_khz[] = {
	0u, 350000u, 421000u, 492000u, 545000u, 599000u, 640000u, 734000u, 791000u, 818000u,
};
static const uint32_t sm8450_a730_fallback_lvl[] = {
	0u, A7_LVL_LOW_SVS, A7_LVL_LOW_SVS_L1, A7_LVL_SVS, A7_LVL_SVS_L0,
	A7_LVL_SVS_L1, A7_LVL_SVS_L2, A7_LVL_NOM, A7_LVL_NOM_L1, A7_LVL_TURBO,
};

static const struct nami_a7xx_profile sm8450_a730_profile = {
	NAMI_OPS_INIT(NAMI_A7XX_PROFILE_ABI_VERSION, struct nami_a7xx_profile),
	.chip_id                      = 0x07030001u,
	.chip_id_mask                 = 0xffffff00u,
	.gmu_chipid                   = 0u,          /* derived from chip_id on A730 */
	.gen7_family                  = NAMI_A7XX_GEN1,
	.hfi_version                  = 2u,
	.silicon_verified             = false,
	.pdc_in_aop                   = true,
	.has_cached_coherent          = true,        /* ADRENO_QUIRK_HAS_CACHED_COHERENT */
	.has_hw_apriv                 = true,        /* ADRENO_QUIRK_HAS_HW_APRIV */
	.has_preemption               = true,        /* ADRENO_QUIRK_PREEMPTION */
	.reserved0                    = 0u,
	.name                         = "Adreno 730",
	.sqe_fw                       = "a730_sqe.fw",
	.gmu_fw                       = "gmu_gen70000.bin",
	.zap_fw                       = "a730_zap.mdt",
	.gmem_size                    = 0x200000u,   /* SZ_2M */
	.preempt_rec_size             = 2860u * 1024u,
	.gmem_base                    = 0x00100000ull,
	.uche_trap_base               = 0x1fffffffff000ull,
	.hang_detect_cycles           = 0xcfffffu,
	.uche_cmdq_config             = 0x6690eu,
	.uche_gbif_gx_config          = 0x10240e0u,
	.rbbm_gbif_qos_cntl           = 0x2120212u,
	.rb_cmp_dbg_eco_set           = (1u << 11),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00020000u,
	.gmu_cgc_delay                = 0x00010111u,
	.gmu_cgc_hyst                 = 0x00005555u,
	.gmu_dtcm_base                = 0x10004000u,
	.gmu_icache_va                = 0x00004000u,
	.gmu_icache_size              = (16u * 1024u * 1024u) - (16u * 1024u),
	.gmu_dummy_va                 = 0x60000000u,
	.gmu_log_va                   = 0x60001000u,
	.gmu_debug_va                 = 0x60400000u,
	.gmu_debug_size               = 28u * 1024u,
	.ahb_fence_upper              = 0x32u,
	.ahb_fence_lower              = 0x8a0u,
	.gpucc = {
		/* Verified against Linux drivers/clk/qcom/gpucc-sm8450.c */
		.cx_gdscr             = 0x9108u,
		.gx_gdscr             = 0x905cu,
		.gmu_rcg              = 0x9318u,
		.ahb                  = 0x911cu,
		.cxo                  = 0x9144u,
		.cx_gmu               = 0x913cu,
		.hub_aon              = 0x93e8u,
		.hlos1_vote_smmu      = 0x7000u,
	},
	.gcc = {
		/* Verified against Linux drivers/clk/qcom/gcc-sm8450.c */
		.qmip_gpu_ahb         = 0x81008u,
		.ddrss_gpu_axi        = 0x81154u,
		.memnoc_gfx           = 0x81010u,
		.snoc_dvm_gfx         = 0x81018u,
	},
	.hwcg_regs                    = sm8450_a730_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm8450_a730_hwcg_regs) / sizeof(sm8450_a730_hwcg_regs[0])),
	.protect_slots                = 48u,
	.protect_regs                 = sm8450_a730_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm8450_a730_protect_regs) / sizeof(sm8450_a730_protect_regs[0])),
	.pwrup_reglist_count          = (uint32_t)(sizeof(sm8450_a7xx_pwrup_reglist_regs) / sizeof(sm8450_a7xx_pwrup_reglist_regs[0])),
	.pwrup_reglist_regs           = sm8450_a7xx_pwrup_reglist_regs,
	.ifpc_reglist_regs            = NULL,
	.ifpc_reglist_count           = 0u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A7_LVL_LOW_SVS,
	.fallback_gpu_khz             = sm8450_a730_fallback_khz,
	.fallback_gpu_lvl             = sm8450_a730_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm8450_a730_fallback_khz) / sizeof(sm8450_a730_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A7_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A7_HW_CAP_ALL_A7XX | A7_HW_CAP_COHERENT_DMA,
	.highest_bank_bit             = 16u,
	.ubwc_swizzle                 = 6u,
	.macrotile_mode               = 1u,
	.ubwc_enc_version             = 4u,
	.ubwc_dec_version             = 4u,
	.ubwc_bank_spread             = true,
	.reserved1                    = { 0u, 0u, 0u },
};

/*
 * Qualcomm SM8450 PMIC layout (upstream Linux pmk8350/pm8350/pm8350c/pm8350b/pm8450.dtsi):
 *   - SPMI PMIC Arbiter v7 (`arb_gen = 7`, core @ 0x0c400000, cnfg @ 0x0c42d000)
 *   - PMK8350 (SID 0): PON_HLOS @ 0x1300 (PON_PBS @ 0x0800), RTC @ 0x6100/0x6200, ADC7 @ 0x3100
 *   - PM8350  (SID 1): temp-alarm @ 0x0a00, GPIOs @ 0x8800
 *   - PM8350C (SID 2): flash LED @ 0xee00, temp-alarm @ 0x0a00
 *   - PM8350B (SID 3): charger/fuel-gauge via ADSP PMIC Glink (no legacy SMB5 MMIO)
 *   - PM8450  (SID 7): secondary power/regulator PMIC (temp-alarm @ 0x0a00, GPIOs @ 0x8800)
 */
static const struct nami_qcom_pmic_profile sm8450_pmic_profile = {
	.name              = "PMK8350+PM8350+PM8350C+PM8350B+PM8450",
	.soc               = "sm8450",
	.silicon_verified  = false,
	.spmi_ee           = 0u,
	.arb_gen           = 7u,
	.reserved0         = 0u,

	.pon_sid           = 0u,
	.pon_kpdpwr_bit    = (uint8_t)(1u << 7),
	.pon_resin_bit     = (uint8_t)(1u << 6),
	.pon_gen           = 3u,
	.pon_base          = 0x1300u,
	.pon_ps_hold_ctl   = 0x5au,
	.pon_ps_hold_ctl2  = 0x5bu,
	.pon_soft_rb_spare = 0x8fu,
	.pon_gen3_reason   = 0xc0u,
	.reserved1         = 0u,

	.rtc_sid           = 0u,
	.rtc_alarm_bit     = (uint8_t)(1u << 1),
	.rtc_rw_base       = 0x6100u,
	.rtc_alarm_base    = 0x6200u,
	.rtc_rdata0_off    = 0x48u,

	.charger_sid       = 3u,
	.bcl_sid           = 3u,
	.adc_sid           = 0u,
	.qg_sid            = NAMI_QCOM_PMIC_SID_NONE,
	.chgr_base         = 0u,
	.dcdc_base         = 0u,
	.batif_base        = 0u,
	.usb_base          = 0u,
	.dc_base           = 0u,
	.typec_base        = 0u,
	.misc_base         = 0u,
	.pdphy_base        = 0u,
	.bcl_base          = 0u,
	.adc_base          = 0x3100u,
	.qg_base           = 0u,
	.qg_sdam_base      = 0u,
	.adc_therm_ch      = 0xffu,
	.adc_vbat_ch       = 0xffu,
	.adc_vusb_ch       = 0xffu,
	.reserved2         = 0u,

	.flash_sid         = 2u,
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 1u,
	.volup_sid         = 1u,
	.flash_base        = 0xee00u,
	.temp_alarm_base   = 0x0a00u,
	.volup_base        = 0x8800u,
	.pdc_pmic_pin      = 1u,
};

/*
 * Qualcomm SM8450 MDSS / DPU 8.1 display profile (SYS-77 Stage 3A; unverified on silicon).
 * Grounded in upstream Linux dpu_8_1_sm8450.h, ubwc_config.c, and sm8450.dtsi.
 */
static const struct nami_mdss_profile sm8450_mdss_profile = {
	.name                 = "SM8450 DPU 8.1",
	.soc                  = "sm8450",
	.silicon_verified     = false,
	.dpu_major            = 8u,
	.dpu_minor            = 1u,
	.scaler_kind          = NAMI_MDSS_SCALER_QSEED3LITE,
	.ubwc_dec_version     = 4u,
	.ubwc_enc_version     = 4u,
	.ubwc_hbb             = 16u,
	.ubwc_swizzle         = 6u,
	.ubwc_macrotile       = 1u,
	.ubwc_has_ctrl2       = true,
	.ubwc_static_force    = false,
	.reserved0            = 0u,
	/* msm_mdss_setup_ubwc_dec_40: swz=6 | bank_spread(1<<3) | (16-13)<<4 | macrotile(1<<12) */
	.mdss_ubwc_static     = 0x103eu,
	.ubwc_ctrl2           = 2u,              /* dec 4.0 + enc 4.0 */
	.ubwc_pred_mode       = 1u,
	.mdp_smmu_sid         = 0x2800u,         /* sm8450.dtsi: iommus = <&apps_smmu 0x2800 0x402> */
	.mdp_smmu_mask        = 0x402u,
	.max_scaler_linewidth = 4096u,
	.m2_preload_h         = 5u,
	.m2_preload_v         = 3u,
	.num_ctls             = 6u,
	.num_vigs             = 4u,
	.num_dmas             = 4u,
	.has_dest_scaler      = true,

	/* DPU 8.1 INTF & DSC block geometry (MDP-relative; MDSS = +0x1000). */
	.intf_base_off        = 0x34000u,        /* INTF_0=0x34000, INTF_1(DSI0)=0x35000, INTF_2(DSI1)=0x36000 */
	.intf_stride          = 0x1000u,
	.dsc_base_off         = 0x80000u,        /* dce_0=0x80000, dce_1=0x81000 */
	.dsc_stride           = 0x1000u,
	.intf_tear_in_intf    = true,
	.reserved1            = { 0u, 0u, 0u },
};

static const struct nami_profile_desc sm8450_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "0x070300*",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_a730_profile,
	.data_size        = sizeof(sm8450_a730_profile),
};

static const struct nami_profile_desc sm8450_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "Adreno 730",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_a730_profile,
	.data_size        = sizeof(sm8450_a730_profile),
};

static const struct nami_profile_desc sm8450_gpu_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "sm8450",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_a730_profile,
	.data_size        = sizeof(sm8450_a730_profile),
};

static const struct nami_profile_desc sm8450_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm8450",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_pmic_profile,
	.data_size        = sizeof(sm8450_pmic_profile),
};

static const struct nami_profile_desc sm8450_pmic_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "qcom,sm8450",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_pmic_profile,
	.data_size        = sizeof(sm8450_pmic_profile),
};

static const struct nami_profile_desc sm8450_mdss_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "sm8450",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_mdss_profile,
	.data_size        = sizeof(sm8450_mdss_profile),
};

static const struct nami_profile_desc sm8450_mdss_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sm8450",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_mdss_profile,
	.data_size        = sizeof(sm8450_mdss_profile),
};

static const struct nami_profile_desc sm8450_mdss_waipio_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,waipio",
	.owner            = "QcomSM8450Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8450_mdss_profile,
	.data_size        = sizeof(sm8450_mdss_profile),
};

#ifndef KERNEL
void nami_qcom_sm8450_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm8450_profile_init(void)
{
	(void)nami_profile_register(&sm8450_gpu_chipid_desc);
	(void)nami_profile_register(&sm8450_gpu_model_desc);
	(void)nami_profile_register(&sm8450_gpu_soc_desc);
	(void)nami_profile_register(&sm8450_pmic_desc);
	(void)nami_profile_register(&sm8450_pmic_compat_desc);
	(void)nami_profile_register(&sm8450_mdss_soc_desc);
	(void)nami_profile_register(&sm8450_mdss_compat_desc);
	(void)nami_profile_register(&sm8450_mdss_waipio_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm8450-profile", nami_qcom_sm8450_profile_init);
#endif
