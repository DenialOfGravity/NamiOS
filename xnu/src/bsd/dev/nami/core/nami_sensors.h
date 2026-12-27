/*
 * NamiOS sensor hub interface (SYS-12 step 6/8, SYS-34).
 *
 * Used by general iokit/Kernel/arm/hid/SweetHID.cpp and QcomDisplayMDSS
 * (NamiFramebuffer.cpp); registered by qcom/nami_qcom_sensors.c.
 */
#ifndef _NAMI_SENSORS_H_
#define _NAMI_SENSORS_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_SENSOR_OPS_ABI_VERSION 1u

struct nami_sensor_ops {
	NAMI_ABI_HEADER;
	void (*wake)(void);
	void (*display)(uint32_t status, uint32_t level, uint32_t hz);
	int  (*als_sync)(void);
};

int  nami_sensors_register(const struct nami_sensor_ops *ops);
void nami_sensors_register_wake(void (*wake_fn)(void));
void nami_sensors_wake(void);
void nami_sensors_display(uint32_t status, uint32_t level, uint32_t hz);
int  nami_sensors_als_sync(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_SENSORS_H_ */
