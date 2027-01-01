/*
 * nami_ios_profile.h: where the kernel patches iOS userland in memory, per iOS build (SYS-35).
 *
 * The addresses are data, not code: tools/ios_profile.py finds them in the user's own iOS files (profiles/sites.toml says
 * how), profiles/ios-<version>-<build>/profile.toml holds the result, and mkimage.py or the installer packs the profile
 * of the image's build into /chosen/nami-ios. A site belongs to one image, named by UUID: the dyld shared cache's, or
 * LC_UUID of a main executable. No site for the image a process runs means that the feature stays off.
 *
 * The top part is plain C so that host tests can include it.
 */
#ifndef _NAMI_IOS_PROFILE_H_
#define _NAMI_IOS_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Feature names: the same ones as in profiles/sites.toml (checked by tools/tests/test_ios_profile.py) */
#define NAMI_IOS_RADIO_TYPE             "radio-type"
#define NAMI_IOS_RADIO_VENDOR           "radio-vendor"
#define NAMI_IOS_QMUX_LIMIT             "qmux-limit"
#define NAMI_IOS_GEMINI                 "gemini"
#define NAMI_IOS_DATA_SUBSCRIPTION      "data-subscription"
#define NAMI_IOS_ABM_SHOULD_BOOT        "abm-should-boot"
#define NAMI_IOS_BATTERY_AUTH           "battery-auth"
#define NAMI_IOS_BATTERY_AUTH_SLOT      "battery-auth-slot"
#define NAMI_IOS_BATTERY_PAGE           "battery-page"
#define NAMI_IOS_GNSS_ICE               "gnss-ice"
#define NAMI_IOS_GNSS_QMI               "gnss-qmi"
#define NAMI_IOS_BATTERY_RECALIBRATION  "battery-recalibration"

#define NAMI_IOS_BLOB_MAGIC     0x3150494eu     /* "NIP1" */
#define NAMI_IOS_BLOB_VERSION   1u
#define NAMI_IOS_MAX_SITES      96u
#define NAMI_IOS_MAX_WORDS      6u

#if defined(__cplusplus)
#define NAMI_IOS_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define NAMI_IOS_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

struct nami_ios_blob_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t site_size;
	uint32_t count;
};

struct nami_ios_site {
	uint8_t  uuid[16];
	char     feature[24];
	uint64_t addr;                          /* unslid cache address, or offset from the Mach-O header */
	uint32_t nwords;
	uint32_t reserved;
	uint32_t words[NAMI_IOS_MAX_WORDS];     /* what must be there before anything is written */
};
NAMI_IOS_STATIC_ASSERT(sizeof(struct nami_ios_blob_hdr) == 16, "nami_ios_blob_hdr is an on-disk format");
NAMI_IOS_STATIC_ASSERT(sizeof(struct nami_ios_site) == 80, "nami_ios_site is an on-disk format");

/*
 * FairPlayIOKit runtime-loader layout & IOAESAccelerator vtable slots (SYS-68).
 * Packed into /chosen/nami-ios "fairplay" from profiles/ios-<ver>-<build>/profile.toml.
 */
#define NAMI_IOS_FP_MAGIC       0x3150464eu     /* "NFP1" */
#define NAMI_IOS_FP_VERSION     1u
#define NAMI_IOS_FP_MAX_SEGS    8u
#define NAMI_IOS_FP_BASE_SLOTS  168u            /* IOService base vtable slots 0..167 */
#define NAMI_IOS_FP_MAX_SLOT    255u

struct nami_ios_fp_seg {
	uint64_t va;
	uint64_t fileoff;
	uint64_t filesize;
	uint64_t vmsize;
	uint32_t prot;                          /* VM_PROT_READ=1, WRITE=2, EXECUTE=4 */
	uint32_t reserved;
};

struct nami_ios_fp_cfg {
	uint32_t magic;
	uint32_t version;
	uint32_t nsegs;
	uint32_t min_filesize;
	uint64_t mod_init_va;
	uint32_t mod_init_count;
	uint32_t aes_perform_slot;              /* e.g. 170 (+0x550) on 24C69 */
	uint32_t aes_caps_slot;                 /* e.g. 172 (+0x560) on 24C69 */
	uint32_t aes_capabilities;              /* e.g. 0x1d on 24C69 */
	struct nami_ios_fp_seg segs[NAMI_IOS_FP_MAX_SEGS];
};
NAMI_IOS_STATIC_ASSERT(sizeof(struct nami_ios_fp_seg) == 40, "nami_ios_fp_seg is an on-disk format");
NAMI_IOS_STATIC_ASSERT(sizeof(struct nami_ios_fp_cfg) == 360, "nami_ios_fp_cfg is an on-disk format");

/*
 * Baseband RAM-patch mode derived from [ios].baseband_chipset (/chosen/nami-ios/baseband-chipset,
 * falling back to /product/baseband-chipset or Qualcomm SoC check when absent; SYS-68).
 */
