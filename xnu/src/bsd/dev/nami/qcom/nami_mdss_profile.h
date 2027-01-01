/*
 * nami_mdss_profile.h — Versioned Qualcomm MDSS/DPU & QSEED hardware data-profile
 * schema and ARM SMMUv2 SMR-to-CB discovery helper (SYS-60 step 4).
 *
 * Registered into `core/nami_profile` under domain "display.mdss" by pure-data
 * chip-profile kexts (QcomSM7250Profile, QcomSM7150Profile, QcomSM8150Profile)
 * and consumed at runtime by QcomDisplayMDSS (`NamiFramebuffer.cpp`,
 * `NamiM2Scaler.cpp`) and `QcomSoC` (`nami_vmmu.c` MDP SMMU bank discovery).
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree data kexts, and host tests.
 */
#ifndef _NAMI_MDSS_PROFILE_H_
#define _NAMI_MDSS_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../core/nami_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_MDSS_PROFILE_DOMAIN       "display.mdss"
#define NAMI_MDSS_PROFILE_ABI_VERSION  1u

enum nami_mdss_scaler_kind {
	NAMI_MDSS_SCALER_NONE       = 0u,
	NAMI_MDSS_SCALER_QSEED3     = 1u, /* DPU 5.0 (SM8150): QSEED3 v2.4 */
	NAMI_MDSS_SCALER_QSEED3LITE = 2u, /* DPU 5.2 / 6.1 (SM7150 / SM7250): QSEED3LITE v3.0 */
};

/*
 * Versioned Qualcomm MDSS / DPU chip hardware profile.
 *
 * All per-chip values are grounded in docs/sys60-soc-comparison.md (Linux
 * mainline dpu_{5_0,5_2,6_1}_*.h, ubwc_config.c, msm_mdss.c, and downstream
 * Pixel *-sde.dtsi). Board-specific addresses/IRQs/splash carve-outs stay in
 * devices/<codename>/device.toml and live FDT (`nami_soc_*()`).
 */
struct nami_mdss_profile {
	const char *name;                  /* e.g. "SM7250 DPU 6.1" */
	const char *soc;                   /* canonical SoC key: "sm7250", "sm7150", "sm8150" */
	bool        silicon_verified;      /* true only on NamiOS-verified silicon */
	uint8_t     dpu_major;             /* MDSS_HW_VERSION major (6 on SM7250, 5 on SM7150/SM8150) */
	uint8_t     dpu_minor;             /* MDSS_HW_VERSION minor (1, 2, 0) */
	uint8_t     scaler_kind;           /* enum nami_mdss_scaler_kind */

	/* UBWC decoder/encoder and MDSS register configuration */
	uint8_t     ubwc_dec_version;      /* MDSS decoder major: 4 (SM7250), 2 (SM7150), 3 (SM8150) */
	uint8_t     ubwc_enc_version;      /* GPU/surface encoder major: 3 (SM7250/SM8150), 2 (SM7150) */
	uint8_t     ubwc_hbb;              /* highest_bank_bit: 14 (SM7250/SM7150), 15 (SM8150) */
	uint8_t     ubwc_swizzle;          /* swizzle level bitmask (6 = lvl 2+3) */
	uint8_t     ubwc_macrotile;        /* macrotile_mode (0 on SM7250/SM7150/SM8150) */
	bool        ubwc_has_ctrl2;        /* true on dec 4.0 (MDSS +0x150 CTRL_2 & +0x154 PRED_MODE) */
	bool        ubwc_static_force;     /* overwrite ABL's MDSS_UBWC_STATIC even if non-zero (SM7250) */
	uint8_t     reserved0;
	uint32_t    mdss_ubwc_static;      /* target MDSS_UBWC_STATIC (+0x144) */
	uint32_t    ubwc_ctrl2;            /* target MDSS_UBWC_CTRL_2 (+0x150) when ubwc_has_ctrl2 */
	uint32_t    ubwc_pred_mode;        /* target MDSS_UBWC_PRED_MODE (+0x154) when ubwc_has_ctrl2 */

	/* Non-secure MDP SMMU stream ID & mask in apps_smmu (overridable by live FDT) */
	uint32_t    mdp_smmu_sid;          /* SM7250: 0xb40, SM7150: 0x800, SM8150: 0x800 */
	uint32_t    mdp_smmu_mask;         /* SM7250: 0x402, SM7150: 0x440, SM8150: 0x420 */

