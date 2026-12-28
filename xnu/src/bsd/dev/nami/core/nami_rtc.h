/*
 * NamiOS platform RTC driver interface & time-of-day core (SYS-44, KRN-21).
 *
 * Drivers register a versioned `struct nami_rtc_ops` with `read_seconds`,
 * optional `write_seconds` (for writable Exynos/Tensor/MediaTek RTCs), and
 * `flags` (including `NAMI_RTC_FLAG_READONLY` for read-only PMIC counters
 * such as Qualcomm PM8150).
 *
 * NamiPlatformExpert::{get,set}GMTTimeOfDay() and sweet_rtc_seconds() route
 * here so KRN-21 can add persistent RTC offset storage purely in core/nami_rtc.c
 * with zero NamiPlatformExpert.cpp or driver changes.
 */
#ifndef _NAMI_RTC_H_
#define _NAMI_RTC_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_RTC_OPS_ABI_VERSION 1u

#define NAMI_RTC_FLAG_READONLY   (1u << 0) /* hardware counter cannot be written; kernel keeps offset */

struct nami_rtc_ops {
	NAMI_ABI_HEADER;
	const char *name;
	uint32_t    flags; /* NAMI_RTC_FLAG_* */
	int (*read_seconds)(uint64_t *secs_out);
	int (*write_seconds)(uint64_t secs); /* optional; NULL when NAMI_RTC_FLAG_READONLY */
};

int         nami_rtc_register(const struct nami_rtc_ops *ops);
bool        nami_rtc_available(void);
bool        nami_rtc_is_readonly(void);
const char *nami_rtc_driver_name(void);

int         nami_rtc_read_seconds(uint64_t *secs_out);
int         nami_rtc_write_seconds(uint64_t secs);

/* Used by NamiPlatformExpert::{get,set}GMTTimeOfDay() and legacy callers. */
long        nami_rtc_get_gmt_time(void);
void        nami_rtc_set_gmt_time(long secs);
int         sweet_rtc_seconds(uint32_t *secs);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_RTC_H_ */
