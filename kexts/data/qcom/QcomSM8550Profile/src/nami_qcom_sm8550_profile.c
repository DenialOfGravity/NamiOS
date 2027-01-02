/*
 * nami_qcom_sm8550_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM8550 (Snapdragon 8 Gen 2 / kalama) (SYS-77 Stage 3B).
 *
 * Out-of-tree (`in_tree = false`), portable class, zero QcomSoC dependency.
 * Experimental / unverified on NamiOS silicon; all register offsets and tables
 * are grounded in upstream Linux v6.14:
 *   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_9_0_sm8550.h
 *   - drivers/gpu/drm/msm/msm_mdss.c (`sm8550_data`: UBWC enc 4.0 / dec 4.3, HBB 16, mode 1)
 *   - drivers/gpu/drm/msm/adreno/a6xx_catalog.c (`0x43050a01`, `a740_hwcg`,
 *     `a730_protect_regs`, `a7xx_pwrup_reglist_regs`, `gmu_chipid = 0x7020100`)
 *   - drivers/gpu/drm/msm/adreno/a6xx_gpu.c & a6xx_gmu.c (A7xx GEN2 / UBWC / BCMs)
 *   - drivers/clk/qcom/gpucc-sm8550.c, drivers/clk/qcom/gcc-sm8550.c
 *   - arch/arm64/boot/dts/qcom/{sm8550,pmk8550,pm8550,pm8550b,pm8550ve,pm8550vs}.dtsi
 */
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a7xx_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_mdss_profile.h"

/* ---- Adreno 740 (SM8550 / kalama) structural hardware tables ---- */

/* Adreno 740 hardware clock gating (Linux v6.14 a6xx_catalog.c a740_hwcg, 54 entries). */
static const struct nami_a7xx_reg_val sm8550_a740_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, /* RBBM_CLOCK_CNTL_SP0 */
	{ 0x00b4u, 0x22022222u }, /* RBBM_CLOCK_CNTL2_SP0 */
	{ 0x00bcu, 0x003cf3cfu }, /* RBBM_CLOCK_HYST_SP0 */
	{ 0x00b8u, 0x00000080u }, /* RBBM_CLOCK_DELAY_SP0 */
	{ 0x00c0u, 0x22222220u }, /* RBBM_CLOCK_CNTL_TP0 */
	{ 0x00c4u, 0x22222222u }, /* RBBM_CLOCK_CNTL2_TP0 */
	{ 0x00c8u, 0x22222222u }, /* RBBM_CLOCK_CNTL3_TP0 */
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
	{ 0x010cu, 0x00222222u }, /* RBBM_CLOCK_CNTL2_UCHE */
	{ 0x0110u, 0x00000444u }, /* RBBM_CLOCK_HYST_UCHE */
	{ 0x010fu, 0x00000222u }, /* RBBM_CLOCK_DELAY_UCHE */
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
	{ 0x0111u, 0x00222222u }, /* RBBM_CLOCK_MODE_VFD */
	{ 0x0288u, 0x00222222u }, /* A7XX_RBBM_CLOCK_MODE_BV_GPC */
	{ 0x0287u, 0x00002222u }, /* A7XX_RBBM_CLOCK_MODE_BV_VFD */
	{ 0x010au, 0x00000000u }, /* RBBM_CLOCK_HYST_TSE_RAS_RBBM */
	{ 0x0116u, 0x04104004u }, /* RBBM_CLOCK_HYST_GPC */
	{ 0x0113u, 0x00000000u }, /* RBBM_CLOCK_HYST_VFD */
	{ 0x0109u, 0x00000000u }, /* RBBM_CLOCK_DELAY_TSE_RAS_RBBM */
	{ 0x0115u, 0x00000200u }, /* RBBM_CLOCK_DELAY_GPC */
	{ 0x0112u, 0x00000000u }, /* RBBM_CLOCK_DELAY_VFD */
	{ 0x011bu, 0x00002222u }, /* RBBM_CLOCK_MODE_HLSQ */
	{ 0x011cu, 0x00000000u }, /* RBBM_CLOCK_DELAY_HLSQ */
	{ 0x011du, 0x00000000u }, /* RBBM_CLOCK_HYST_HLSQ */
	{ 0x0284u, 0x55555552u }, /* A7XX_RBBM_CLOCK_MODE_BV_LRZ */
	{ 0x012fu, 0x00000000u }, /* A7XX_RBBM_CLOCK_HYST2_VFD */
	{ 0x0260u, 0x00000222u }, /* A7XX_RBBM_CLOCK_MODE_CP */
	{ 0x00aeu, 0x8aa8aa82u }, /* RBBM_CLOCK_CNTL */
	{ 0x0533u, 0x00000182u }, /* RBBM_ISDB_CNT */
	{ 0x0044u, 0x00000000u }, /* RBBM_RAC_THRESHOLD_CNT */
	{ 0x0042u, 0x00000000u }, /* RBBM_SP_HYST_CNT */
	{ 0x0118u, 0x00000222u }, /* RBBM_CLOCK_CNTL_GMU_GX */
	{ 0x0119u, 0x00000111u }, /* RBBM_CLOCK_DELAY_GMU_GX */
	{ 0x011au, 0x00000555u }, /* RBBM_CLOCK_HYST_GMU_GX */
};

