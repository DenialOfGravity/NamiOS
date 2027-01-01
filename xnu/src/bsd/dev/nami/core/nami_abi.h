/*
 * NamiOS versioned driver ops & KPI ABI contract (SYS-23).
 *
 * Every driver registration ops/descriptor struct crossing the NamiOS core <->
 * driver boundary starts with `NAMI_ABI_HEADER;` (`abi_version`, `struct_size`),
 * initialized via `NAMI_OPS_INIT(ver, type)` (or `NAMI_ABI_SET(ptr, ver)` for
 * runtime-populated structs).
 *
 * One-time registration entry points pass the caller's table through
 * `NAMI_ABI_ADOPT()` and fail closed (logging a clear diagnostic line and
 * returning EINVAL / false) on a mismatch instead of installing a corrupt
 * function-pointer table.  Per-frame / per-interrupt hot paths NEVER re-check
 * the ABI header.
 *
 * Tables grow (SYS-62): a table of the same version that is SHORTER than the
 * core's struct comes from a driver built before members were appended.  It is
 * copied into a permanent, zero-filled full-size table, so readers only test a
 * member for NULL.  Longer tables, other versions and sizes smaller than the
 * header are refused.  A full-size table is used in place (no copy).
 *
 * Rules for a new member (no version bump needed):
 *   - append it at the end; keep it pointer-aligned and never place it in tail
 *     padding of the previous layout (an old driver's padding would read as it);
 *   - zero must mean "absent / behave as before", and every reader tests it.
 * A shorter table is a snapshot: the driver changing its own table after
 * registration is not seen, so set every member before registering.
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies so it compiles
 * cleanly in BSD, Mach, pexpert, IOKit C++ (gnu++2b), and host unit tests.
 */
#ifndef _NAMI_ABI_H_
#define _NAMI_ABI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_iface.h"

#if defined(KERNEL) && !defined(NAMI_KEXT_BUILD)
#define _NAMI_ABI_RECORD_OK(tag, ops_ptr) \
	nami_iface_record_ok((tag), (ops_ptr), __builtin_return_address(0))
#define _NAMI_ABI_RECORD_REJECT(tag, ops_ptr, reason, gv, wv, gs, ws) \
	nami_iface_record_reject((tag), (ops_ptr), __builtin_return_address(0), \
	    (reason), (uint32_t)(gv), (uint32_t)(wv), (uint32_t)(gs), (uint32_t)(ws))
#else
#define _NAMI_ABI_RECORD_OK(tag, ops_ptr)                             ((void)0)
#define _NAMI_ABI_RECORD_REJECT(tag, ops_ptr, reason, gv, wv, gs, ws) ((void)0)
#endif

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
 * Pure ABI header validator (zero logging side effects): same version, at least
 * the 8-byte header, at most `want_size`, and ending on a member boundary
 * (`align` is the struct's alignment, so no member is cut in half).
 */
static inline bool
nami_abi_valid(const void *ptr, uint32_t got_ver, uint32_t got_size,
    uint32_t want_ver, uint32_t want_size, uint32_t align)
{
	return ptr != NULL && got_ver == want_ver &&
	       got_size >= 2U * (uint32_t)sizeof(uint32_t) && got_size <= want_size &&
	       align != 0U && got_size % align == 0U;
}

/*
 * Diagnostic logging hooks used ONLY on registration rejection paths.
 * Kernel callers include <libkern/libkern.h> or <sys/systm.h> for printf().
 * Host unit tests (!KERNEL) stay quiet unless compiled with -DNAMI_ABI_HOST_LOG.
 */
#ifdef KERNEL
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) \
	printf("NAMI ABI: %s registration rejected: abi_version=%u (want %u) struct_size=%u (want %u or a shorter layout)\n", \
	    (tag), (unsigned)(got_ver), (unsigned)(want_ver), \
	    (unsigned)(got_sz), (unsigned)(want_sz))
#define NAMI_ABI_REJECT_NULL_LOG(tag) \
	printf("NAMI ABI: %s registration rejected: ops is NULL\n", (tag))
#define NAMI_ABI_REJECT_FULL_LOG(tag) \
	printf("NAMI ABI: %s registration rejected: no free slot for a shorter table\n", (tag))
#else
#ifdef NAMI_ABI_HOST_LOG
#include <stdio.h>
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) \
	fprintf(stderr, "NAMI ABI: %s registration rejected: abi_version=%u (want %u) struct_size=%u (want %u or a shorter layout)\n", \
	    (tag), (unsigned)(got_ver), (unsigned)(want_ver), \
	    (unsigned)(got_sz), (unsigned)(want_sz))
#define NAMI_ABI_REJECT_NULL_LOG(tag) \
	fprintf(stderr, "NAMI ABI: %s registration rejected: ops is NULL\n", (tag))