	/* Scaler / M2Scaler limits and pipe counts */
	uint16_t    max_scaler_linewidth;  /* 2560 on SM7250/SM7150/SM8150, 4096 on SM8350 */
	uint8_t     m2_preload_h;          /* VIG1 QSEED horizontal preload (5 QSEED3LITE, 4 QSEED3) */
	uint8_t     m2_preload_v;          /* VIG1 QSEED vertical preload (3 QSEED3LITE, 4 QSEED3) */
	uint8_t     num_ctls;              /* 4 on SM7250, 6 on SM7150/SM8150/SM8350 */
	uint8_t     num_vigs;              /* 2 on SM7250/SM7150, 4 on SM8150/SM8350 */
	uint8_t     num_dmas;              /* 3 on SM7250/SM7150, 4 on SM8150/SM8350 */
	bool        has_dest_scaler;       /* DS0/DS1 present at 0x61000/0x61800/0x62000 */

	/*
	 * SYS-77: DPU >= 7.0 register layout overrides (strictly additive tail;
	 * zero-initialized legacy DPU 5.x/6.x profiles default to legacy layout).
	 * All block base offsets below are MDP-relative (relative to MDSS + 0x1000),
	 * matching upstream Linux drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_*.h.
	 */
	uint32_t    intf_base_off;         /* INTF_0 MDP-relative offset: 0 -> legacy 0x6a000; DPU >= 7.0 -> 0x34000 */
	uint32_t    intf_stride;           /* INTF block stride: 0 -> legacy 0x800; DPU >= 7.0 -> 0x1000 */
	uint32_t    dsc_base_off;          /* DSC_0 MDP-relative offset: 0 -> legacy 0x80000 */
	uint32_t    dsc_stride;            /* DSC block stride: 0 -> legacy 0x400; DPU >= 7.0 DCE -> 0x1000 */
	bool        intf_tear_in_intf;     /* true when INTF_TEAR_* lives in INTF (+0x280; DPU >= 5.0; tear IRQ at INTF+0x800 on DPU >= 7.0) */
	uint8_t     reserved1[3];
};

/* Pre-SYS-77 ABI v1 minimum size so older binary profile kexts remain accepted. */
#define NAMI_MDSS_PROFILE_V1_MIN_SIZE      offsetof(struct nami_mdss_profile, intf_base_off)

/* Upstream Linux DPU register map constants (MDP-relative unless noted *_MDSS_*). */
#define NAMI_MDSS_MDP_TOP_OFF              0x1000u  /* mdss_mdp offset inside MDSS (0x0ae00000) */
#define NAMI_MDSS_LEGACY_INTF_BASE_OFF     0x6a000u /* DPU 5.x/6.x INTF_0 (MDP-relative) */
#define NAMI_MDSS_LEGACY_INTF_STRIDE       0x800u   /* DPU 5.x/6.x INTF stride (INTF_1 DSI0 = 0x6a800, MDSS 0x6b800) */
#define NAMI_MDSS_LEGACY_INTF_TEAR_BASE    0x6d700u /* DPU 5.x/6.x MDP_INTF_TEAR_OFF(0) (MDP-relative) */
#define NAMI_MDSS_LEGACY_INTF_TEAR_STRIDE  0x100u   /* DPU 5.x/6.x tear-IRQ stride (INTF_1 = 0x6d800, MDSS 0x6e800) */
#define NAMI_MDSS_DPU7_INTF_BASE_OFF       0x34000u /* DPU >= 7.0 INTF_0 (MDP-relative, dpu_7_0_sm8350.h / dpu_8_1_sm8450.h) */
#define NAMI_MDSS_DPU7_INTF_STRIDE         0x1000u  /* DPU >= 7.0 INTF stride (INTF_1 DSI0 = 0x35000, MDSS 0x36000) */
#define NAMI_MDSS_DPU7_INTF_TEAR_DELTA     0x800u   /* DPU >= 7.0 dpu_intr_set_7xxx tear IRQ at INTF_n + 0x800 (INTF_1 = 0x35800, MDSS 0x36800) */
#define NAMI_MDSS_LEGACY_DSC_BASE_OFF      0x80000u /* DPU 5.x/6.x DSC_0 (MDP-relative; MDSS 0x81000) */
#define NAMI_MDSS_LEGACY_DSC_STRIDE        0x400u   /* DPU 5.x/6.x DSC stride (DSC_1 = 0x80400, MDSS 0x81400) */
#define NAMI_MDSS_DPU7_DSC_STRIDE          0x1000u  /* DPU >= 7.0 DCE block stride (dce_0 at 0x80000, dce_1 at 0x81000) */

