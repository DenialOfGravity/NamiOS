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
uint32_t     sweet_fb_sleep_blank = 1;
int          sweet_ubwc_disp = 0;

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

#endif /* ARM64_BOARD_CONFIG_NAMI */
