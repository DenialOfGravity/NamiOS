/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, DPU
 * backend registry with warm linear framebuffer fallback, and pluggable
 * panel registry (SYS-12 step 6, SYS-22, SYS-26).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_display.h"

volatile int sweet_display_off;
uint32_t     sweet_pm_idle_flags = 0xff;
uint32_t     sweet_bl_nits = 1;
uint32_t     sweet_bl_fix = 59;     /* 1 + 2 + 8 + 16 (wake cached ALS) + 32 (True Tone); bit 4 keep-alive off */
uint32_t     sweet_fb_sleep_blank = 1;
uint32_t     sweet_pace_trace = 0;
int          sweet_ubwc_disp = 0;
int          sweet_display_fit_x, sweet_display_fit_y, sweet_display_fit_w, sweet_display_fit_h;

#ifdef KERNEL
LCK_GRP_DECLARE(nami_disp_caps_lck_grp, "nami_display_caps");
LCK_MTX_DECLARE(nami_disp_caps_lck, &nami_disp_caps_lck_grp);

#define NAMI_DISP_LOCK()   lck_mtx_lock(&nami_disp_caps_lck)
#define NAMI_DISP_UNLOCK() lck_mtx_unlock(&nami_disp_caps_lck)
#define NAMI_ATOMIC_QUAL   _Atomic
#define NAMI_ATOMIC_LOAD_ACQ(p)     os_atomic_load((p), acquire)
#define NAMI_ATOMIC_LOAD_RLX(p)     os_atomic_load((p), relaxed)
#define NAMI_ATOMIC_STORE_REL(p, v) os_atomic_store((p), (v), release)
#else
#define NAMI_DISP_LOCK()   ((void)0)
#define NAMI_DISP_UNLOCK() ((void)0)
#define NAMI_ATOMIC_QUAL
#define NAMI_ATOMIC_LOAD_ACQ(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define NAMI_ATOMIC_LOAD_RLX(p)     __atomic_load_n((p), __ATOMIC_RELAXED)
#define NAMI_ATOMIC_STORE_REL(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

static size_t
nami_disp_strlcpy(char *dst, const char *src, size_t size)
{
	size_t slen = strlen(src);
	if (size > 0) {
		size_t copy = slen >= size ? size - 1u : slen;
		memcpy(dst, src, copy);
		dst[copy] = '\0';
	}
	return slen;
}

static size_t
nami_disp_strlcat(char *dst, const char *src, size_t size)
{
	size_t dlen = strlen(dst);
	if (dlen >= size) {
		return dlen + strlen(src);
	}
	return dlen + nami_disp_strlcpy(dst + dlen, src, size - dlen);
}

#define strlcpy nami_disp_strlcpy
#define strlcat nami_disp_strlcat
#endif

static const struct nami_display_ops *NAMI_ATOMIC_QUAL nami_disp_ops;
static struct nami_display_caps nami_disp_caps_cur;
static uint32_t nami_disp_mod_force_on;
static uint32_t nami_disp_mod_force_off;
static uint64_t NAMI_ATOMIC_QUAL nami_disp_frames_presented;

/* --------------------------------------------------------------------------
 * Pluggable panel driver registry (SYS-26: core/nami_panel.h)
 * -------------------------------------------------------------------------- */

static const struct nami_panel_ops *nami_panel_drivers[NAMI_PANEL_MAX_DRIVERS];
static uint32_t nami_panel_driver_count;
static const struct nami_panel_ops *NAMI_ATOMIC_QUAL nami_panel_cur;

int
nami_panel_register_ops(const struct nami_panel_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_panel_ops", ops, NAMI_PANEL_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0') {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	for (uint32_t i = 0; i < nami_panel_driver_count; i++) {
		if (nami_panel_drivers[i] == ops ||
		    strcmp(nami_panel_drivers[i]->name, ops->name) == 0) {
			NAMI_DISP_UNLOCK();
			return EEXIST;
		}
	}
	if (nami_panel_driver_count >= NAMI_PANEL_MAX_DRIVERS) {
		NAMI_DISP_UNLOCK();
		return ENOMEM;
	}
	nami_panel_drivers[nami_panel_driver_count++] = ops;
	NAMI_DISP_UNLOCK();
	return 0;
}

uint32_t
nami_panel_registered_count(void)
{
	NAMI_DISP_LOCK();
	uint32_t n = nami_panel_driver_count;
	NAMI_DISP_UNLOCK();
	return n;
}

const struct nami_panel_ops *
nami_panel_active(void)
{
	return NAMI_ATOMIC_LOAD_ACQ(&nami_panel_cur);
}

const struct nami_panel_ops *
nami_panel_select(const struct nami_panel_probe_info *info)
{
	const struct nami_panel_ops *candidates[NAMI_PANEL_MAX_DRIVERS];
	uint32_t n = 0;

	NAMI_DISP_LOCK();
	n = nami_panel_driver_count;
	for (uint32_t i = 0; i < n; i++) {
		candidates[i] = nami_panel_drivers[i];
	}
	NAMI_DISP_UNLOCK();

	const struct nami_panel_ops *matched = NULL;
	for (uint32_t i = 0; i < n; i++) {
		const struct nami_panel_ops *ops = candidates[i];
		bool ok = false;
		if (ops->probe != NULL) {
			ok = ops->probe(info);
		} else if (info != NULL) {
			if (info->board_panel != NULL && info->board_panel[0] != '\0' &&
			    strcmp(info->board_panel, ops->name) == 0) {
				ok = true;
			} else if (ops->compatible != NULL && info->fdt_compat != NULL &&
			    strcmp(info->fdt_compat, ops->compatible) == 0) {
				ok = true;
			}
		}
		if (ok) {
			matched = ops;
			break;
		}
	}

	NAMI_ATOMIC_STORE_REL(&nami_panel_cur, matched);
	return matched;
}

bool
nami_panel_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_brightness == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_brightness(dsi, level);
}

bool
nami_panel_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_refresh_hz == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_refresh_hz(dsi, hz);
}

bool
nami_panel_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->blank == NULL || dsi == NULL) {
		return false;
	}
	return ops->blank(dsi, flags);
}

bool
nami_panel_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->unblank == NULL || dsi == NULL) {
		return false;
	}
	return ops->unblank(dsi, hz, flags);
}

bool
nami_panel_set_te2(const struct nami_dsi_host *dsi, uint32_t hz,
    uint32_t rise_override, uint32_t fall_override)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_te2 == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_te2(dsi, hz, rise_override, fall_override);
}

uint32_t
nami_panel_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->get_modes == NULL || modes == NULL || max_modes == 0) {
		return 0;
	}
	return ops->get_modes(modes, max_modes);
}

