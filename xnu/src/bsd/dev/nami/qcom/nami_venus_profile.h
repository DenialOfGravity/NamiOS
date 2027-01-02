/*
 * nami_venus_profile.h — Versioned Qualcomm Venus / IRIS video codec hardware
 * data-profile schema (SYS-60 Step 4, Option B).
 *
 * Registered into `core/nami_profile` under domain "video.venus" by pure-data
 * chip-profile kexts (QcomSM7250Profile, QcomSM7150Profile, QcomSM8150Profile)
 * and consumed at runtime by `QcomVenus` (`qcom/nami_venus.c`).
 *
 * All per-chip values are grounded in docs/sys60-soc-comparison.md (Linux
 * v6.14 `videocc-sm{7150,8150}.c`, `gcc-sm{7150,8150}.c`, `clk-alpha-pll.c`,
 * and downstream Pixel `*-vidc.dtsi`). Unknown/unconfirmed runtime fields
 * (such as RPMh BCM names on unverified chips) are left NULL/0 so `QcomVenus`
 * declines safely without guessing or hanging the bus.
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree data kexts, and host tests.
 */
#ifndef _NAMI_VENUS_PROFILE_H_
#define _NAMI_VENUS_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include "nami_profile.h"
#else
#include "../core/nami_profile.h"
#endif
#include "nami_qcom_alpha_pll.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_VENUS_PROFILE_DOMAIN       "video.venus"
#define NAMI_VENUS_PROFILE_ABI_VERSION  1u

#define NAMI_VENUS_MAX_GCC_AXI          4u
#define NAMI_VENUS_MAX_NS_SIDS          8u

struct nami_venus_branch {
	const char *name;
	uint32_t    off;        /* offset inside VideoCC */
	uint8_t     voted;      /* 1 = BRANCH_VOTED (delay on disable instead of halt poll) */
	uint8_t     reserved[3];
};

enum nami_venus_bcm_kind {
	NAMI_VENUS_BCM_SCALED = 0u, /* BW-scaled vote (e.g. MM3, MM2, SH0, MC0) */
	NAMI_VENUS_BCM_ACV    = 1u, /* Fixed active flag vote (e.g. ACV: 0x8) */
	NAMI_VENUS_BCM_FIXED  = 2u, /* Fixed low BW vote when active (e.g. CN0: 1000 kbps) */
};

struct nami_venus_bcm {
	const char *res;        /* cmd-db BCM resource name (e.g. "MM3") */
	uint16_t    bw;         /* bus width in bytes (0 for ACV) */
	uint8_t     ports;      /* port count (0 for ACV) */
	uint8_t     kind;       /* enum nami_venus_bcm_kind */
};

struct nami_venus_smmu_sid {
	uint16_t    sid;        /* 15-bit ARM SMMUv2 stream ID */
	uint16_t    mask;       /* 15-bit ARM SMMUv2 SMR mask */
};

/*
 * Versioned Qualcomm Venus / IRIS chip hardware profile.
 * Board-specific addresses (core, vcc, fw_mem, qblk, smmu_tbl, np_slot) stay
 * in `devices/<codename>/device.toml` and live FDT (`nami_soc_pa()`).
 */
struct nami_venus_profile {
	const char *name;                      /* e.g. "SM7250 Venus (IRIS1)" */
	const char *soc;                       /* canonical SoC key: "sm7250", "sm7150", "sm8150" */
	bool        silicon_verified;          /* true only on NamiOS-verified silicon */
	uint8_t     hfi_version;               /* 4 for Venus 5.x / HFI 4xx */
	uint8_t     pas_id;                    /* TZ PIL PAS ID (9 on SM7250/SM7150/SM8150) */
	bool        needs_llcc_slices;         /* true on SM8150 (vidsc0/vidsc1 LLCC activation) */

	/* GCC video clocks and TBU vote (offsets relative to NAMI_PA_GCC) */
	uint32_t    gcc_ahb_off;               /* e.g. 0xb004 */
	uint32_t    gcc_xo_off;                /* SM7250: 0xb038, SM7150: 0xb028, SM8150: 0xb040 */
	uint32_t    gcc_axi_offs[NAMI_VENUS_MAX_GCC_AXI];
	uint8_t     gcc_axi_count;             /* SM7250/SM7150: 1, SM8150: 3 (axi0/axi1/axic) */
	uint8_t     reserved0[3];
	uint32_t    gcc_tbu_vote_off;          /* SM7250/SM8150: 0x7d054, SM7150: 0x7d044 */

	/* Optional QFPROM video efuse (0 / mask==0 when absent or unconfirmed) */
	uint32_t    efuse_video_off;           /* offset from NAMI_PA_EFUSE (SM7250: 0x0008) */
	uint32_t    efuse_low_fmax_mask;       /* bitmask selecting pll_l_low_fmax (0 = disabled) */
	uint32_t    pll_l_low_fmax;            /* alternate PLL0 L_VAL when efuse bits set (SM7250: 0x14) */
	bool        efuse_required;            /* true if NAMI_PA_EFUSE must exist to boot */
	uint8_t     reserved1[3];

