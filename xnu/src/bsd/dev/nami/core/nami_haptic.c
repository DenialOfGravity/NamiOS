/*
 * NamiOS haptics driver registry (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_haptic.h"

static const struct nami_haptic_ops *_Atomic nami_haptic_cur;

int
nami_haptic_register(const struct nami_haptic_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_haptic_ops", ops, NAMI_HAPTIC_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_haptic_cur, ops, release);
	return 0;
}

int
nami_haptic_drive(unsigned ms, unsigned strength)
{
	const struct nami_haptic_ops *ops = os_atomic_load(&nami_haptic_cur, acquire);
	if (ops == NULL || ops->drive == NULL) {
		return ENODEV;
	}
	return ops->drive(ms, strength);
}

int
nami_haptic_request(unsigned ms, unsigned strength)
{
	const struct nami_haptic_ops *ops = os_atomic_load(&nami_haptic_cur, acquire);
	if (ops == NULL || ops->request == NULL) {
		return ENODEV;
	}
	return ops->request(ms, strength);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