bool
nami_panel_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops != NULL && ops->get_backlight_caps != NULL && ops->get_backlight_caps(out)) {
		if (out->max_level == 0) {
			out->max_level = 0x3ffu;
		}
		if (out->max_nits == 0) {
			out->max_nits = 500u;
		}
		return true;
	}
	/* Safe generic defaults when no panel driver is registered. */
	out->min_level           = 0x4u;
	out->max_level           = 0x3ffu;
	out->min_nits            = 2u;
	out->mid_nits_milli      = 155000u;
	out->max_nits            = 500u;
	out->current_max_ua      = 20000u;
	out->current_mid_ua      = 6200u;
	out->current_hw_limit_ua = 25000u;
	return false;
}

uint32_t
nami_panel_clamp_level(const struct nami_panel_backlight_caps *caps,
    uint32_t level, uint32_t min_floor)
{
	uint32_t min_l = (caps != NULL && caps->min_level > 0) ? caps->min_level : 0x4u;
	uint32_t max_l = (caps != NULL && caps->max_level > min_l) ? caps->max_level : 0x3ffu;
	uint32_t floor_l = min_floor < min_l ? min_l : (min_floor > max_l ? max_l : min_floor);
	if (level < floor_l) {
		return floor_l;
	}
	if (level > max_l) {
		return max_l;
	}
	return level;
}

uint32_t
nami_panel_nits_to_level(const struct nami_panel_backlight_caps *caps,
    uint64_t nits_q16, uint32_t max_nits_override)
{
	uint32_t min_l = (caps != NULL && caps->min_level > 0) ? caps->min_level : 0x4u;
	uint32_t max_l = (caps != NULL && caps->max_level > min_l) ? caps->max_level : 0x3ffu;
	uint32_t max_nits = max_nits_override != 0 ? max_nits_override :
	    ((caps != NULL && caps->max_nits != 0) ? caps->max_nits : 500u);
	uint64_t max_q16 = (uint64_t)max_nits << 16;

	if (nits_q16 == 0) {
		return 0;
	}
	if (nits_q16 >= max_q16) {
		return max_l;
	}
	return min_l + (uint32_t)((nits_q16 * (uint64_t)(max_l - min_l)) / max_q16);
}

/* --------------------------------------------------------------------------
 * DPU backend registry & warm linear framebuffer fallback (SYS-26)
 * -------------------------------------------------------------------------- */

struct nami_dpu_binding {
	const struct nami_dpu_ops *ops;
	void                      *ctx;
};

static struct nami_dpu_binding nami_dpu_slots[2];
static uint32_t nami_dpu_gen;
static const struct nami_dpu_binding *NAMI_ATOMIC_QUAL nami_dpu_cur;
static bool nami_dpu_cur_is_fallback;

struct nami_surf_mod_binding {
	const struct nami_surface_mod_ops *ops;
	void                              *ctx;
};

static struct nami_surf_mod_binding nami_surf_mod_slots[2];
static uint32_t nami_surf_mod_gen;
static const struct nami_surf_mod_binding *NAMI_ATOMIC_QUAL nami_surf_mod_cur;

struct nami_warm_fb {
	bool     valid;
	void    *kva;
	uint64_t pa;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint64_t vsync_seq;
};

static struct nami_warm_fb nami_warm_fb_state;

static bool
nami_warm_fb_ensure_geom_locked(void)
{
	if (nami_warm_fb_state.valid) {
		return true;
	}
#ifdef KERNEL
	uint64_t pa = 0;
	uint32_t w = 0, h = 0, stride = 0;
	if (nami_board_boot_video(&pa, &w, &h, &stride) &&
	    pa != 0 && w != 0 && h != 0 && stride >= w * 4u) {
		nami_warm_fb_state.pa     = pa;
		nami_warm_fb_state.width  = w;
		nami_warm_fb_state.height = h;
		nami_warm_fb_state.stride = stride;
		nami_warm_fb_state.valid  = true;
		return true;
	}
#endif
	return false;
}

void
nami_dpu_warm_fb_configure(void *fb_kva, uint64_t fb_pa,
    uint32_t width, uint32_t height, uint32_t stride)
{
	NAMI_DISP_LOCK();
	if ((fb_kva == NULL && fb_pa == 0) || width == 0 || height == 0 || stride < width * 4u) {
		memset(&nami_warm_fb_state, 0, sizeof(nami_warm_fb_state));
	} else {
		nami_warm_fb_state.valid  = true;
		nami_warm_fb_state.kva    = fb_kva;
		nami_warm_fb_state.pa     = fb_pa;
		nami_warm_fb_state.width  = width;
		nami_warm_fb_state.height = height;
		nami_warm_fb_state.stride = stride;
	}
	NAMI_DISP_UNLOCK();
}

static uint32_t nami_disp_sync_enabled_locked(const struct nami_display_caps *caps);

static bool
nami_display_caps_store_checked(const struct nami_display_caps *caps, bool from_fallback)
{
	struct nami_display_caps snap = *caps;
	snap.driver_name[NAMI_DISP_NAME_MAX - 1] = '\0';
	snap.valid = 1;
	snap.supported_mods |= NAMI_DISP_MOD_LINEAR;
	snap.enabled_mods = (snap.enabled_mods & snap.supported_mods) | NAMI_DISP_MOD_LINEAR;

	NAMI_DISP_LOCK();
	if (from_fallback && nami_dpu_cur != NULL && !nami_dpu_cur_is_fallback) {
		NAMI_DISP_UNLOCK();
		return false;
	}
	snap.enabled_mods = nami_disp_sync_enabled_locked(&snap);
	nami_disp_caps_cur = snap;
	NAMI_DISP_UNLOCK();
	return true;
}

static void
nami_display_caps_store(const struct nami_display_caps *caps)
{
	(void)nami_display_caps_store_checked(caps, false);
}

static int
nami_dpu_register_internal(const struct nami_dpu_ops *ops, void *ctx, bool is_fallback)
{
	NAMI_DISP_LOCK();
	if (is_fallback && nami_dpu_cur != NULL && !nami_dpu_cur_is_fallback) {
		NAMI_DISP_UNLOCK();
		return EEXIST;
	}
	uint32_t slot = ++nami_dpu_gen & 1u;
	nami_dpu_slots[slot].ops = ops;
	nami_dpu_slots[slot].ctx = ctx;
	nami_dpu_cur_is_fallback = is_fallback;
	NAMI_ATOMIC_STORE_REL(&nami_dpu_cur, &nami_dpu_slots[slot]);
	NAMI_DISP_UNLOCK();

	if (ops->get_caps != NULL) {
		struct nami_display_caps caps;
		memset(&caps, 0, sizeof(caps));
		NAMI_ABI_SET(&caps, NAMI_DISPLAY_CAPS_ABI_VERSION);
		if (ops->get_caps(ctx, &caps) &&
		    nami_abi_valid(&caps, caps.abi_version, caps.struct_size,
		    NAMI_DISPLAY_CAPS_ABI_VERSION, (uint32_t)sizeof(caps),
		    (uint32_t)__alignof__(caps))) {
			if (nami_display_caps_store_checked(&caps, is_fallback)) {
#if defined(KERNEL) && !defined(NAMI_KEXT_BUILD)
				nami_iface_record_ok("nami_display_caps", ops, __builtin_return_address(0));
#endif
			}
		}
	}
	return 0;
}

