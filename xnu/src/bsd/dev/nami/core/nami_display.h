/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, and
 * driver interface (SYS-12 step 6, SYS-22).
 *
 * Generic display state (display_off, pm_idle_flags, bl_nits, fb_sleep_blank)
 * and scanout modifier negotiation (nami_display_caps) live in core/ so
 * IOPMrootDomain, sweet_motion, SweetMesa, and NamiSurface do not link
 * directly against hardware display drivers (iokit/Kernel/arm/nami/qcom/).
 *
 * Driver-to-core contract:
 *   1. Register display runtime hooks via nami_display_register() (optional).
 *   2. Register static hardware geometry and supported scanout modifiers via
 *      nami_display_caps_register(). NAMI_DISP_MOD_LINEAR is always forced on
 *      as the universal baseline; optional modifiers (Qualcomm UBWC, ARM AFBC,
 *      NVIDIA block-linear) are advertised in supported_mods and negotiated
 *      with GPU capabilities (core/nami_gpu.h) and runtime policy.
 *   3. When no display driver is registered, core/ reports linear-only caps.
 */
#ifndef _NAMI_DISPLAY_H_
#define _NAMI_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Vendor-neutral scanout surface modifiers (SYS-22). */
#define NAMI_DISP_MOD_LINEAR     (1u << 0)  /* universal linear scanout (always supported) */
#define NAMI_DISP_MOD_QCOM_UBWC  (1u << 1)  /* Qualcomm UBWC compressed scanout */
#define NAMI_DISP_MOD_ARM_AFBC   (1u << 2)  /* ARM AFBC compressed scanout */
#define NAMI_DISP_MOD_NV_BLOCK   (1u << 3)  /* NVIDIA block-linear scanout */

#define NAMI_DISP_NAME_MAX       64

struct nami_display_caps {
	uint32_t valid;                           /* non-zero once populated by an active display driver */
	char     driver_name[NAMI_DISP_NAME_MAX]; /* human-readable display controller name (e.g. "qcom-dpu") */
	uint32_t panel_width;                     /* native panel pixels */
	uint32_t panel_height;
	uint32_t logical_width;                   /* presented logical pixels */
	uint32_t logical_height;
	uint32_t max_refresh_hz;                  /* peak panel refresh rate */
	uint32_t supported_mods;                  /* NAMI_DISP_MOD_* bitmask supported by DPU (LINEAR always set) */
	uint32_t enabled_mods;                    /* NAMI_DISP_MOD_* bitmask currently enabled by runtime policy */
};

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

void     nami_display_register(const struct nami_display_ops *ops);
void     nami_display_logical_size(uint32_t *w, uint32_t *h);
void     nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void     nami_display_touch_trace_event(uint64_t irq, uint64_t hid);

void     nami_display_caps_register(const struct nami_display_caps *caps);
bool     nami_display_caps_get(struct nami_display_caps *out);
void     nami_display_caps_format(const struct nami_display_caps *caps, char *buf, size_t len);
uint32_t nami_display_supported_mods(void);
uint32_t nami_display_enabled_mods(void);
bool     nami_display_mod_enabled(uint32_t mod);
int      nami_display_mod_set(uint32_t mod, bool on);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_DISPLAY_H_ */