/* Adreno 740 CP_PROTECT (Linux v6.14 a6xx_catalog.c a730_protect_regs, 48 slots). */
static const uint32_t sm8550_a740_protect_regs[] = {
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

/* Adreno 7xx GMU/IFPC power-up register list (Linux v6.14 a6xx_catalog.c a7xx_pwrup_reglist_regs, 17 regs). */
static const uint32_t sm8550_a7xx_pwrup_reglist_regs[] = {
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

/* SM8550 GPU OPPs (Linux v6.14 sm8550.dtsi gpu_opp_table, ascending Hz -> kHz). */
static const uint32_t sm8550_a740_fallback_khz[] = {
	0u, 220000u, 295000u, 348000u, 401000u, 475000u, 550000u, 615000u, 680000u,
};
static const uint32_t sm8550_a740_fallback_lvl[] = {
	0u, A7_LVL_LOW_SVS_D2, A7_LVL_LOW_SVS_D1, A7_LVL_LOW_SVS_D0, A7_LVL_LOW_SVS,
	A7_LVL_LOW_SVS_L1, A7_LVL_SVS, A7_LVL_SVS_L0, A7_LVL_SVS_L1,
};

static const struct nami_a7xx_profile sm8550_a740_profile = {
	NAMI_OPS_INIT(NAMI_A7XX_PROFILE_ABI_VERSION, struct nami_a7xx_profile),
	.chip_id                      = 0x43050a01u,
	.chip_id_mask                 = 0xffffff00u,
	.gmu_chipid                   = 0x07020100u, /* Linux a6xx_catalog.c: .gmu_chipid = 0x7020100 */
	.gen7_family                  = NAMI_A7XX_GEN2,
	.hfi_version                  = 2u,
	.silicon_verified             = false,
	.pdc_in_aop                   = true,
	.has_cached_coherent          = true,        /* ADRENO_QUIRK_HAS_CACHED_COHERENT */
	.has_hw_apriv                 = true,        /* ADRENO_QUIRK_HAS_HW_APRIV */
	.has_preemption               = true,        /* ADRENO_QUIRK_PREEMPTION */
	.reserved0                    = 0u,
	.name                         = "Adreno 740",
	.sqe_fw                       = "a740_sqe.fw",
	.gmu_fw                       = "gmu_gen70200.bin",
	.zap_fw                       = "a740_zap.mdt",
	.gmem_size                    = 0x300000u,   /* 3 * SZ_1M */
	.preempt_rec_size             = 4192u * 1024u,
	.gmem_base                    = 0x01000000ull, /* SZ_16M on A740+ */
	.uche_trap_base               = 0x1fffffffff000ull,
	.hang_detect_cycles           = 0xcfffffu,
	.uche_cmdq_config             = 0x6690eu,
	.uche_gbif_gx_config          = 0x10240e0u,
	.rbbm_gbif_qos_cntl           = 0x2120212u,
	.rb_cmp_dbg_eco_set           = (1u << 11),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00020202u, /* Linux a6xx_catalog.c A740 */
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
		/* Verified against Linux v6.14 drivers/clk/qcom/gpucc-sm8550.c */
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
		/* Verified against Linux v6.14 drivers/clk/qcom/gcc-sm8550.c */
		.qmip_gpu_ahb         = 0x71008u,
		.ddrss_gpu_axi        = 0x71154u,
		.memnoc_gfx           = 0x71010u,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.hwcg_regs                    = sm8550_a740_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm8550_a740_hwcg_regs) / sizeof(sm8550_a740_hwcg_regs[0])),
	.protect_slots                = 48u,
	.protect_regs                 = sm8550_a740_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm8550_a740_protect_regs) / sizeof(sm8550_a740_protect_regs[0])),
	.pwrup_reglist_count          = (uint32_t)(sizeof(sm8550_a7xx_pwrup_reglist_regs) / sizeof(sm8550_a7xx_pwrup_reglist_regs[0])),
	.pwrup_reglist_regs           = sm8550_a7xx_pwrup_reglist_regs,
	.ifpc_reglist_regs            = NULL,
	.ifpc_reglist_count           = 0u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A7_LVL_LOW_SVS,
	.fallback_gpu_khz             = sm8550_a740_fallback_khz,
	.fallback_gpu_lvl             = sm8550_a740_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm8550_a740_fallback_khz) / sizeof(sm8550_a740_fallback_khz[0])),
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
	.ubwc_enc_version             = 4u,          /* UBWC 4.0 enc */
	.ubwc_dec_version             = 43u,         /* UBWC 4.3 dec */
	.ubwc_bank_spread             = true,
	.reserved1                    = { 0u, 0u, 0u },
	.tpl1_dbg_eco_cntl1           = 0u,
	.acv_perfmode_bit             = (1u << 3),   /* Linux a6xx_catalog.c A740 ACV perfmode */
	.acv_perfmode_bw_kbps         = 16500000u,
	.bcm_sh_buswidth              = 16u,
	.bcm_mc_buswidth              = 4u,
	.rscc_tcs3_val                = 0x80000021u, /* Linux a6xx_gmu.c:606 A740+ */
	.address_space_size           = 16ull << 30, /* SZ_16G */
};

