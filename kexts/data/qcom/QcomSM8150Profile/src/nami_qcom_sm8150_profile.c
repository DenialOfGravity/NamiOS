/*
 * nami_qcom_sm8150_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM8150 (Snapdragon 855 / msmnile, e.g. Pixel 4 flame) (SYS-53).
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

/* ---- Adreno 640 (SM8150 / msmnile) structural hardware tables ---- */

/* Legacy non-A650 GMU RSC sequencer uCode (upstream Linux a6xx_gmu.c:626-630). */
static const uint32_t sm8150_rsc_seq[] = {
	0xa7a506a0u, 0xa1e6a6e7u, 0xa2e081e1u, 0xe9a982e2u, 0x0020e8a8u,
};

static const struct nami_a6xx_reg_val sm8150_rscc_regs[] = {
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

static const uint32_t sm8150_pdc_seq[] = {
	0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu,
};

/* Adreno 640 hardware clock gating (upstream Linux v6.14 a6xx_catalog.c a640_hwcg, 49 regs). */
static const struct nami_a6xx_reg_val sm8150_a640_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, { 0x00b4u, 0x02222220u }, { 0x00b8u, 0x00000080u }, { 0x00bcu, 0x0000f3cfu },
	{ 0x00c0u, 0x02222222u }, { 0x00c4u, 0x22222222u }, { 0x00c8u, 0x22222222u }, { 0x00ccu, 0x00022222u },
	{ 0x00d0u, 0x11111111u }, { 0x00d4u, 0x11111111u }, { 0x00d8u, 0x11111111u }, { 0x00dcu, 0x00011111u },
	{ 0x00e0u, 0x77777777u }, { 0x00e4u, 0x77777777u }, { 0x00e8u, 0x77777777u }, { 0x00ecu, 0x00077777u },
	{ 0x00f0u, 0x22222222u }, { 0x00f4u, 0x01002222u }, { 0x00f8u, 0x00002220u }, { 0x0100u, 0x00040f00u },
	{ 0x0104u, 0x05222022u }, { 0x0105u, 0x00005555u }, { 0x0106u, 0x00000011u }, { 0x0107u, 0x00445044u },
	{ 0x0108u, 0x04222222u }, { 0x0111u, 0x00002222u }, { 0x0114u, 0x00222222u }, { 0x0117u, 0x00000002u },
	{ 0x011bu, 0x00002222u }, { 0x0109u, 0x00004000u }, { 0x0112u, 0x00002222u }, { 0x0115u, 0x00000200u },
	{ 0x011cu, 0x00000000u }, { 0x010au, 0x00000000u }, { 0x0113u, 0x00000000u }, { 0x0116u, 0x04104004u },
	{ 0x011du, 0x00000000u }, { 0x0120u, 0x00000222u }, { 0x0121u, 0x00000111u }, { 0x0122u, 0x00000000u },
	{ 0x010bu, 0x22222222u }, { 0x0110u, 0x00000004u }, { 0x010fu, 0x00000002u }, { 0x0533u, 0x00000182u },
	{ 0x0044u, 0x00000000u }, { 0x0042u, 0x00000000u }, { 0x0118u, 0x00000222u }, { 0x0119u, 0x00000111u },
	{ 0x011au, 0x00000555u },
};

