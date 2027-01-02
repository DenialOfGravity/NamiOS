/*
 * nami_qcom_sm7150_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM7150 (Snapdragon 730G / sdmmagpie, e.g. Pixel 4a sunfish) (SYS-53).
 *
 * Out-of-tree (`in_tree = false`), zero QcomSoC dependency. Structural /
 * unverified on NamiOS silicon.
 */
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_mdss_profile.h"
#include "nami_venus_profile.h"

/* ---- Adreno 618 (SM7150 / sdmmagpie) structural hardware tables ---- */

/* Legacy non-A650 GMU RSC sequencer uCode (upstream Linux a6xx_gmu.c:626-630). */
static const uint32_t sm7150_rsc_seq[] = {
	0xa7a506a0u, 0xa1e6a6e7u, 0xa2e081e1u, 0xe9a982e2u, 0x0020e8a8u,
};

static const struct nami_a6xx_reg_val sm7150_rscc_regs[] = {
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

static const uint32_t sm7150_pdc_seq[] = {
	0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu,
};

/* Adreno 618 (qcom,sm7150) hardware clock gating (upstream Linux v6.14 a6xx_catalog.c a615_hwcg, 63 regs). */
static const struct nami_a6xx_reg_val sm7150_a618_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, { 0x00b4u, 0x02222220u }, { 0x00b8u, 0x00000080u }, { 0x00bcu, 0x0000f3cfu },
	{ 0x00c0u, 0x02222222u }, { 0x00c1u, 0x02222222u }, { 0x00c4u, 0x22222222u }, { 0x00c5u, 0x22222222u },
	{ 0x00c8u, 0x22222222u }, { 0x00c9u, 0x22222222u }, { 0x00ccu, 0x00022222u }, { 0x00cdu, 0x00022222u },
	{ 0x00e0u, 0x77777777u }, { 0x00e1u, 0x77777777u }, { 0x00e4u, 0x77777777u }, { 0x00e5u, 0x77777777u },
	{ 0x00e8u, 0x77777777u }, { 0x00e9u, 0x77777777u }, { 0x00ecu, 0x00077777u }, { 0x00edu, 0x00077777u },
	{ 0x00d0u, 0x11111111u }, { 0x00d1u, 0x11111111u }, { 0x00d4u, 0x11111111u }, { 0x00d5u, 0x11111111u },
	{ 0x00d8u, 0x11111111u }, { 0x00d9u, 0x11111111u }, { 0x00dcu, 0x00011111u }, { 0x00ddu, 0x00011111u },
	{ 0x010bu, 0x22222222u }, { 0x010cu, 0x22222222u }, { 0x010du, 0x22222222u }, { 0x010eu, 0x00222222u },
	{ 0x0110u, 0x00000004u }, { 0x010fu, 0x00000002u }, { 0x00f0u, 0x22222222u }, { 0x00f4u, 0x00002222u },
	{ 0x00f8u, 0x00002020u }, { 0x00f9u, 0x00002220u }, { 0x00fau, 0x00002220u }, { 0x00fbu, 0x00002220u },
	{ 0x0100u, 0x00040f00u }, { 0x0101u, 0x00040f00u }, { 0x0102u, 0x00040f00u }, { 0x0103u, 0x00040f00u },
	{ 0x0104u, 0x05022022u }, { 0x0105u, 0x00005555u }, { 0x0106u, 0x00000011u }, { 0x0107u, 0x00445044u },
	{ 0x0108u, 0x04222222u }, { 0x0114u, 0x00222222u }, { 0x0111u, 0x00002222u }, { 0x010au, 0x00000000u },
	{ 0x0116u, 0x04104004u }, { 0x0113u, 0x00000000u }, { 0x011cu, 0x00000000u }, { 0x0109u, 0x00004000u },
	{ 0x0115u, 0x00000200u }, { 0x0112u, 0x00002222u }, { 0x0117u, 0x00000002u }, { 0x011bu, 0x00002222u },
	{ 0x0118u, 0x00000222u }, { 0x0119u, 0x00000111u }, { 0x011au, 0x00000555u },
};