/*
 * Return true when `prof` describes Qualcomm DPU >= 7.0 (SM8350 DPU 7.0,
 * SM8450 DPU 8.1, etc.), which relocated INTF blocks to 0x34000 (stride 0x1000)
 * and INTF tear interrupts to INTF_n + 0x800 (0x34800 + 0x1000 * n).
 */
static inline bool
nami_mdss_is_dpu7_plus(const struct nami_mdss_profile *prof)
{
	return prof != NULL && prof->dpu_major >= 7u;
}

/*
 * Decode MDSS_HW_VERSION (MDSS + 0x0000 / MDP + 0x0000):
 *   major = (mdss_hw_ver >> 28) & 0xf   (e.g. 6 on SM7250, 7 on SM8350, 8 on SM8450)
 *   minor = (mdss_hw_ver >> 16) & 0xfff (e.g. 1 on SM7250/SM8450, 0 on SM8350)
 * Returns false on invalid/unclocked reads (0, 0xffffffff, or major == 0).
 */
static inline bool
nami_mdss_detect_dpu_version(uint32_t mdss_hw_ver, uint8_t *major_out, uint8_t *minor_out)
{
	if (mdss_hw_ver == 0u || mdss_hw_ver == 0xffffffffu) {
		if (major_out != NULL) {
			*major_out = 0u;
		}
		if (minor_out != NULL) {
			*minor_out = 0u;
		}
		return false;
	}
	uint8_t maj = (uint8_t)((mdss_hw_ver >> 28) & 0xfu);
	uint16_t min12 = (uint16_t)((mdss_hw_ver >> 16) & 0xfffu);
	if (maj == 0u || min12 > 0xffu) {
		if (major_out != NULL) {
			*major_out = 0u;
		}
		if (minor_out != NULL) {
			*minor_out = 0u;
		}
		return false;
	}
	if (major_out != NULL) {
		*major_out = maj;
	}
	if (minor_out != NULL) {
		*minor_out = (uint8_t)min12;
	}
	return true;
}

/*
 * MDP-relative offset of INTF_<intf_idx> (matches Linux dpu_*.h catalogs):
 *   DPU 5.x/6.x: 0x6a000 + intf_idx * 0x800  (INTF_0=0x6a000, INTF_1/DSI0=0x6a800, INTF_2/DSI1=0x6b000)
 *   DPU >= 7.0:  0x34000 + intf_idx * 0x1000 (INTF_0=0x34000, INTF_1/DSI0=0x35000, INTF_2/DSI1=0x36000)
 */
static inline uint32_t
nami_mdss_intf_off(const struct nami_mdss_profile *prof, uint32_t intf_idx)
{
	bool dpu7 = nami_mdss_is_dpu7_plus(prof);
	uint32_t base = (prof != NULL && prof->intf_base_off != 0u) ? prof->intf_base_off :
	    (dpu7 ? NAMI_MDSS_DPU7_INTF_BASE_OFF : NAMI_MDSS_LEGACY_INTF_BASE_OFF);
	uint32_t stride = (prof != NULL && prof->intf_stride != 0u) ? prof->intf_stride :
	    (dpu7 ? NAMI_MDSS_DPU7_INTF_STRIDE : NAMI_MDSS_LEGACY_INTF_STRIDE);
	return base + intf_idx * stride;
}

/* MDSS-relative offset (from NAMI_PA_MDSS = 0x0ae00000) of INTF_<intf_idx>. */
static inline uint32_t
nami_mdss_intf_mdss_off(const struct nami_mdss_profile *prof, uint32_t intf_idx)
{
	return NAMI_MDSS_MDP_TOP_OFF + nami_mdss_intf_off(prof, intf_idx);
}

/*
 * MDP-relative offset of INTF_<intf_idx>'s tear-check interrupt register triad
 * (+0x00 EN, +0x04 STATUS, +0x08 CLEAR; Linux dpu_hw_interrupts.c):
 *   DPU 5.x/6.x (dpu_intr_set_legacy): 0x6d700 + intf_idx * 0x100 (INTF_1=0x6d800, MDSS 0x6e800)
 *   DPU >= 7.0  (dpu_intr_set_7xxx):   INTF_n + 0x800             (INTF_1=0x35800, MDSS 0x36800)
 */
