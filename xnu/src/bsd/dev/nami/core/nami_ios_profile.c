/*
 * nami_ios_profile.c: the iOS build profile from the device tree, and the one place that patches iOS userland in memory
 * (SYS-35). See nami_ios_profile.h. What is patched, in which process and why is up to the callers (nami_abp.c).
 *
 * nami.board.ios_profile: "BUILD N sites; on: ...; off: ...", where on and off are the features tried since boot, by the
 * result of the last try.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
#include <sys/codesign.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <mach/vm_attributes.h>
#include <os/atomic_private.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/nami_board.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include "nami_sysctl.h"
#include "nami_ios_profile.h"

extern kern_return_t mach_vm_machine_attribute(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size,
    vm_machine_attribute_t attribute, vm_machine_attribute_val_t *value);
extern kern_return_t vm_map_protect(vm_map_t map, vm_map_offset_t start, vm_map_offset_t end,
    boolean_t set_max, vm_prot_t new_prot);
extern char kernel_uuid_string[];
extern uint64_t sweet_current_task_main_macho(void);    /* osfmk/platform/nami/nami_task_helpers.c */

static SECURITY_READ_ONLY_LATE(struct nami_ios_site) ios_sites[NAMI_IOS_MAX_SITES];
static SECURITY_READ_ONLY_LATE(uint32_t) ios_nsites;
static SECURITY_READ_ONLY_LATE(char) ios_build[16] = "none";
static SECURITY_READ_ONLY_LATE(char) ios_baseband[32] = "";
static SECURITY_READ_ONLY_LATE(bool) ios_baseband_present;
static SECURITY_READ_ONLY_LATE(struct nami_ios_fp_cfg) ios_fp_cfg;
static SECURITY_READ_ONLY_LATE(bool) ios_fp_cfg_valid;

/* the last result per feature, for the sysctl */
#define IOS_MAX_TRIED   24
static const char *ios_tried[IOS_MAX_TRIED];
static int ios_result[IOS_MAX_TRIED];

__startup_func
static void
nami_ios_profile_init(void)
{
	DTEntry node;
	void const *data;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen/nami-ios", &node) == kSuccess) {
		if (SecureDTGetProperty(node, "build", &data, &size) == kSuccess && size > 1) {
			strlcpy(ios_build, data, MIN(sizeof(ios_build), size));
		}
		if (SecureDTGetProperty(node, "baseband-chipset", &data, &size) == kSuccess && data != NULL) {
			ios_baseband_present = true;
			if (size > 0) {
				strlcpy(ios_baseband, data, MIN(sizeof(ios_baseband), size));
			}
		}
		if (SecureDTGetProperty(node, "fairplay", &data, &size) == kSuccess && data != NULL) {
			struct nami_ios_fp_cfg fp;
			if (nami_ios_fp_cfg_check(data, size, &fp)) {
				ios_fp_cfg = fp;
				ios_fp_cfg_valid = true;
			}
		}
		if (SecureDTGetProperty(node, "sites", &data, &size) == kSuccess) {
			int n = nami_ios_blob_check(data, size);
			if (n > 0) {
				memcpy(ios_sites, (const uint8_t *)data + sizeof(struct nami_ios_blob_hdr),
				    (size_t)n * sizeof(ios_sites[0]));
				ios_nsites = (uint32_t)n;
			}
		}
	}
	if (!ios_baseband_present &&
	    SecureDTLookupEntry(NULL, "/product", &node) == kSuccess &&
	    SecureDTGetProperty(node, "baseband-chipset", &data, &size) == kSuccess && data != NULL) {
		ios_baseband_present = true;
		if (size > 0) {
			strlcpy(ios_baseband, data, MIN(sizeof(ios_baseband), size));
		}
	}
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, nami_ios_profile_init);

const char *
nami_ios_baseband_chipset(void)
{
	return ios_baseband_present ? ios_baseband : "";
}

enum nami_bb_patch_mode
nami_ios_baseband_patch_mode(void)
{
	bool is_qcom = nami_ios_soc_is_qcom(nami_board_soc());
	return nami_ios_classify_baseband(ios_baseband_present ? ios_baseband : NULL, is_qcom);
}

bool
nami_ios_fairplay_cfg(struct nami_ios_fp_cfg *out)
{
	if (!ios_fp_cfg_valid) {
		return false;
	}
	if (out != NULL) {
		*out = ios_fp_cfg;
	}
	return true;
}

