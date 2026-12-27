/*
 * NamiOS versioned driver ops & KPI ABI contract (SYS-23).
 *
 * Every driver registration ops/descriptor struct crossing the NamiOS core <->
 * driver boundary starts with `NAMI_ABI_HEADER;` (`abi_version`, `struct_size`),
 * initialized via `NAMI_OPS_INIT(ver, type)` (or `NAMI_ABI_SET(ptr, ver)` for
 * runtime-populated structs).
 *
 * One-time registration entry points validate the header via `NAMI_ABI_CHECK()`
 * and fail closed (logging a clear diagnostic line and returning EINVAL / false)
 * on any mismatch instead of installing a corrupt function-pointer table.
 * Per-frame / per-interrupt hot paths NEVER re-check the ABI header.
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies so it compiles
 * cleanly in BSD, Mach, pexpert, IOKit C++ (gnu++2b), and host unit tests.
 */
#ifndef _NAMI_ABI_H_
#define _NAMI_ABI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Common ABI header placed as the first two fields of every versioned NamiOS
 * driver registration struct (8 bytes, naturally aligned, zero leading padding).
 */
#define NAMI_ABI_HEADER \
	uint32_t abi_version; \
	uint32_t struct_size

/*
 * Compile-time designated initializer prefix for static/aggregate ops structs.
 * Valid in C99/C11/C17 and C++20 (XNU gnu++2b) when placed first in the
 * initializer list matching NAMI_ABI_HEADER declaration order.
 */
#define NAMI_OPS_INIT(ver, type) \
	.abi_version = (uint32_t)(ver), \
	.struct_size = (uint32_t)sizeof(type)

/*
 * Runtime initializer for stack- or heap-allocated versioned structs.
 */
#define NAMI_ABI_SET(ptr, ver) do { \
	(ptr)->abi_version = (uint32_t)(ver); \
	(ptr)->struct_size = (uint32_t)sizeof(*(ptr)); \
} while (0)

/*
 * Pure ABI header validator (zero logging side effects).
 */
static inline bool
nami_abi_valid(const void *ptr, uint32_t got_ver, uint32_t got_size,
    uint32_t want_ver, uint32_t want_size)
{
	return ptr != NULL && got_ver == want_ver && got_size == want_size;
}

/*
 * Diagnostic logging hooks used ONLY on registration rejection paths.
 * Kernel callers include <libkern/libkern.h> or <sys/systm.h> for printf().
 * Host unit tests (!KERNEL) stay quiet unless compiled with -DNAMI_ABI_HOST_LOG.
 */
#ifdef KERNEL
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) \
	printf("NAMI ABI: %s registration rejected: abi_version=%u (want %u) struct_size=%u (want %u)\n", \
	    (tag), (unsigned)(got_ver), (unsigned)(want_ver), \
	    (unsigned)(got_sz), (unsigned)(want_sz))
#define NAMI_ABI_REJECT_NULL_LOG(tag) \
	printf("NAMI ABI: %s registration rejected: ops is NULL\n", (tag))
#else
#ifdef NAMI_ABI_HOST_LOG
#include <stdio.h>
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) \
	fprintf(stderr, "NAMI ABI: %s registration rejected: abi_version=%u (want %u) struct_size=%u (want %u)\n", \
	    (tag), (unsigned)(got_ver), (unsigned)(want_ver), \
	    (unsigned)(got_sz), (unsigned)(want_sz))
#define NAMI_ABI_REJECT_NULL_LOG(tag) \
	fprintf(stderr, "NAMI ABI: %s registration rejected: ops is NULL\n", (tag))
#else
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) ((void)0)
#define NAMI_ABI_REJECT_NULL_LOG(tag) ((void)0)
#endif
#endif

/*
 * Validate an ops/descriptor struct pointer `ops` against `expected_ver` and
 * `sizeof(*(ops))`. Logs a diagnostic line and evaluates to false on NULL or
 * any version/size mismatch.
 */
#define NAMI_ABI_CHECK(tag, ops, expected_ver) \
	((ops) == NULL \
	    ? (NAMI_ABI_REJECT_NULL_LOG(tag), false) \
	    : (nami_abi_valid((ops), (ops)->abi_version, (ops)->struct_size, \
	          (uint32_t)(expected_ver), (uint32_t)sizeof(*(ops))) \
	        ? true \
	        : (NAMI_ABI_REJECT_LOG((tag), (ops)->abi_version, (expected_ver), \
	              (ops)->struct_size, sizeof(*(ops))), false)))

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_ABI_H_ */