static inline uint32_t
nami_mdss_intf_tear_intr_off(const struct nami_mdss_profile *prof, uint32_t intf_idx)
{
	if (nami_mdss_is_dpu7_plus(prof)) {
		return nami_mdss_intf_off(prof, intf_idx) + NAMI_MDSS_DPU7_INTF_TEAR_DELTA;
	}
	return NAMI_MDSS_LEGACY_INTF_TEAR_BASE + intf_idx * NAMI_MDSS_LEGACY_INTF_TEAR_STRIDE;
}

/* MDSS-relative offset of INTF_<intf_idx>'s tear-check interrupt register triad. */
static inline uint32_t
nami_mdss_intf_tear_intr_mdss_off(const struct nami_mdss_profile *prof, uint32_t intf_idx)
{
	return NAMI_MDSS_MDP_TOP_OFF + nami_mdss_intf_tear_intr_off(prof, intf_idx);
}

/* MDP-relative offset of DSC_<dsc_idx> (DPU 5.x/6.x: 0x80000 + 0x400*n; DPU >= 7.0 DCE: 0x80000 + 0x1000*n). */
static inline uint32_t
nami_mdss_dsc_off(const struct nami_mdss_profile *prof, uint32_t dsc_idx)
{
	bool dpu7 = nami_mdss_is_dpu7_plus(prof);
	uint32_t base = (prof != NULL && prof->dsc_base_off != 0u) ? prof->dsc_base_off :
	    NAMI_MDSS_LEGACY_DSC_BASE_OFF;
	uint32_t stride = (prof != NULL && prof->dsc_stride != 0u) ? prof->dsc_stride :
	    (dpu7 ? NAMI_MDSS_DPU7_DSC_STRIDE : NAMI_MDSS_LEGACY_DSC_STRIDE);
	return base + dsc_idx * stride;
}

/* MDSS-relative offset of DSC_<dsc_idx> (DPU 5.x/6.x: 0x81000 + 0x400*n). */
static inline uint32_t
nami_mdss_dsc_mdss_off(const struct nami_mdss_profile *prof, uint32_t dsc_idx)
{
	return NAMI_MDSS_MDP_TOP_OFF + nami_mdss_dsc_off(prof, dsc_idx);
}

/* True when command-mode tear-check registers live inside INTF (+0x280; DPU >= 5.0). */
static inline bool
nami_mdss_has_intf_tear(const struct nami_mdss_profile *prof)
{
	return prof != NULL && (prof->intf_tear_in_intf || prof->dpu_major >= 5u);
}

static inline bool
nami_mdss_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static inline bool
nami_mdss_has_prefix(const char *s, const char *pfx)
{
	if (s == NULL || pfx == NULL) {
		return false;
	}
	while (*pfx != '\0') {
		if (*s++ != *pfx++) {
			return false;
		}
	}
	return true;
}

/*
 * Resolve the active "display.mdss" hardware profile from board metadata and
 * the bootloader's live FDT root "compatible" stringlist.
 *
 * Rules (preserving SYS-60 step 1 safety):
 *   - If live FDT names any Qualcomm chip ("qcom,..."), live FDT wins:
 *     we must find a non-wildcard profile matching one of those "qcom,..."
 *     compatible entries, and if `board_soc` is non-empty it must agree with
 *     `profile->soc`. An SM7250 image booted on an SM8150 (or unknown qcom
 *     chip) cleanly returns NULL.
 *   - Otherwise (no live FDT, or FDT names no "qcom,..." chip), fall back to
 *     exact `board_soc` lookup.
 *   - Catch-all "*" profiles are never accepted for display hardware.
 *   - An optional exact `board_codename` override (e.g. "redfin") wins if
 *     registered for the same `soc`.
 */
static inline const struct nami_mdss_profile *
nami_mdss_profile_lookup(const char *board_codename, const char *board_soc,
    const char *fdt_compat, uint32_t fdt_compat_len,
    struct nami_profile_info *info_out)
{
	bool board_silent = (board_soc == NULL || board_soc[0] == '\0');
	bool names_qcom = false;
	const struct nami_mdss_profile *fdt_prof = NULL;
	struct nami_profile_info fdt_info;

