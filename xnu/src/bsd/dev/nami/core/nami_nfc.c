/*
 * NamiOS NFC controller user-client registry (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_nfc.h"

static const struct nami_nfc_ops *_Atomic nami_nfc_cur;

int
nami_nfc_register(const struct nami_nfc_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_nfc_ops", ops, NAMI_NFC_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_nfc_cur, ops, release);
	return 0;
}

int
nami_nfc_uc_call(uint32_t sel, uint32_t nin, uint64_t v)
{
	const struct nami_nfc_ops *ops = os_atomic_load(&nami_nfc_cur, acquire);
	if (ops == NULL || ops->uc_call == NULL) {
		return ENODEV;
	}
	return ops->uc_call(sel, nin, v);
}

void
nami_nfc_uc_event(int open, uint32_t type)
{
	const struct nami_nfc_ops *ops = os_atomic_load(&nami_nfc_cur, acquire);
	if (ops != NULL && ops->uc_event != NULL) {
		ops->uc_event(open, type);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
