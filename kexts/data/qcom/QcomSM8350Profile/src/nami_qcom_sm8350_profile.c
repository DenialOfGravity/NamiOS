/*
 * nami_qcom_sm8350_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM8350 (Snapdragon 888 / lahaina) (SYS-77 Stage 2).
 *
 * Out-of-tree (`in_tree = false`), zero QcomSoC dependency. Experimental /
 * unverified on NamiOS silicon; all register offsets and tables are grounded
 * in upstream Linux v6.14:
 *   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_7_0_sm8350.h
 *   - drivers/gpu/drm/msm/msm_mdss.c (`sm8350_data`, `msm_mdss_setup_ubwc_dec_40`)
 *   - drivers/gpu/drm/msm/adreno/a6xx_catalog.c (`0x06060001`, `a660_hwcg`, `a660_protect_regs`)
 *   - drivers/gpu/drm/msm/adreno/a6xx_gpu.c (`a6xx_calc_ubwc_config`, `a6xx_set_ubwc_config`)
 *   - drivers/clk/qcom/gpucc-sm8350.c, drivers/clk/qcom/gcc-sm8350.c
 *   - arch/arm64/boot/dts/qcom/{sm8350,pmk8350,pm8350,pm8350b,pm8350c}.dtsi
 */
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_mdss_profile.h"

/* ---- Adreno 660 (SM8350 / lahaina) structural hardware tables ---- */

/* A650/A660-family GMU RSC sequencer uCode (upstream Linux v6.14 a6xx_gmu.c). */
static const uint32_t sm8350_rsc_seq[] = {
	0xeaaae5a0u, 0xe1a1ebabu, 0xa2e0a581u, 0xecac82e2u, 0x0020edadu,
};

static const struct nami_a6xx_reg_val sm8350_rscc_regs[] = {
	{ 0x0004u, 1u << 24 },
	{ 0x000bu, 1u },
	{ 0x000eu, 0u },
	{ 0x000du, 0u },
	{ 0x0010u, 0u },
	{ 0x000fu, 0u },
	{ 0x0012u, 0x80000000u },
	{ 0x0011u, 0u },
	{ 0x0100u, 0u },
	{ 0x0008u, 0x4520u },
	{ 0x0009u, 0x4510u },
	{ 0x000au, 0x4514u },
};

static const uint32_t sm8350_pdc_seq[] = {
	0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu,
};

/* Adreno 660 hardware clock gating (upstream Linux v6.14 a6xx_catalog.c a660_hwcg, 49 regs). */
static const struct nami_a6xx_reg_val sm8350_a660_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, { 0x00b4u, 0x02222220u }, { 0x00b8u, 0x00000080u }, { 0x00bcu, 0x0000f3cfu },
	{ 0x00c0u, 0x22222222u }, { 0x00c4u, 0x22222222u }, { 0x00c8u, 0x22222222u }, { 0x00ccu, 0x00022222u },
	{ 0x00d0u, 0x11111111u }, { 0x00d4u, 0x11111111u }, { 0x00d8u, 0x11111111u }, { 0x00dcu, 0x00011111u },
	{ 0x00e0u, 0x77777777u }, { 0x00e4u, 0x77777777u }, { 0x00e8u, 0x77777777u }, { 0x00ecu, 0x00077777u },
	{ 0x00f0u, 0x22222222u }, { 0x00f4u, 0x01002222u }, { 0x00f8u, 0x00002220u }, { 0x0100u, 0x00040f00u },
	{ 0x0104u, 0x25222022u }, { 0x0105u, 0x00005555u }, { 0x0106u, 0x00000011u }, { 0x0107u, 0x00445044u },
	{ 0x0108u, 0x04222222u }, { 0x0111u, 0x00002222u }, { 0x0114u, 0x00222222u }, { 0x0117u, 0x00000002u },
	{ 0x011bu, 0x00002222u }, { 0x0109u, 0x00004000u }, { 0x0112u, 0x00002222u }, { 0x0115u, 0x00000200u },
	{ 0x011cu, 0x00000000u }, { 0x010au, 0x00000000u }, { 0x0113u, 0x00000000u }, { 0x0116u, 0x04104004u },
	{ 0x011du, 0x00000000u }, { 0x0120u, 0x00000222u }, { 0x0121u, 0x00000111u }, { 0x0122u, 0x00000000u },
	{ 0x010bu, 0x22222222u }, { 0x0110u, 0x00000004u }, { 0x010fu, 0x00000002u }, { 0x0533u, 0x00000182u },
	{ 0x0044u, 0x00000000u }, { 0x0042u, 0x00000000u }, { 0x0118u, 0x00000222u }, { 0x0119u, 0x00000111u },
	{ 0x011au, 0x00000555u },
};