	for (uint32_t off = 0; fdt_compat != NULL && off < fdt_compat_len;) {
		const char *s = fdt_compat + off;
		uint32_t n = 0;
		while (off + n < fdt_compat_len && s[n] != '\0') {
			n++;
		}
		if (off + n == fdt_compat_len) {
			break; /* unterminated stringlist entry */
		}
		if (nami_mdss_has_prefix(s, "qcom,")) {
			names_qcom = true;
			if (fdt_prof == NULL) {
				struct nami_profile_info cand_info;
				const struct nami_mdss_profile *cand =
				    (const struct nami_mdss_profile *)nami_profile_find_ex(
				        NAMI_MDSS_PROFILE_DOMAIN, s,
				        NAMI_MDSS_PROFILE_ABI_VERSION,
				        NAMI_MDSS_PROFILE_V1_MIN_SIZE,
				        &cand_info);
				if (cand != NULL && !nami_mdss_streq(cand_info.key, "*")) {
					fdt_prof = cand;
					fdt_info = cand_info;
				}
			}
		}
		off += n + 1u;
	}

	const struct nami_mdss_profile *resolved = NULL;
	struct nami_profile_info resolved_info;

	if (names_qcom) {
		if (fdt_prof == NULL) {
			return NULL;
		}
		if (!board_silent && !nami_mdss_streq(board_soc, fdt_prof->soc)) {
			return NULL;
		}
		resolved = fdt_prof;
		resolved_info = fdt_info;
	} else if (!board_silent) {
		struct nami_profile_info soc_info;
		const struct nami_mdss_profile *soc_prof =
		    (const struct nami_mdss_profile *)nami_profile_find_ex(
		        NAMI_MDSS_PROFILE_DOMAIN, board_soc,
		        NAMI_MDSS_PROFILE_ABI_VERSION,
		        NAMI_MDSS_PROFILE_V1_MIN_SIZE,
		        &soc_info);
		if (soc_prof == NULL || nami_mdss_streq(soc_info.key, "*")) {
			return NULL;
		}
		resolved = soc_prof;
		resolved_info = soc_info;
	} else {
		return NULL;
	}

	if (board_codename != NULL && board_codename[0] != '\0') {
		struct nami_profile_info binfo;
		const struct nami_mdss_profile *bprof =
		    (const struct nami_mdss_profile *)nami_profile_find_ex(
		        NAMI_MDSS_PROFILE_DOMAIN, board_codename,
		        NAMI_MDSS_PROFILE_ABI_VERSION,
		        NAMI_MDSS_PROFILE_V1_MIN_SIZE,
		        &binfo);
		if (bprof != NULL && !nami_mdss_streq(binfo.key, "*") &&
		    nami_mdss_streq(bprof->soc, resolved->soc)) {
			resolved = bprof;
			resolved_info = binfo;
		}
	}

	if (info_out != NULL) {
		*info_out = resolved_info;
	}
	return resolved;
}

static inline uint32_t
nami_smmu_popcount15(uint32_t v)
{
	uint32_t c = 0;
	v &= 0x7fffu;
	while (v != 0) {
		c += v & 1u;
		v >>= 1;
	}
	return c;
}

/*
 * Dynamic ARM SMMUv2 SMR-to-context-bank lookup for a non-secure stream
 * `(target_sid, target_mask)`.
 *
 * Scans `smrs[0..nsmr-1]` and `s2crs[0..nsmr-1]` (capped at 128 SMRs),
 * requiring VALID SMRs (bit 31) pointing to translating S2CRs (`TYPE == 0`)
 * with `CBNDX < ncb`. Never matches a secure stream (bit 0 mismatch when
 * bit 0 is not masked) for a non-secure target.
 *
 * Preference order:
 *   1. Direct match (`target_sid` itself satisfies `SMR(id, mask)`) over overlap.
 *   2. Exact mask match (`mask == target_mask`).
 *   3. Narrowest SMR mask (fewest wildcard bits).
 *
 * Returns context bank index `[0, ncb - 1]` on success, or `-1` if none matches.
 */