/*
 * Qualcomm SM8550 PMIC layout (upstream Linux v6.14 pmk8550/pm8550/pm8550b/pm8550ve/pm8550vs.dtsi):
 *   - SPMI PMIC Arbiter v7 dual-bus (`arb_gen = 7`, core @ 0x0c400000, cnfg @ 0x0c42d000)
 *   - PMK8550 (SID 0): PON_HLOS @ 0x1300 (PON_PBS @ 0x0800), RTC @ 0x6100/0x6200, ADC7 @ 0x3100
 *   - PM8550  (SID 1): temp-alarm @ 0x0a00, GPIOs @ 0x8800, flash LED @ 0xee00
 *   - PM8550B (SID 7): charger/fuel-gauge via ADSP PMIC Glink (no legacy SMB5 MMIO), eUSB2 @ 0xfd00
 *   - PM8550VS/PM8550VE: secondary power/regulator PMICs
 */
static const struct nami_qcom_pmic_profile sm8550_pmic_profile = {
	.name              = "PMK8550+PM8550+PM8550B+PM8550VE+PM8550VS",
	.soc               = "sm8550",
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

	.charger_sid       = 7u,
	.bcl_sid           = 7u,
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

	.flash_sid         = 1u,                 /* pm8550.dtsi: pm8550_flash @ 0xee00 on SID 1 */
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 1u,
	.volup_sid         = 1u,
	.flash_base        = 0xee00u,
	.temp_alarm_base   = 0x0a00u,
	.volup_base        = 0x8800u,
	.pdc_pmic_pin      = 1u,
};

/*
 * Qualcomm SM8550 MDSS / DPU 9.0 display profile (SYS-77 Stage 3B; unverified on silicon).
 * Grounded in upstream Linux v6.14 dpu_9_0_sm8550.h, msm_mdss.c (`sm8550_data`), and sm8550.dtsi.
 */
