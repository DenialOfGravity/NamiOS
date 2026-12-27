/*
 * NamiOS sensor worker wakeup registry (SYS-12 step 6/8).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <os/atomic_private.h>
#include "nami_sensors.h"

static void (*_Atomic nami_sensors_wake_fn)(void);

void
nami_sensors_register_wake(void (*wake_fn)(void))
{
	os_atomic_store(&nami_sensors_wake_fn, wake_fn, release);
}

void
nami_sensors_wake(void)
{
	void (*fn)(void) = os_atomic_load(&nami_sensors_wake_fn, acquire);
	if (fn != NULL) {
		fn();
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