/* Adreno 640 CP_PROTECT (upstream Linux v6.14 a6xx_catalog.c a630_protect_regs, 32 slots). */
static const uint32_t sm8150_a640_protect_regs[] = {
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

static const uint32_t sm8150_a640_fallback_khz[] = { 0u, 257000u, 345000u, 427000u, 499000u, 585000u };
static const uint32_t sm8150_a640_fallback_lvl[] = { 0u, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const struct nami_a6xx_profile sm8150_a640_profile = {
	.chip_id                      = 0x06040001u,
	.chip_id_mask                 = 0xffffff00u,
	.name                         = "Adreno 640",
	.silicon_verified             = false,
	.gmu_fw                       = "a640_gmu.bin",
	.sqe_fw                       = "a630_sqe.fw",
	.zap_mdt                      = "a640_zap.mdt",
	.zap_b02                      = "a640_zap.b02",
	.hfi_version                  = 2u,
	.gmu_vma_a650                 = false,
	.veto_fal10                   = false,
	.has_apriv                    = false,
	.has_bicubic                  = false,
	.has_vrm_soc                  = false,
	.gmu_log_va                   = 0x60001000u,
	.oob_gpu_set_bit              = 26u,
	.oob_gpu_clr_bit              = 27u,
	.oob_gpu_ack_bit              = 27u,
	.tcs3_cx_val                  = 3u,
	.gmem_size                    = 0x100000u,
	.preempt_rec_size             = 0x00400000u,
	.hang_detect_cycles           = 0x1ffffu,
	.pc_dbg_eco_cntl              = 0x00180000u,
	.rb_ccu_cntl                  = 0x10000000u,
	.rb_nc_mode_cntl              = (1u << 4) | (2u << 1),
	.tpl1_nc_mode_cntl            = (2u << 1),
	.sp_nc_mode_cntl              = (2u << 1),
	.uche_mode_cntl               = (2u << 21),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00020202u,
	.gmu_cgc_delay                = 0x00010111u,
	.gmu_cgc_hyst                 = 0x00005555u,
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
		/* Verified against Linux v6.14 gcc-sm8150.c:1574 & LOS msm-4.14 gcc-sm8150.c:2008 (0x36004 is gcc_tsif_ahb_clk) */
		.cfg_ahb              = 0x71004u,
		.ddrss_gpu_axi        = 0x71154u,
		.memnoc_gfx           = 0x7100cu,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.rsc_seq                      = sm8150_rsc_seq,
	.rsc_seq_count                = (uint32_t)(sizeof(sm8150_rsc_seq) / sizeof(sm8150_rsc_seq[0])),
	.rscc_regs                    = sm8150_rscc_regs,
	.rscc_reg_count               = (uint32_t)(sizeof(sm8150_rscc_regs) / sizeof(sm8150_rscc_regs[0])),
	.pdc_seq                      = sm8150_pdc_seq,
	.pdc_seq_count                = (uint32_t)(sizeof(sm8150_pdc_seq) / sizeof(sm8150_pdc_seq[0])),
	.hwcg_regs                    = sm8150_a640_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm8150_a640_hwcg_regs) / sizeof(sm8150_a640_hwcg_regs[0])),
	.protect_regs                 = sm8150_a640_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm8150_a640_protect_regs) / sizeof(sm8150_a640_protect_regs[0])),
	.protect_slots                = 32u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A6_LVL_MIN_SVS,
	.fallback_gpu_khz             = sm8150_a640_fallback_khz,
	.fallback_gpu_lvl             = sm8150_a640_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm8150_a640_fallback_khz) / sizeof(sm8150_a640_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A6_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A6_HW_CAP_ALL_A6XX,
	.highest_bank_bit             = 15u,
	.ubwc_swizzle                 = 6u,
	.macrotile_mode               = 0u,
	.ubwc_version                 = 3u,
};

/* ---- Qualcomm SM8150 PMIC layout: PM8150 (SID 0) + PM8150B (SID 2) + PM8150L (SID 4/5) ---- */

static const struct nami_qcom_pmic_profile sm8150_pmic_profile = {
	.name              = "PM8150+PM8150B+PM8150L",
	.soc               = "sm8150",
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

	.charger_sid       = 2u,
	.bcl_sid           = 2u,
	.adc_sid           = 2u,
	.qg_sid            = 2u,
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

	.flash_sid         = 5u,
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 4u,
	.volup_sid         = 0u,
	.flash_base        = 0xd300u,
	.temp_alarm_base   = 0x2400u,
	.volup_base        = 0xc500u, /* PM8150 GPIO6 on Pixel 4 */
	.pdc_pmic_pin      = 1u,
};

