/*
 * NamiOS sensor hub registry (SYS-12 step 6/8, SYS-34).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_sensors.h"

static const struct nami_sensor_ops *_Atomic nami_sensor_cur;
static void (*_Atomic nami_sensors_wake_fn)(void);

int
nami_sensors_register(const struct nami_sensor_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_sensor_ops", ops, NAMI_SENSOR_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_sensor_cur, ops, release);
	return 0;
}

void
nami_sensors_register_wake(void (*wake_fn)(void))
{
	os_atomic_store(&nami_sensors_wake_fn, wake_fn, release);
}

void
nami_sensors_wake(void)
{
	const struct nami_sensor_ops *ops = os_atomic_load(&nami_sensor_cur, acquire);
	if (ops != NULL && ops->wake != NULL) {
		ops->wake();
		return;
	}
	void (*fn)(void) = os_atomic_load(&nami_sensors_wake_fn, acquire);
	if (fn != NULL) {
		fn();
	}
}

void
nami_sensors_display(uint32_t status, uint32_t level, uint32_t hz)
{
	const struct nami_sensor_ops *ops = os_atomic_load(&nami_sensor_cur, acquire);
	if (ops != NULL && ops->display != NULL) {
		ops->display(status, level, hz);
	}
}

int
nami_sensors_als_sync(void)
{
	const struct nami_sensor_ops *ops = os_atomic_load(&nami_sensor_cur, acquire);
	return (ops != NULL && ops->als_sync != NULL) ? ops->als_sync() : 0;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
