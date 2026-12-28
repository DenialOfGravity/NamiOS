/*
 * NamiOS platform RTC registry & time-of-day policy (SYS-44, KRN-21).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include "nami_rtc.h"

static const struct nami_rtc_ops *_Atomic nami_rtc_cur;

int
nami_rtc_register(const struct nami_rtc_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_rtc_ops", ops, NAMI_RTC_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_rtc_cur, ops, release);
	return 0;
}

bool
nami_rtc_available(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	return ops != NULL && ops->read_seconds != NULL;
}

bool
nami_rtc_is_readonly(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL) {
		return true;
	}
	return ((ops->flags & NAMI_RTC_FLAG_READONLY) != 0) || (ops->write_seconds == NULL);
}

const char *
nami_rtc_driver_name(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	return (ops != NULL && ops->name != NULL) ? ops->name : "none";
}

int
nami_rtc_read_seconds(uint64_t *secs_out)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL || ops->read_seconds == NULL || secs_out == NULL) {
		return -1;
	}
	return ops->read_seconds(secs_out);
}

int
nami_rtc_write_seconds(uint64_t secs)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL || (ops->flags & NAMI_RTC_FLAG_READONLY) != 0 || ops->write_seconds == NULL) {
		return ENOTSUP;
	}
	return ops->write_seconds(secs);
}

int
sweet_rtc_seconds(uint32_t *secs)
{
	uint64_t s64 = 0;
	if (secs == NULL || nami_rtc_read_seconds(&s64) != 0) {
		return -1;
	}
	*secs = (uint32_t)s64;
	return 0;
}

long
nami_rtc_get_gmt_time(void)
{
	uint64_t rtc = 0;
	uint64_t off = 0;
	if (nami_rtc_read_seconds(&rtc) != 0) {
		return 0;
	}
	if (nami_rtc_is_readonly()) {
		(void)PE_parse_boot_argn("sweetrtcoff", &off, sizeof(off));
	}
	return (long)(rtc + off);
}

void
nami_rtc_set_gmt_time(long secs)
{
	if (!nami_rtc_is_readonly() && secs >= 0) {
		if (nami_rtc_write_seconds((uint64_t)secs) == 0) {
			printf("SWEET RTC: time set to %ld (RTC %ld, offset 0)\n", secs, secs);
			return;
		}
	}
	uint64_t rtc = 0;
	if (nami_rtc_read_seconds(&rtc) == 0) {
		/* Exact log format parsed by tools/agent/mkimage.py (RTC_SET_RX) and KRN-21. */
		printf("SWEET RTC: time set to %ld (RTC %llu, offset %ld); the RTC is read-only, not kept\n",
		    secs, (unsigned long long)rtc, secs - (long)rtc);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