int
nami_dpu_register(const struct nami_dpu_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_dpu_ops", ops, NAMI_DPU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return nami_dpu_register_internal(ops, ctx, false);
}

int
nami_dpu_register_fallback(const struct nami_dpu_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_dpu_ops", ops, NAMI_DPU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return nami_dpu_register_internal(ops, ctx, true);
}

bool
nami_dpu_has_hardware_driver(void)
{
	NAMI_DISP_LOCK();
	bool hw = (nami_dpu_cur != NULL && !nami_dpu_cur_is_fallback);
	NAMI_DISP_UNLOCK();
	return hw;
}

bool
nami_dpu_is_fallback(void)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	return b == NULL || b->ops == NULL;
}

const char *
nami_dpu_driver_name(void)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->name != NULL && b->ops->name[0] != '\0') {
		return b->ops->name;
	}
	NAMI_DISP_LOCK();
	bool has_warm = nami_warm_fb_ensure_geom_locked();
	NAMI_DISP_UNLOCK();
	return has_warm ? "warm-linear-fb" : "none";
}

static int
nami_warm_fb_present(const struct nami_dpu_surface *surf)
{
	if (surf == NULL || surf->pixels == NULL || surf->width == 0 || surf->height == 0) {
		return EINVAL;
	}
	if (surf->modifier != 0 && surf->modifier != NAMI_DISP_MOD_LINEAR) {
		return ENOTSUP;
	}
	if (surf->stride < surf->width * 4u) {
		return EINVAL;
	}

	NAMI_DISP_LOCK();
	if (!nami_warm_fb_ensure_geom_locked()) {
		NAMI_DISP_UNLOCK();
		return ENODEV;
	}
#ifdef KERNEL
	if (nami_warm_fb_state.kva == NULL && nami_warm_fb_state.pa != 0) {
		size_t fb_bytes = (size_t)nami_warm_fb_state.stride * nami_warm_fb_state.height;
		nami_warm_fb_state.kva = (void *)ml_io_map((vm_offset_t)nami_warm_fb_state.pa, fb_bytes);
	}
#endif
	uint8_t *dst_base = (uint8_t *)nami_warm_fb_state.kva;
	uint32_t fb_w = nami_warm_fb_state.width;
	uint32_t fb_h = nami_warm_fb_state.height;
	uint32_t fb_stride = nami_warm_fb_state.stride;
	NAMI_DISP_UNLOCK();

	if (dst_base == NULL) {
		return ENODEV;
	}
	if (surf->dst_x >= fb_w || surf->dst_y >= fb_h) {
		return 0;
	}
	uint32_t copy_w = surf->width;
	uint32_t copy_h = surf->height;
	if (copy_w > fb_w - surf->dst_x) {
		copy_w = fb_w - surf->dst_x;
	}
	if (copy_h > fb_h - surf->dst_y) {
		copy_h = fb_h - surf->dst_y;
	}
	const uint8_t *src_base = (const uint8_t *)surf->pixels;
	size_t row_bytes = (size_t)copy_w * 4u;
	for (uint32_t y = 0; y < copy_h; y++) {
		uint8_t *dst = dst_base + (size_t)(surf->dst_y + y) * fb_stride + (size_t)surf->dst_x * 4u;
		const uint8_t *src = src_base + (size_t)y * surf->stride;
		memcpy(dst, src, row_bytes);
	}
#if defined(KERNEL) && defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
	return 0;
}

int
nami_dpu_present_surface(const struct nami_dpu_surface *surf)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->present_surface != NULL) {
		return b->ops->present_surface(b->ctx, surf);
	}
	return nami_warm_fb_present(surf);
}

int
nami_dpu_wait_vsync(uint64_t *ts_abs_out, uint64_t *seq_out)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->wait_vsync != NULL) {
		return b->ops->wait_vsync(b->ctx, ts_abs_out, seq_out);
	}
	NAMI_DISP_LOCK();
	if (!nami_warm_fb_ensure_geom_locked()) {
		NAMI_DISP_UNLOCK();
		return ENODEV;
	}
	uint64_t seq = ++nami_warm_fb_state.vsync_seq;
	NAMI_DISP_UNLOCK();
	if (ts_abs_out != NULL) {
#ifdef KERNEL
		*ts_abs_out = mach_absolute_time();
#else
		*ts_abs_out = seq * 16666667ULL;
#endif
	}
	if (seq_out != NULL) {
		*seq_out = seq;
	}
	return 0;
}

int
nami_dpu_set_power(bool on)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->set_power != NULL) {
		return b->ops->set_power(b->ctx, on);
	}
	NAMI_ATOMIC_STORE_REL(&sweet_display_off, on ? 0 : 1);
	if (!on) {
		NAMI_DISP_LOCK();
		void *kva = nami_warm_fb_state.kva;
		size_t bytes = nami_warm_fb_state.valid ?
		    (size_t)nami_warm_fb_state.stride * nami_warm_fb_state.height : 0;
		NAMI_DISP_UNLOCK();
		if (kva != NULL && bytes != 0) {
			memset(kva, 0, bytes);
		}
	}
	return 0;
}

int
nami_dpu_send_dsi_cmd(const struct nami_dsi_cmd *cmd)
{
	if (cmd == NULL || cmd->payload == NULL || cmd->len == 0 || cmd->len > 28u) {
		return EINVAL;
	}
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->send_dsi_cmd != NULL) {
		return b->ops->send_dsi_cmd(b->ctx, cmd);
	}
	return ENODEV;
}

bool
nami_dpu_get_caps(struct nami_display_caps *out)
{
	if (out == NULL) {
		return false;
	}
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->get_caps != NULL && b->ops->get_caps(b->ctx, out)) {
		out->valid = 1;
		out->supported_mods |= NAMI_DISP_MOD_LINEAR;
		NAMI_DISP_LOCK();
		out->enabled_mods = nami_disp_sync_enabled_locked(out);
		NAMI_DISP_UNLOCK();
		return true;
	}
	if (nami_display_caps_get(out)) {
		return true;
	}
	NAMI_DISP_LOCK();
	bool has_warm = nami_warm_fb_ensure_geom_locked();
	if (has_warm) {
		memset(out, 0, sizeof(*out));
		NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
		out->valid          = 1;
		strlcpy(out->driver_name, "warm-linear-fb", sizeof(out->driver_name));
		out->panel_width    = nami_warm_fb_state.width;
		out->panel_height   = nami_warm_fb_state.height;
		out->logical_width  = nami_warm_fb_state.width;
		out->logical_height = nami_warm_fb_state.height;
		out->max_refresh_hz = 60u;
		out->supported_mods = NAMI_DISP_MOD_LINEAR;
		out->enabled_mods   = NAMI_DISP_MOD_LINEAR;
	}
	NAMI_DISP_UNLOCK();
	return has_warm;
}

