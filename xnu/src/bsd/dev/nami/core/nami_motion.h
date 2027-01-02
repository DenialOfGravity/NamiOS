/*
 * SWEET (redfin 0971/0972): the C interface between /dev/redwood-motion + `poke m` (nami_motion.c)
 * and the sensor HID services in SweetHID.cpp. Also forwarded by iokit/Kernel/arm/hid/SweetMotion.h.
 */
#ifndef _SWEET_MOTION_H
#define _SWEET_MOTION_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What sensd writes: values are IEEE754 single-precision bit patterns (the kernel does no FP math). */
struct sweet_motion_sample {
	uint32_t type;		/* 13 accel m/s², 20 gyro rad/s, 12 als lux [1] CCT, 14 prox [0] near [1] raw,
				 * 21 compass µT, 31 pressure kPa, 10 orientation [0] UIDeviceOrientation */
	uint32_t flags;		/* bits 0-1 accuracy, bit 31 synthetic */
	uint64_t ts_mach;	/* SEE timestamp (19.2 MHz QTimer = mach_absolute_time); 0 = now */
	uint32_t v[4];
};
#define SWEET_MOTION_SYNTHETIC	0x80000000u
#define SWEET_MOTION_ALS_RGB	0x00010000u	/* ALS v[1..3] are TCS3701 R, G, B counts */

enum { SWEET_SENSOR_ACCEL, SWEET_SENSOR_GYRO, SWEET_SENSOR_ALS, SWEET_SENSOR_PROX, SWEET_SENSOR_COMPASS,
	SWEET_SENSOR_PRESSURE, SWEET_SENSOR_ORIENT, SWEET_SENSOR_COUNT };

struct sweet_motion_want {
	uint32_t version;
	uint32_t present;
	uint32_t clients[8];
	uint32_t interval_us[8];
	uint32_t interval_set[8];
};

uint32_t sweet_motion_mask(void);
int sweet_hid_sensor(const struct sweet_motion_sample *s);
int sweet_hid_sensor_status(char *buf, int len);
void sweet_hid_sensor_want(struct sweet_motion_want *w);
int sweet_hid_sensor_knob(const char *name, int64_t value);
void sweet_hid_sensor_knobs_print(void);
void sweet_hid_sensor_relog(void);
void sweet_hid_als_fix_changed(void);
int sweet_motion_index(uint32_t type);
uint32_t sweet_milli_to_f32(int64_t milli);
int64_t sweet_f32_to_milli(uint32_t u);
void sweet_sensors_wake(void);

struct sweet_motion_batch {
	uint32_t batch_us[8];
	uint32_t max_fifo[8];
};
void sweet_hid_sensor_batch(struct sweet_motion_batch *b);

struct sweet_spu_stats {
	uint64_t timesync_reads;
	uint64_t ts_hw_ok;
	uint64_t ts_fallback;
	uint64_t ts_nonmono;
	uint64_t ts_last_lag_us;
	uint64_t ts_max_lag_us;
	uint64_t ts_last_sleep_us;
};
void sweet_spu_get_stats(struct sweet_spu_stats *out);

int sweet_hid_devmotion_want(uint32_t *interval_us_out);
int sweet_hid_devmotion_want_ex(uint32_t *interval_us_out, uint32_t *batch_us_out);
void sweet_hid_devmotion_post(uint64_t ts, const uint8_t *report, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif /* _SWEET_MOTION_H */
