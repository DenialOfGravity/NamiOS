/*
 * NamiOS display shared state and driver interface (SYS-12 step 6).
 *
 * Generic display flags (display_off, pm_idle_flags, bl_nits, fb_sleep_blank)
 * live in core/ so IOPMrootDomain, sweet_motion, and SweetMesa do not link
 * directly against hardware display drivers (iokit/Kernel/arm/nami/qcom/).
 */
#ifndef _NAMI_DISPLAY_H_
#define _NAMI_DISPLAY_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern volatile int sweet_display_off;
extern uint32_t     sweet_pm_idle_flags;
extern uint32_t     sweet_bl_nits;
extern uint32_t     sweet_fb_sleep_blank;
extern int          sweet_ubwc_disp;

struct nami_display_ops {
	void (*logical_size)(uint32_t *w, uint32_t *h);
};

void nami_display_register(const struct nami_display_ops *ops);
void nami_display_logical_size(uint32_t *w, uint32_t *h);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_DISPLAY_H_ */