/* --------------------------------------------------------------------------
 * Vendor-neutral scanout modifier caps (SYS-22)
 * -------------------------------------------------------------------------- */

static uint32_t
nami_disp_sync_enabled_locked(const struct nami_display_caps *caps)
{
	uint32_t sup = (caps->valid != 0) ? (caps->supported_mods | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	uint32_t en = (caps->valid != 0) ? ((caps->enabled_mods & sup) | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	en |= (nami_disp_mod_force_on & sup);
	en &= ~(nami_disp_mod_force_off & NAMI_DISP_MOD_COMPRESSED);
	en |= NAMI_DISP_MOD_LINEAR;
	if ((sup & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		if (NAMI_ATOMIC_LOAD_ACQ(&sweet_ubwc_disp) != 0) {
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
		{ NAMI_DISP_MOD_ARM_AFRC,  "arm_afrc" },
		{ NAMI_DISP_MOD_AMD_DCC,   "amd_dcc" },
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

int
nami_display_caps_register(const struct nami_display_caps *caps)
{
	caps = NAMI_ABI_ADOPT("nami_display_caps", caps, NAMI_DISPLAY_CAPS_ABI_VERSION);
	if (caps == NULL) {
		return EINVAL;
	}
	nami_display_caps_store(caps);
	return 0;
}

bool
nami_display_caps_get(struct nami_display_caps *out)
{
	NAMI_DISP_LOCK();
	bool valid = (nami_disp_caps_cur.valid != 0);
	if (valid && out != NULL) {
		*out = nami_disp_caps_cur;
		out->supported_mods |= NAMI_DISP_MOD_LINEAR;
		out->enabled_mods = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	}
	NAMI_DISP_UNLOCK();
	return valid;
}

uint32_t
nami_display_supported_mods(void)
{
	NAMI_DISP_LOCK();
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	NAMI_DISP_UNLOCK();
	return sup;
}

uint32_t
nami_display_enabled_mods(void)
{
	NAMI_DISP_LOCK();
	uint32_t en = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	NAMI_DISP_UNLOCK();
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
	if (mod == 0 || (mod & ~NAMI_DISP_MOD_ALL) != 0 || (!on && (mod & NAMI_DISP_MOD_LINEAR) != 0)) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	if (on && (sup & mod) != mod) {
		NAMI_DISP_UNLOCK();
		return ENOTSUP;
	}
	uint32_t comp_bits = mod & NAMI_DISP_MOD_COMPRESSED;
	if (on) {
		nami_disp_mod_force_on |= comp_bits;
		nami_disp_mod_force_off &= ~comp_bits;
	} else {
		nami_disp_mod_force_off |= comp_bits;
		nami_disp_mod_force_on &= ~comp_bits;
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
		NAMI_ATOMIC_STORE_REL(&sweet_ubwc_disp, on ? 1 : 0);
	}
	NAMI_DISP_UNLOCK();
	return 0;
}

int
nami_display_mods_set_mask(uint32_t mask)
{
	uint32_t want = mask | NAMI_DISP_MOD_LINEAR;
	if ((want & ~NAMI_DISP_MOD_ALL) != 0) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	if ((want & ~sup) != 0) {
		NAMI_DISP_UNLOCK();
		return ENOTSUP;
	}
	uint32_t comp_sup = sup & NAMI_DISP_MOD_COMPRESSED;
	nami_disp_mod_force_on = want & comp_sup;
	nami_disp_mod_force_off = comp_sup & ~want;
	if (nami_disp_caps_cur.valid != 0) {
		nami_disp_caps_cur.enabled_mods = want;
	}
	if ((sup & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		NAMI_ATOMIC_STORE_REL(&sweet_ubwc_disp,
		    (want & NAMI_DISP_MOD_QCOM_UBWC) != 0 ? 1 : 0);
	}
	NAMI_DISP_UNLOCK();
	return 0;
}

/* --------------------------------------------------------------------------
 * Geometry, GPU row stride, scanout slot length, and refresh-rate list (DSP-24)
 * -------------------------------------------------------------------------- */

uint32_t
nami_display_calc_gpu_rowbytes(uint32_t width, uint32_t row_align)
{
	if (width == 0u) {
		return 0u;
	}
	uint32_t align = row_align != 0u ? row_align : 64u;
	uint64_t raw = (uint64_t)width * 4ULL;
	uint64_t aligned;
	if ((align & (align - 1u)) == 0u) {
		aligned = (raw + (uint64_t)align - 1ULL) & ~((uint64_t)align - 1ULL);
	} else {
		aligned = ((raw + (uint64_t)align - 1ULL) / (uint64_t)align) * (uint64_t)align;
	}
	if (aligned > 0xffffffffULL) {
		return 0xffffffffu;
	}
	return (uint32_t)aligned;
}

uint64_t
nami_display_calc_slot_len(uint32_t panel_w, uint32_t panel_h,
    uint32_t logical_w, uint32_t logical_h,
    uint32_t row_align, uint32_t supported_mods, bool compress_enabled)
{
	const uint64_t page_sz = 0x4000ULL;
	bool want_comp = compress_enabled && ((supported_mods & NAMI_DISP_MOD_COMPRESSED) != 0u);
	uint64_t base_min = want_comp ? NAMI_DISPLAY_SLOT_LEN_COMP_MIN : NAMI_DISPLAY_SLOT_LEN_LINEAR_MIN;
	uint32_t w = panel_w > logical_w ? panel_w : logical_w;
	uint32_t h = panel_h > logical_h ? panel_h : logical_h;
	if (w == 0u || h == 0u) {
		return base_min;
	}
	uint32_t align = row_align != 0u ? row_align : 64u;
	uint64_t need;
	if (want_comp) {
		/*
		 * Compressed scanout (UBWC/AFBC/AFRC/DCC): tile-aligned height (16-row macrotile /
		 * superblock), >=256 B row pitch, plus metadata/header plane (>=128 KiB, or 16 B per
		 * 16x16 superblock rounded to 4 KiB).
		 */
		uint32_t comp_align = align > 256u ? align : 256u;
		uint64_t row = (uint64_t)nami_display_calc_gpu_rowbytes(w, comp_align);
		uint64_t h_aligned = ((uint64_t)h + 15ULL) & ~15ULL;
		uint64_t blocks = (((uint64_t)w + 15ULL) / 16ULL) * (((uint64_t)h + 15ULL) / 16ULL);
		uint64_t meta = blocks * 16ULL;
		if (meta < 0x20000ULL) {
			meta = 0x20000ULL;
		}
		meta = (meta + 0xfffULL) & ~0xfffULL;
		need = row * h_aligned + meta;
	} else {
		uint64_t row = (uint64_t)nami_display_calc_gpu_rowbytes(w, align);
		need = row * (uint64_t)h;
	}
	need = (need + page_sz - 1ULL) & ~(page_sz - 1ULL);
	return need > base_min ? need : base_min;
}

uint64_t
nami_display_hz_to_period_ns(uint32_t hz)
{
	if (hz == 0u) {
		hz = 60u;
	}
	return (1000000000ULL + (uint64_t)(hz / 2u)) / (uint64_t)hz;
}

uint32_t
nami_display_hz_to_period_us(uint32_t hz)
{
	if (hz == 0u) {
		hz = 60u;
	}
	return (uint32_t)((1000000ULL + (uint64_t)(hz / 2u)) / (uint64_t)hz);
}

uint32_t
nami_display_hz_to_period_ms(uint32_t hz)
{
	if (hz == 0u) {
		hz = 60u;
	}
	uint32_t ms = 1000u / hz;
	return ms > 0u ? ms : 1u;
}

static void
nami_disp_refresh_insert(struct nami_display_refresh_list *list, uint32_t hz, uint64_t period_ns)
{
	if (hz < 10u || hz > 480u) {
		return;
	}
	uint64_t pns = period_ns != 0u ? period_ns : nami_display_hz_to_period_ns(hz);
	for (uint32_t i = 0; i < list->count; i++) {
		if (list->rates[i] == hz) {
			if (period_ns != 0u) {
				list->period_ns[i] = period_ns;
			}
			return;
		}
	}
	if (list->count >= NAMI_DISPLAY_MAX_REFRESH_RATES) {
		return;
	}
	uint32_t pos = list->count;
	while (pos > 0u && list->rates[pos - 1u] > hz) {
		list->rates[pos] = list->rates[pos - 1u];
		list->period_ns[pos] = list->period_ns[pos - 1u];
		pos--;
	}
	list->rates[pos] = hz;
	list->period_ns[pos] = pns;
	list->count++;
}

void
nami_display_build_refresh_list(const struct nami_panel_mode *modes, uint32_t nmodes,
    uint32_t cap_max_hz, uint32_t board_hz, struct nami_display_refresh_list *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (modes != NULL) {
		for (uint32_t i = 0; i < nmodes; i++) {
			nami_disp_refresh_insert(out, modes[i].refresh_hz, modes[i].nominal_period_ns);
		}
	}
	if (out->count == 0u) {
		nami_disp_refresh_insert(out, 60u, 0u);
		if (cap_max_hz >= 10u && cap_max_hz <= 480u && cap_max_hz != 60u) {
			nami_disp_refresh_insert(out, cap_max_hz, 0u);
		} else if (board_hz >= 10u && board_hz <= 480u && board_hz != 60u) {
			nami_disp_refresh_insert(out, board_hz, 0u);
		}
	}
}

bool
nami_display_refresh_list_contains(const struct nami_display_refresh_list *list, uint32_t hz)
{
	if (list == NULL || hz == 0u) {
		return false;
	}
	for (uint32_t i = 0; i < list->count && i < NAMI_DISPLAY_MAX_REFRESH_RATES; i++) {
		if (list->rates[i] == hz) {
			return true;
		}
	}
	return false;
}

uint32_t
nami_display_refresh_list_max(const struct nami_display_refresh_list *list)
{
	if (list == NULL || list->count == 0u) {
		return 60u;
	}
	uint32_t idx = list->count > NAMI_DISPLAY_MAX_REFRESH_RATES ?
	    NAMI_DISPLAY_MAX_REFRESH_RATES - 1u : list->count - 1u;
	return list->rates[idx] != 0u ? list->rates[idx] : 60u;
}

uint64_t
nami_display_refresh_list_period_ns(const struct nami_display_refresh_list *list, uint32_t hz)
{
	if (list != NULL && hz != 0u) {
		for (uint32_t i = 0; i < list->count && i < NAMI_DISPLAY_MAX_REFRESH_RATES; i++) {
			if (list->rates[i] == hz && list->period_ns[i] != 0u) {
				return list->period_ns[i];
			}
		}
	}
	return nami_display_hz_to_period_ns(hz);
}

uint32_t
nami_display_refresh_list_pick(const struct nami_display_refresh_list *list,
    uint32_t requested_hz, bool has_request)
{
	if (list == NULL || list->count == 0u) {
		return 60u;
	}
	if (!has_request) {
		return nami_display_refresh_list_max(list);
	}
	if (nami_display_refresh_list_contains(list, requested_hz)) {
		return requested_hz;
	}
	if (nami_display_refresh_list_contains(list, 60u)) {
		return 60u;
	}
	return list->rates[0] != 0u ? list->rates[0] : 60u;
}

int
nami_surface_mod_register(const struct nami_surface_mod_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_surface_mod_ops", ops, NAMI_SURFACE_MOD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->modifier == 0 || ops->modifier == NAMI_DISP_MOD_LINEAR ||
	    ops->compute_layout == NULL) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t slot = ++nami_surf_mod_gen & 1u;
	nami_surf_mod_slots[slot].ops = ops;
	nami_surf_mod_slots[slot].ctx = ctx;
	NAMI_ATOMIC_STORE_REL(&nami_surf_mod_cur, &nami_surf_mod_slots[slot]);
	NAMI_DISP_UNLOCK();
	return 0;
}

bool
nami_display_has_mod_ops(void)
{
	const struct nami_surf_mod_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_surf_mod_cur);
	return b != NULL && b->ops != NULL && b->ops->compute_layout != NULL;
}

uint32_t
nami_display_mod_ops_modifier(void)
{
	const struct nami_surf_mod_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_surf_mod_cur);
	return (b != NULL && b->ops != NULL) ? b->ops->modifier : 0u;
}

int
nami_display_compute_mod_layout(uint32_t width, uint32_t height,
    uint32_t pixel_format, uint64_t max_bytes, struct nami_display_mod_layout *out)
{
	if (out == NULL || width == 0 || height == 0) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	const struct nami_surf_mod_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_surf_mod_cur);
	if (b == NULL || b->ops == NULL || b->ops->compute_layout == NULL) {
		return ENOTSUP;
	}
	if (!nami_display_mod_enabled(b->ops->modifier)) {
		return ENOTSUP;
	}
	int err = b->ops->compute_layout(b->ctx, width, height, pixel_format, max_bytes, out);
	if (err != 0) {
		memset(out, 0, sizeof(*out));
		return err;
	}
	if (out->modifier == 0) {
		out->modifier = b->ops->modifier;
	}
	if (out->modifier != b->ops->modifier || out->total_size == 0 ||
	    (max_bytes != 0 && out->total_size > max_bytes)) {
		memset(out, 0, sizeof(*out));
		return EOVERFLOW;
	}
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

void
nami_panel_format(char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	const struct nami_panel_ops *ops = nami_panel_active();
	const char *dpu = nami_dpu_driver_name();
	if (ops == NULL) {
		snprintf(buf, len, "panel=none(warm) dpu=%s registered=%u",
		    dpu, nami_panel_registered_count());
		return;
	}
	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	uint32_t nmodes = nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES);
	char mbuf[64];
	mbuf[0] = '\0';
	for (uint32_t i = 0; i < nmodes; i++) {
		char tok[16];
		snprintf(tok, sizeof(tok), "%s%u", i ? "," : "", modes[i].refresh_hz);
		strlcat(mbuf, tok, sizeof(mbuf));
	}
	if (mbuf[0] == '\0') {
		strlcpy(mbuf, "warm", sizeof(mbuf));
	}
	struct nami_panel_backlight_caps bcaps;
	(void)nami_panel_get_backlight_caps(&bcaps);
	snprintf(buf, len, "panel=%s compat=%s dpu=%s modes=%sHz bl=%u..%u(%u..%units)",
	    ops->name ? ops->name : "unknown",
	    (ops->compatible && ops->compatible[0]) ? ops->compatible : "none",
	    dpu, mbuf,
	    bcaps.min_level, bcaps.max_level,
	    bcaps.min_nits, bcaps.max_nits);
}

#ifdef KERNEL
static int
sysctl_nami_ubwc_disp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = NAMI_ATOMIC_LOAD_RLX(&sweet_ubwc_disp);
	int changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e != 0 || !changed) {
		return e;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	NAMI_DISP_LOCK();
	if (v != 0 && nami_disp_caps_cur.valid != 0 &&
	    (nami_disp_caps_cur.supported_mods & NAMI_DISP_MOD_QCOM_UBWC) == 0) {
		NAMI_DISP_UNLOCK();
		return ENOTSUP;
	}
	NAMI_ATOMIC_STORE_REL(&sweet_ubwc_disp, v);
	if (v != 0) {
		nami_disp_mod_force_on |= NAMI_DISP_MOD_QCOM_UBWC;
		nami_disp_mod_force_off &= ~NAMI_DISP_MOD_QCOM_UBWC;
	} else {
		nami_disp_mod_force_off |= NAMI_DISP_MOD_QCOM_UBWC;
		nami_disp_mod_force_on &= ~NAMI_DISP_MOD_QCOM_UBWC;
	}
	if (nami_disp_caps_cur.valid != 0) {
		if (v != 0) {
			nami_disp_caps_cur.enabled_mods |= NAMI_DISP_MOD_QCOM_UBWC;
		} else {
			nami_disp_caps_cur.enabled_mods &= ~NAMI_DISP_MOD_QCOM_UBWC;
		}
	}
	NAMI_DISP_UNLOCK();
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, ubwc_disp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_ubwc_disp, "I",
    "SWEET SURF: new display surfaces UBWC-ready, compressed once hakios-metal asks (1111, needs boot-arg sweetubwc; default 0)");

static int
sysctl_nami_display_mods SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t v = nami_display_enabled_mods();
	int changed = 0;
	int e = sysctl_io_number(req, (int)v, sizeof(v), &v, &changed);
	if (e != 0 || !changed) {
		return e;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	return nami_display_mods_set_mask(v);
}
SYSCTL_PROC(_nami_display, OID_AUTO, mods, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_mods, "IU",
    "DSP-24: enabled vendor-neutral scanout modifier bitmask (NAMI_DISP_MOD_*)");

static int
sysctl_nami_display_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_display_caps caps;
	char buf[256];
	if (nami_dpu_get_caps(&caps)) {
		nami_display_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_display_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_display, OID_AUTO, caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_caps, "A", "SYS-22/26: vendor-neutral display capabilities and scanout modifiers");

static int
sysctl_nami_display_panel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	nami_panel_format(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_display, OID_AUTO, panel, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_panel, "A", "SYS-26: active pluggable display panel and DPU backend");
#endif /* KERNEL */

const struct nami_display_gpu_ops *nami_display_gpu_ops_ptr;

const struct nami_display_gpu_ops *
nami_display_gpu_ops_get(void)
{
	return __atomic_load_n(&nami_display_gpu_ops_ptr, __ATOMIC_ACQUIRE);
}

int
nami_display_gpu_register(const struct nami_display_gpu_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_display_gpu_ops", ops, NAMI_DISPLAY_GPU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_display_gpu_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

int
nami_display_register(const struct nami_display_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_display_ops", ops, NAMI_DISPLAY_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	NAMI_ATOMIC_STORE_REL(&nami_disp_ops, ops);
	return 0;
}

void
nami_display_logical_size(uint32_t *w, uint32_t *h)
{
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->logical_size != NULL) {
		ops->logical_size(w, h);
		return;
	}
	struct nami_display_caps caps;
	if (nami_dpu_get_caps(&caps) && caps.logical_width != 0 && caps.logical_height != 0) {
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
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->pace_trace_touch != NULL) {
		ops->pace_trace_touch(finger, down, was, now);
	}
}

void
nami_display_touch_trace_event(uint64_t irq, uint64_t hid)
{
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->touch_trace_event != NULL) {
		ops->touch_trace_event(irq, hid);
	}
}

void
nami_display_notify_frame_presented(void)
{
#ifdef KERNEL
	os_atomic_inc(&nami_disp_frames_presented, relaxed);
#else
	__atomic_fetch_add(&nami_disp_frames_presented, 1ULL, __ATOMIC_RELAXED);
#endif
}

uint64_t
nami_display_frame_count(void)
{
	return NAMI_ATOMIC_LOAD_ACQ(&nami_disp_frames_presented);
}

/* --------------------------------------------------------------------------
 * Hardware framebuffer/DPU scanout backend registry (SYS-79c)
 * -------------------------------------------------------------------------- */

struct nami_fb_hw_binding {
	const struct nami_fb_hw_ops *ops;
	void                        *ctx;
};

static struct nami_fb_hw_binding nami_fb_hw_slots[2];
static uint32_t nami_fb_hw_gen;
static const struct nami_fb_hw_binding *NAMI_ATOMIC_QUAL nami_fb_hw_cur;

int
nami_fb_hw_register(const struct nami_fb_hw_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_fb_hw_ops", ops, NAMI_FB_HW_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t slot = ++nami_fb_hw_gen & 1u;
	nami_fb_hw_slots[slot].ops = ops;
	nami_fb_hw_slots[slot].ctx = ctx;
	NAMI_ATOMIC_STORE_REL(&nami_fb_hw_cur, &nami_fb_hw_slots[slot]);
	NAMI_DISP_UNLOCK();
	return 0;
}

void
nami_fb_hw_unregister(void)
{
	NAMI_DISP_LOCK();
	NAMI_ATOMIC_STORE_REL(&nami_fb_hw_cur, NULL);
	NAMI_DISP_UNLOCK();
}

bool
nami_fb_hw_is_registered(void)
{
	const struct nami_fb_hw_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_fb_hw_cur);
	return b != NULL && b->ops != NULL;
}