enum nami_bb_patch_mode {
	NAMI_BB_PATCH_NONE       = 0,           /* non-Qualcomm, disabled, or unknown: no Mav17/QMI RAM patches */
	NAMI_BB_PATCH_QCOM_MAV17 = 1,           /* Qualcomm Maverick/QMI: patch CommCenter/locationd for Mav17+QMI */
	NAMI_BB_PATCH_INTEL_ICE  = 2,           /* Intel ICE/ARI: leave native D421AP Intel ICE paths intact */
};

struct nami_abp_patch_plan {
	bool patch_gnss_ice_off;                /* locationd: isIceModem -> 0 */
	bool patch_gnss_qmi_on;                 /* locationd: isQmiModem -> 1 */
	bool patch_qcom_mav17;                  /* CommCenter/helpers/locationd: Mav17 radio/vendor/qmux/gemini/shouldBoot */
};

static inline char
nami_ios_tolower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static inline bool
nami_ios_has_prefix_ci(const char *s, const char *pfx)
{
	if (s == NULL || pfx == NULL) {
		return false;
	}
	while (*pfx != '\0') {
		if (nami_ios_tolower(*s++) != nami_ios_tolower(*pfx++)) {
			return false;
		}
	}
	return true;
}

static inline bool
nami_ios_soc_is_qcom(const char *soc)
{
	if (soc == NULL || soc[0] == '\0') {
		return false;
	}
	if (nami_ios_has_prefix_ci(soc, "qcom") ||
	    nami_ios_has_prefix_ci(soc, "qualcomm") ||
	    nami_ios_has_prefix_ci(soc, "snapdragon")) {
		return true;
	}
	if ((nami_ios_has_prefix_ci(soc, "sm") || nami_ios_has_prefix_ci(soc, "sc")) &&
	    soc[2] >= '0' && soc[2] <= '9') {
		return true;
	}
	if ((nami_ios_has_prefix_ci(soc, "sdm") || nami_ios_has_prefix_ci(soc, "msm") ||
	    nami_ios_has_prefix_ci(soc, "apq") || nami_ios_has_prefix_ci(soc, "mdm") ||
	    nami_ios_has_prefix_ci(soc, "qcs") || nami_ios_has_prefix_ci(soc, "qcm")) &&
	    soc[3] >= '0' && soc[3] <= '9') {
		return true;
	}
	return false;
}

static inline enum nami_bb_patch_mode
nami_ios_classify_baseband(const char *chipset, bool is_qcom_soc)
{
	if (chipset == NULL) {
		return is_qcom_soc ? NAMI_BB_PATCH_QCOM_MAV17 : NAMI_BB_PATCH_NONE;
	}
	if (chipset[0] == '\0') {
		return NAMI_BB_PATCH_NONE;
	}
	if (nami_ios_has_prefix_ci(chipset, "mav") ||
	    nami_ios_has_prefix_ci(chipset, "qcom") ||
	    nami_ios_has_prefix_ci(chipset, "qualcomm") ||
	    nami_ios_has_prefix_ci(chipset, "qmi")) {
		return NAMI_BB_PATCH_QCOM_MAV17;
	}
	if (nami_ios_has_prefix_ci(chipset, "ice") ||
	    nami_ios_has_prefix_ci(chipset, "intel") ||
	    nami_ios_has_prefix_ci(chipset, "ari")) {
		return NAMI_BB_PATCH_INTEL_ICE;
	}
	return NAMI_BB_PATCH_NONE;
}

static inline struct nami_abp_patch_plan
nami_abp_compute_patch_plan(enum nami_bb_patch_mode bb_mode, bool locd_noice,
    bool locd_qmi, bool locd_qmi_forced, bool abp_services, bool bb_proto_qmi)
{
	struct nami_abp_patch_plan plan;
	bool is_qcom = (bb_mode == NAMI_BB_PATCH_QCOM_MAV17);
	bool is_intel = (bb_mode == NAMI_BB_PATCH_INTEL_ICE);

	plan.patch_gnss_ice_off = locd_noice && !is_intel;
	plan.patch_gnss_qmi_on = locd_qmi && abp_services &&
	    ((is_qcom && bb_proto_qmi) || locd_qmi_forced);
	plan.patch_qcom_mav17 = is_qcom;
	return plan;
}