/* Adreno 660 CP_PROTECT (upstream Linux v6.14 a6xx_catalog.c a660_protect_regs, 41 entries / 48 slots). */
static const uint32_t sm8350_a660_protect_regs[] = {
	A6_PROT_RDONLY(0x00000, 0x04ff), A6_PROT_RDONLY(0x00501, 0x0005), A6_PROT_RDONLY(0x0050b, 0x02f4),
	A6_PROT_NORDWR(0x0050e, 0x0000), A6_PROT_NORDWR(0x00510, 0x0000), A6_PROT_NORDWR(0x00534, 0x0000),
	A6_PROT_NORDWR(0x00800, 0x0082), A6_PROT_NORDWR(0x008a0, 0x0008), A6_PROT_NORDWR(0x008ab, 0x0024),
	A6_PROT_RDONLY(0x008de, 0x00ae), A6_PROT_NORDWR(0x00900, 0x004d), A6_PROT_NORDWR(0x0098d, 0x0272),
	A6_PROT_NORDWR(0x00e00, 0x0001), A6_PROT_NORDWR(0x00e03, 0x000c), A6_PROT_NORDWR(0x03c00, 0x00c3),
	A6_PROT_RDONLY(0x03cc4, 0x1fff), A6_PROT_NORDWR(0x08630, 0x01cf), A6_PROT_NORDWR(0x08e00, 0x0000),
	A6_PROT_NORDWR(0x08e08, 0x0000), A6_PROT_NORDWR(0x08e50, 0x001f), A6_PROT_NORDWR(0x08e80, 0x027f),
	A6_PROT_NORDWR(0x09624, 0x01db), A6_PROT_NORDWR(0x09e60, 0x0011), A6_PROT_NORDWR(0x09e78, 0x0187),
	A6_PROT_NORDWR(0x0a630, 0x01cf), A6_PROT_NORDWR(0x0ae02, 0x0000), A6_PROT_NORDWR(0x0ae50, 0x012f),
	A6_PROT_NORDWR(0x0b604, 0x0000), A6_PROT_NORDWR(0x0b608, 0x0006), A6_PROT_NORDWR(0x0be02, 0x0001),
	A6_PROT_NORDWR(0x0be20, 0x015f), A6_PROT_NORDWR(0x0d000, 0x05ff), A6_PROT_NORDWR(0x0f000, 0x0bff),
	A6_PROT_RDONLY(0x0fc00, 0x1fff), A6_PROT_NORDWR(0x18400, 0x1fff), A6_PROT_NORDWR(0x1a400, 0x1fff),
	A6_PROT_NORDWR(0x1f400, 0x0443), A6_PROT_RDONLY(0x1f844, 0x007b), A6_PROT_NORDWR(0x1f860, 0x0000),
	A6_PROT_NORDWR(0x1f887, 0x001b), A6_PROT_NORDWR(0x1f8c0, 0x0000),
};

/* SM8350 GPU OPPs (upstream Linux v6.14 sm8350.dtsi gpu_opp_table, conservative subset up to TURBO). */
static const uint32_t sm8350_a660_fallback_khz[] = {
	0u, 315000u, 443000u, 540000u, 608000u, 676000u, 738000u, 778000u,
};
static const uint32_t sm8350_a660_fallback_lvl[] = {
	0u, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_SVS_L2, A6_LVL_NOM, A6_LVL_NOM_L1, A6_LVL_TURBO,
};

