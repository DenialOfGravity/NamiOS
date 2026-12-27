/*
 * nami_a6xx_catalog.h — Runtime Adreno A6xx chip catalog (SYS-16).
 *
 * Replaces compile-time #if A6_GPU_ID conditionals and inline A620 tables with
 * a single runtime table keyed by chip_id (from FDT qcom,chipid / compatible or
 * /chosen/nami-board), modeled on upstream Linux drivers/gpu/drm/msm/adreno/a6xx_catalog.c.
 *
 * Only Adreno 620 (0x06020000, SM7250 / Pixel 5) is silicon_verified on NamiOS.
 * Structural entries for A618, A619, A640, and A650 keep the catalog ready for
 * future Snapdragon 7xx/8xx bring-ups without claiming silicon verification.
 */
#ifndef _NAMI_A6XX_CATALOG_H_
#define _NAMI_A6XX_CATALOG_H_

#ifdef KERNEL
#include <sys/types.h>
#include <stdbool.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#endif

struct a6xx_reg_val {
	uint32_t reg;
	uint32_t val;
};

struct a6xx_gpucc_regs {
	uint32_t cx_gdscr;
	uint32_t gx_gdscr;
	uint32_t gmu_rcg;
	uint32_t ahb;
	uint32_t cxo;
	uint32_t cx_gmu;
	uint32_t hlos1_vote_smmu;	/* 0 if absent on this SoC */
};

struct a6xx_gcc_regs {
	uint32_t cfg_ahb;
	uint32_t ddrss_gpu_axi;
	uint32_t memnoc_gfx;
	uint32_t snoc_dvm_gfx;
};

struct a6xx_chip_desc {
	uint32_t chip_id;		/* canonical qcom,chipid (e.g. 0x06020000) */
	uint32_t chip_id_mask;		/* family fallback mask when exact rev differs */
	const char *name;
	bool silicon_verified;		/* true only for chips verified on NamiOS silicon */

	/* Default firmware filenames (overridable via /chosen/nami-board) */
	const char *gmu_fw;
	const char *sqe_fw;
	const char *zap_mdt;
	const char *zap_b02;

	/* GMU / HFI / architecture features */
	uint8_t  hfi_version;		/* 1 = legacy (A618), 2 = HFI v2 (A620/A640/A650) */
	bool     gmu_vma_a650;		/* A650-family GMU VMA (PREALLOC_REQ, DTCM @ 0x10004000, separate RSCC) */
	bool     veto_fal10;		/* write GMU_CX_FAL_INTF (0x1f8f0) = 1 */
	bool     has_apriv;		/* program CP_APRIV_CNTL (0x0844) */
	bool     has_bicubic;		/* program TPL1_BICUBIC_WEIGHTS_TABLE_0..4 (0xb608..0xb60c) */
	bool     has_vrm_soc;		/* add TCS1/TCS3 cmd3 for vrm.soc + 4 when in cmd-db */
	uint32_t gmu_log_va;		/* 0x60001000u (A620/A640/A650) or 0x60010000u (A618) */
	uint32_t oob_gpu_set_bit;	/* GMU_H2G_SET bit for OOB_GPU_SET */
	uint32_t oob_gpu_clr_bit;	/* GMU_H2G_SET bit for OOB_GPU_CLEAR */
	uint32_t oob_gpu_ack_bit;	/* GMU_G2H_INFO bit for OOB_GPU_SET ack */
	uint32_t tcs3_cx_val;		/* PDC TCS3 cmd1 data (2 on A618/A620/A650, 3 on A640) */