/* Adreno 618/630 CP_PROTECT (upstream Linux v6.14 a6xx_catalog.c a630_protect_regs, 32 slots). */
static const uint32_t sm7150_a618_protect_regs[] = {
	A6_PROT_RDONLY(0x00000, 0x04ff), A6_PROT_RDONLY(0x00501, 0x0005), A6_PROT_RDONLY(0x0050b, 0x02f4),
	A6_PROT_NORDWR(0x0050e, 0x0000), A6_PROT_NORDWR(0x00510, 0x0000), A6_PROT_NORDWR(0x00534, 0x0000),
	A6_PROT_NORDWR(0x00800, 0x0082), A6_PROT_NORDWR(0x008a0, 0x0008), A6_PROT_NORDWR(0x008ab, 0x0024),
	A6_PROT_RDONLY(0x008de, 0x00ae), A6_PROT_NORDWR(0x00900, 0x004d), A6_PROT_NORDWR(0x0098d, 0x0272),
	A6_PROT_NORDWR(0x00e00, 0x0001), A6_PROT_NORDWR(0x00e03, 0x000c), A6_PROT_NORDWR(0x03c00, 0x00c3),
	A6_PROT_RDONLY(0x03cc4, 0x1fff), A6_PROT_NORDWR(0x08630, 0x01cf), A6_PROT_NORDWR(0x08e00, 0x0000),
	A6_PROT_NORDWR(0x08e08, 0x0000), A6_PROT_NORDWR(0x08e50, 0x001f), A6_PROT_NORDWR(0x09624, 0x01db),
	A6_PROT_NORDWR(0x09e70, 0x0001), A6_PROT_NORDWR(0x09e78, 0x0187), A6_PROT_NORDWR(0x0a630, 0x01cf),
	A6_PROT_NORDWR(0x0ae02, 0x0000), A6_PROT_NORDWR(0x0ae50, 0x032f), A6_PROT_NORDWR(0x0b604, 0x0000),
	A6_PROT_NORDWR(0x0be02, 0x0001), A6_PROT_NORDWR(0x0be20, 0x17df), A6_PROT_NORDWR(0x0f000, 0x0bff),
	A6_PROT_RDONLY(0x0fc00, 0x1fff), A6_PROT_NORDWR(0x11c00, 0x0000),
};

static const uint32_t sm7150_a618_fallback_khz[] = { 0u, 180000u, 267000u, 355000u, 430000u, 565000u };
static const uint32_t sm7150_a618_fallback_lvl[] = { 0u, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const struct nami_a6xx_profile sm7150_a618_profile = {
	.chip_id                      = 0x06010800u,
	.chip_id_mask                 = 0xffffff00u,
	.name                         = "Adreno 618",
	.silicon_verified             = false,
	.gmu_fw                       = "a630_gmu.bin",
	.sqe_fw                       = "a630_sqe.fw",
	.zap_mdt                      = "a615_zap.mdt",
	.zap_b02                      = "a615_zap.b02",
	.hfi_version                  = 1u,
	.gmu_vma_a650                 = false,
	.veto_fal10                   = false,
	.has_apriv                    = false,
	.has_bicubic                  = false,
	.has_vrm_soc                  = false,
	.gmu_log_va                   = 0x60010000u,
	.oob_gpu_set_bit              = 26u,
	.oob_gpu_clr_bit              = 27u,
	.oob_gpu_ack_bit              = 27u,
	.tcs3_cx_val                  = 2u,
	.gmem_size                    = 0x80000u,
	.preempt_rec_size             = 0x00400000u,
	.hang_detect_cycles           = 0x1ffffu,
	.pc_dbg_eco_cntl              = 0x00180000u,
	.rb_ccu_cntl                  = 0x08000000u,
	.rb_nc_mode_cntl              = (1u << 1),
	.tpl1_nc_mode_cntl            = (1u << 1),
	.sp_nc_mode_cntl              = (1u << 1),
	.uche_mode_cntl               = (1u << 21),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00000222u,
	.gmu_cgc_delay                = 0x00000111u,
	.gmu_cgc_hyst                 = 0x00000555u,
	.gpucc = {
		.cx_gdscr             = 0x106cu,
		.gx_gdscr             = 0x100cu,
		.gmu_rcg              = 0x1120u,
		.ahb                  = 0x1078u,
		.cxo                  = 0x109cu,
		.cx_gmu               = 0x1098u,
		.hlos1_vote_smmu      = 0u,
	},
	.gcc = {
		/* Verified against Linux v6.14 gcc-sm7150.c & LOS msm-4.14 gcc-sdmmagpie.c */
		.cfg_ahb              = 0x71004u,
		.ddrss_gpu_axi        = 0x4452cu,
		.memnoc_gfx           = 0x7100cu,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.rsc_seq                      = sm7150_rsc_seq,
	.rsc_seq_count                = (uint32_t)(sizeof(sm7150_rsc_seq) / sizeof(sm7150_rsc_seq[0])),
	.rscc_regs                    = sm7150_rscc_regs,
	.rscc_reg_count               = (uint32_t)(sizeof(sm7150_rscc_regs) / sizeof(sm7150_rscc_regs[0])),
	.pdc_seq                      = sm7150_pdc_seq,
	.pdc_seq_count                = (uint32_t)(sizeof(sm7150_pdc_seq) / sizeof(sm7150_pdc_seq[0])),
	.hwcg_regs                    = sm7150_a618_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm7150_a618_hwcg_regs) / sizeof(sm7150_a618_hwcg_regs[0])),
	.protect_regs                 = sm7150_a618_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm7150_a618_protect_regs) / sizeof(sm7150_a618_protect_regs[0])),
	.protect_slots                = 32u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = NULL,
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A6_LVL_MIN_SVS,
	.fallback_gpu_khz             = sm7150_a618_fallback_khz,
	.fallback_gpu_lvl             = sm7150_a618_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm7150_a618_fallback_khz) / sizeof(sm7150_a618_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A6_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A6_HW_CAP_ALL_A6XX,
	.highest_bank_bit             = 14u,
	.ubwc_swizzle                 = 6u,
	.macrotile_mode               = 0u,
	.ubwc_version                 = 2u,
};