static const struct nami_mdss_profile sm8550_mdss_profile = {
	.name                 = "SM8550 DPU 9.0",
	.soc                  = "sm8550",
	.silicon_verified     = false,
	.dpu_major            = 9u,
	.dpu_minor            = 0u,
	.scaler_kind          = NAMI_MDSS_SCALER_QSEED3LITE,
	.ubwc_dec_version     = 4u,              /* MDSS decoder major 4 (4.3 via ubwc_ctrl2 = 3) */
	.ubwc_enc_version     = 4u,              /* UBWC 4.0 encoder */
	.ubwc_hbb             = 16u,
	.ubwc_swizzle         = 6u,
	.ubwc_macrotile       = 1u,
	.ubwc_has_ctrl2       = true,
	.ubwc_static_force    = false,
	.reserved0            = 0u,
	/* msm_mdss_setup_ubwc_dec_40: swz=6 | bank_spread(1<<3) | (16-13)<<4 | macrotile(1<<12) */
	.mdss_ubwc_static     = 0x103eu,
	.ubwc_ctrl2           = 3u,              /* Linux msm_mdss.c:218 UBWC_4_3 decoder */
	.ubwc_pred_mode       = 1u,
	.mdp_smmu_sid         = 0x1c00u,         /* sm8550.dtsi: iommus = <&apps_smmu 0x1c00 0x2> */
	.mdp_smmu_mask        = 0x2u,
	.max_scaler_linewidth = 5120u,           /* dpu_9_0_sm8550.h: .max_linewidth = 5120 */
	.m2_preload_h         = 5u,
	.m2_preload_v         = 3u,
	.num_ctls             = 6u,
	.num_vigs             = 4u,
	.num_dmas             = 6u,
	.has_dest_scaler      = true,

	/* DPU 9.0 INTF & DSC block geometry (MDP-relative; MDSS = +0x1000). */
	.intf_base_off        = 0x34000u,        /* INTF_0=0x34000, INTF_1(DSI0)=0x35000, INTF_2(DSI1)=0x36000 */
	.intf_stride          = 0x1000u,
	.dsc_base_off         = 0x80000u,        /* dce_0=0x80000, dce_1=0x81000 */
	.dsc_stride           = 0x1000u,
	.intf_tear_in_intf    = true,
	.reserved1            = { 0u, 0u, 0u },
};

static const struct nami_profile_desc sm8550_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "0x43050a*",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_a740_profile,
	.data_size        = sizeof(sm8550_a740_profile),
};

static const struct nami_profile_desc sm8550_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "Adreno 740",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_a740_profile,
	.data_size        = sizeof(sm8550_a740_profile),
};

static const struct nami_profile_desc sm8550_gpu_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A7XX_PROFILE_DOMAIN,
	.key              = "sm8550",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A7XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_a740_profile,
	.data_size        = sizeof(sm8550_a740_profile),
};

static const struct nami_profile_desc sm8550_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm8550",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_pmic_profile,
	.data_size        = sizeof(sm8550_pmic_profile),
};

static const struct nami_profile_desc sm8550_pmic_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "qcom,sm8550",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_pmic_profile,
	.data_size        = sizeof(sm8550_pmic_profile),
};

static const struct nami_profile_desc sm8550_mdss_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "sm8550",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_mdss_profile,
	.data_size        = sizeof(sm8550_mdss_profile),
};

static const struct nami_profile_desc sm8550_mdss_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sm8550",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_mdss_profile,
	.data_size        = sizeof(sm8550_mdss_profile),
};

static const struct nami_profile_desc sm8550_mdss_kalama_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,kalama",
	.owner            = "QcomSM8550Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8550_mdss_profile,
	.data_size        = sizeof(sm8550_mdss_profile),
};

#ifndef KERNEL
void nami_qcom_sm8550_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm8550_profile_init(void)
{
	(void)nami_profile_register(&sm8550_gpu_chipid_desc);
	(void)nami_profile_register(&sm8550_gpu_model_desc);
	(void)nami_profile_register(&sm8550_gpu_soc_desc);
	(void)nami_profile_register(&sm8550_pmic_desc);
	(void)nami_profile_register(&sm8550_pmic_compat_desc);
	(void)nami_profile_register(&sm8550_mdss_soc_desc);
	(void)nami_profile_register(&sm8550_mdss_compat_desc);
	(void)nami_profile_register(&sm8550_mdss_kalama_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm8550-profile", nami_qcom_sm8550_profile_init);
#endif