/* ---- Qualcomm SM8150 MDSS / DPU 5.0 display & QSEED3 profile (SYS-60; unverified on silicon) ---- */

static const struct nami_mdss_profile sm8150_mdss_profile = {
	.name                 = "SM8150 DPU 5.0",
	.soc                  = "sm8150",
	.silicon_verified     = false,
	.dpu_major            = 5u,
	.dpu_minor            = 0u,
	.scaler_kind          = NAMI_MDSS_SCALER_QSEED3,
	.ubwc_dec_version     = 3u,
	.ubwc_enc_version     = 3u,
	.ubwc_hbb             = 15u,
	.ubwc_swizzle         = 6u,
	.ubwc_macrotile       = 0u,
	.ubwc_has_ctrl2       = false,
	.ubwc_static_force    = false,
	.reserved0            = 0u,
	.mdss_ubwc_static     = 0x42eu, /* msm_mdss_setup_ubwc_dec_30: swz=6 | static=1 | (hbb-13)<<4 | enc3.0 */
	.ubwc_ctrl2           = 0u,
	.ubwc_pred_mode       = 0u,
	.mdp_smmu_sid         = 0x800u,
	.mdp_smmu_mask        = 0x420u,
	.max_scaler_linewidth = 2560u,
	.m2_preload_h         = 4u,
	.m2_preload_v         = 4u,
	.num_ctls             = 6u,
	.num_vigs             = 4u,
	.num_dmas             = 4u,
	.has_dest_scaler      = true,
};

/*
 * Qualcomm SM8150 Venus 5.x video codec profile (SYS-60 Step 4; unverified on silicon).
 * Clock (3 GCC AXI clocks, 4 VideoCC branches), Trion PLL0, TBU vote, and SMMU stream IDs
 * verified against Linux v6.14 (`videocc-sm8150.c`, `gcc-sm8150.c`) and LOS-msm4.14
 * (`sm8150-vidc.dtsi`). RPMh BCM names are unconfirmed without a live cmd-db dump (left
 * NULL/0) and LLCC slice activation (`vidsc0`/`vidsc1`) is flagged via `needs_llcc_slices`
 * so QcomVenus declines safely until confirmed on silicon.
 */
static const struct nami_venus_branch sm8150_venus_branches[] = {
	{ "mvsc_core", 0x850u, 0u, { 0u, 0u, 0u } },
	{ "mvs0_core", 0x890u, 1u, { 0u, 0u, 0u } },
	{ "mvs1_core", 0x8d0u, 1u, { 0u, 0u, 0u } },
	{ "iris_ahb",  0x8f4u, 1u, { 0u, 0u, 0u } },
};