/* ---- Qualcomm SM7150 PMIC layout: PM6150 (SID 0) + PM6150L (SID 4/5, pm6150l.dtsi) ---- */

static const struct nami_qcom_pmic_profile sm7150_pmic_profile = {
	.name              = "PM6150+PM6150L",
	.soc               = "sm7150",
	.silicon_verified  = false,
	.spmi_ee           = 0u,
	.arb_gen           = 5u,
	.reserved0         = 0u,

	.pon_sid           = 0u,
	.pon_kpdpwr_bit    = (uint8_t)(1u << 0),
	.pon_resin_bit     = (uint8_t)(1u << 1),
	.pon_gen           = 3u,
	.pon_base          = 0x0800u,
	.pon_ps_hold_ctl   = 0x5au,
	.pon_ps_hold_ctl2  = 0x5bu,
	.pon_soft_rb_spare = 0x8fu,
	.pon_gen3_reason   = 0xc0u,
	.reserved1         = 0u,

	.rtc_sid           = 0u,
	.rtc_alarm_bit     = (uint8_t)(1u << 1),
	.rtc_rw_base       = 0x6000u,
	.rtc_alarm_base    = 0x6100u,
	.rtc_rdata0_off    = 0x48u,

	.charger_sid       = 0u,
	.bcl_sid           = 0u,
	.adc_sid           = 0u,
	.qg_sid            = 0u,
	.chgr_base         = 0x1000u,
	.dcdc_base         = 0x1100u,
	.batif_base        = 0x1200u,
	.usb_base          = 0x1300u,
	.dc_base           = 0x1400u,
	.typec_base        = 0x1500u,
	.misc_base         = 0x1600u,
	.pdphy_base        = 0x1700u,
	.bcl_base          = 0x1d00u,
	.adc_base          = 0x3100u,
	.qg_base           = 0x4800u,
	.qg_sdam_base      = 0xb100u,
	.adc_therm_ch      = 0x4au,
	.adc_vbat_ch       = 0x84u,
	.adc_vusb_ch       = 0x08u,
	.reserved2         = 0u,

	/* PM6150L (SID 4/5): flash LED (SID 5 0xd300), temp alarm (SID 4 0x2400), VolUp GPIO2 (SID 4 0xc100) */
	.flash_sid         = 5u,
	.flash_ch_mask     = 0x1u,
	.temp_alarm_sid    = 4u,
	.volup_sid         = 4u,
	.flash_base        = 0xd300u,
	.temp_alarm_base   = 0x2400u,
	.volup_base        = 0xc100u, /* PM6150L GPIO2 */
	.pdc_pmic_pin      = 1u,
};