#define NAMI_ABI_REJECT_FULL_LOG(tag) \
	fprintf(stderr, "NAMI ABI: %s registration rejected: no free slot for a shorter table\n", (tag))
#else
#define NAMI_ABI_REJECT_LOG(tag, got_ver, want_ver, got_sz, want_sz) ((void)0)
#define NAMI_ABI_REJECT_NULL_LOG(tag) ((void)0)
#define NAMI_ABI_REJECT_FULL_LOG(tag) ((void)0)
#endif
#endif

/*
 * Shorter-table copies, one small pool per registration call site.  Registrations
 * happen once at boot; an identical table re-registered gets the same copy, and a
 * copy is never freed or rewritten because readers keep the pointer.
 * Raised to 32 slots in SYS-74 to support multi-instance phandle-routed SoC providers.
 */
#define NAMI_ABI_COPY_SLOTS 32u

static inline const void *
nami_abi_adopt(const void *src, uint32_t want_ver,
    uint32_t want_size, uint32_t align, unsigned char *slots, uint32_t stride,
    uint32_t *claimed, uint64_t *ready)
{
	const uint32_t *hdr = (const uint32_t *)src;

	if (src == NULL) {
		return NULL;
	}
	const uint32_t got_size = hdr[1];
	if (!nami_abi_valid(src, hdr[0], got_size, want_ver, want_size, align)) {
		return NULL;
	}
	if (got_size == want_size) {
		return src;
	}

	const uint64_t done = __atomic_load_n(ready, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < NAMI_ABI_COPY_SLOTS; i++) {
		if ((done & (1ULL << i)) != 0ULL &&
		    __builtin_memcmp(slots + (size_t)i * stride, src, got_size) == 0) {
			return slots + (size_t)i * stride;
		}
	}
	const uint32_t i = __atomic_fetch_add(claimed, 1u, __ATOMIC_ACQ_REL);
	if (i >= NAMI_ABI_COPY_SLOTS) {
		return NULL;
	}
	unsigned char *copy = slots + (size_t)i * stride;
	__builtin_memset(copy, 0, want_size);
	__builtin_memcpy(copy, src, got_size);
	__atomic_fetch_or(ready, 1ULL << i, __ATOMIC_RELEASE);
	return copy;
}

/*
 * Accept the ops/descriptor struct `ops` against `expected_ver` and
 * `sizeof(*(ops))`.  Evaluates to the table the core must keep and read from:
 * `ops` itself when full-size, a zero-extended copy when shorter, NULL (after
 * one diagnostic line) when refused.  Store the result, never the argument;
 * keep the argument only as the key for a later unregister.
 */
#define NAMI_ABI_ADOPT(tag, ops, expected_ver) \
	__extension__ ({ \
		static unsigned char _nami_abi_slots[NAMI_ABI_COPY_SLOTS][(sizeof(*(ops)) + 7u) & ~(size_t)7u] \
		    __attribute__((aligned(8))); \
		static uint32_t _nami_abi_claimed; \
		static uint64_t _nami_abi_ready; \
		__typeof__(ops) _nami_abi_got = (__typeof__(ops))nami_abi_adopt((ops), (uint32_t)(expected_ver), \
		    (uint32_t)sizeof(*(ops)), (uint32_t)__alignof__(*(ops)), &_nami_abi_slots[0][0], \
		    (uint32_t)sizeof(_nami_abi_slots[0]), &_nami_abi_claimed, &_nami_abi_ready); \
		if (_nami_abi_got == NULL) { \
			if ((ops) == NULL) { \
				NAMI_ABI_REJECT_NULL_LOG(tag); \
				_NAMI_ABI_RECORD_REJECT((tag), NULL, "null", 0u, (expected_ver), 0u, sizeof(*(ops))); \
			} else if (nami_abi_valid((ops), (ops)->abi_version, (ops)->struct_size, (uint32_t)(expected_ver), \
			    (uint32_t)sizeof(*(ops)), (uint32_t)__alignof__(*(ops)))) { \
				NAMI_ABI_REJECT_FULL_LOG(tag); \
				_NAMI_ABI_RECORD_REJECT((tag), (ops), "slots-full", (ops)->abi_version, (expected_ver), \
				    (ops)->struct_size, sizeof(*(ops))); \
			} else { \
				NAMI_ABI_REJECT_LOG((tag), (ops)->abi_version, (expected_ver), \
				    (ops)->struct_size, sizeof(*(ops))); \
				_NAMI_ABI_RECORD_REJECT((tag), (ops), \
				    ((ops)->abi_version != (uint32_t)(expected_ver)) ? "abi-version" : "struct-size", \
				    (ops)->abi_version, (expected_ver), (ops)->struct_size, sizeof(*(ops))); \
			} \
		} else { \
			_NAMI_ABI_RECORD_OK((tag), (ops)); \
		} \
		_nami_abi_got; \
	})

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_ABI_H_ */
