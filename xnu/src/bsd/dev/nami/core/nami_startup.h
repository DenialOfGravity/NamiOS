/*
 * NamiOS phased startup & deferred-probe registry (SYS-12, SYS-53, SYS-71).
 *
 * Drivers and core subsystems register themselves into a read-only Mach-O
 * linker section (__DATA_CONST,__nami_init) with a semantic phase constant
 * (or legacy numeric rank).
 *
 * Boot stages:
 *   1. Pre-root (`rank <= NAMI_PHASE_PREROOT_MAX`, phases PROFILE..STORAGE):
 *      executed deterministically in nami_startup_run_early() during
 *      STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND) — after post-VM FDT rebase
 *      and before StartIOKitMatching() / IOFindBSDRoot() — in both monolithic
 *      kernels and NAMI_NO_DRIVERS=1 prelinked kext boots.
 *   2. Post-root (`rank > NAMI_PHASE_PREROOT_MAX`, phases PLATFORM..LATE):
 *      executed in nami_startup_run() once after root storage init (or on the
 *      non-namiroot / driverless fallback path), sorted by (rank, name).
 *
 * Deferred probe (SYS-71 Tier B, strictly additive on KPI ABI v2):
 *   - Legacy `NAMI_STARTUP_ENTRY(phase, name, void_fn)` sets `flags = 0` and
 *     runs once unchanged (full binary compatibility with v2 kexts).
 *   - Opt-in `NAMI_STARTUP_PROBABLE_ENTRY(phase, name, int_fn)` sets
 *     `flags = NAMI_STARTUP_F_PROBABLE`. Returning `-NAMI_PROBE_DEFER`
 *     (`-EPROBE_DEFER`) or `-EAGAIN` defers the entry and re-invokes it
 *     automatically whenever a core/ ops provider registers (bounded by
 *     `NAMI_STARTUP_DEFER_MAX_RETRIES`, with post-boot diagnostics for any
 *     unresolved deferrals).
 *
 * Dual-compiles in XNU (KERNEL), portable kexts, C++20 IOKit, and host tests.
 */
#ifndef _NAMI_STARTUP_H_
#define _NAMI_STARTUP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) && defined(XNU_KERNEL_PRIVATE)
#include <libkern/section_keywords.h>
#define __NAMI_STARTUP_PLACE_IN_SECTION(segsect) __PLACE_IN_SECTION(segsect)
#else
#define __NAMI_STARTUP_PLACE_IN_SECTION(segsect) __attribute__((used, section(segsect)))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_STARTUP_SEGMENT "__DATA_CONST"
#define NAMI_STARTUP_SECTION "__nami_init"

/* Entry flags stored in struct nami_startup_entry.flags (0 on legacy v2 kexts). */
#define NAMI_STARTUP_F_PROBABLE  0x1u /* probe_fn returns int; -NAMI_PROBE_DEFER/-EAGAIN retries */

/*
 * Portable deferred-probe errno (SYS-71). XNU <sys/errno.h> omits Linux's
 * EPROBE_DEFER (517), so portable drivers may return -NAMI_PROBE_DEFER
 * (or -EPROBE_DEFER / -EAGAIN / EAGAIN).
 */
#define NAMI_PROBE_DEFER         517
#ifndef EPROBE_DEFER
#define EPROBE_DEFER             NAMI_PROBE_DEFER
#endif

/* Bounded retry limit per deferred probable entry (prevents infinite loops). */
#define NAMI_STARTUP_DEFER_MAX_RETRIES  16u

/*
 * Padded and aligned to 32 bytes so every .o file contributes an exact
 * multiple of 32 bytes with zero inter-object padding in the section.
 * Binary layout is frozen across KPI ABI v2 (flags was previously reserved=0).
 */
struct nami_startup_entry {
	uint32_t    rank;
	uint32_t    flags;
	const char *name;
	union {
		void (*fn)(void);
		int  (*probe_fn)(void);
	};
	uint64_t    pad;
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#endif

#define NAMI_STARTUP_ENTRY(rank_v, name_v, fn_v) \
	static const struct nami_startup_entry \
	__NAMI_STARTUP_PLACE_IN_SECTION(NAMI_STARTUP_SEGMENT "," NAMI_STARTUP_SECTION) \
	__attribute__((aligned(32))) \
	__nami_startup_entry_ ## fn_v = { \
		.rank  = (rank_v), \
		.flags = 0u, \
		.name  = (name_v), \
		.fn    = (fn_v), \
		.pad   = 0u, \
	}

