/*
 * NamiOS generic AMFI / Sandbox / Entitlements interconnect (SYS-79b).
 *
 * Decouples the generic Apple `AppleMobileFileIntegrity` IOService and
 * `NamiEntitlements` OSObject C++ shells (compiled in base
 * `iokit/Kernel/arm/nami/{NamiAMFI,NamiEntitlements}.cpp`) from the pure-C
 * MACF policy provider (`NamiAMFI.kext` / `bsd/kern/nami_amfi.c`).
 *
 * Strictly additive in KPI ABI v2. Dual-compiles in XNU (KERNEL, C11 & C++20)
 * and standalone host tests (!KERNEL).
 */
#ifndef _NAMI_AMFI_H_
#define _NAMI_AMFI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_AMFI_OPS_ABI_VERSION 1u

/*
 * Versioned AMFI policy provider ops table (SYS-79b).
 * `policy_init` is required; `trust_cache_query` is optional (NULL answers trusted).
 */
struct nami_amfi_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void (*policy_init)(void *ctx);
	int  (*trust_cache_query)(void *ctx, const void *cdhash, size_t len);
};

int  nami_amfi_register_ops(const struct nami_amfi_ops *ops, void *ctx);
void nami_amfi_unregister_ops(void);
bool nami_amfi_is_active(void);
int  nami_amfi_trust_cache_query(const void *cdhash, size_t len);

/* Backwards-compatible v2 policy registration hook (also declared in core/nami_kpi.h). */
void nami_amfi_register_policy_init(void (*fn)(void));
void nami_amfi_policy_init(void);

/*
 * Generic XML entitlements OSObject helpers implemented in base
 * `iokit/Kernel/arm/nami/NamiEntitlements.cpp` and exported for pure-C
 * AMFI policy kexts. `blob` / `*out_blob` are opaque `CS_GenericBlob *`
 * pointers so this header stays free of XNU-private `<kern/cs_blobs.h>`.
 */
void        *nami_entitlements_create(const void *blob, size_t blob_len);
void        *nami_entitlements_copy_dict(const void *ent);
bool         nami_entitlements_copy_xml(const void *ent, void **out_blob);
bool         nami_entitlements_bool(const void *ent, const char *name);
bool         nami_entitlements_string(const void *ent, const char *name, const char *value);
void        *nami_entitlements_copy_object(const void *ent, const char *name);
unsigned int nami_entitlements_count(const void *ent);
void         nami_entitlements_release(void *obj);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_AMFI_H_ */