/* ---- Qualcomm SM7150 MDSS / DPU 5.2 display & QSEED3LITE profile (SYS-60; unverified on silicon) ---- */

static const struct nami_mdss_profile sm7150_mdss_profile = {
	.name                 = "SM7150 DPU 5.2",
	.soc                  = "sm7150",
	.silicon_verified     = false,
	.dpu_major            = 5u,
	.dpu_minor            = 2u,
	.scaler_kind          = NAMI_MDSS_SCALER_QSEED3LITE,
	.ubwc_dec_version     = 2u,
	.ubwc_enc_version     = 2u,
	.ubwc_hbb             = 14u,
	.ubwc_swizzle         = 6u,
	.ubwc_macrotile       = 0u,
	.ubwc_has_ctrl2       = false,
	.ubwc_static_force    = false,
	.reserved0            = 0u,
	.mdss_ubwc_static     = 0x10u, /* msm_mdss_setup_ubwc_dec_20: (swz & 1) | ((hbb - 13) << 4) */
	.ubwc_ctrl2           = 0u,
	.ubwc_pred_mode       = 0u,
	.mdp_smmu_sid         = 0x800u,
	.mdp_smmu_mask        = 0x440u,
	.max_scaler_linewidth = 2560u,
	.m2_preload_h         = 5u,
	.m2_preload_v         = 3u,
	.num_ctls             = 6u,
	.num_vigs             = 2u,
	.num_dmas             = 3u,
	.has_dest_scaler      = true,
};

/*
 * Qualcomm SM7150 Venus 5.4 video codec profile (SYS-60 Step 4; unverified on silicon).
 * Clock, Fabia PLL0, TBU vote, and SMMU stream IDs verified against Linux v6.14
 * (`videocc-sm7150.c`, `gcc-sm7150.c`) and LOS-msm4.14 (`sdmmagpie-vidc.dtsi`).
 * RPMh BCM names are unconfirmed without a live cmd-db dump (left NULL/0 so QcomVenus
 * declines safely until confirmed on silicon).
 */
static const struct nami_venus_branch sm7150_venus_branches[] = {
	{ "mvsc_ctl_axi", 0x9ccu, 0u, { 0u, 0u, 0u } },
	{ "mvs0_axi",     0x9ecu, 0u, { 0u, 0u, 0u } },
	{ "mvs1_axi",     0xa0cu, 0u, { 0u, 0u, 0u } },
	{ "mvsc_core",    0x850u, 0u, { 0u, 0u, 0u } },
	{ "mvs0_core",    0x890u, 1u, { 0u, 0u, 0u } },
	{ "mvs1_core",    0x8d0u, 1u, { 0u, 0u, 0u } },
	{ "venus_ahb",    0xa6cu, 0u, { 0u, 0u, 0u } },
	{ "iris_ahb",     0x8f4u, 1u, { 0u, 0u, 0u } },
};