static const struct nami_a6xx_profile sm8350_a660_profile = {
	.chip_id                      = 0x06060001u,
	.chip_id_mask                 = 0xffffff00u,
	.name                         = "Adreno 660",
	.silicon_verified             = false,
	.gmu_fw                       = "a660_gmu.bin",
	.sqe_fw                       = "a660_sqe.fw",
	.zap_mdt                      = "a660_zap.mdt",
	.zap_b02                      = "a660_zap.b02",
	.hfi_version                  = 2u,
	.gmu_vma_a650                 = true,
	.veto_fal10                   = true,
	.has_apriv                    = true,
	.has_bicubic                  = true,
	.has_vrm_soc                  = true,
	.gmu_log_va                   = 0x60001000u,
	.oob_gpu_set_bit              = 30u,
	.oob_gpu_clr_bit              = 31u,
	.oob_gpu_ack_bit              = 31u,
	.tcs3_cx_val                  = 2u,
	/* Upstream Linux v6.14 a6xx_catalog.c (0x06060001): SZ_1M + SZ_512K (1.5 MiB GMEM). */
	.gmem_size                    = 0x180000u,
	.preempt_rec_size             = 0x00440000u,
	.hang_detect_cycles           = 0x1fffffu,
	.pc_dbg_eco_cntl              = 0x00300200u,
	.rb_ccu_cntl                  = 0x18000000u, /* 3 CCUs * 64 KiB sysmem CCU layout */
	/* a6xx_set_ubwc_config: hbb=16 (hbb_lo=3), swz=6, amsbc=1, rgb565_pred=1, uavflagprd_inv=2 */
	.rb_nc_mode_cntl              = (1u << 11) | (1u << 4) | (3u << 1),
	.tpl1_nc_mode_cntl            = (3u << 1),
	.sp_nc_mode_cntl              = (2u << 4) | (3u << 1),
	.uche_mode_cntl               = (3u << 21),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00020000u,
	.gmu_cgc_delay                = 0x00010111u,
	.gmu_cgc_hyst                 = 0x00005555u,
	.gpucc = {
		/* Verified against Linux v6.14 drivers/clk/qcom/gpucc-sm8350.c */
		.cx_gdscr             = 0x106cu,
		.gx_gdscr             = 0x100cu,
		.gmu_rcg              = 0x1120u,
		.ahb                  = 0x1078u,
		.cxo                  = 0x109cu,
		.cx_gmu               = 0x1098u,
		.hlos1_vote_smmu      = 0x5000u,
	},
	.gcc = {
		/* Verified against Linux v6.14 drivers/clk/qcom/gcc-sm8350.c */
		.cfg_ahb              = 0x71004u,
		.ddrss_gpu_axi        = 0x71154u,
		.memnoc_gfx           = 0x7100cu,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.rsc_seq                      = sm8350_rsc_seq,
	.rsc_seq_count                = (uint32_t)(sizeof(sm8350_rsc_seq) / sizeof(sm8350_rsc_seq[0])),
	.rscc_regs                    = sm8350_rscc_regs,
	.rscc_reg_count               = (uint32_t)(sizeof(sm8350_rscc_regs) / sizeof(sm8350_rscc_regs[0])),
	.pdc_seq                      = sm8350_pdc_seq,
	.pdc_seq_count                = (uint32_t)(sizeof(sm8350_pdc_seq) / sizeof(sm8350_pdc_seq[0])),
	.hwcg_regs                    = sm8350_a660_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm8350_a660_hwcg_regs) / sizeof(sm8350_a660_hwcg_regs[0])),
	.protect_regs                 = sm8350_a660_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm8350_a660_protect_regs) / sizeof(sm8350_a660_protect_regs[0])),
	.protect_slots                = 48u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A6_LVL_MIN_SVS,
	.fallback_gpu_khz             = sm8350_a660_fallback_khz,
	.fallback_gpu_lvl             = sm8350_a660_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm8350_a660_fallback_khz) / sizeof(sm8350_a660_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A6_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A6_HW_CAP_ALL_A6XX,
	.highest_bank_bit             = 16u,
	.ubwc_swizzle                 = 6u,
	.macrotile_mode               = 1u,
	.ubwc_version                 = 4u,
};

/*
 * Qualcomm SM8350 PMIC layout (upstream Linux v6.14 pmk8350/pm8350/pm8350b/pm8350c.dtsi):
 *   - PMK8350 (SID 0): PON_HLOS @ 0x1300 (PON_PBS @ 0x0800), RTC @ 0x6100/0x6200, ADC7 @ 0x3100
 *   - PM8350  (SID 1): temp-alarm @ 0x0a00, GPIOs @ 0x8800
 *   - PM8350C (SID 2): flash LED @ 0xee00, temp-alarm @ 0x0a00
 *   - PM8350B (SID 3): charger/fuel-gauge managed via ADSP PMIC Glink (no legacy SMB5 MMIO)
 */
