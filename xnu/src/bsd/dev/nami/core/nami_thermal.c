/*
 * NamiOS thermal sensor ops registry (SYS-69).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_thermal.h"

static const struct nami_thermal_ops *_Atomic g_nami_thermal_ops;

int
nami_thermal_register(const struct nami_thermal_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_thermal_ops", ops, NAMI_THERMAL_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&g_nami_thermal_ops, ops, release);
	return 0;
}

int
nami_thermal_torch_dc(void)
{
	const struct nami_thermal_ops *ops = os_atomic_load(&g_nami_thermal_ops, acquire);
	if (ops == NULL || ops->torch_dc == NULL) {
		return NAMI_THERMAL_TEMP_NONE;
	}
	return ops->torch_dc();
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