static const struct nami_venus_profile sm7150_venus_profile = {
	.name                = "SM7150 Venus 5.4",
	.soc                 = "sm7150",
	.silicon_verified    = false,
	.hfi_version         = 4u,
	.pas_id              = 9u,
	.needs_llcc_slices   = false,
	.gcc_ahb_off         = 0xb004u,
	.gcc_xo_off          = 0xb028u,
	.gcc_axi_offs        = { 0xb01cu, 0u, 0u, 0u },
	.gcc_axi_count       = 1u,
	.gcc_tbu_vote_off    = 0x7d044u,
	.efuse_video_off     = 0u,     /* 0x00786018 bit meanings unconfirmed */
	.efuse_low_fmax_mask = 0u,
	.pll_l_low_fmax      = 0u,
	.efuse_required      = false,
	.pll0 = {
		.type          = NAMI_ALPHA_PLL_FABIA,
		.offset        = 0x42cu,
		.l             = 0x19u,
		.alpha         = 0x0u,
		.cal_l         = 0x0u,
		.config_ctl    = 0x20485699u,
		.config_ctl_u  = 0x00002067u,
		.config_ctl_u1 = 0x0u,
		.user_ctl      = 0x00000001u,
		.user_ctl_u    = 0x00004805u,
		.user_ctl_u1   = 0x0u,
		.test_ctl      = 0x0u,
		.test_ctl_u    = 0x40000000u,
		.test_ctl_u1   = 0x0u,
	},
	.vcc_end_off         = 0xb94u,
	.iris_rcg_off        = 0x7f0u,
	.iris_rcg_src        = 1u,
	.iris_rcg_divf       = 3u,
	.gdsc_mvsc_off       = 0x814u,
	.gdsc_mvs0_off       = 0x874u,
	.gdsc_mvs1_off       = 0x8b4u,
	.vcc_xo_off          = 0x984u,
	.branches            = sm7150_venus_branches,
	.branch_count        = (uint32_t)(sizeof(sm7150_venus_branches) / sizeof(sm7150_venus_branches[0])),
	.rpmh_rail           = "cx.lvl",
	.rpmh_rail_corner    = 64u,
	.bcms                = NULL,   /* unconfirmed without live cmd-db dump */
	.bcm_count           = 0u,
	.bcm_fallback_a      = NULL,
	.bcm_fallback_b      = NULL,
	.smmu_ns_sids        = {
		{ 0x1080u, 0x0u },     /* sdmmagpie-vidc.dtsi: 0x1080 mask 0x60 expanded */
		{ 0x10a0u, 0x0u },
		{ 0x10c0u, 0x0u },
		{ 0x10e0u, 0x0u },
	},
	.smmu_ns_sid_count   = 4u,
	.smmu_np_sid         = { 0x1084u, 0x60u },
};

static const struct nami_profile_desc sm7150_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "0x060108*",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_a618_profile,
	.data_size        = sizeof(sm7150_a618_profile),
};

static const struct nami_profile_desc sm7150_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "Adreno 618",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_a618_profile,
	.data_size        = sizeof(sm7150_a618_profile),
};

static const struct nami_profile_desc sm7150_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm7150",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_pmic_profile,
	.data_size        = sizeof(sm7150_pmic_profile),
};

static const struct nami_profile_desc sm7150_mdss_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "sm7150",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_mdss_profile,
	.data_size        = sizeof(sm7150_mdss_profile),
};

static const struct nami_profile_desc sm7150_mdss_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sm7150",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_mdss_profile,
	.data_size        = sizeof(sm7150_mdss_profile),
};

static const struct nami_profile_desc sm7150_mdss_magpie_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sdmmagpie",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_mdss_profile,
	.data_size        = sizeof(sm7150_mdss_profile),
};

static const struct nami_profile_desc sm7150_venus_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "sm7150",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_venus_profile,
	.data_size        = sizeof(sm7150_venus_profile),
};

static const struct nami_profile_desc sm7150_venus_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "qcom,sm7150",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_venus_profile,
	.data_size        = sizeof(sm7150_venus_profile),
};

static const struct nami_profile_desc sm7150_venus_magpie_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "qcom,sdmmagpie",
	.owner            = "QcomSM7150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7150_venus_profile,
	.data_size        = sizeof(sm7150_venus_profile),
};

#ifndef KERNEL
void nami_qcom_sm7150_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm7150_profile_init(void)
{
	(void)nami_profile_register(&sm7150_gpu_chipid_desc);
	(void)nami_profile_register(&sm7150_gpu_model_desc);
	(void)nami_profile_register(&sm7150_pmic_desc);
	(void)nami_profile_register(&sm7150_mdss_soc_desc);
	(void)nami_profile_register(&sm7150_mdss_compat_desc);
	(void)nami_profile_register(&sm7150_mdss_magpie_desc);
	(void)nami_profile_register(&sm7150_venus_soc_desc);
	(void)nami_profile_register(&sm7150_venus_compat_desc);
	(void)nami_profile_register(&sm7150_venus_magpie_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm7150-profile", nami_qcom_sm7150_profile_init);
#endif