const char *
nami_fb_hw_driver_name(void)
{
	const struct nami_fb_hw_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_fb_hw_cur);
	if (b != NULL && b->ops != NULL && b->ops->name != NULL && b->ops->name[0] != '\0') {
		return b->ops->name;
	}
	return "none";
}

#define NAMI_FB_HW_CALL(member, call, fallback) do { \
	const struct nami_fb_hw_binding *_b = NAMI_ATOMIC_LOAD_ACQ(&nami_fb_hw_cur); \
	if (_b != NULL && _b->ops != NULL && _b->ops->member != NULL) { \
		return _b->ops->call; \
	} \
	return (fallback); \
} while (0)

#define NAMI_FB_HW_VOID(member, call) do { \
	const struct nami_fb_hw_binding *_b = NAMI_ATOMIC_LOAD_ACQ(&nami_fb_hw_cur); \
	if (_b != NULL && _b->ops != NULL && _b->ops->member != NULL) { \
		_b->ops->call; \
	} \
} while (0)

int
nami_fb_hw_probe(struct nami_fb_hw_info *out)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	NAMI_FB_HW_CALL(probe, probe(_b->ctx, out), ENODEV);
}

void
nami_fb_hw_bind_shell(const struct nami_fb_shell_cb *cb, void *shell)
{
	NAMI_FB_HW_VOID(bind_shell, bind_shell(_b->ctx, cb, shell));
}