#define NAMI_STARTUP_PROBABLE_ENTRY(phase_v, name_v, fn_v) \
	static const struct nami_startup_entry \
	__NAMI_STARTUP_PLACE_IN_SECTION(NAMI_STARTUP_SEGMENT "," NAMI_STARTUP_SECTION) \
	__attribute__((aligned(32))) \
	__nami_startup_entry_ ## fn_v = { \
		.rank     = (phase_v), \
		.flags    = NAMI_STARTUP_F_PROBABLE, \
		.name     = (name_v), \
		.probe_fn = (fn_v), \
		.pad      = 0u, \
	}

/*
 * Named semantic startup phases (SYS-71) mapped to backwards-compatible rank
 * bands so existing numeric ranks and previously compiled v2 kexts interleave
 * cleanly without squeezing new drivers into magic integers.
 *
 * Pre-root band (0..NAMI_PHASE_PREROOT_MAX): runs in nami_startup_run_early()
 * at STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND) before StartIOKitMatching() and
 * IOFindBSDRoot().
 */
#define NAMI_PHASE_PROFILE       1u
#define NAMI_PHASE_IRQ           4u
#define NAMI_PHASE_BUS           5u
#define NAMI_PHASE_PMIC          6u
#define NAMI_PHASE_IOMMU         7u
#define NAMI_PHASE_STORAGE       8u
#define NAMI_PHASE_PREROOT_MAX   9u

/* Backwards-compatible aliases for pre-SYS-71 callers. */
#define NAMI_STARTUP_RANK_PROFILE      NAMI_PHASE_PROFILE
#define NAMI_STARTUP_RANK_PROFILE_MAX  3u

/*
 * Post-root band (> NAMI_PHASE_PREROOT_MAX): runs in nami_startup_run() after
 * root block device open (or non-namiroot fallback).
 */
#define NAMI_PHASE_PLATFORM     20u
#define NAMI_PHASE_GRAPHICS     40u
#define NAMI_PHASE_COMMS       150u
#define NAMI_PHASE_LATE        240u

struct nami_startup_stats {
	uint32_t early_ran;
	uint32_t post_ran;
	uint32_t deferred_total;
	uint32_t deferred_resolved;
	uint32_t deferred_pending;
	uint32_t deferred_exhausted;
	uint32_t deferred_failed;
	uint32_t provider_events;
};

void nami_startup_run_early(void);
void nami_startup_run(void);
void nami_startup_notify_provider(const char *iface);
bool nami_startup_boot_pass_done(void);
void nami_startup_get_stats(struct nami_startup_stats *out);

#ifndef KERNEL
void   nami_startup_test_reset(void);
void   nami_startup_test_set_entries(const struct nami_startup_entry *const *entries, size_t count);
size_t nami_startup_test_format_status(char *buf, size_t cap);
void   nami_startup_test_log_unresolved(void);
#endif

#define NAMI_ROOTDEV_SEGMENT "__DATA_CONST"
#define NAMI_ROOTDEV_SECTION "__nami_rootdev"

struct nami_rootdev_entry {
	const char *name;
	int       (*open)(int *dev_out);
	uint64_t    pad[2];
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_rootdev_entry) == 32, "nami_rootdev_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_rootdev_entry) == 32, "nami_rootdev_entry must be 32 bytes");
#endif

#define NAMI_ROOTDEV_ENTRY(name_v, fn_v) \
	static const struct nami_rootdev_entry \
	__NAMI_STARTUP_PLACE_IN_SECTION(NAMI_ROOTDEV_SEGMENT "," NAMI_ROOTDEV_SECTION) \
	__attribute__((aligned(32))) \
	__nami_rootdev_entry_ ## fn_v = { \
		.name = (name_v), \
		.open = (fn_v), \
		.pad  = { 0, 0 }, \
	}

/* Returns 0 on success, ENOENT if no registered rootdev matches rd_name, or driver errno. */
int nami_rootdev_open(const char *rd_name, int *dev_out);

#define NAMI_IOKIT_PUB_SEGMENT "__DATA_CONST"
#define NAMI_IOKIT_PUB_SECTION "__nami_iokit_pub"

struct nami_iokit_pub_entry {
	const char *name;
	void      (*publish)(void);
	uint64_t    pad[2];
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_iokit_pub_entry) == 32, "nami_iokit_pub_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_iokit_pub_entry) == 32, "nami_iokit_pub_entry must be 32 bytes");
#endif

#define NAMI_IOKIT_PUBLISH_ENTRY(name_v, fn_v) \
	static const struct nami_iokit_pub_entry \
	__NAMI_STARTUP_PLACE_IN_SECTION(NAMI_IOKIT_PUB_SEGMENT "," NAMI_IOKIT_PUB_SECTION) \
	__attribute__((aligned(32))) \
	__nami_iokit_pub_entry_ ## fn_v = { \
		.name    = (name_v), \
		.publish = (fn_v), \
		.pad     = { 0, 0 }, \
	}

void nami_iokit_publish_run(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_STARTUP_H_ */
