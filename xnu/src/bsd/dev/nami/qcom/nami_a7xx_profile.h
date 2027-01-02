/*
 * nami_a7xx_profile.h — Versioned Adreno A7xx hardware data-profile schema (SYS-77 Stage 3A).
 *
 * Registered into `core/nami_profile` under domain "gpu.a7xx" by standalone pure-data
 * SoC profile kexts (e.g. QcomSM8450Profile, future QcomSM8550Profile/QcomSM8650Profile)
 * and consumed at runtime by `QcomAdrenoA7xx`.
 *
 * Starts with NAMI_ABI_HEADER so both the profile container (`nami_profile_desc`)
 * and the payload struct itself are independently versioned and size-checked.
 * Dual-compiles in XNU (KERNEL), standalone !in_tree kexts, and host unit tests.
 */
#ifndef _NAMI_A7XX_PROFILE_H_
#define _NAMI_A7XX_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include "nami_abi.h"
#include "nami_profile.h"
#else
#include "../core/nami_abi.h"
#include "../core/nami_profile.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_A7XX_PROFILE_DOMAIN       "gpu.a7xx"
#define NAMI_A7XX_PROFILE_ABI_VERSION  1u

struct nami_a7xx_reg_val {
	uint32_t reg;
	uint32_t val;
};

struct nami_a7xx_gpucc_regs {
	uint32_t cx_gdscr;
	uint32_t gx_gdscr;
	uint32_t gmu_rcg;
	uint32_t ahb;
	uint32_t cxo;
	uint32_t cx_gmu;
	uint32_t hub_aon;
	uint32_t hlos1_vote_smmu; /* 0 if absent on this SoC */
};

struct nami_a7xx_gcc_regs {
	uint32_t qmip_gpu_ahb;
	uint32_t ddrss_gpu_axi;
	uint32_t memnoc_gfx;
	uint32_t snoc_dvm_gfx;
};

/* Adreno 7xx generation discriminator matching Linux ADRENO_7XX_GEN1..3. */
#define NAMI_A7XX_GEN1                 1u /* Adreno 730 (SM8450 / waipio) */
#define NAMI_A7XX_GEN2                 2u /* Adreno 740 (SM8550 / kalama) */
#define NAMI_A7XX_GEN3                 3u /* Adreno 750 (SM8650 / pineapple) */

/*
 * Versioned Adreno A7xx hardware data profile.
 * Contains zero board-specific physical addresses, IRQs, or stream IDs (those
 * come from devices/<codename>/device.toml + live FDT via nami_soc_*()).
 */
struct nami_a7xx_profile {
	NAMI_ABI_HEADER;

	uint32_t    chip_id;           /* canonical qcom,chipid (e.g. 0x07030001) */
	uint32_t    chip_id_mask;      /* family fallback mask (e.g. 0xffffff00) */
	uint32_t    gmu_chipid;        /* explicit GMU_GENERAL_10 chipid (0 = derive from chip_id) */
	uint8_t     gen7_family;       /* NAMI_A7XX_GEN1..3 */
	uint8_t     hfi_version;       /* 2 = HFI v2 */
	bool        silicon_verified;  /* true only on verified NamiOS silicon */
	bool        pdc_in_aop;        /* true on A730/A740/A750 (AOP owns PDC sequencer) */
	bool        has_cached_coherent; /* ADRENO_QUIRK_HAS_CACHED_COHERENT */
	bool        has_hw_apriv;      /* ADRENO_QUIRK_HAS_HW_APRIV */
	bool        has_preemption;    /* ADRENO_QUIRK_PREEMPTION */
	uint8_t     reserved0;

	const char *name;              /* e.g. "Adreno 730" */
	const char *sqe_fw;            /* e.g. "a730_sqe.fw" */
	const char *gmu_fw;            /* e.g. "gmu_gen70000.bin" */
	const char *zap_fw;            /* e.g. "a730_zap.mdt" */

