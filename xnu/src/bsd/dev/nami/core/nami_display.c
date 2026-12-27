/*
 * NamiOS display shared state and driver registry (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/sysctl.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_display.h"

volatile int sweet_display_off;
uint32_t     sweet_pm_idle_flags = 0xff;
uint32_t     sweet_bl_nits = 1;
uint32_t     sweet_bl_fix = 59;     /* 1 + 2 + 8 + 16 (wake cached ALS) + 32 (True Tone); bit 4 keep-alive off */
uint32_t     sweet_fb_sleep_blank = 1;
uint32_t     sweet_pace_trace = 0;
int          sweet_ubwc_disp = 0;
int          sweet_display_fit_x, sweet_display_fit_y, sweet_display_fit_w, sweet_display_fit_h;

SYSCTL_INT(_nami_display, OID_AUTO, ubwc_disp, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_disp, 0,
    "SWEET SURF: new display surfaces UBWC-ready, compressed once hakios-metal asks (1111, needs boot-arg sweetubwc; default 0)");

static const struct nami_display_ops *_Atomic nami_disp_ops;

void
nami_display_register(const struct nami_display_ops *ops)
{
	os_atomic_store(&nami_disp_ops, ops, release);
}

void
nami_display_logical_size(uint32_t *w, uint32_t *h)
{
	const struct nami_display_ops *ops = os_atomic_load(&nami_disp_ops, acquire);
	if (ops != NULL && ops->logical_size != NULL) {
		ops->logical_size(w, h);
		return;
	}
	if (w != NULL) {
		*w = 1080;
	}
	if (h != NULL) {
		*h = 2340;
	}
}

void
nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now)
{
	const struct nami_display_ops *ops = os_atomic_load(&nami_disp_ops, acquire);
	if (ops != NULL && ops->pace_trace_touch != NULL) {
		ops->pace_trace_touch(finger, down, was, now);
	}
}

void
nami_display_touch_trace_event(uint64_t irq, uint64_t hid)
{
	const struct nami_display_ops *ops = os_atomic_load(&nami_disp_ops, acquire);
	if (ops != NULL && ops->touch_trace_event != NULL) {
		ops->touch_trace_event(irq, hid);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