	/* Core geometry, preemption, and HW quirks */
	uint32_t gmem_size;		/* GMEM bytes (0x80000 = 512 KB, 0x100000 = 1 MB) */
	uint32_t preempt_rec_size;	/* privileged preemption record bytes */
	uint32_t hang_detect_cycles;	/* RBBM_INTERFACE_HANG_INT_CNTL low bits */
	uint32_t pc_dbg_eco_cntl;	/* 0x9e00 */
	uint32_t rb_ccu_cntl;		/* 0x8e07 (blit_init sysmem CCU layout) */
	uint32_t rb_nc_mode_cntl;	/* 0x8e08 */
	uint32_t tpl1_nc_mode_cntl;	/* 0xb604 */
	uint32_t sp_nc_mode_cntl;	/* 0xae02 */
	uint32_t uche_mode_cntl;	/* 0x0e01 */
	uint32_t rbbm_clock_cntl_on;	/* 0x00ae */
	uint32_t gmu_cgc_mode;		/* 0x23b09 */
	uint32_t gmu_cgc_delay;		/* 0x23b0a */
	uint32_t gmu_cgc_hyst;		/* 0x23b0b */

	/* Clock register offsets */
	struct a6xx_gpucc_regs gpucc;
	struct a6xx_gcc_regs   gcc;

	/* Hardware clock gating & CP_PROTECT tables */
	const struct a6xx_reg_val *hwcg_regs;
	uint32_t hwcg_count;
	const uint32_t *protect_regs;
	uint32_t protect_count;
	uint32_t protect_slots;

	/* RPMh BCM names for bus bandwidth voting */
	const char *bcm_mc;
	const char *bcm_sh;
	const char *bcm_cn;
	const char *bcm_acv;

	/* Default GMU OPP when FDT qcom,gmu omits operating-points-v2 */
	uint32_t gmu_default_khz;
	uint32_t gmu_default_lvl;

	/* Fallback GPU OPPs when live FDT is absent or has no GPU OPPs */
	const uint32_t *fallback_gpu_khz;
	const uint32_t *fallback_gpu_lvl;
	uint32_t fallback_gpu_n;

	/* Hardware compute/render capabilities (SYS-18, published to core/nami_gpu.h) */
	uint32_t max_threads_per_threadgroup;
	uint32_t max_threadgroup_memory;
	uint32_t min_linear_texture_alignment;
	uint32_t sample_count_mask;
	uint64_t max_buffer_length;
	uint32_t max_viewport_count;
	uint32_t hw_feature_flags;
};

/* Adreno A6xx hardware capability flags (translated to NAMI_GPU_CAP_* in sweet_a6xx.c) */
#define A6_HW_CAP_UBWC           (1u << 0)
#define A6_HW_CAP_XR10           (1u << 1)
#define A6_HW_CAP_ASTC           (1u << 2)
#define A6_HW_CAP_NONUNIFORM_TG  (1u << 3)
#define A6_HW_CAP_3D             (1u << 4)
#define A6_HW_CAP_ALL_A6XX       (A6_HW_CAP_UBWC | A6_HW_CAP_XR10 | A6_HW_CAP_ASTC | \
                                  A6_HW_CAP_NONUNIFORM_TG | A6_HW_CAP_3D)
#define A6_SAMPLE_MASK_1_2_4     ((1u << 1) | (1u << 2) | (1u << 4))

#define A6_PROT_RDONLY(r, l)	((((uint32_t)(l) & 0x3fffu) << 18) | ((uint32_t)(r) & 0x3ffffu))
#define A6_PROT_NORDWR(r, l)	((1u << 31) | A6_PROT_RDONLY((r), (l)))

/* RPMh ARC voltage corner levels */
#define A6_LVL_MIN_SVS	48u
#define A6_LVL_LOW_SVS	64u
#define A6_LVL_SVS	128u
#define A6_LVL_SVS_L1	192u
#define A6_LVL_SVS_L2	224u
#define A6_LVL_NOM	256u
#define A6_LVL_NOM_L1	320u
#define A6_LVL_TURBO	384u