/* What this image is, for a log that was read off the phone (installer/report.py parses the line). */
__startup_func
static void
nami_ios_profile_announce(void)
{
	printf("NAMI IOS: image for iOS build %s, %u sites, bb=%s (mode=%u), fp=%s, kernel uuid %s\n",
	    ios_build, ios_nsites, ios_baseband_present ? (ios_baseband[0] ? ios_baseband : "none") : "default",
	    (unsigned)nami_ios_baseband_patch_mode(), ios_fp_cfg_valid ? "dt" : "fallback", kernel_uuid_string);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, nami_ios_profile_announce);

static int
ios_note(const char *feature, int result)
{
	for (uint32_t i = 0; i < IOS_MAX_TRIED; i++) {
		/* take a free slot; if another process was faster, look at what it put there */
		(void)os_atomic_cmpxchg(&ios_tried[i], NULL, feature, acq_rel);
		if (strcmp(os_atomic_load(&ios_tried[i], acquire), feature) == 0) {
			os_atomic_store(&ios_result[i], result, relaxed);
			break;
		}
	}
	return result;
}

bool
nami_ios_image_cache(uint64_t cache_start, struct nami_ios_image *im)
{
	uint8_t hdr[0x68];      /* dyld_cache_header: magic, mappingOffset at 0x10, uuid at 0x58 */
	uint64_t map0 = 0;
	uint32_t moff;

	if (cache_start == 0) {
		return false;
	}
	if (copyin((user_addr_t)cache_start, hdr, sizeof(hdr)) || memcmp(hdr, "dyld_v1", 7) != 0) {
		printf("NAMI IOS: pid %d: no dyld cache header at 0x%llx: refused\n", proc_selfpid(), cache_start);
		return false;
	}
	memcpy(&moff, hdr + 0x10, sizeof(moff));
	if (moff < 0x18 || moff > 0x1000 || copyin((user_addr_t)(cache_start + moff), &map0, sizeof(map0)) ||
	    cache_start < map0) {
		printf("NAMI IOS: pid %d: dyld cache at 0x%llx has a bad first mapping (0x%x): refused\n", proc_selfpid(),
		    cache_start, moff);
		return false;
	}
	memcpy(im->uuid, hdr + 0x58, sizeof(im->uuid));
	im->base = cache_start - map0;
	im->cache = true;
	return true;
}

bool
nami_ios_image_main(proc_t p, struct nami_ios_image *im)
{
	im->base = sweet_current_task_main_macho();
	im->cache = false;
	if (im->base == 0) {
		printf("NAMI IOS: pid %d: no main Mach-O base: refused\n", proc_selfpid());
		return false;
	}
	proc_getexecutableuuid(p, im->uuid, sizeof(im->uuid));
	return true;
}

