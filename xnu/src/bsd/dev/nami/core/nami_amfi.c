/*
 * NamiOS generic AMFI policy provider registry (SYS-79b).
 *
 * Bridges `bsd_init()` and base-kernel `AppleMobileFileIntegrity` (`NamiAMFI.cpp`)
 * to the pure-C `NamiAMFI.kext` (`bsd/kern/nami_amfi.c`) without direct symbol
 * dependencies, while keeping the v2 `nami_amfi_register_policy_init()` entry
 * point binary-compatible for existing v2 kexts.
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_amfi.h"

struct nami_amfi_binding {
	const struct nami_amfi_ops *ops;
	void                       *ctx;
};

static struct nami_amfi_binding g_amfi_slots[2];
static uint32_t g_amfi_slot_gen;
static const struct nami_amfi_binding *g_amfi_active;
static void (*g_amfi_legacy_policy_init_fn)(void);

static inline const struct nami_amfi_binding *
nami_amfi_load_active(void)
{
	return __atomic_load_n(&g_amfi_active, __ATOMIC_ACQUIRE);
}

int
nami_amfi_register_ops(const struct nami_amfi_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_amfi_ops", ops, NAMI_AMFI_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0' || ops->policy_init == NULL) {
		return EINVAL;
	}
	uint32_t idx = __atomic_fetch_add(&g_amfi_slot_gen, 1u, __ATOMIC_ACQ_REL) & 1u;
	g_amfi_slots[idx].ops = ops;
	g_amfi_slots[idx].ctx = ctx;
	__atomic_store_n(&g_amfi_active, &g_amfi_slots[idx], __ATOMIC_RELEASE);
#if defined(KERNEL) && !defined(NAMI_KEXT_BUILD)
	nami_iface_record_ok("nami_amfi_policy", (const void *)ops, __builtin_return_address(0));
#endif
	return 0;
}

void
nami_amfi_unregister_ops(void)
{
	__atomic_store_n(&g_amfi_active, (const struct nami_amfi_binding *)NULL, __ATOMIC_RELEASE);
}

void
nami_amfi_register_policy_init(void (*fn)(void))
{
	__atomic_store_n(&g_amfi_legacy_policy_init_fn, fn, __ATOMIC_RELEASE);
#if defined(KERNEL) && !defined(NAMI_KEXT_BUILD)
	if (fn != NULL) {
		nami_iface_record_ok("nami_amfi_policy", (const void *)fn, __builtin_return_address(0));
	}
#endif
}

bool
nami_amfi_is_active(void)
{
	if (nami_amfi_load_active() != NULL) {
		return true;
	}
	return __atomic_load_n(&g_amfi_legacy_policy_init_fn, __ATOMIC_ACQUIRE) != NULL;
}

int
nami_amfi_trust_cache_query(const void *cdhash, size_t len)
{
	const struct nami_amfi_binding *b = nami_amfi_load_active();
	if (b != NULL && b->ops != NULL) {
		if (b->ops->trust_cache_query != NULL) {
			return b->ops->trust_cache_query(b->ctx, cdhash, len);
		}
		return 0; /* default permissive stand-in: trusted */
	}
	if (__atomic_load_n(&g_amfi_legacy_policy_init_fn, __ATOMIC_ACQUIRE) != NULL) {
		return 0;
	}
	return ENODEV;
}

void
nami_amfi_policy_init(void)
{
	const struct nami_amfi_binding *b = nami_amfi_load_active();
	if (b != NULL && b->ops != NULL && b->ops->policy_init != NULL) {
		b->ops->policy_init(b->ctx);
		return;
	}
	void (*fn)(void) = __atomic_load_n(&g_amfi_legacy_policy_init_fn, __ATOMIC_ACQUIRE);
	if (fn != NULL) {
		fn();
		return;
	}
#ifdef KERNEL
	printf("NAMI AMFI: no AMFI provider registered; MACF policies skipped\n");
#endif
}

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