/* GPU-39: Adreno 620 hardware clock gating (upstream Linux a6xx_catalog.c a620_hwcg) */
static const struct a6xx_reg_val a620_hwcg_regs[] = {
	{ 0x00b0, 0x02222222u }, { 0x00b4, 0x02222220u }, { 0x00b8, 0x00000080u }, { 0x00bc, 0x0000f3cfu },
	{ 0x00c0, 0x02222222u }, { 0x00c4, 0x22222222u }, { 0x00c8, 0x22222222u }, { 0x00cc, 0x00022222u },
	{ 0x00d0, 0x11111111u }, { 0x00d4, 0x11111111u }, { 0x00d8, 0x11111111u }, { 0x00dc, 0x00011111u },
	{ 0x00e0, 0x77777777u }, { 0x00e4, 0x77777777u }, { 0x00e8, 0x77777777u }, { 0x00ec, 0x00077777u },
	{ 0x00f0, 0x22222222u }, { 0x00f4, 0x01002222u }, { 0x00f8, 0x00002220u }, { 0x0100, 0x00040f00u },
	{ 0x0104, 0x25222022u }, { 0x0105, 0x00005555u }, { 0x0106, 0x00000011u }, { 0x0107, 0x00445044u },
	{ 0x0108, 0x04222222u }, { 0x0111, 0x00002222u }, { 0x0114, 0x00222222u }, { 0x0117, 0x00000002u },
	{ 0x011b, 0x00002222u }, { 0x0109, 0x00004000u }, { 0x0112, 0x00002222u }, { 0x0115, 0x00000200u },
	{ 0x011c, 0x00000000u }, { 0x010a, 0x00000000u }, { 0x0113, 0x00000000u }, { 0x0116, 0x04104004u },
	{ 0x011d, 0x00000000u }, { 0x0120, 0x00000222u }, { 0x0121, 0x00000111u }, { 0x0122, 0x00000777u },
	{ 0x010b, 0x22222222u }, { 0x0110, 0x00000004u }, { 0x010f, 0x00000002u }, { 0x0533, 0x00000182u },
	{ 0x0044, 0x00000000u }, { 0x0042, 0x00000000u }, { 0x0118, 0x00000222u }, { 0x0119, 0x00000111u },
	{ 0x011a, 0x00000555u },
};

/* GPU-39: Adreno 620/650 CP_PROTECT (upstream Linux a6xx_catalog.c a650_protect_regs, 48 slots) */
static const uint32_t a650_protect_regs[] = {
	A6_PROT_RDONLY(0x00000, 0x04ff), A6_PROT_RDONLY(0x00501, 0x0005), A6_PROT_RDONLY(0x0050b, 0x02f4),
	A6_PROT_NORDWR(0x0050e, 0x0000), A6_PROT_NORDWR(0x00510, 0x0000), A6_PROT_NORDWR(0x00534, 0x0000),
	A6_PROT_NORDWR(0x00800, 0x0082), A6_PROT_NORDWR(0x008a0, 0x0008), A6_PROT_NORDWR(0x008ab, 0x0024),
	A6_PROT_RDONLY(0x008de, 0x00ae), A6_PROT_NORDWR(0x00900, 0x004d), A6_PROT_NORDWR(0x0098d, 0x0272),
	A6_PROT_NORDWR(0x00e00, 0x0001), A6_PROT_NORDWR(0x00e03, 0x000c), A6_PROT_NORDWR(0x03c00, 0x00c3),
	A6_PROT_RDONLY(0x03cc4, 0x1fff), A6_PROT_NORDWR(0x08630, 0x01cf), A6_PROT_NORDWR(0x08e00, 0x0000),
	A6_PROT_NORDWR(0x08e08, 0x0000), A6_PROT_NORDWR(0x08e50, 0x001f), A6_PROT_NORDWR(0x08e80, 0x027f),
	A6_PROT_NORDWR(0x09624, 0x01db), A6_PROT_NORDWR(0x09e60, 0x0011), A6_PROT_NORDWR(0x09e78, 0x0187),
	A6_PROT_NORDWR(0x0a630, 0x01cf), A6_PROT_NORDWR(0x0ae02, 0x0000), A6_PROT_NORDWR(0x0ae50, 0x032f),
	A6_PROT_NORDWR(0x0b604, 0x0000), A6_PROT_NORDWR(0x0b608, 0x0007), A6_PROT_NORDWR(0x0be02, 0x0001),
	A6_PROT_NORDWR(0x0be20, 0x17df), A6_PROT_NORDWR(0x0f000, 0x0bff), A6_PROT_RDONLY(0x0fc00, 0x1fff),
	A6_PROT_NORDWR(0x18400, 0x1fff), A6_PROT_NORDWR(0x1a800, 0x1fff), A6_PROT_NORDWR(0x1f400, 0x0443),
	A6_PROT_RDONLY(0x1f844, 0x007b), A6_PROT_NORDWR(0x1f887, 0x001b), A6_PROT_NORDWR(0x1f8c0, 0x0000),
};