bool
nami_fb_hw_has_flip(void)
{
	NAMI_FB_HW_CALL(has_flip, has_flip(_b->ctx), false);
}

bool
nami_fb_hw_ds_eligible(uint32_t panel_w, uint32_t panel_h, uint32_t log_w, uint32_t log_h)
{
	NAMI_FB_HW_CALL(ds_eligible, ds_eligible(_b->ctx, panel_w, panel_h, log_w, log_h), false);
}

void
nami_fb_hw_configure_canvas(uint32_t panel_w, uint32_t panel_h,
    uint32_t log_w, uint32_t log_h, bool want_ds)
{
	NAMI_FB_HW_VOID(configure_canvas,
	    configure_canvas(_b->ctx, panel_w, panel_h, log_w, log_h, want_ds));
}

bool
nami_fb_hw_ds_active(void)
{
	NAMI_FB_HW_CALL(ds_active, ds_active(_b->ctx), false);
}

uint32_t
nami_fb_hw_get_lm_half(void)
{
	NAMI_FB_HW_CALL(get_lm_half, get_lm_half(_b->ctx), 540u);
}

uint32_t
nami_fb_hw_get_layers_mask(void)
{
	NAMI_FB_HW_CALL(get_layers_mask, get_layers_mask(_b->ctx), 0u);
}