static inline int
nami_smmu_find_cb_for_stream(const uint32_t *smrs, const uint32_t *s2crs,
    uint32_t nsmr, uint32_t ncb, uint32_t target_sid, uint32_t target_mask,
    uint32_t *smr_idx_out)
{
	if (smrs == NULL || s2crs == NULL || nsmr == 0 || ncb == 0) {
		return -1;
	}
	if (nsmr > 128u) {
		nsmr = 128u;
	}

	uint32_t t_sid = target_sid & 0x7fffu;
	uint32_t t_mask = target_mask & 0x7fffu;

	int best_cb = -1;
	uint32_t best_smr = 0;
	uint32_t best_tier = 0;
	bool best_exact_mask = false;
	uint32_t best_mask_bits = 32u;

	for (uint32_t i = 0; i < nsmr; i++) {
		uint32_t smr = smrs[i];
		if ((smr & (1u << 31)) == 0u) {
			continue;
		}
		uint32_t s2cr = s2crs[i];
		uint32_t type = (s2cr >> 16) & 3u;
		uint32_t cb = s2cr & 0xffu;
		if (type != 0u || cb >= ncb) {
			continue; /* skip bypass/fault or out-of-range CB */
		}

		uint32_t id = smr & 0x7fffu;
		uint32_t mask = (smr >> 16) & 0x7fffu;

		/* Never bind a secure SMR (e.g. 0x801 / 0xb41) for a non-secure target (0x800 / 0xb40). */
		if ((mask & 1u) == 0u && (((id ^ t_sid) & 1u) != 0u)) {
			continue;
		}

		uint32_t tier = 0u;
		if ((((id ^ t_sid) & ~mask) & 0x7fffu) == 0u) {
			tier = 2u; /* direct match for target_sid */
		} else if ((((id ^ t_sid) & ~(mask | t_mask)) & 0x7fffu) == 0u) {
			tier = 1u; /* overlapping subset/superset with matching NS bit */
		} else {
			continue;
		}

		bool exact_mask = (mask == t_mask);
		uint32_t mask_bits = nami_smmu_popcount15(mask);
		bool better = false;
		if (best_cb < 0) {
			better = true;
		} else if (tier != best_tier) {
			better = tier > best_tier;
		} else if (exact_mask != best_exact_mask) {
			better = exact_mask;
		} else if (mask_bits != best_mask_bits) {
			better = mask_bits < best_mask_bits;
		}

		if (better) {
			best_cb = (int)cb;
			best_smr = i;
			best_tier = tier;
			best_exact_mask = exact_mask;
			best_mask_bits = mask_bits;
		}
	}

	if (best_cb >= 0 && smr_idx_out != NULL) {
		*smr_idx_out = best_smr;
	}
	return best_cb;
}

/*
 * SYS-67: Generalize DPU destination-scaler (DS0/DS1) eligibility beyond a
 * hardcoded 1080x2340 panel check so sibling panels (e.g. barbet 1080x2400,
 * flame 1080x2280) enable DS0/DS1 whenever the active panel has an even width,
 * differs from the logical canvas, and fits within the 2048 px per-LM limit.
 */
static inline bool
nami_mdss_ds_eligible(uint32_t panel_w, uint32_t panel_h,
    uint32_t logical_w, uint32_t logical_h, bool has_dest_scaler)
{
	if (!has_dest_scaler || panel_w == 0u || panel_h == 0u || (panel_w & 1u) != 0u) {
		return false;
	}
	if (logical_w == 0u || logical_h == 0u || (logical_w == panel_w && logical_h == panel_h)) {
		return false;
	}
	uint32_t lm_half = (logical_w + 1u) >> 1;
	return lm_half > 0u && lm_half <= 2048u;
}

/*
 * SYS-67: Probe ABL's warm-handoff CTL0 pipes (1-pipe VIG0, 2-pipe VIG0+VIG1,
 * or DMA0/DMA1) from CTL0 layer-staging registers and SSPP SRC0/OUT_SIZE rather
 * than assuming 2-pipe VIG0+VIG1 on every device.
 */
#define NAMI_MDSS_PIPE_VIG0       0u
#define NAMI_MDSS_PIPE_VIG1       1u
#define NAMI_MDSS_PIPE_DMA0       2u
#define NAMI_MDSS_PIPE_DMA1       3u
#define NAMI_MDSS_WARM_PIPES_MAX  4u

struct nami_mdss_warm_pipes {
	uint8_t  pipes[NAMI_MDSS_WARM_PIPES_MAX]; /* NAMI_MDSS_PIPE_* indices */
	uint32_t count;                           /* 1..NAMI_MDSS_WARM_PIPES_MAX */
	uint32_t flush_mask;                      /* CTL0 flush bits for probed pipes */
};