static inline bool
nami_ios_fp_cfg_check(const void *blob, size_t size, struct nami_ios_fp_cfg *out)
{
	struct nami_ios_fp_cfg cfg;

	if (blob == NULL || size != sizeof(cfg)) {
		return false;
	}
	__builtin_memcpy(&cfg, blob, sizeof(cfg));
	if (cfg.magic != NAMI_IOS_FP_MAGIC || cfg.version != NAMI_IOS_FP_VERSION ||
	    cfg.nsegs == 0 || cfg.nsegs > NAMI_IOS_FP_MAX_SEGS ||
	    cfg.mod_init_va == 0 || cfg.mod_init_count == 0 || cfg.mod_init_count > 32u ||
	    cfg.aes_perform_slot < NAMI_IOS_FP_BASE_SLOTS || cfg.aes_perform_slot > NAMI_IOS_FP_MAX_SLOT ||
	    cfg.aes_caps_slot < NAMI_IOS_FP_BASE_SLOTS || cfg.aes_caps_slot > NAMI_IOS_FP_MAX_SLOT ||
	    cfg.aes_perform_slot == cfg.aes_caps_slot) {
		return false;
	}
	uint64_t max_end = 0;
	for (uint32_t i = 0; i < cfg.nsegs; i++) {
		const struct nami_ios_fp_seg *s = &cfg.segs[i];
		if (s->va == 0 || s->vmsize == 0 || s->filesize > s->vmsize ||
		    (s->prot & ~7u) != 0 || (s->prot & 1u) == 0) {
			return false;
		}
		if (s->fileoff > UINT64_MAX - s->filesize) {
			return false;
		}
		uint64_t end = s->fileoff + s->filesize;
		if (end > max_end) {
			max_end = end;
		}
	}
	if (cfg.min_filesize == 0) {
		if (max_end > UINT32_MAX) {
			return false;
		}
		cfg.min_filesize = (uint32_t)max_end;
	} else if ((uint64_t)cfg.min_filesize < max_end) {
		return false;
	}
	if (out != NULL) {
		*out = cfg;
	}
	return true;
}

/* Number of sites in a well-formed blob, or -1. The blob may be unaligned. */
static inline int
nami_ios_blob_check(const void *blob, size_t size)
{
	struct nami_ios_blob_hdr h;

	if (blob == NULL || size < sizeof(h)) {
		return -1;
	}
	__builtin_memcpy(&h, blob, sizeof(h));
	if (h.magic != NAMI_IOS_BLOB_MAGIC || h.version != NAMI_IOS_BLOB_VERSION ||
	    h.site_size != sizeof(struct nami_ios_site) || h.count == 0 || h.count > NAMI_IOS_MAX_SITES ||
	    size != sizeof(h) + (size_t)h.count * sizeof(struct nami_ios_site)) {
		return -1;
	}
	for (uint32_t i = 0; i < h.count; i++) {
		struct nami_ios_site s;
		__builtin_memcpy(&s, (const uint8_t *)blob + sizeof(h) + i * sizeof(s), sizeof(s));
		if (s.feature[0] == '\0' || s.feature[sizeof(s.feature) - 1] != '\0' || s.addr == 0 || (s.addr & 3) != 0 ||
		    s.nwords == 0 || s.nwords > NAMI_IOS_MAX_WORDS) {
			return -1;
		}
	}
	return (int)h.count;
}

static inline const struct nami_ios_site *
nami_ios_site_find(const struct nami_ios_site *sites, uint32_t count, const uint8_t uuid[16], const char *feature)
{
	for (uint32_t i = 0; i < count; i++) {
		if (__builtin_memcmp(sites[i].uuid, uuid, 16) == 0 && __builtin_strcmp(sites[i].feature, feature) == 0) {
			return &sites[i];
		}
	}
	return NULL;
}

#ifdef KERNEL
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/proc.h>

/* An image mapped into the current process. */
struct nami_ios_image {
	uint8_t  uuid[16];
	uint64_t base;          /* add to nami_ios_site.addr: the cache's slide, or the Mach-O header */
	bool     cache;
};

/* False if there is none or it cannot be read (logged). cache_start: what shared_region_check_np returned. */
bool nami_ios_image_cache(uint64_t cache_start, struct nami_ios_image *im);
bool nami_ios_image_main(proc_t p, struct nami_ios_image *im);

/*
 * Write n (1 or 2) instructions over the start of the feature's site in the current process, copy on write.
 * 1 patched, 2 was already patched, < 0 nothing changed (logged; -9 = this build has no site for it).
 */
int nami_ios_patch(proc_t p, const struct nami_ios_image *im, const char *feature, const uint32_t *insn, uint32_t n);

/* The same for one 32-bit word of read-only data; the new word is (old & keep) | set. */
int nami_ios_patch_data(proc_t p, const struct nami_ios_image *im, const char *feature, uint32_t keep, uint32_t set);

/* Baseband chipset from /chosen/nami-ios (or /product fallback) and derived RAM-patch mode (SYS-68). */
const char *nami_ios_baseband_chipset(void);
enum nami_bb_patch_mode nami_ios_baseband_patch_mode(void);

/* FairPlayIOKit segment table & IOAESAccelerator slot config from /chosen/nami-ios (SYS-68). */
bool nami_ios_fairplay_cfg(struct nami_ios_fp_cfg *out);
#ifdef __cplusplus
}
#endif
#endif /* KERNEL */

#endif /* _NAMI_IOS_PROFILE_H_ */