bool
nami_fb_hw_dsi_init(uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out)
{
	NAMI_FB_HW_CALL(dsi_init, dsi_init(_b->ctx, ctrl_out, status_out, trig_out), false);
}

bool
nami_fb_hw_dsi_send(const uint8_t *pkt, uint32_t size)
{
	NAMI_FB_HW_CALL(dsi_send, dsi_send(_b->ctx, pkt, size), false);
}

void
nami_fb_hw_dsi_status(uint32_t *ctrl_out, uint32_t *status_out)
{
	if (ctrl_out != NULL) {
		*ctrl_out = 0u;
	}
	if (status_out != NULL) {
		*status_out = 0u;
	}
	NAMI_FB_HW_VOID(dsi_status, dsi_status(_b->ctx, ctrl_out, status_out));
}

bool
nami_fb_hw_dsi_busy(void)
{
	NAMI_FB_HW_CALL(dsi_busy, dsi_busy(_b->ctx), false);
}

uint32_t
nami_fb_hw_frame_count(void)
{
	NAMI_FB_HW_CALL(frame_count, frame_count(_b->ctx), 0u);
}

uint32_t
nami_fb_hw_autorefresh_get(void)
{
	NAMI_FB_HW_CALL(autorefresh_get, autorefresh_get(_b->ctx), 0u);
}

void
nami_fb_hw_autorefresh_set(bool pause, uint32_t *saved_val)
{
	NAMI_FB_HW_VOID(autorefresh_set, autorefresh_set(_b->ctx, pause, saved_val));
}

void
nami_fb_hw_scale_tear_vsync(uint32_t old_hz, uint32_t new_hz, uint32_t *base_tear_vsync)
{
	NAMI_FB_HW_VOID(scale_tear_vsync, scale_tear_vsync(_b->ctx, old_hz, new_hz, base_tear_vsync));
}

void
nami_fb_hw_fc_diag_log(uint32_t hz)
{
	NAMI_FB_HW_VOID(fc_diag_log, fc_diag_log(_b->ctx, hz));
}

int
nami_fb_hw_vsync_irq_set_mode(int mode)
{
	NAMI_FB_HW_CALL(vsync_irq_set_mode, vsync_irq_set_mode(_b->ctx, mode), ENODEV);
}

void
nami_fb_hw_vsync_irq_mask(bool mask, bool clear_stale)
{
	NAMI_FB_HW_VOID(vsync_irq_mask, vsync_irq_mask(_b->ctx, mask, clear_stale));
}

bool
nami_fb_hw_vsync_irq_get_state(struct nami_fb_vsync_irq_state *out)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	NAMI_FB_HW_CALL(vsync_irq_get_state, vsync_irq_get_state(_b->ctx, out), false);
}

void
nami_fb_hw_vsync_irq_note_tick(uint64_t now, uint64_t period, bool panel_on, bool in_irq)
{
	NAMI_FB_HW_VOID(vsync_irq_note_tick, vsync_irq_note_tick(_b->ctx, now, period, panel_on, in_irq));
}

void
nami_fb_hw_vsync_irq_5s_line(bool power_off, uint64_t chords)
{
	NAMI_FB_HW_VOID(vsync_irq_5s_line, vsync_irq_5s_line(_b->ctx, power_off, chords));
}

void
nami_fb_hw_panel_stride(uint32_t stride)
{
	NAMI_FB_HW_VOID(panel_stride, panel_stride(_b->ctx, stride));
}

void
nami_fb_hw_panel_reset_front(void)
{
	NAMI_FB_HW_VOID(panel_reset_front, panel_reset_front(_b->ctx));
}

bool
nami_fb_hw_flip(uint64_t from_pa, uint64_t to_pa)
{
	NAMI_FB_HW_CALL(flip, flip(_b->ctx, from_pa, to_pa), false);
}

int
nami_fb_hw_flip_state(void)
{
	NAMI_FB_HW_CALL(flip_state, flip_state(_b->ctx), NAMI_DISPLAY_FLIP_LATCHED);
}

bool
nami_fb_hw_scanout_enter(const struct nami_fb_hw_frame *frame, struct nami_fb_hw_flip_out *out)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	NAMI_FB_HW_CALL(scanout_enter, scanout_enter(_b->ctx, frame, out), false);
}

