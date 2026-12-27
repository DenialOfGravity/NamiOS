/*
 * NamiOS ranked post-root startup list (SYS-12 step 3).
 *
 * Drivers and core subsystems register themselves into a read-only Mach-O
 * linker section (__DATA_CONST,__nami_init) with an explicit numeric rank.
 * General code runs nami_startup_run() once after the root device is up,
 * sorted by (rank, name), so storage drivers no longer call every other
 * subsystem by name and absent hardware drivers simply are not linked in.
 */
#ifndef _NAMI_STARTUP_H_
#define _NAMI_STARTUP_H_

#include <stdint.h>
#include <libkern/section_keywords.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_STARTUP_SEGMENT "__DATA_CONST"
#define NAMI_STARTUP_SECTION "__nami_init"

/*
 * Padded and aligned to 32 bytes so every .o file contributes an exact
 * multiple of 32 bytes with zero inter-object padding in the section.
 */
struct nami_startup_entry {
	uint32_t    rank;
	uint32_t    reserved;
	const char *name;
	void      (*fn)(void);
	uint64_t    pad;
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#endif

#define NAMI_STARTUP_ENTRY(rank_v, name_v, fn_v) \
	static const struct nami_startup_entry \
	__PLACE_IN_SECTION(NAMI_STARTUP_SEGMENT "," NAMI_STARTUP_SECTION) \
	__attribute__((aligned(32))) \
	__nami_startup_entry_ ## fn_v = { \
		.rank     = (rank_v), \
		.reserved = 0, \
		.name     = (name_v), \
		.fn       = (fn_v), \
		.pad      = 0, \
	}

void nami_startup_run(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_STARTUP_H_ */
