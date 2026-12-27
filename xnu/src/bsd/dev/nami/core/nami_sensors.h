/*
 * NamiOS sensor worker wakeup interface (SYS-12 step 6/8).
 *
 * Used by general iokit/Kernel/arm/hid/SweetHID.cpp to wake the sensor hub
 * driver when clients open/close or change rates; registered by qcom/sweet_sensors.c.
 */
#ifndef _NAMI_SENSORS_H_
#define _NAMI_SENSORS_H_

#ifdef __cplusplus
extern "C" {
#endif

void nami_sensors_register_wake(void (*wake_fn)(void));
void nami_sensors_wake(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_SENSORS_H_ */