/* Replace the first n words of a site that holds what the profile says. */
static int
ios_write(proc_t p, const struct nami_ios_image *im, const struct nami_ios_site *s, const uint32_t *nw, uint32_t n, bool text)
{
	const vm_prot_t prot = text ? VM_PROT_READ | VM_PROT_EXECUTE : VM_PROT_READ;
	uint32_t w[NAMI_IOS_MAX_WORDS], back[2] = { 0, 0 };
	const size_t len = n * sizeof(uint32_t);
	uint64_t at = im->base + s->addr;
	int pid = proc_selfpid();
	char name[32];

	proc_selfname(name, (int)sizeof(name));
	if (copyin((user_addr_t)at, w, s->nwords * sizeof(uint32_t))) {
		printf("NAMI IOS: %s pid %d: cannot read %s at 0x%llx: refused\n", name, pid, s->feature, at);
		return -3;
	}
	bool already = memcmp(w, nw, len) == 0;
	for (uint32_t i = already ? n : 0; i < s->nwords; i++) {
		if (w[i] != s->words[i]) {
			printf("NAMI IOS: %s pid %d: %s at 0x%llx differs (word %u is %08x, not %08x): refused\n", name, pid,
			    s->feature, at, i, w[i], s->words[i]);
			return -4;
		}
	}
	if (already) {
		return 2;
	}
	if (text && !cs_allow_invalid(p)) {
		printf("NAMI IOS: %s pid %d: %s: cs_allow_invalid refused\n", name, pid, s->feature);
		return -5;
	}
	vm_map_t map = current_map();
	uint64_t pmask = (uint64_t)vm_map_page_mask(map);
	uint64_t pg = at & ~pmask;
	uint64_t pend = ((at + len - 1) & ~pmask) + pmask + 1;
	kern_return_t kr = vm_map_protect(map, pg, pend, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		printf("NAMI IOS: %s pid %d: %s: vm_protect(COPY|rw) 0x%llx failed (%d)\n", name, pid, s->feature, pg, kr);
		return -6;
	}
	int ce = copyout(nw, (user_addr_t)at, len);
	kr = vm_map_protect(map, pg, pend, FALSE, prot);
	if (kr != KERN_SUCCESS) {
		kr = vm_map_protect(map, pg, pend, FALSE, prot);
	}
	if (kr != KERN_SUCCESS) {
		kern_return_t kr_ro = vm_map_protect(map, pg, pend, FALSE, VM_PROT_READ);
		printf("NAMI IOS: CRITICAL %s pid %d: %s: W^X restore failed (%d, ro fallback %d) at 0x%llx\n", name, pid,
		    s->feature, kr, kr_ro, pg);
		return -7;
	}
	if (ce) {
		printf("NAMI IOS: %s pid %d: %s: write failed (%d)\n", name, pid, s->feature, ce);
		return -7;
	}
	if (text) {
		vm_machine_attribute_val_t v = MATTR_VAL_CACHE_SYNC;
		kr = mach_vm_machine_attribute(map, at, len, MATTR_CACHE, &v);
	}
	if (copyin((user_addr_t)at, back, len) || memcmp(back, nw, len) != 0) {
		printf("NAMI IOS: %s pid %d: %s: read-back %08x %08x mismatch\n", name, pid, s->feature, back[0], back[1]);
		return -8;
	}
	printf("NAMI IOS: %s pid %d: patched %s at 0x%llx (%08x %08x, cache sync %d)\n", name, pid, s->feature, at,
	    back[0], back[1], kr);
	return 1;
}

static const struct nami_ios_site *
ios_find(const struct nami_ios_image *im, const char *feature)
{
	const struct nami_ios_site *s = nami_ios_site_find(ios_sites, ios_nsites, im->uuid, feature);
	if (s == NULL) {
		char name[32];
		uuid_string_t u;
		proc_selfname(name, (int)sizeof(name));
		uuid_unparse(im->uuid, u);
		printf("NAMI IOS: %s pid %d: %s off: profile %s has no site for %s %s\n", name, proc_selfpid(), feature,
		    ios_build, im->cache ? "dyld cache" : "executable", u);
	}
	return s;
}

int
nami_ios_patch(proc_t p, const struct nami_ios_image *im, const char *feature, const uint32_t *insn, uint32_t n)
{
	const struct nami_ios_site *s = ios_find(im, feature);
	if (s == NULL || n == 0 || n > 2 || n > s->nwords) {
		return ios_note(feature, -9);
	}
	return ios_note(feature, ios_write(p, im, s, insn, n, true));
}

int
nami_ios_patch_data(proc_t p, const struct nami_ios_image *im, const char *feature, uint32_t keep, uint32_t set)
{
	const struct nami_ios_site *s = ios_find(im, feature);
	if (s == NULL) {
		return ios_note(feature, -9);
	}
	uint32_t nw = (s->words[0] & keep) | set;
	return ios_note(feature, ios_write(p, im, s, &nw, 1, false));
}

static int
sysctl_ios_profile SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[768];
	size_t o = (size_t)scnprintf(buf, sizeof(buf), "%s %u sites", ios_build, ios_nsites);

	for (int on = 1; on >= 0; on--) {
		o += (size_t)scnprintf(buf + o, sizeof(buf) - o, on ? "; on:" : "; off:");
		for (uint32_t i = 0; i < IOS_MAX_TRIED; i++) {
			const char *f = os_atomic_load(&ios_tried[i], acquire);
			int r = os_atomic_load(&ios_result[i], relaxed);
			if (f != NULL && r != 0 && (r > 0) == (on == 1)) {
				o += (size_t)scnprintf(buf + o, sizeof(buf) - o, on ? " %s" : " %s(%d)", f, r);
			}
		}
	}
	return SYSCTL_OUT(req, buf, o + 1);
}
SYSCTL_PROC(_nami_board, OID_AUTO, ios_profile, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_ios_profile, "A",
    "SYS-35: iOS build profile (/chosen/nami-ios) and which in-memory patches of iOS are on or off (-9 = no site for this build)");
#endif /* ARM64_BOARD_CONFIG_NAMI */
