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
_Static_assert(sizeof(struct nami_ios_blob_hdr) == 16, "nami_ios_blob_hdr is an on-disk format");
_Static_assert(sizeof(struct nami_ios_site) == 80, "nami_ios_site is an on-disk format");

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
#endif /* KERNEL */

#endif /* _NAMI_IOS_PROFILE_H_ */