static const struct nami_qcom_pmic_profile sm8350_pmic_profile = {
	.name              = "PMK8350+PM8350+PM8350C+PM8350B",
	.soc               = "sm8350",
	.silicon_verified  = false,
	.spmi_ee           = 0u,
	.arb_gen           = 5u,
	.reserved0         = 0u,

	.pon_sid           = 0u,
	.pon_kpdpwr_bit    = (uint8_t)(1u << 7), /* pmk8350.dtsi irq 0x7 */
	.pon_resin_bit     = (uint8_t)(1u << 6), /* pmk8350.dtsi irq 0x6 */
	.pon_gen           = 3u,
	.pon_base          = 0x1300u,            /* PMK8350 PON_HLOS (PON_PBS @ 0x0800) */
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

	.charger_sid       = 3u,                 /* PM8350B SID 3 (ADSP PMIC Glink; SMB5 bases 0) */
	.bcl_sid           = 3u,
	.adc_sid           = 0u,                 /* PMK8350 ADC7 */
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

	.flash_sid         = 2u,                 /* PM8350C SID 2 */
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 1u,                 /* PM8350 SID 1 */
	.volup_sid         = 1u,                 /* PM8350 SID 1 */
	.flash_base        = 0xee00u,            /* pm8350c_flash */
	.temp_alarm_base   = 0x0a00u,            /* pm8350_temp_alarm */
	.volup_base        = 0x8800u,            /* pm8350_gpios base (board-specific pin offset) */
	.pdc_pmic_pin      = 1u,
};

/*
 * Qualcomm SM8350 MDSS / DPU 7.0 display profile (SYS-77 Stage 2; unverified on silicon).
 * Grounded in upstream Linux v6.14 dpu_7_0_sm8350.h, msm_mdss.c (`sm8350_data`), and sm8350.dtsi.
 */
static const struct nami_mdss_profile sm8350_mdss_profile = {
	.name                 = "SM8350 DPU 7.0",
	.soc                  = "sm8350",
	.silicon_verified     = false,
	.dpu_major            = 7u,
	.dpu_minor            = 0u,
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
	.mdp_smmu_sid         = 0x820u,          /* sm8350.dtsi: iommus = <&apps_smmu 0x820 0x402> */
	.mdp_smmu_mask        = 0x402u,
	.max_scaler_linewidth = 4096u,
	.m2_preload_h         = 5u,
	.m2_preload_v         = 3u,
	.num_ctls             = 6u,
	.num_vigs             = 4u,
	.num_dmas             = 4u,
	.has_dest_scaler      = true,

	/* DPU >= 7.0 INTF & DSC block geometry (MDP-relative; MDSS = +0x1000). */
	.intf_base_off        = 0x34000u,        /* INTF_0=0x34000, INTF_1(DSI0)=0x35000, INTF_2(DSI1)=0x36000 */
	.intf_stride          = 0x1000u,
	.dsc_base_off         = 0x80000u,        /* dce_0=0x80000, dce_1=0x81000 */
	.dsc_stride           = 0x1000u,
	.intf_tear_in_intf    = true,
	.reserved1            = { 0u, 0u, 0u },
};

static const struct nami_profile_desc sm8350_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "0x060600*",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_a660_profile,
	.data_size        = sizeof(sm8350_a660_profile),
};

static const struct nami_profile_desc sm8350_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "Adreno 660",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_a660_profile,
	.data_size        = sizeof(sm8350_a660_profile),
};

static const struct nami_profile_desc sm8350_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm8350",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_pmic_profile,
	.data_size        = sizeof(sm8350_pmic_profile),
};

static const struct nami_profile_desc sm8350_mdss_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "sm8350",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_mdss_profile,
	.data_size        = sizeof(sm8350_mdss_profile),
};

static const struct nami_profile_desc sm8350_mdss_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sm8350",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_mdss_profile,
	.data_size        = sizeof(sm8350_mdss_profile),
};

static const struct nami_profile_desc sm8350_mdss_lahaina_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,lahaina",
	.owner            = "QcomSM8350Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8350_mdss_profile,
	.data_size        = sizeof(sm8350_mdss_profile),
};

#ifndef KERNEL
void nami_qcom_sm8350_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm8350_profile_init(void)
{
	(void)nami_profile_register(&sm8350_gpu_chipid_desc);
	(void)nami_profile_register(&sm8350_gpu_model_desc);
	(void)nami_profile_register(&sm8350_pmic_desc);
	(void)nami_profile_register(&sm8350_mdss_soc_desc);
	(void)nami_profile_register(&sm8350_mdss_compat_desc);
	(void)nami_profile_register(&sm8350_mdss_lahaina_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm8350-profile", nami_qcom_sm8350_profile_init);
#endif