static inline void
nami_mdss_probe_warm_pipes(uint32_t ctl_l0, uint32_t ctl_l1,
    const uint32_t src0[4], const uint32_t out_size[4],
    uint32_t max_vigs, uint32_t max_dmas,
    struct nami_mdss_warm_pipes *out)
{
	static const uint8_t ctl_shift[4] = { 0u, 3u, 18u, 21u }; /* VIG0, VIG1, DMA0, DMA1 */
	static const uint32_t flush_bit[4] = { 0x1u, 0x2u, (1u << 11), (1u << 12) };

	if (out == NULL) {
		return;
	}
	out->count = 0u;
	out->flush_mask = 0u;
	for (uint32_t i = 0; i < NAMI_MDSS_WARM_PIPES_MAX; i++) {
		out->pipes[i] = 0u;
	}
	if (max_vigs > 2u) {
		max_vigs = 2u;
	}
	if (max_dmas > 2u) {
		max_dmas = 2u;
	}

	/* Pass 1: check staged active VIG pipes on CTL0 LM0/LM1. */
	for (uint32_t p = 0; p < max_vigs; p++) {
		bool staged = ((((ctl_l0 >> ctl_shift[p]) & 7u) | ((ctl_l1 >> ctl_shift[p]) & 7u)) != 0u);
		if (staged && src0[p] != 0u && out_size[p] != 0u) {
			out->pipes[out->count++] = (uint8_t)p;
			out->flush_mask |= flush_bit[p];
		}
	}
	/* Pass 2: if no VIG pipe was staged, check staged active DMA pipes. */
	if (out->count == 0u) {
		for (uint32_t d = 0; d < max_dmas; d++) {
			uint32_t p = 2u + d;
			bool staged = ((((ctl_l0 >> ctl_shift[p]) & 7u) | ((ctl_l1 >> ctl_shift[p]) & 7u)) != 0u);
			if (staged && src0[p] != 0u && out_size[p] != 0u) {
				out->pipes[out->count++] = (uint8_t)p;
				out->flush_mask |= flush_bit[p];
			}
		}
	}
	/* Defensive fallback if CTL/SSPP registers were not active yet: VIG0..(max_vigs-1). */
	if (out->count == 0u) {
		uint32_t n = (max_vigs != 0u) ? max_vigs : 2u;
		for (uint32_t p = 0; p < n; p++) {
			out->pipes[out->count++] = (uint8_t)p;
			out->flush_mask |= flush_bit[p];
		}
	}
}

#ifdef _NAMI_FDT_H_
/*
 * Resolve the active board/live-FDT "display.mdss" profile.
 * Requires `<pexpert/arm64/nami_board.h>` and `"nami_fdt.h"` to be included first.
 */
static inline const struct nami_mdss_profile *
nami_mdss_profile_active(struct nami_profile_info *info_out)
{
	uint32_t clen = 0;
	const char *compat = NULL;
	if (nami_fdt_available()) {
		compat = (const char *)nami_fdt_get_prop(nami_fdt_root(), "compatible", &clen);
	}
	return nami_mdss_profile_lookup(nami_board_codename(), nami_board_soc(),
	    compat, clen, info_out);
}

/*
 * Resolve the non-secure MDP SMMU stream ID & mask: prefers live FDT
 * `qcom,smmu_sde_unsec` when present, otherwise uses `prof->mdp_smmu_{sid,mask}`.
 */
static inline bool
nami_mdss_resolve_mdp_stream(const struct nami_mdss_profile *prof,
    uint32_t *sid_out, uint32_t *mask_out)
{
	if (prof == NULL) {
		return false;
	}
	uint32_t sid = prof->mdp_smmu_sid;
	uint32_t mask = prof->mdp_smmu_mask;
	if (nami_fdt_available()) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smmu_sde_unsec");
		if (n < 0) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smmu-sde-unsec");
		}
		if (n < 0) {
			n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,smmu_sde_unsec");
		}
		uint32_t fdt_sid = 0, fdt_mask = 0;
		if (n >= 0 && nami_fdt_get_iommu(n, 0u, &fdt_sid, &fdt_mask, NULL)) {
			sid = fdt_sid;
			mask = fdt_mask;
		}
	}
	if (sid_out != NULL) {
		*sid_out = sid;
	}
	if (mask_out != NULL) {
		*mask_out = mask;
	}
	return true;
}
#endif /* _NAMI_FDT_H_ */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_MDSS_PROFILE_H_ */
