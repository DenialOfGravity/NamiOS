/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, and
 * driver registry (SYS-12 step 6, SYS-22).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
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

static const struct nami_display_ops *_Atomic nami_disp_ops;

LCK_GRP_DECLARE(nami_disp_caps_lck_grp, "nami_display_caps");
LCK_MTX_DECLARE(nami_disp_caps_lck, &nami_disp_caps_lck_grp);

static struct nami_display_caps nami_disp_caps_cur;

static uint32_t
nami_disp_sync_enabled_locked(const struct nami_display_caps *caps)
{
	uint32_t sup = (caps->valid != 0) ? (caps->supported_mods | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	uint32_t en = (caps->valid != 0) ? ((caps->enabled_mods & sup) | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	if ((sup & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		if (os_atomic_load(&sweet_ubwc_disp, acquire) != 0) {
			en |= NAMI_DISP_MOD_QCOM_UBWC;
		} else {
			en &= ~NAMI_DISP_MOD_QCOM_UBWC;
		}
	}
	return en;
}

static void
nami_disp_fmt_mods(uint32_t mask, char *buf, size_t len)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} mod_names[] = {
		{ NAMI_DISP_MOD_LINEAR,    "linear" },
		{ NAMI_DISP_MOD_QCOM_UBWC, "qcom_ubwc" },
		{ NAMI_DISP_MOD_ARM_AFBC,  "arm_afbc" },
		{ NAMI_DISP_MOD_NV_BLOCK,  "nv_block" },
	};
	buf[0] = '\0';
	for (size_t i = 0; i < sizeof(mod_names) / sizeof(mod_names[0]); i++) {
		if ((mask & mod_names[i].bit) != 0) {
			if (buf[0] != '\0') {
				strlcat(buf, ",", len);
			}
			strlcat(buf, mod_names[i].name, len);
		}
	}
	if (buf[0] == '\0') {
		strlcpy(buf, "none", len);
	}
}

void
nami_display_caps_register(const struct nami_display_caps *caps)
{
	if (caps == NULL) {
		return;
	}
	struct nami_display_caps snap = *caps;
	snap.driver_name[NAMI_DISP_NAME_MAX - 1] = '\0';
	snap.valid = 1;
	snap.supported_mods |= NAMI_DISP_MOD_LINEAR;
	snap.enabled_mods = (snap.enabled_mods & snap.supported_mods) | NAMI_DISP_MOD_LINEAR;

	lck_mtx_lock(&nami_disp_caps_lck);
	if ((snap.supported_mods & NAMI_DISP_MOD_QCOM_UBWC) != 0 &&
	    os_atomic_load(&sweet_ubwc_disp, acquire) != 0) {
		snap.enabled_mods |= NAMI_DISP_MOD_QCOM_UBWC;
	}
	nami_disp_caps_cur = snap;
	lck_mtx_unlock(&nami_disp_caps_lck);
}

bool
nami_display_caps_get(struct nami_display_caps *out)
{
	lck_mtx_lock(&nami_disp_caps_lck);
	bool valid = (nami_disp_caps_cur.valid != 0);
	if (valid && out != NULL) {
		*out = nami_disp_caps_cur;
		out->supported_mods |= NAMI_DISP_MOD_LINEAR;
		out->enabled_mods = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	}
	lck_mtx_unlock(&nami_disp_caps_lck);
	return valid;
}

uint32_t
nami_display_supported_mods(void)
{
	lck_mtx_lock(&nami_disp_caps_lck);
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	lck_mtx_unlock(&nami_disp_caps_lck);
	return sup;
}

uint32_t
nami_display_enabled_mods(void)
{
	lck_mtx_lock(&nami_disp_caps_lck);
	uint32_t en = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	lck_mtx_unlock(&nami_disp_caps_lck);
	return en;
}

bool
nami_display_mod_enabled(uint32_t mod)
{
	return (nami_display_enabled_mods() & mod) == mod && mod != 0;
}

int
nami_display_mod_set(uint32_t mod, bool on)
{
	if (mod == 0 || (!on && (mod & NAMI_DISP_MOD_LINEAR) != 0)) {
		return EINVAL;
	}
	lck_mtx_lock(&nami_disp_caps_lck);
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	if (on && (sup & mod) != mod) {
		lck_mtx_unlock(&nami_disp_caps_lck);
		return ENOTSUP;
	}
	if (nami_disp_caps_cur.valid != 0) {
		if (on) {
			nami_disp_caps_cur.enabled_mods |= mod;
		} else {
			nami_disp_caps_cur.enabled_mods &= ~mod;
		}
		nami_disp_caps_cur.enabled_mods |= NAMI_DISP_MOD_LINEAR;
	}
	if ((mod & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		os_atomic_store(&sweet_ubwc_disp, on ? 1 : 0, release);
	}
	lck_mtx_unlock(&nami_disp_caps_lck);
	return 0;
}

void
nami_display_caps_format(const struct nami_display_caps *caps, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	char sm[64], em[64];
	if (caps == NULL || caps->valid == 0) {
		nami_disp_fmt_mods(NAMI_DISP_MOD_LINEAR, sm, sizeof(sm));
		snprintf(buf, len, "driver=none mods=0x%x(%s) enabled=0x%x(%s)",
		    NAMI_DISP_MOD_LINEAR, sm, NAMI_DISP_MOD_LINEAR, sm);
		return;
	}
	nami_disp_fmt_mods(caps->supported_mods, sm, sizeof(sm));
	nami_disp_fmt_mods(caps->enabled_mods, em, sizeof(em));
	snprintf(buf, len,
	    "driver=%s panel=%ux%u logical=%ux%u hz=%u mods=0x%x(%s) enabled=0x%x(%s)",
	    caps->driver_name[0] ? caps->driver_name : "unknown",
	    caps->panel_width, caps->panel_height,
	    caps->logical_width, caps->logical_height,
	    caps->max_refresh_hz,
	    caps->supported_mods, sm,
	    caps->enabled_mods, em);
}

static int
sysctl_nami_ubwc_disp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = os_atomic_load(&sweet_ubwc_disp, relaxed);
	int changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e != 0 || !changed) {
		return e;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	lck_mtx_lock(&nami_disp_caps_lck);
	if (v != 0 && nami_disp_caps_cur.valid != 0 &&
	    (nami_disp_caps_cur.supported_mods & NAMI_DISP_MOD_QCOM_UBWC) == 0) {
		lck_mtx_unlock(&nami_disp_caps_lck);
		return ENOTSUP;
	}
	os_atomic_store(&sweet_ubwc_disp, v, release);
	if (nami_disp_caps_cur.valid != 0) {
		if (v != 0) {
			nami_disp_caps_cur.enabled_mods |= NAMI_DISP_MOD_QCOM_UBWC;
		} else {
			nami_disp_caps_cur.enabled_mods &= ~NAMI_DISP_MOD_QCOM_UBWC;
		}
	}
	lck_mtx_unlock(&nami_disp_caps_lck);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, ubwc_disp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_ubwc_disp, "I",
    "SWEET SURF: new display surfaces UBWC-ready, compressed once hakios-metal asks (1111, needs boot-arg sweetubwc; default 0)");

static int
sysctl_nami_display_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_display_caps caps;
	char buf[256];
	if (nami_display_caps_get(&caps)) {
		nami_display_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_display_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_display, OID_AUTO, caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_caps, "A", "SYS-22: vendor-neutral display capabilities and scanout modifiers");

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
	struct nami_display_caps caps;
	if (nami_display_caps_get(&caps) && caps.logical_width != 0 && caps.logical_height != 0) {
		if (w != NULL) {
			*w = caps.logical_width;
		}
		if (h != NULL) {
			*h = caps.logical_height;
		}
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
