/*
 * NamiOS display shared state and driver interface (SYS-12 step 6).
 *
 * Generic display flags (display_off, pm_idle_flags, bl_nits, fb_sleep_blank)
 * live in core/ so IOPMrootDomain, sweet_motion, and SweetMesa do not link
 * directly against hardware display drivers (iokit/Kernel/arm/nami/qcom/).
 */
#ifndef _NAMI_DISPLAY_H_
#define _NAMI_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern volatile int sweet_display_off;
extern uint32_t     sweet_pm_idle_flags;
extern uint32_t     sweet_bl_nits;
extern uint32_t     sweet_bl_fix;
extern uint32_t     sweet_fb_sleep_blank;
extern uint32_t     sweet_pace_trace;
extern int          sweet_ubwc_disp;
extern int          sweet_display_fit_x;
extern int          sweet_display_fit_y;
extern int          sweet_display_fit_w;
extern int          sweet_display_fit_h;

struct nami_display_ops {
	void (*logical_size)(uint32_t *w, uint32_t *h);
	void (*pace_trace_touch)(int finger, bool down, bool was, uint64_t now);
	void (*touch_trace_event)(uint64_t irq, uint64_t hid);
};

void nami_display_register(const struct nami_display_ops *ops);
void nami_display_logical_size(uint32_t *w, uint32_t *h);
void nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void nami_display_touch_trace_event(uint64_t irq, uint64_t hid);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_DISPLAY_H_ */