	/* VideoCC PLL0, RCG, GDSCs, XO, and branch table (offsets relative to NAMI_PA_VENUS_VCC) */
	struct nami_qcom_alpha_pll_cfg pll0;
	uint32_t    vcc_end_off;               /* VideoCC gate upper bound (0xb94) */
	uint32_t    iris_rcg_off;              /* IRIS clock RCG cmd_rcgr (0x7f0) */
	uint32_t    iris_rcg_src;              /* RCG parent mux index for PLL0_OUT_MAIN (1) */
	uint32_t    iris_rcg_divf;             /* RCG hid_div value (3 = /2) */
	uint32_t    gdsc_mvsc_off;             /* 0x814 */
	uint32_t    gdsc_mvs0_off;             /* 0x874 */
	uint32_t    gdsc_mvs1_off;             /* 0x8b4 */
	uint32_t    vcc_xo_off;                /* SM7250: 0x980, SM7150/SM8150: 0x984 */
	const struct nami_venus_branch *branches;
	uint32_t    branch_count;

	/* RPMh power rail & BCM voting (NULL / 0 when unconfirmed without live cmd-db) */
	const char *rpmh_rail;                 /* e.g. "cx.lvl" (SM7250/SM7150), "mmcx.lvl" (SM8150) */
	uint32_t    rpmh_rail_corner;          /* target corner (e.g. 64) */
	const struct nami_venus_bcm *bcms;
	uint32_t    bcm_count;
	const char *bcm_fallback_a;            /* non-aggregated fallback BCM 1 (e.g. "MM3") */
	const char *bcm_fallback_b;            /* non-aggregated fallback BCM 2 (e.g. "MM2") */

	/* Default apps_smmu stream IDs (overridden by live FDT / device.toml when present) */
	struct nami_venus_smmu_sid smmu_ns_sids[NAMI_VENUS_MAX_NS_SIDS];
	uint8_t     smmu_ns_sid_count;         /* SM7250: 5, SM7150: 4, SM8150: 4 */
	uint8_t     reserved2[3];
	struct nami_venus_smmu_sid smmu_np_sid; /* secure non-pixel bank (e.g. 0x1304/0xe0) */
};

static inline bool
nami_venus_streq(const char *a, const char *b)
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
nami_venus_has_prefix(const char *s, const char *pfx)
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
 * Resolve the active "video.venus" hardware profile from board metadata and
 * the bootloader's live FDT root "compatible" stringlist.
 *
 * Rules (matching nami_mdss_profile_lookup / SYS-60 chip safety):
 *   - If live FDT names any Qualcomm chip ("qcom,..."), live FDT wins:
 *     we must find a non-wildcard profile matching one of those "qcom,..."
 *     compatible entries, and if `board_soc` is non-empty it must agree with
 *     `profile->soc`. An SM7250 image booted on an SM8150 (or unknown qcom
 *     chip) cleanly returns NULL.
 *   - Otherwise (no live FDT, or FDT names no "qcom,..." chip), fall back to
 *     exact `board_soc` lookup.
 *   - Catch-all "*" profiles are never accepted for Venus hardware.
 *   - An optional exact `board_codename` override (e.g. "redfin") wins if
 *     registered for the same `soc`.
 */
static inline const struct nami_venus_profile *
nami_venus_profile_lookup(const char *board_codename, const char *board_soc,
    const char *fdt_compat, uint32_t fdt_compat_len,
    struct nami_profile_info *info_out)
{
	bool board_silent = (board_soc == NULL || board_soc[0] == '\0');
	bool names_qcom = false;
	const struct nami_venus_profile *fdt_prof = NULL;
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
		if (nami_venus_has_prefix(s, "qcom,")) {
			names_qcom = true;
			if (fdt_prof == NULL) {
				struct nami_profile_info cand_info;
				const struct nami_venus_profile *cand =
				    (const struct nami_venus_profile *)nami_profile_find_ex(
				        NAMI_VENUS_PROFILE_DOMAIN, s,
				        NAMI_VENUS_PROFILE_ABI_VERSION,
				        sizeof(struct nami_venus_profile),
				        &cand_info);
				if (cand != NULL && !nami_venus_streq(cand_info.key, "*")) {
					fdt_prof = cand;
					fdt_info = cand_info;
				}
			}
		}
		off += n + 1u;
	}

	const struct nami_venus_profile *resolved = NULL;
	struct nami_profile_info resolved_info;

	if (names_qcom) {
		if (fdt_prof == NULL) {
			return NULL;
		}
		if (!board_silent && !nami_venus_streq(board_soc, fdt_prof->soc)) {
			return NULL;
		}
		resolved = fdt_prof;
		resolved_info = fdt_info;
	} else if (!board_silent) {
		struct nami_profile_info soc_info;
		const struct nami_venus_profile *soc_prof =
		    (const struct nami_venus_profile *)nami_profile_find_ex(
		        NAMI_VENUS_PROFILE_DOMAIN, board_soc,
		        NAMI_VENUS_PROFILE_ABI_VERSION,
		        sizeof(struct nami_venus_profile),
		        &soc_info);
		if (soc_prof == NULL || nami_venus_streq(soc_info.key, "*")) {
			return NULL;
		}
		resolved = soc_prof;
		resolved_info = soc_info;
	} else {
		return NULL;
	}

	if (board_codename != NULL && board_codename[0] != '\0') {
		struct nami_profile_info binfo;
		const struct nami_venus_profile *bprof =
		    (const struct nami_venus_profile *)nami_profile_find_ex(
		        NAMI_VENUS_PROFILE_DOMAIN, board_codename,
		        NAMI_VENUS_PROFILE_ABI_VERSION,
		        sizeof(struct nami_venus_profile),
		        &binfo);
		if (bprof != NULL && !nami_venus_streq(binfo.key, "*") &&
		    nami_venus_streq(bprof->soc, resolved->soc)) {
			resolved = bprof;
			resolved_info = binfo;
		}
	}

	if (info_out != NULL) {
		*info_out = resolved_info;
	}
	return resolved;
}