static const uint32_t a620_fallback_khz[] = { 0, 275000, 400000, 500000, 625000 };
static const uint32_t a620_fallback_lvl[] = { 0, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM };

static const uint32_t a618_fallback_khz[] = { 0, 180000, 267000, 355000, 430000, 565000 };
static const uint32_t a618_fallback_lvl[] = { 0, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const uint32_t a640_fallback_khz[] = { 0, 257000, 345000, 427000, 499000, 585000 };
static const uint32_t a640_fallback_lvl[] = { 0, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const uint32_t a650_fallback_khz[] = { 0, 305000, 400000, 490000, 525000, 587000 };
static const uint32_t a650_fallback_lvl[] = { 0, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const struct a6xx_chip_desc a6xx_chip_catalog[] = {
	/* Adreno 620 — Qualcomm SM7250 (lito / Snapdragon 765G, Google Pixel 5 redfin): SILICON-VERIFIED */
	{
		.chip_id = 0x06020000u,
		.chip_id_mask = 0xffffff00u,
		.name = "Adreno 620",
		.silicon_verified = true,
		.gmu_fw = "a650_gmu.bin",
		.sqe_fw = "a650_sqe.fw",
		.zap_mdt = "a620_zap.mdt",
		.zap_b02 = "a620_zap.b02",
		.hfi_version = 2,
		.gmu_vma_a650 = true,
		.veto_fal10 = true,
		.has_apriv = true,
		.has_bicubic = true,
		.has_vrm_soc = true,
		.gmu_log_va = 0x60001000u,
		.oob_gpu_set_bit = 30u,
		.oob_gpu_clr_bit = 31u,
		.oob_gpu_ack_bit = 31u,
		.tcs3_cx_val = 2u,
		.gmem_size = 0x80000u,
		.preempt_rec_size = 0x00440000u,
		.hang_detect_cycles = 0x3ffffu,
		.pc_dbg_eco_cntl = 0x00010000u | (1u << 9),
		.rb_ccu_cntl = 0x08000000u,
		.rb_nc_mode_cntl = (1u << 4) | (1u << 1),
		.tpl1_nc_mode_cntl = (1u << 1),
		.sp_nc_mode_cntl = (2u << 4) | (1u << 1),
		.uche_mode_cntl = (1u << 21),
		.rbbm_clock_cntl_on = 0x8aa8aa82u,
		.gmu_cgc_mode = 0x00020200u,
		.gmu_cgc_delay = 0x00010111u,
		.gmu_cgc_hyst = 0x00005555u,
		.gpucc = {
			.cx_gdscr = 0x106cu,
			.gx_gdscr = 0x100cu,
			.gmu_rcg = 0x1120u,
			.ahb = 0x1078u,
			.cxo = 0x109cu,
			.cx_gmu = 0x1098u,
			.hlos1_vote_smmu = 0x5000u,
		},
		.gcc = {
			.cfg_ahb = 0x71004u,
			.ddrss_gpu_axi = 0x71154u,
			.memnoc_gfx = 0x7100cu,
			.snoc_dvm_gfx = 0x71018u,
		},
		.hwcg_regs = a620_hwcg_regs,
		.hwcg_count = (uint32_t)(sizeof(a620_hwcg_regs) / sizeof(a620_hwcg_regs[0])),
		.protect_regs = a650_protect_regs,
		.protect_count = (uint32_t)(sizeof(a650_protect_regs) / sizeof(a650_protect_regs[0])),
		.protect_slots = 48u,
		.bcm_mc = "MC0",
		.bcm_sh = "SH0",
		.bcm_cn = "CN0",
		.bcm_acv = "ACV",
		.gmu_default_khz = 200000u,
		.gmu_default_lvl = A6_LVL_MIN_SVS,
		.fallback_gpu_khz = a620_fallback_khz,
		.fallback_gpu_lvl = a620_fallback_lvl,
		.fallback_gpu_n = (uint32_t)(sizeof(a620_fallback_khz) / sizeof(a620_fallback_khz[0])),
		.max_threads_per_threadgroup = 1024u,
		.max_threadgroup_memory = 32768u,
		.min_linear_texture_alignment = 64u,
		.sample_count_mask = A6_SAMPLE_MASK_1_2_4,
		.max_buffer_length = 256ull << 20,
		.max_viewport_count = 16u,
		.hw_feature_flags = A6_HW_CAP_ALL_A6XX,
	},

	/* Adreno 618 — Qualcomm SM7150 (Snapdragon 730G, e.g. Pixel 4a sunfish): UNVERIFIED structural slot */
	{
		.chip_id = 0x06010800u,
		.chip_id_mask = 0xffffff00u,
		.name = "Adreno 618",
		.silicon_verified = false,
		.gmu_fw = "a630_gmu.bin",
		.sqe_fw = "a630_sqe.fw",
		.zap_mdt = "a615_zap.mdt",
		.zap_b02 = "a615_zap.b02",
		.hfi_version = 1,
		.gmu_vma_a650 = false,
		.veto_fal10 = false,
		.has_apriv = false,
		.has_bicubic = false,
		.has_vrm_soc = false,
		.gmu_log_va = 0x60010000u,
		.oob_gpu_set_bit = 26u,
		.oob_gpu_clr_bit = 27u,
		.oob_gpu_ack_bit = 27u,
		.tcs3_cx_val = 2u,
		.gmem_size = 0x80000u,
		.preempt_rec_size = 0x00400000u,
		.hang_detect_cycles = 0x1ffffu,
		.pc_dbg_eco_cntl = 0x00180000u,
		.rb_ccu_cntl = 0x08000000u,
		.rb_nc_mode_cntl = (1u << 1),
		.tpl1_nc_mode_cntl = (1u << 1),
		.sp_nc_mode_cntl = (1u << 1),
		.uche_mode_cntl = (1u << 21),
		.rbbm_clock_cntl_on = 0u,
		.gmu_cgc_mode = 0u,
		.gmu_cgc_delay = 0u,
		.gmu_cgc_hyst = 0u,
		.gpucc = {
			.cx_gdscr = 0x106cu,
			.gx_gdscr = 0x100cu,
			.gmu_rcg = 0x1120u,
			.ahb = 0x1078u,
			.cxo = 0x109cu,
			.cx_gmu = 0x1098u,
			.hlos1_vote_smmu = 0u,
		},
		.gcc = {
			.cfg_ahb = 0x71004u,
			.ddrss_gpu_axi = 0x71154u,
			.memnoc_gfx = 0x7100cu,
			.snoc_dvm_gfx = 0x71018u,
		},
		.hwcg_regs = NULL,
		.hwcg_count = 0u,
		.protect_regs = NULL,
		.protect_count = 0u,
		.protect_slots = 32u,
		.bcm_mc = "MC0",
		.bcm_sh = "SH0",
		.bcm_cn = "CN0",
		.bcm_acv = NULL,
		.gmu_default_khz = 200000u,
		.gmu_default_lvl = A6_LVL_MIN_SVS,
		.fallback_gpu_khz = a618_fallback_khz,
		.fallback_gpu_lvl = a618_fallback_lvl,
		.fallback_gpu_n = (uint32_t)(sizeof(a618_fallback_khz) / sizeof(a618_fallback_khz[0])),
		.max_threads_per_threadgroup = 1024u,
		.max_threadgroup_memory = 32768u,
		.min_linear_texture_alignment = 64u,
		.sample_count_mask = A6_SAMPLE_MASK_1_2_4,
		.max_buffer_length = 256ull << 20,
		.max_viewport_count = 16u,
		.hw_feature_flags = A6_HW_CAP_ALL_A6XX,
	},

	/* Adreno 619 — Qualcomm SM6350/SM7225 (Snapdragon 750G/695): UNVERIFIED structural slot */
	{
		.chip_id = 0x06010900u,
		.chip_id_mask = 0xffffff00u,
		.name = "Adreno 619",
		.silicon_verified = false,
		.gmu_fw = "a650_gmu.bin",
		.sqe_fw = "a650_sqe.fw",
		.zap_mdt = "a619_zap.mdt",
		.zap_b02 = "a619_zap.b02",
		.hfi_version = 2,
		.gmu_vma_a650 = true,
		.veto_fal10 = true,
		.has_apriv = true,
		.has_bicubic = true,
		.has_vrm_soc = true,
		.gmu_log_va = 0x60001000u,
		.oob_gpu_set_bit = 30u,
		.oob_gpu_clr_bit = 31u,
		.oob_gpu_ack_bit = 31u,
		.tcs3_cx_val = 2u,
		.gmem_size = 0x80000u,
		.preempt_rec_size = 0x00440000u,
		.hang_detect_cycles = 0x3ffffu,
		.pc_dbg_eco_cntl = 0x00010000u,
		.rb_ccu_cntl = 0x08000000u,
		.rb_nc_mode_cntl = (1u << 4) | (1u << 1),
		.tpl1_nc_mode_cntl = (1u << 1),
		.sp_nc_mode_cntl = (2u << 4) | (1u << 1),
		.uche_mode_cntl = (1u << 21),
		.rbbm_clock_cntl_on = 0x8aa8aa82u,
		.gmu_cgc_mode = 0x00020200u,
		.gmu_cgc_delay = 0x00010111u,
		.gmu_cgc_hyst = 0x00005555u,
		.gpucc = {
			.cx_gdscr = 0x106cu,
			.gx_gdscr = 0x100cu,
			.gmu_rcg = 0x1120u,
			.ahb = 0x1078u,
			.cxo = 0x109cu,
			.cx_gmu = 0x1098u,
			.hlos1_vote_smmu = 0x5000u,
		},
		.gcc = {
			.cfg_ahb = 0x71004u,
			.ddrss_gpu_axi = 0x71154u,
			.memnoc_gfx = 0x7100cu,
			.snoc_dvm_gfx = 0x71018u,
		},
		.hwcg_regs = NULL,
		.hwcg_count = 0u,
		.protect_regs = a650_protect_regs,
		.protect_count = (uint32_t)(sizeof(a650_protect_regs) / sizeof(a650_protect_regs[0])),
		.protect_slots = 48u,
		.bcm_mc = "MC0",
		.bcm_sh = "SH0",
		.bcm_cn = "CN0",
		.bcm_acv = "ACV",
		.gmu_default_khz = 200000u,
		.gmu_default_lvl = A6_LVL_MIN_SVS,
		.fallback_gpu_khz = a620_fallback_khz,
		.fallback_gpu_lvl = a620_fallback_lvl,
		.fallback_gpu_n = (uint32_t)(sizeof(a620_fallback_khz) / sizeof(a620_fallback_khz[0])),
		.max_threads_per_threadgroup = 1024u,
		.max_threadgroup_memory = 32768u,
		.min_linear_texture_alignment = 64u,
		.sample_count_mask = A6_SAMPLE_MASK_1_2_4,
		.max_buffer_length = 256ull << 20,
		.max_viewport_count = 16u,
		.hw_feature_flags = A6_HW_CAP_ALL_A6XX,
	},

	/* Adreno 640 — Qualcomm SM8150 (Snapdragon 855, e.g. Pixel 4 flame): UNVERIFIED structural slot */
	{
		.chip_id = 0x06040001u,
		.chip_id_mask = 0xffffff00u,
		.name = "Adreno 640",
		.silicon_verified = false,
		.gmu_fw = "a640_gmu.bin",
		.sqe_fw = "a630_sqe.fw",
		.zap_mdt = "a640_zap.mdt",
		.zap_b02 = "a640_zap.b02",
		.hfi_version = 2,
		.gmu_vma_a650 = false,
		.veto_fal10 = false,
		.has_apriv = false,
		.has_bicubic = false,
		.has_vrm_soc = false,
		.gmu_log_va = 0x60001000u,
		.oob_gpu_set_bit = 26u,
		.oob_gpu_clr_bit = 27u,
		.oob_gpu_ack_bit = 27u,
		.tcs3_cx_val = 3u,
		.gmem_size = 0x100000u,
		.preempt_rec_size = 0x00400000u,
		.hang_detect_cycles = 0x1ffffu,
		.pc_dbg_eco_cntl = 0x00180000u,
		.rb_ccu_cntl = 0x10000000u,
		.rb_nc_mode_cntl = (1u << 4) | (2u << 1),
		.tpl1_nc_mode_cntl = (2u << 1),
		.sp_nc_mode_cntl = (2u << 1),
		.uche_mode_cntl = (2u << 21),
		.rbbm_clock_cntl_on = 0u,
		.gmu_cgc_mode = 0u,
		.gmu_cgc_delay = 0u,
		.gmu_cgc_hyst = 0u,
		.gpucc = {
			.cx_gdscr = 0x106cu,
			.gx_gdscr = 0x100cu,
			.gmu_rcg = 0x1120u,
			.ahb = 0x1078u,
			.cxo = 0x109cu,
			.cx_gmu = 0x1098u,
			.hlos1_vote_smmu = 0u,
		},
		.gcc = {
			.cfg_ahb = 0x71004u,
			.ddrss_gpu_axi = 0x71154u,
			.memnoc_gfx = 0x7100cu,
			.snoc_dvm_gfx = 0x71018u,
		},
		.hwcg_regs = NULL,
		.hwcg_count = 0u,
		.protect_regs = NULL,
		.protect_count = 0u,
		.protect_slots = 32u,
		.bcm_mc = "MC0",
		.bcm_sh = "SH0",
		.bcm_cn = "CN0",
		.bcm_acv = "ACV",
		.gmu_default_khz = 200000u,
		.gmu_default_lvl = A6_LVL_MIN_SVS,
		.fallback_gpu_khz = a640_fallback_khz,
		.fallback_gpu_lvl = a640_fallback_lvl,
		.fallback_gpu_n = (uint32_t)(sizeof(a640_fallback_khz) / sizeof(a640_fallback_khz[0])),
		.max_threads_per_threadgroup = 1024u,
		.max_threadgroup_memory = 32768u,
		.min_linear_texture_alignment = 64u,
		.sample_count_mask = A6_SAMPLE_MASK_1_2_4,
		.max_buffer_length = 256ull << 20,
		.max_viewport_count = 16u,
		.hw_feature_flags = A6_HW_CAP_ALL_A6XX,
	},

	/* Adreno 650 — Qualcomm SM8250 (Snapdragon 865): UNVERIFIED structural slot */
	{
		.chip_id = 0x06050002u,
		.chip_id_mask = 0xffffff00u,
		.name = "Adreno 650",
		.silicon_verified = false,
		.gmu_fw = "a650_gmu.bin",
		.sqe_fw = "a650_sqe.fw",
		.zap_mdt = "a650_zap.mdt",
		.zap_b02 = "a650_zap.b02",
		.hfi_version = 2,
		.gmu_vma_a650 = true,
		.veto_fal10 = true,
		.has_apriv = true,
		.has_bicubic = true,
		.has_vrm_soc = true,
		.gmu_log_va = 0x60001000u,
		.oob_gpu_set_bit = 30u,
		.oob_gpu_clr_bit = 31u,
		.oob_gpu_ack_bit = 31u,
		.tcs3_cx_val = 2u,
		.gmem_size = 0x100000u,
		.preempt_rec_size = 0x00440000u,
		.hang_detect_cycles = 0x3ffffu,
		.pc_dbg_eco_cntl = 0x00010000u,
		.rb_ccu_cntl = 0x10000000u,
		.rb_nc_mode_cntl = (1u << 4) | (2u << 1),
		.tpl1_nc_mode_cntl = (2u << 1),
		.sp_nc_mode_cntl = (2u << 4) | (2u << 1),
		.uche_mode_cntl = (2u << 21),
		.rbbm_clock_cntl_on = 0x8aa8aa82u,
		.gmu_cgc_mode = 0x00020200u,
		.gmu_cgc_delay = 0x00010111u,
		.gmu_cgc_hyst = 0x00005555u,
		.gpucc = {
			.cx_gdscr = 0x106cu,
			.gx_gdscr = 0x100cu,
			.gmu_rcg = 0x1120u,
			.ahb = 0x1078u,
			.cxo = 0x109cu,
			.cx_gmu = 0x1098u,
			.hlos1_vote_smmu = 0x5000u,
		},
		.gcc = {
			.cfg_ahb = 0x71004u,
			.ddrss_gpu_axi = 0x71154u,
			.memnoc_gfx = 0x7100cu,
			.snoc_dvm_gfx = 0x71018u,
		},
		.hwcg_regs = NULL,
		.hwcg_count = 0u,
		.protect_regs = a650_protect_regs,
		.protect_count = (uint32_t)(sizeof(a650_protect_regs) / sizeof(a650_protect_regs[0])),
		.protect_slots = 48u,
		.bcm_mc = "MC0",
		.bcm_sh = "SH0",
		.bcm_cn = "CN0",
		.bcm_acv = "ACV",
		.gmu_default_khz = 200000u,
		.gmu_default_lvl = A6_LVL_MIN_SVS,
		.fallback_gpu_khz = a650_fallback_khz,
		.fallback_gpu_lvl = a650_fallback_lvl,
		.fallback_gpu_n = (uint32_t)(sizeof(a650_fallback_khz) / sizeof(a650_fallback_khz[0])),
		.max_threads_per_threadgroup = 1024u,
		.max_threadgroup_memory = 32768u,
		.min_linear_texture_alignment = 64u,
		.sample_count_mask = A6_SAMPLE_MASK_1_2_4,
		.max_buffer_length = 256ull << 20,
		.max_viewport_count = 16u,
		.hw_feature_flags = A6_HW_CAP_ALL_A6XX,
	},
};

static inline const struct a6xx_chip_desc *
a6xx_catalog_find(uint32_t chip_id)
{
	if (chip_id == 0) {
		return NULL;
	}
	const size_t n = sizeof(a6xx_chip_catalog) / sizeof(a6xx_chip_catalog[0]);
	for (size_t i = 0; i < n; i++) {
		if (a6xx_chip_catalog[i].chip_id == chip_id) {
			return &a6xx_chip_catalog[i];
		}
	}
	for (size_t i = 0; i < n; i++) {
		uint32_t mask = a6xx_chip_catalog[i].chip_id_mask;
		if (mask != 0 && (chip_id & mask) == (a6xx_chip_catalog[i].chip_id & mask)) {
			return &a6xx_chip_catalog[i];
		}
	}
	return NULL;
}

#endif /* !_NAMI_A6XX_CATALOG_H_ */