static const struct nami_venus_profile sm8150_venus_profile = {
	.name                = "SM8150 Venus 5.x",
	.soc                 = "sm8150",
	.silicon_verified    = false,
	.hfi_version         = 4u,
	.pas_id              = 9u,
	.needs_llcc_slices   = true,
	.gcc_ahb_off         = 0xb004u,
	.gcc_xo_off          = 0xb040u,
	.gcc_axi_offs        = { 0xb024u, 0xb028u, 0xb02cu, 0u }, /* axi0, axi1, axic */
	.gcc_axi_count       = 3u,
	.gcc_tbu_vote_off    = 0x7d054u,
	.efuse_video_off     = 0u,
	.efuse_low_fmax_mask = 0u,
	.pll_l_low_fmax      = 0u,
	.efuse_required      = false,
	.pll0 = {
		.type          = NAMI_ALPHA_PLL_TRION,
		.offset        = 0x42cu,
		.l             = 0x14u,
		.alpha         = 0xd555u,
		.cal_l         = 0x44u,
		.config_ctl    = 0x20485699u,
		.config_ctl_u  = 0x00002267u,
		.config_ctl_u1 = 0x00000024u,
		.user_ctl      = 0x00000000u,
		.user_ctl_u    = 0x00000805u,
		.user_ctl_u1   = 0x000000d0u,
		.test_ctl      = 0x0u,
		.test_ctl_u    = 0x0u,
		.test_ctl_u1   = 0x00000020u,
	},
	.vcc_end_off         = 0xb94u,
	.iris_rcg_off        = 0x7f0u,
	.iris_rcg_src        = 1u,
	.iris_rcg_divf       = 3u,
	.gdsc_mvsc_off       = 0x814u,
	.gdsc_mvs0_off       = 0x874u,
	.gdsc_mvs1_off       = 0x8b4u,
	.vcc_xo_off          = 0x984u,
	.branches            = sm8150_venus_branches,
	.branch_count        = (uint32_t)(sizeof(sm8150_venus_branches) / sizeof(sm8150_venus_branches[0])),
	.rpmh_rail           = "mmcx.lvl",
	.rpmh_rail_corner    = 64u,
	.bcms                = NULL,   /* unconfirmed without live cmd-db dump */
	.bcm_count           = 0u,
	.bcm_fallback_a      = NULL,
	.bcm_fallback_b      = NULL,
	.smmu_ns_sids        = {
		{ 0x1300u, 0x0u },     /* sm8150-vidc.dtsi: 0x1300 mask 0x60 expanded */
		{ 0x1320u, 0x0u },
		{ 0x1340u, 0x0u },
		{ 0x1360u, 0x0u },
	},
	.smmu_ns_sid_count   = 4u,
	.smmu_np_sid         = { 0x1304u, 0x60u },
};

static const struct nami_profile_desc sm8150_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "0x060400*",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_a640_profile,
	.data_size        = sizeof(sm8150_a640_profile),
};

static const struct nami_profile_desc sm8150_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "Adreno 640",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_a640_profile,
	.data_size        = sizeof(sm8150_a640_profile),
};

static const struct nami_profile_desc sm8150_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_pmic_profile,
	.data_size        = sizeof(sm8150_pmic_profile),
};

static const struct nami_profile_desc sm8150_mdss_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_mdss_profile,
	.data_size        = sizeof(sm8150_mdss_profile),
};

static const struct nami_profile_desc sm8150_mdss_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_mdss_profile,
	.data_size        = sizeof(sm8150_mdss_profile),
};

static const struct nami_profile_desc sm8150_mdss_nile_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_MDSS_PROFILE_DOMAIN,
	.key              = "qcom,msmnile",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_mdss_profile,
	.data_size        = sizeof(sm8150_mdss_profile),
};

static const struct nami_profile_desc sm8150_venus_soc_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_venus_profile,
	.data_size        = sizeof(sm8150_venus_profile),
};

static const struct nami_profile_desc sm8150_venus_compat_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "qcom,sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_venus_profile,
	.data_size        = sizeof(sm8150_venus_profile),
};

static const struct nami_profile_desc sm8150_venus_nile_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_VENUS_PROFILE_DOMAIN,
	.key              = "qcom,msmnile",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_VENUS_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_venus_profile,
	.data_size        = sizeof(sm8150_venus_profile),
};

#ifndef KERNEL
void nami_qcom_sm8150_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm8150_profile_init(void)
{
	(void)nami_profile_register(&sm8150_gpu_chipid_desc);
	(void)nami_profile_register(&sm8150_gpu_model_desc);
	(void)nami_profile_register(&sm8150_pmic_desc);
	(void)nami_profile_register(&sm8150_mdss_soc_desc);
	(void)nami_profile_register(&sm8150_mdss_compat_desc);
	(void)nami_profile_register(&sm8150_mdss_nile_desc);
	(void)nami_profile_register(&sm8150_venus_soc_desc);
	(void)nami_profile_register(&sm8150_venus_compat_desc);
	(void)nami_profile_register(&sm8150_venus_nile_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm8150-profile", nami_qcom_sm8150_profile_init);
#endif