/*
 * Check whether `prof` has all required runtime fields confirmed and supported
 * by QcomVenus (so unconfirmed non-SM7250 fields such as unknown RPMh BCMs or
 * unimplemented LLCC slices cause QcomVenus to decline cleanly before touching
 * any clock or power register).
 */
static inline bool
nami_venus_profile_runtime_ready(const struct nami_venus_profile *prof,
    const char **reason_out)
{
	const char *reason = NULL;
	struct nami_qcom_alpha_pll_regmap rm;

	if (prof == NULL) {
		reason = "no-profile";
	} else if (prof->hfi_version != 4u) {
		reason = "unsupported-hfi";
	} else if (!nami_qcom_alpha_pll_regs(prof->pll0.type, &rm) || prof->pll0.l == 0u) {
		reason = "unconfirmed-pll";
	} else if (prof->gcc_ahb_off == 0u || prof->gcc_axi_count == 0u ||
	    prof->gcc_axi_count > NAMI_VENUS_MAX_GCC_AXI || prof->gcc_tbu_vote_off == 0u) {
		reason = "unconfirmed-gcc";
	} else if (prof->vcc_xo_off == 0u || prof->iris_rcg_off == 0u ||
	    prof->gdsc_mvsc_off == 0u || prof->gdsc_mvs0_off == 0u || prof->gdsc_mvs1_off == 0u ||
	    prof->branches == NULL || prof->branch_count == 0u) {
		reason = "unconfirmed-vcc";
	} else if (prof->rpmh_rail == NULL || prof->rpmh_rail[0] == '\0') {
		reason = "unconfirmed-rail";
	} else if (prof->bcms == NULL || prof->bcm_count == 0u) {
		reason = "unconfirmed-bcm";
	} else if (prof->smmu_ns_sid_count == 0u || prof->smmu_ns_sid_count > NAMI_VENUS_MAX_NS_SIDS) {
		reason = "unconfirmed-smmu";
	} else if (prof->needs_llcc_slices) {
		reason = "unimplemented-llcc";
	}

	if (reason_out != NULL) {
		*reason_out = reason;
	}
	return reason == NULL;
}

/*
 * Compute target VideoCC PLL0 L_VAL from profile and optional QFPROM efuse.
 */
static inline uint32_t
nami_venus_profile_pll_l(const struct nami_venus_profile *prof, uint32_t efuse_val)
{
	if (prof == NULL) {
		return 0u;
	}
	if (prof->efuse_low_fmax_mask != 0u && prof->pll_l_low_fmax != 0u &&
	    (efuse_val & prof->efuse_low_fmax_mask) != 0u) {
		return prof->pll_l_low_fmax;
	}
	return prof->pll0.l;
}

#ifdef _NAMI_FDT_H_
/*
 * Resolve the active board/live-FDT "video.venus" profile.
 * Requires `<pexpert/arm64/nami_board.h>` and `"nami_fdt.h"` to be included first.
 */
static inline const struct nami_venus_profile *
nami_venus_profile_active(struct nami_profile_info *info_out)
{
	uint32_t clen = 0;
	const char *compat = NULL;
	if (nami_fdt_available()) {
		compat = (const char *)nami_fdt_get_prop(nami_fdt_root(), "compatible", &clen);
	}
	return nami_venus_profile_lookup(nami_board_codename(), nami_board_soc(),
	    compat, clen, info_out);
}
#endif /* _NAMI_FDT_H_ */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_VENUS_PROFILE_H_ */