	/* Core geometry, preemption, and HW quirks */
	uint32_t    gmem_size;         /* GMEM bytes (0x200000 = 2 MiB on A730) */
	uint32_t    preempt_rec_size;  /* privileged preemption record bytes */
	uint64_t    gmem_base;         /* on-chip GMEM GPU VA base (0x100000 A730, 0x1000000 A740+) */
	uint64_t    uche_trap_base;    /* UCHE trap/write-thru base (0x1fffffffff000ULL) */
	uint32_t    hang_detect_cycles;/* RBBM_INTERFACE_HANG_INT_CNTL low bits (0xcfffff) */
	uint32_t    uche_cmdq_config;  /* REG_A6XX_UCHE_CMDQ_CONFIG (0x6690e on GEN7) */
	uint32_t    uche_gbif_gx_config;/* REG_A6XX_UCHE_GBIF_GX_CONFIG (0x10240e0) */
	uint32_t    rbbm_gbif_qos_cntl;/* REG_A6XX_RBBM_GBIF_CLIENT_QOS_CNTL (0x2120212) */
	uint32_t    rb_cmp_dbg_eco_set;/* bits to set in REG_A6XX_RB_CMP_DBG_ECO_CNTL */
	uint32_t    rbbm_clock_cntl_on;/* REG_A6XX_RBBM_CLOCK_CNTL (0x8aa8aa82) */
	uint32_t    gmu_cgc_mode;      /* REG_A6XX_GPU_GMU_AO_GMU_CGC_MODE_CNTL (0x20000) */
	uint32_t    gmu_cgc_delay;     /* REG_A6XX_GPU_GMU_AO_GMU_CGC_DELAY_CNTL (0x10111) */
	uint32_t    gmu_cgc_hyst;      /* REG_A6XX_GPU_GMU_AO_GMU_CGC_HYST_CNTL (0x5555) */

	/* GMU v3 VMA & AHB fence geometry */
	uint32_t    gmu_dtcm_base;     /* 0x10004000 */
	uint32_t    gmu_icache_va;     /* 0x00004000 */
	uint32_t    gmu_icache_size;   /* 16 MiB - 16 KiB */
	uint32_t    gmu_dummy_va;      /* 0x60000000 */
	uint32_t    gmu_log_va;        /* 0x60001000 */
	uint32_t    gmu_debug_va;      /* 0x60400000 */
	uint32_t    gmu_debug_size;    /* 28 KiB */
	uint32_t    ahb_fence_upper;   /* 0x32 on A7xx */
	uint32_t    ahb_fence_lower;   /* 0x8a0 on A7xx */

	/* Clock register offsets */
	struct nami_a7xx_gpucc_regs gpucc;
	struct nami_a7xx_gcc_regs   gcc;

	/* Hardware clock gating, CP_PROTECT, and IFPC/pwrup register lists */
	const struct nami_a7xx_reg_val *hwcg_regs;
	uint32_t                        hwcg_count;
	uint32_t                        protect_slots;
	const uint32_t                 *protect_regs;
	uint32_t                        protect_count;
	uint32_t                        pwrup_reglist_count;
	const uint32_t                 *pwrup_reglist_regs;
	const uint32_t                 *ifpc_reglist_regs;
	uint32_t                        ifpc_reglist_count;

	/* RPMh BCM names for HFI v2 bus bandwidth voting */
	const char *bcm_mc;
	const char *bcm_sh;
	const char *bcm_cn;
	const char *bcm_acv;

	/* Default GMU OPP & fallback GPU OPPs */
	uint32_t        gmu_default_khz;
	uint32_t        gmu_default_lvl;
	const uint32_t *fallback_gpu_khz;
	const uint32_t *fallback_gpu_lvl;
	uint32_t        fallback_gpu_n;

	/* Hardware compute/render capabilities published via core/nami_gpu.h */
	uint32_t    max_threads_per_threadgroup;
	uint32_t    max_threadgroup_memory;
	uint32_t    min_linear_texture_alignment;
	uint32_t    sample_count_mask;
	uint64_t    max_buffer_length;
	uint32_t    max_viewport_count;
	uint32_t    hw_feature_flags;

	/* UBWC / tiling geometry (Linux drivers/soc/qcom/ubwc_config.c) */
	uint32_t    highest_bank_bit;  /* 16 on SM8450/SM8550/SM8650 */
	uint32_t    ubwc_swizzle;      /* 0x6 (LVL2 | LVL3) */
	uint32_t    macrotile_mode;    /* 1 (8-channel) */
	uint32_t    ubwc_enc_version;  /* 4 (UBWC 4.0) or 43 (UBWC 4.3 on SM8650) */
	uint32_t    ubwc_dec_version;  /* 4 (UBWC 4.0 on SM8450; 43 for 4.3 on SM8550+) */
	bool        ubwc_bank_spread;  /* true on SM8450+ */
	uint8_t     reserved1[3];