void
nami_fb_hw_scanout_flip(const struct nami_fb_hw_frame *frame, struct nami_fb_hw_flip_out *out)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	NAMI_FB_HW_VOID(scanout_flip, scanout_flip(_b->ctx, frame, out));
}

bool
nami_fb_hw_scanout_check_latch(uint32_t flip_frame, uint32_t flush_mask,
    uint64_t flip_virq_n, uint32_t *frames_out, bool *bits_clear_out)
{
	if (frames_out != NULL) {
		*frames_out = 0u;
	}
	if (bits_clear_out != NULL) {
		*bits_clear_out = true;
	}
	NAMI_FB_HW_CALL(scanout_check_latch,
	    scanout_check_latch(_b->ctx, flip_frame, flush_mask, flip_virq_n, frames_out, bits_clear_out),
	    true);
}

void
nami_fb_hw_scanout_leave(const char *why, bool was_geom)
{
	NAMI_FB_HW_VOID(scanout_leave, scanout_leave(_b->ctx, why, was_geom));
}

bool
nami_fb_hw_scanout_is_ssplit(void)
{
	NAMI_FB_HW_CALL(scanout_is_ssplit, scanout_is_ssplit(_b->ctx), false);
}

void
nami_fb_hw_scanout_5s_stats(uint32_t *ubwc_skipped_io, uint32_t *ubwc_corners_io,
    uint32_t *ssplit_mode_out, uint32_t *ds_mode_out, bool *ds_on_out, uint32_t *ds_sw_out)
{
	if (ssplit_mode_out != NULL) {
		*ssplit_mode_out = 0u;
	}
	if (ds_mode_out != NULL) {
		*ds_mode_out = 0u;
	}
	if (ds_on_out != NULL) {
		*ds_on_out = false;
	}
	if (ds_sw_out != NULL) {
		*ds_sw_out = 0u;
	}
	NAMI_FB_HW_VOID(scanout_5s_stats,
	    scanout_5s_stats(_b->ctx, ubwc_skipped_io, ubwc_corners_io,
	                     ssplit_mode_out, ds_mode_out, ds_on_out, ds_sw_out));
}

void
nami_fb_hw_set_dither_boot(uint32_t mode)
{
	NAMI_FB_HW_VOID(set_dither_boot, set_dither_boot(_b->ctx, mode));
}

void
nami_fb_hw_invalidate_corners_stage(void)
{
	NAMI_FB_HW_VOID(invalidate_corners_stage, invalidate_corners_stage(_b->ctx));
}

bool
nami_fb_hw_cm_write(bool enable, const int32_t c[9], bool swap, uint32_t neg, uint32_t *clamped_out)
{
	if (clamped_out != NULL) {
		*clamped_out = 0u;
	}
	NAMI_FB_HW_CALL(cm_write, cm_write(_b->ctx, enable, c, swap, neg, clamped_out), false);
}

void
nami_fb_hw_cm_lone_flush(void)
{
	NAMI_FB_HW_VOID(cm_lone_flush, cm_lone_flush(_b->ctx));
}

void
nami_fb_hw_cm_check_flush(uint32_t *ctl_flush_out, uint32_t *pcc0_en_out, uint32_t *pcc1_en_out)
{
	if (ctl_flush_out != NULL) {
		*ctl_flush_out = 0u;
	}
	if (pcc0_en_out != NULL) {
		*pcc0_en_out = 0u;
	}
	if (pcc1_en_out != NULL) {
		*pcc1_en_out = 0u;
	}
	NAMI_FB_HW_VOID(cm_check_flush, cm_check_flush(_b->ctx, ctl_flush_out, pcc0_en_out, pcc1_en_out));
}

void
nami_fb_hw_cm_dump(const char *why)
{
	NAMI_FB_HW_VOID(cm_dump, cm_dump(_b->ctx, why));
}

void
nami_fb_hw_mdp_cmd(const char *s, const char *end)
{
	NAMI_FB_HW_VOID(mdp_cmd, mdp_cmd(_b->ctx, s, end));
}

void
nami_fb_hw_mdp_timer_fired(void)
{
	NAMI_FB_HW_VOID(mdp_timer_fired, mdp_timer_fired(_b->ctx));
}

void
nami_fb_hw_get_diag_state(bool *active_out, bool *scan_out,
    uint32_t *intf_fc_out, uint32_t *ctl0_flush_out)
{
	if (active_out != NULL) {
		*active_out = false;
	}
	if (scan_out != NULL) {
		*scan_out = false;
	}
	if (intf_fc_out != NULL) {
		*intf_fc_out = 0u;
	}
	if (ctl0_flush_out != NULL) {
		*ctl0_flush_out = 0u;
	}
	NAMI_FB_HW_VOID(get_diag_state,
	    get_diag_state(_b->ctx, active_out, scan_out, intf_fc_out, ctl0_flush_out));
}

void
nami_fb_hw_notify_frame(void)
{
	NAMI_FB_HW_VOID(notify_frame, notify_frame(_b->ctx));
}

void
nami_fb_hw_notify_display_changed(void)
{
	NAMI_FB_HW_VOID(notify_display_changed, notify_display_changed(_b->ctx));
}

#ifndef KERNEL
void
nami_panel_reset_for_test(void)
{
	memset(nami_panel_drivers, 0, sizeof(nami_panel_drivers));
	nami_panel_driver_count = 0;
	NAMI_ATOMIC_STORE_REL(&nami_panel_cur, NULL);
}

void
nami_display_reset_for_test(void)
{
	nami_panel_reset_for_test();
	NAMI_ATOMIC_STORE_REL(&nami_disp_ops, NULL);
	NAMI_ATOMIC_STORE_REL(&nami_dpu_cur, NULL);
	nami_dpu_cur_is_fallback = false;
	NAMI_ATOMIC_STORE_REL(&nami_surf_mod_cur, NULL);
	NAMI_ATOMIC_STORE_REL(&nami_fb_hw_cur, NULL);
	NAMI_ATOMIC_STORE_REL(&nami_disp_frames_presented, 0ULL);
	memset(&nami_disp_caps_cur, 0, sizeof(nami_disp_caps_cur));
	nami_disp_mod_force_on = 0u;
	nami_disp_mod_force_off = 0u;
	memset(&nami_warm_fb_state, 0, sizeof(nami_warm_fb_state));
	memset(nami_dpu_slots, 0, sizeof(nami_dpu_slots));
	memset(nami_surf_mod_slots, 0, sizeof(nami_surf_mod_slots));
	memset(nami_fb_hw_slots, 0, sizeof(nami_fb_hw_slots));
	nami_dpu_gen = 0;
	nami_surf_mod_gen = 0;
	nami_fb_hw_gen = 0;
	sweet_display_off = 0;
	sweet_ubwc_disp = 0;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