	/*
	 * SYS-77 Stage 3B additive tail (zero-initialized in Stage 3A structs;
	 * checked via nami_a7xx_profile_has_ext() so Stage 3A binary profiles
	 * remain ABI v1 compatible).
	 */
	uint32_t    tpl1_dbg_eco_cntl1;   /* REG_A6XX_TPL1_DBG_ECO_CNTL1 (0xc0700 on A750, 0 else) */
	uint32_t    acv_perfmode_bit;     /* ACV BCM perfmode bit (BIT(3) A730/A740, BIT(2) A750) */
	uint32_t    acv_perfmode_bw_kbps; /* BW threshold (kB/s) to assert ACV perfmode (0 = always/static) */
	uint32_t    bcm_sh_buswidth;      /* SH0 buswidth divisor (16 on A730/A740/A750; 0 -> default 16) */
	uint32_t    bcm_mc_buswidth;      /* MC0 buswidth divisor (4 on A730/A740/A750; 0 -> default 4) */
	uint32_t    rscc_tcs3_val;        /* RSCC_HIDDEN_TCS_CMD0_DATA+4 (0x80000000 A730, 0x80000021 A740+) */
	uint64_t    address_space_size;   /* per-process GPU VA size (16 GiB on A730/A740/A750) */
};

/* Stage 3A ABI v1 minimum size so older binary profile kexts remain accepted. */
#define NAMI_A7XX_PROFILE_V1_MIN_SIZE   offsetof(struct nami_a7xx_profile, tpl1_dbg_eco_cntl1)

/* Adreno A7xx hardware capability flags (translated to NAMI_GPU_CAP_* in QcomAdrenoA7xx) */
#define A7_HW_CAP_UBWC           (1u << 0)
#define A7_HW_CAP_XR10           (1u << 1)
#define A7_HW_CAP_ASTC           (1u << 2)
#define A7_HW_CAP_NONUNIFORM_TG  (1u << 3)
#define A7_HW_CAP_3D             (1u << 4)
#define A7_HW_CAP_COHERENT_DMA   (1u << 5)
#define A7_HW_CAP_ALL_A7XX       (A7_HW_CAP_UBWC | A7_HW_CAP_XR10 | A7_HW_CAP_ASTC | \
                                  A7_HW_CAP_NONUNIFORM_TG | A7_HW_CAP_3D)
#define A7_SAMPLE_MASK_1_2_4     ((1u << 1) | (1u << 2) | (1u << 4))

#define A7_PROT_RDONLY(r, l)     ((((uint32_t)(l) & 0x3fffu) << 18) | ((uint32_t)(r) & 0x3ffffu))
#define A7_PROT_NORDWR(r, l)     ((1u << 31) | A7_PROT_RDONLY((r), (l)))

/* RPMh ARC voltage corner levels (Linux dt-bindings/power/qcom-rpmpd.h) */
#define A7_LVL_MIN_SVS           48u
#define A7_LVL_LOW_SVS_D2        52u
#define A7_LVL_LOW_SVS_D1        56u
#define A7_LVL_LOW_SVS_D0        60u
#define A7_LVL_LOW_SVS           64u
#define A7_LVL_LOW_SVS_L1        80u
#define A7_LVL_SVS               128u
#define A7_LVL_SVS_L0            144u
#define A7_LVL_SVS_L1            192u
#define A7_LVL_SVS_L2            224u
#define A7_LVL_NOM               256u
#define A7_LVL_NOM_L1            320u
#define A7_LVL_TURBO             384u

static inline bool
nami_a7xx_profile_valid(const struct nami_a7xx_profile *p)
{
	if (p == NULL || p->struct_size < (uint32_t)NAMI_A7XX_PROFILE_V1_MIN_SIZE) {
		return false;
	}
	return nami_abi_valid(p, p->abi_version, p->struct_size,
	    NAMI_A7XX_PROFILE_ABI_VERSION, (uint32_t)sizeof(struct nami_a7xx_profile),
	    (uint32_t)__alignof__(struct nami_a7xx_profile));
}

static inline bool
nami_a7xx_profile_has_ext(const struct nami_a7xx_profile *p)
{
	return nami_a7xx_profile_valid(p) &&
	    p->struct_size >= (uint32_t)sizeof(struct nami_a7xx_profile);
}

static inline const struct nami_a7xx_profile *
nami_a7xx_profile_lookup(const char *key, struct nami_profile_info *info_out)
{
	const struct nami_a7xx_profile *p = (const struct nami_a7xx_profile *)nami_profile_find_ex(
	    NAMI_A7XX_PROFILE_DOMAIN, key,
	    NAMI_A7XX_PROFILE_ABI_VERSION, NAMI_A7XX_PROFILE_V1_MIN_SIZE, info_out);
	if (!nami_a7xx_profile_valid(p)) {
		return NULL;
	}
	return p;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_A7XX_PROFILE_H_ */
