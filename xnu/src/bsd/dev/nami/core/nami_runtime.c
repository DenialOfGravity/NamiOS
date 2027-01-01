/*
 * NamiOS KPI ABI v2 consolidated runtime accessors & vendor-neutral shims (SYS-73).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Every underlying legacy global/function remains exported in the base kernel
 * under `[deprecated]` in tools/nami-core.exports for KPI v2 binary compat
 * until KPI ABI v3 (SYS-79).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/redwood_audio.h>
#include <sys/redwood_net.h>
#include <sys/redwood_sta.h>
#include <libkern/libkern.h>
#include "nami_display.h"
#include "nami_stall.h"
#include "nami_bt.h"
#include "nami_pdp.h"
#include "nami_wlan.h"
#else
#include <errno.h>
#include <string.h>
#endif

#include "nami_runtime.h"

#ifdef KERNEL

/* External kernel-owned globals (base kernel only; kexts use nami_rt_param_*). */
extern int               sweet_console_muted;
extern int               sweet_fast_abstime;
extern uint32_t          sweet_wake_opt;
extern uint32_t          sweet_vsync_idle_ms;
extern uint32_t          sweet_vsync_idle_held;
extern uint32_t          sweet_vsync_idle_pauses;
extern uint32_t          sweet_vsync_idle_resumes;
extern uint32_t          sweet_pace_sched;
extern volatile uint64_t sweet_pace_tick_abs;
extern int               sweet_defer_pbind;
extern int               sweet_ui_pbind;
extern int               sweet_ui_bigcore;
extern int               sweet_ui_app_pull_us;
extern int               sweet_ui_rebal;
extern int               sweet_edge_p_buckets;
extern int               sweet_edge_p_pin;
extern volatile uint64_t sweet_hid_touch_abs[2];
extern volatile uint32_t sweet_hid_touch_down;
extern volatile uint64_t sweet_hid_swipe_abs;

/* External kernel-owned legacy functions wrapped by vendor-neutral accessors. */
extern int      sweet_flag_venus_on(void);
extern int      sweet_flag_venus_hwrc(void);
extern int      sweet_flag_venus_rpmh_soft(void);
extern int      sweet_flag_venus_hevc(void);
extern int      sweet_ui90_on(int bit);

extern void     sweet_stall_start(void);

extern int      sweet_syssleep_mode_get(void);
extern int      sweet_syssleep_mode_set(int mode);
extern uint32_t sweet_syssleep_wake_get(void);
extern int      sweet_syssleep_wake_set(uint32_t mask);
extern int      sweet_syssleep_poll_ms_get(void);
extern int      sweet_syssleep_poll_ms_set(int ms);
extern uint32_t sweet_syssleep_alarm_rel_get(void);
extern void     sweet_syssleep_set_alarm_rel(uint32_t secs);
extern void     sweet_syssleep_clear_alarm(void);
extern uint32_t sweet_syssleep_last_wake(uint32_t *sleep_no);
extern void     sweet_syssleep_stats(char *buf, size_t len);
extern void     sweet_syssleep_log(char *buf, size_t len);
extern int      sweet_idle_mode_get(void);
extern int      sweet_idle_mode_set(int mode);
extern void     sweet_idle_stats(char *buf, size_t len);

extern int      sweet_clpc_get(int which);
extern int      sweet_clpc_set(int which, int v);
extern int      sweet_clpc_freq_active(void);
extern uint32_t sweet_clpc_p_load(void);
extern uint32_t sweet_clpc_need_khz(unsigned dom, uint64_t now);
extern int      sweet_clpc_report(char *buf, size_t len);
extern int      sweet_edge_psets_report(char *buf, size_t len);

extern void     sweet_ui_appmain_sync(const char *why);
extern void     sweet_ui_bigcore_log(void);
extern int      sweet_ui_rebal_set(int value, const char *why);
extern uint64_t sweet_cpu_idle_abs(int cpu);

extern void     sweet_pace_acc_read(uint64_t out[15]);
extern void     sweet_pace_cur_thread(uint64_t *epoch, uint64_t *made, uint32_t *cpu, uint32_t *cls);
extern uint64_t sweet_pace_set_sb(struct task *task);
extern void     sweet_pace_wake_read(uint64_t *tick, uint64_t *on, uint32_t *cpu);

extern int      sweet_vfs_mkdir(const char *path, int mode);
extern int      sweet_vfs_rename(const char *from, const char *to);
extern int      sweet_vfs_rmdir(const char *path);
extern int      sweet_vfs_unlink(const char *path);
extern uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
extern uint64_t sweet_log_position(void);
extern void     sweet_prof_cmd(const char *s, const char *end);
extern struct task *sweet_prof_find_task(const char *name, size_t len, int pid,
    int *pid_out, char *name_out, size_t name_len);
extern int      sweet_rtc_seconds(uint32_t *secs);
extern void     sweet_fp_load(void);
extern int      sweet_fp_try_load(void);

extern void     sweet_pm_notify_display_changed(bool off);
extern void     sweet_pm_notify_external_changed(int external);
extern int      sweet_pm_request_sleep(void);
extern void     sweet_wake_stage(int stage);
extern void     sweet_battery_kick(void);
extern void     sweet_bootfish_stop(void);

extern void     sweet_hid_key(int key, int down);
extern void     sweet_hid_touch(int finger, int down, int x, int y);
extern int      sweet_hid_sensor(const struct sweet_motion_sample *s);
extern void     sweet_hid_sensor_batch(struct sweet_motion_batch *b);
extern void     sweet_hid_sensor_want(struct sweet_motion_want *w);
extern int      sweet_hid_sensor_knob(const char *name, int64_t value);
extern void     sweet_hid_als_fix_changed(void);
extern void     sweet_spu_get_stats(struct sweet_spu_stats *out);
extern int      sweet_hid_devmotion_want_ex(uint32_t *interval_us_out, uint32_t *batch_us_out);
extern void     sweet_hid_devmotion_post(uint64_t ts, const uint8_t *report, uint32_t len);
extern uint32_t sweet_motion_mask(void);
extern int      sweet_motion_rot(int o, uint32_t secs);
extern void     sweet_motion_fakes_stop(void);
extern int64_t  sweet_f32_to_milli(uint32_t u);
extern uint32_t sweet_milli_to_f32(int64_t milli);

extern void     sweet_mesa_kbackend_attach(void);
extern void     sweet_mesa_kbackend_detach(void);
extern void     sweet_mesa_kbackend_wake(void);
extern void     sweet_mesa_display(int off);
extern int      sweet_mesa_kbackend_wait(uint32_t *seq, uint32_t *cmd, uint8_t *data,
    uint32_t *len, uint32_t cap, uint32_t timeout_ms);
extern int      sweet_mesa_kbackend_reply(uint32_t seq, int32_t status,
    const uint8_t *data, uint32_t len);
extern int      sweet_mesa_kbackend_event(uint32_t subtype, const uint8_t *data, uint32_t len);

extern void     sweet_abp_set_ready(bool v, const char *why);
extern int      SweetABPPublish(bool on, const char *why);
extern void     SweetABPBasebandMessage(uint32_t code);
extern int      SweetABPDeliver(unsigned pipe, uint32_t sess, const void *data, uint32_t len);

extern void     sweet_voicedev_call(bool up, uint32_t rate, int mode);
extern void     sweet_voicedev_dl(const int16_t *s, uint32_t n, uint64_t mach);
extern void     sweet_voicedev_ul(int16_t *out, uint32_t n);
extern uint32_t sweet_voicedev_rate_wanted(void);

extern void     MiniIONetworkStackStart(void);
extern void     SweetBTNubStart(void);
extern int      SweetNFCPublish(bool on, const char *why);

#else /* !KERNEL host unit-test backing state */

static uint32_t g_test_params[32];
static uint64_t g_test_param64[4];
static uint32_t g_test_flags[8] = { 0, 1, 1, 1, 1, 0x1f };
static struct nami_rt_touch_state g_test_touch;

void
nami_runtime_reset_for_test(void)
{
	memset(g_test_params, 0, sizeof(g_test_params));
	memset(g_test_param64, 0, sizeof(g_test_param64));
	memset(&g_test_touch, 0, sizeof(g_test_touch));
	g_test_params[NAMI_RT_PM_IDLE_FLAGS] = 0xffu;
	g_test_params[NAMI_RT_BL_NITS] = 1u;
	g_test_params[NAMI_RT_BL_FIX] = 59u;
	g_test_params[NAMI_RT_FB_SLEEP_BLANK] = 1u;
	g_test_params[NAMI_RT_FAST_ABSTIME] = 1u;
	g_test_params[NAMI_RT_WAKE_OPT] = 0x7bu;
	g_test_params[NAMI_RT_VSYNC_IDLE_MS] = 100u;
	g_test_params[NAMI_RT_DEFER_PBIND] = 1u;
	g_test_params[NAMI_RT_UI_APP_PULL_US] = 2000u;
	g_test_flags[NAMI_RT_FLAG_VENUS_ON] = 1u;
	g_test_flags[NAMI_RT_FLAG_VENUS_HWRC] = 1u;
	g_test_flags[NAMI_RT_FLAG_VENUS_RPMH_SOFT] = 1u;
	g_test_flags[NAMI_RT_FLAG_VENUS_HEVC] = 1u;
	g_test_flags[NAMI_RT_FLAG_UI90_BIT] = 0x1fu;
}

#endif /* KERNEL */

/* --------------------------------------------------------------------------
 * 1. Mutable runtime parameter accessors
 * -------------------------------------------------------------------------- */

uint32_t
nami_rt_param_get(uint32_t key)
{
#ifdef KERNEL
	switch (key) {
	case NAMI_RT_DISPLAY_OFF:
		return (uint32_t)__atomic_load_n(&sweet_display_off, __ATOMIC_ACQUIRE);
	case NAMI_RT_PM_IDLE_FLAGS:
		return __atomic_load_n(&sweet_pm_idle_flags, __ATOMIC_RELAXED);
	case NAMI_RT_BL_NITS:
		return __atomic_load_n(&sweet_bl_nits, __ATOMIC_RELAXED);
	case NAMI_RT_BL_FIX:
		return __atomic_load_n(&sweet_bl_fix, __ATOMIC_RELAXED);
	case NAMI_RT_FB_SLEEP_BLANK:
		return __atomic_load_n(&sweet_fb_sleep_blank, __ATOMIC_RELAXED);
	case NAMI_RT_PACE_TRACE:
		return __atomic_load_n(&sweet_pace_trace, __ATOMIC_RELAXED);
	case NAMI_RT_UBWC_DISP:
		return (uint32_t)__atomic_load_n(&sweet_ubwc_disp, __ATOMIC_ACQUIRE);
	case NAMI_RT_CONSOLE_MUTED:
		return (uint32_t)__atomic_load_n(&sweet_console_muted, __ATOMIC_RELAXED);
	case NAMI_RT_FAST_ABSTIME:
		return (uint32_t)__atomic_load_n(&sweet_fast_abstime, __ATOMIC_RELAXED);
	case NAMI_RT_DISPLAY_FIT_X:
		return (uint32_t)__atomic_load_n(&sweet_display_fit_x, __ATOMIC_RELAXED);
	case NAMI_RT_DISPLAY_FIT_Y:
		return (uint32_t)__atomic_load_n(&sweet_display_fit_y, __ATOMIC_RELAXED);
	case NAMI_RT_DISPLAY_FIT_W:
		return (uint32_t)__atomic_load_n(&sweet_display_fit_w, __ATOMIC_RELAXED);
	case NAMI_RT_DISPLAY_FIT_H:
		return (uint32_t)__atomic_load_n(&sweet_display_fit_h, __ATOMIC_RELAXED);
	case NAMI_RT_WAKE_OPT:
		return __atomic_load_n(&sweet_wake_opt, __ATOMIC_RELAXED);
	case NAMI_RT_VSYNC_IDLE_MS:
		return __atomic_load_n(&sweet_vsync_idle_ms, __ATOMIC_RELAXED);
	case NAMI_RT_VSYNC_IDLE_HELD:
		return __atomic_load_n(&sweet_vsync_idle_held, __ATOMIC_RELAXED);
	case NAMI_RT_VSYNC_IDLE_PAUSES:
		return __atomic_load_n(&sweet_vsync_idle_pauses, __ATOMIC_RELAXED);
	case NAMI_RT_VSYNC_IDLE_RESUMES:
		return __atomic_load_n(&sweet_vsync_idle_resumes, __ATOMIC_RELAXED);
	case NAMI_RT_PACE_SCHED:
		return __atomic_load_n(&sweet_pace_sched, __ATOMIC_RELAXED);
	case NAMI_RT_DEFER_PBIND:
		return (uint32_t)__atomic_load_n(&sweet_defer_pbind, __ATOMIC_RELAXED);
	case NAMI_RT_UI_PBIND:
		return (uint32_t)__atomic_load_n(&sweet_ui_pbind, __ATOMIC_RELAXED);
	case NAMI_RT_UI_BIGCORE:
		return (uint32_t)__atomic_load_n(&sweet_ui_bigcore, __ATOMIC_RELAXED);
	case NAMI_RT_UI_APP_PULL_US:
		return (uint32_t)__atomic_load_n(&sweet_ui_app_pull_us, __ATOMIC_RELAXED);
	case NAMI_RT_UI_REBAL:
		return (uint32_t)__atomic_load_n(&sweet_ui_rebal, __ATOMIC_RELAXED);
	case NAMI_RT_EDGE_P_BUCKETS:
		return (uint32_t)__atomic_load_n(&sweet_edge_p_buckets, __ATOMIC_RELAXED);
	case NAMI_RT_EDGE_P_PIN:
		return (uint32_t)__atomic_load_n(&sweet_edge_p_pin, __ATOMIC_RELAXED);
	default:
		return 0u;
	}
#else
	if (key < 1u || key > NAMI_RT_EDGE_P_PIN) {
		return 0u;
	}
	return g_test_params[key];
#endif
}

int
nami_rt_param_set(uint32_t key, uint32_t value)
{
#ifdef KERNEL
	switch (key) {
	case NAMI_RT_DISPLAY_OFF:
		__atomic_store_n(&sweet_display_off, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_PM_IDLE_FLAGS:
		__atomic_store_n(&sweet_pm_idle_flags, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_BL_NITS:
		__atomic_store_n(&sweet_bl_nits, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_BL_FIX:
		__atomic_store_n(&sweet_bl_fix, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_FB_SLEEP_BLANK:
		__atomic_store_n(&sweet_fb_sleep_blank, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_PACE_TRACE:
		__atomic_store_n(&sweet_pace_trace, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_UBWC_DISP:
		__atomic_store_n(&sweet_ubwc_disp, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_CONSOLE_MUTED:
		__atomic_store_n(&sweet_console_muted, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_FAST_ABSTIME:
		__atomic_store_n(&sweet_fast_abstime, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_DISPLAY_FIT_X:
		__atomic_store_n(&sweet_display_fit_x, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_DISPLAY_FIT_Y:
		__atomic_store_n(&sweet_display_fit_y, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_DISPLAY_FIT_W:
		__atomic_store_n(&sweet_display_fit_w, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_DISPLAY_FIT_H:
		__atomic_store_n(&sweet_display_fit_h, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_WAKE_OPT:
		__atomic_store_n(&sweet_wake_opt, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_VSYNC_IDLE_MS:
		__atomic_store_n(&sweet_vsync_idle_ms, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_VSYNC_IDLE_HELD:
		__atomic_store_n(&sweet_vsync_idle_held, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_VSYNC_IDLE_PAUSES:
		__atomic_store_n(&sweet_vsync_idle_pauses, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_VSYNC_IDLE_RESUMES:
		__atomic_store_n(&sweet_vsync_idle_resumes, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_PACE_SCHED:
		__atomic_store_n(&sweet_pace_sched, value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_DEFER_PBIND:
		__atomic_store_n(&sweet_defer_pbind, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_UI_PBIND:
		__atomic_store_n(&sweet_ui_pbind, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_UI_BIGCORE:
		__atomic_store_n(&sweet_ui_bigcore, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_UI_APP_PULL_US:
		__atomic_store_n(&sweet_ui_app_pull_us, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_UI_REBAL:
		__atomic_store_n(&sweet_ui_rebal, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_EDGE_P_BUCKETS:
		__atomic_store_n(&sweet_edge_p_buckets, (int)value, __ATOMIC_RELEASE);
		return 0;
	case NAMI_RT_EDGE_P_PIN:
		__atomic_store_n(&sweet_edge_p_pin, (int)value, __ATOMIC_RELEASE);
		return 0;
	default:
		return EINVAL;
	}
#else
	if (key < 1u || key > NAMI_RT_EDGE_P_PIN) {
		return EINVAL;
	}
	g_test_params[key] = value;
	return 0;
#endif
}

uint32_t
nami_rt_param_add(uint32_t key, int32_t delta)
{
#ifdef KERNEL
	switch (key) {
	case NAMI_RT_VSYNC_IDLE_PAUSES:
		return __atomic_add_fetch(&sweet_vsync_idle_pauses, (uint32_t)delta, __ATOMIC_RELAXED);
	case NAMI_RT_VSYNC_IDLE_RESUMES:
		return __atomic_add_fetch(&sweet_vsync_idle_resumes, (uint32_t)delta, __ATOMIC_RELAXED);
	default: {
		uint32_t next = nami_rt_param_get(key) + (uint32_t)delta;
		(void)nami_rt_param_set(key, next);
		return next;
	}
	}
#else
	if (key < 1u || key > NAMI_RT_EDGE_P_PIN) {
		return 0u;
	}
	g_test_params[key] += (uint32_t)delta;
	return g_test_params[key];
#endif
}

uint64_t
nami_rt_param64_get(uint32_t key)
{
#ifdef KERNEL
	if (key == NAMI_RT64_PACE_TICK_ABS) {
		return __atomic_load_n(&sweet_pace_tick_abs, __ATOMIC_ACQUIRE);
	}
	return 0ull;
#else
	if (key < 1u || key >= 4u) {
		return 0ull;
	}
	return g_test_param64[key];
#endif
}

int
nami_rt_param64_set(uint32_t key, uint64_t value)
{
#ifdef KERNEL
	if (key == NAMI_RT64_PACE_TICK_ABS) {
		__atomic_store_n(&sweet_pace_tick_abs, value, __ATOMIC_RELEASE);
		return 0;
	}
	return EINVAL;
#else
	if (key < 1u || key >= 4u) {
		return EINVAL;
	}
	g_test_param64[key] = value;
	return 0;
#endif
}

int
nami_rt_flag_get(uint32_t flag_id, uint32_t arg)
{
#ifdef KERNEL
	switch (flag_id) {
	case NAMI_RT_FLAG_VENUS_ON:
		return sweet_flag_venus_on();
	case NAMI_RT_FLAG_VENUS_HWRC:
		return sweet_flag_venus_hwrc();
	case NAMI_RT_FLAG_VENUS_RPMH_SOFT:
		return sweet_flag_venus_rpmh_soft();
	case NAMI_RT_FLAG_VENUS_HEVC:
		return sweet_flag_venus_hevc();
	case NAMI_RT_FLAG_UI90_BIT:
		return sweet_ui90_on((int)arg);
	default:
		return 0;
	}
#else
	if (flag_id == NAMI_RT_FLAG_UI90_BIT) {
		return (g_test_flags[flag_id] & arg) != 0u ? 1 : 0;
	}
	if (flag_id >= 1u && flag_id <= NAMI_RT_FLAG_VENUS_HEVC) {
		return (int)g_test_flags[flag_id];
	}
	return 0;
#endif
}

void
nami_rt_touch_state_get(struct nami_rt_touch_state *out)
{
	if (out == NULL) {
		return;
	}
#ifdef KERNEL
	out->touch_abs[0] = __atomic_load_n(&sweet_hid_touch_abs[0], __ATOMIC_RELAXED);
	out->touch_abs[1] = __atomic_load_n(&sweet_hid_touch_abs[1], __ATOMIC_RELAXED);
	out->swipe_abs    = __atomic_load_n(&sweet_hid_swipe_abs, __ATOMIC_RELAXED);
	out->touch_down   = __atomic_load_n(&sweet_hid_touch_down, __ATOMIC_RELAXED);
#else
	*out = g_test_touch;
#endif
}

#ifdef KERNEL

/* --------------------------------------------------------------------------
 * 2. Stall watchdog & MMIO breadcrumbs
 * -------------------------------------------------------------------------- */

void
nami_stall_ctl(uint32_t op, unsigned id, const char *where)
{
	switch (op) {
	case NAMI_STALL_OP_BEAT:
		sweet_stall_beat(id, where);
		break;
	case NAMI_STALL_OP_IDLE:
		sweet_stall_idle(id, where);
		break;
	case NAMI_STALL_OP_WHERE:
		if (id < SWEET_STALL_N) {
			sweet_stall_hb[id].where = where;
		}
		break;
	case NAMI_STALL_OP_START:
		sweet_stall_start();
		break;
	default:
		break;
	}
}

void
nami_mmio_trace(bool enter, const char *tag, uint64_t pa)
{
	if (enter) {
		sweet_mmio_enter(tag, pa);
	} else {
		sweet_mmio_exit();
	}
}

/* --------------------------------------------------------------------------
 * 3. Syssleep, CPU idle, CLPC, UI scheduler, & frame pacing
 * -------------------------------------------------------------------------- */

int64_t
nami_syssleep_ctl(uint32_t op, uint32_t arg)
{
	switch (op) {
	case NAMI_SYSSLEEP_MODE_GET:
		return (int64_t)sweet_syssleep_mode_get();
	case NAMI_SYSSLEEP_MODE_SET:
		return (int64_t)sweet_syssleep_mode_set((int)arg);
	case NAMI_SYSSLEEP_WAKE_GET:
		return (int64_t)(uint64_t)sweet_syssleep_wake_get();
	case NAMI_SYSSLEEP_WAKE_SET:
		return (int64_t)sweet_syssleep_wake_set(arg);
	case NAMI_SYSSLEEP_POLL_MS_GET:
		return (int64_t)sweet_syssleep_poll_ms_get();
	case NAMI_SYSSLEEP_POLL_MS_SET:
		return (int64_t)sweet_syssleep_poll_ms_set((int)arg);
	case NAMI_SYSSLEEP_ALARM_REL_GET:
		return (int64_t)(uint64_t)sweet_syssleep_alarm_rel_get();
	case NAMI_SYSSLEEP_ALARM_REL_SET:
		sweet_syssleep_set_alarm_rel(arg);
		return 0;
	case NAMI_SYSSLEEP_CLEAR_ALARM:
		sweet_syssleep_clear_alarm();
		return 0;
	case NAMI_SYSSLEEP_IDLE_MODE_GET:
		return (int64_t)sweet_idle_mode_get();
	case NAMI_SYSSLEEP_IDLE_MODE_SET:
		return (int64_t)sweet_idle_mode_set((int)arg);
	default:
		return -EINVAL;
	}
}

uint32_t
nami_syssleep_last_wake(uint32_t *sleep_no)
{
	return sweet_syssleep_last_wake(sleep_no);
}

void
nami_syssleep_format(uint32_t which, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	switch (which) {
	case NAMI_SYSSLEEP_FMT_STATS:
		sweet_syssleep_stats(buf, len);
		break;
	case NAMI_SYSSLEEP_FMT_LOG:
		sweet_syssleep_log(buf, len);
		break;
	case NAMI_SYSSLEEP_FMT_IDLE_STATS:
		sweet_idle_stats(buf, len);
		break;
	default:
		buf[0] = '\0';
		break;
	}
}

int
nami_clpc_ctl(uint32_t op, int arg0, int arg1)
{
	switch (op) {
	case NAMI_CLPC_OP_GET:
		return sweet_clpc_get(arg0);
	case NAMI_CLPC_OP_SET:
		return sweet_clpc_set(arg0, arg1);
	case NAMI_CLPC_OP_FREQ_ACTIVE:
		return sweet_clpc_freq_active();
	case NAMI_CLPC_OP_P_LOAD:
		return (int)sweet_clpc_p_load();
	default:
		return -EINVAL;
	}
}

uint32_t
nami_clpc_need_khz(unsigned dom, uint64_t now)
{
	return sweet_clpc_need_khz(dom, now);
}

int
nami_clpc_format(uint32_t which, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return 0;
	}
	if (which == 0u) {
		return sweet_clpc_report(buf, len);
	}
	if (which == 1u) {
		return sweet_edge_psets_report(buf, len);
	}
	buf[0] = '\0';
	return 0;
}

int64_t
nami_sched_ui_ctl(uint32_t op, int arg, const char *str)
{
	switch (op) {
	case NAMI_SCHED_UI_APPMAIN_SYNC:
		sweet_ui_appmain_sync(str);
		return 0;
	case NAMI_SCHED_UI_BIGCORE_LOG:
		sweet_ui_bigcore_log();
		return 0;
	case NAMI_SCHED_UI_REBAL_SET:
		return (int64_t)sweet_ui_rebal_set(arg, str);
	case NAMI_SCHED_UI_CPU_IDLE_ABS:
		return (int64_t)sweet_cpu_idle_abs(arg);
	default:
		return -EINVAL;
	}
}

uint64_t
nami_pace_ctl(uint32_t op, void *ptr)
{
	switch (op) {
	case NAMI_PACE_OP_ACC_READ:
		if (ptr != NULL) {
			sweet_pace_acc_read((uint64_t *)ptr);
		}
		return 0;
	case NAMI_PACE_OP_CUR_THREAD:
		if (ptr != NULL) {
			struct nami_pace_thread_info *ti = (struct nami_pace_thread_info *)ptr;
			sweet_pace_cur_thread(&ti->epoch, &ti->made, &ti->cpu, &ti->cls);
		}
		return 0;
	case NAMI_PACE_OP_SET_SB:
		return sweet_pace_set_sb((struct task *)ptr);
	case NAMI_PACE_OP_WAKE_READ:
		if (ptr != NULL) {
			struct nami_pace_wake_info *wi = (struct nami_pace_wake_info *)ptr;
			sweet_pace_wake_read(&wi->tick, &wi->on, &wi->cpu);
		}
		return 0;
	default:
		return 0;
	}
}

/* --------------------------------------------------------------------------
 * 4. VFS compat, kernel log, profiler, RTC, FairPlay, PM, wake, battery, bootfish
 * -------------------------------------------------------------------------- */

int
nami_vfs_op(uint32_t op, const char *path0, const char *path1, int mode)
{
	switch (op) {
	case NAMI_VFS_OP_MKDIR:
		return sweet_vfs_mkdir(path0, mode);
	case NAMI_VFS_OP_RENAME:
		return sweet_vfs_rename(path0, path1);
	case NAMI_VFS_OP_RMDIR:
		return sweet_vfs_rmdir(path0);
	case NAMI_VFS_OP_UNLINK:
		return sweet_vfs_unlink(path0);
	default:
		return EINVAL;
	}
}

uint64_t
nami_log_read(uint64_t *pos, char *out, uint32_t max)
{
	if (out == NULL) {
		return sweet_log_position();
	}
	return (uint64_t)sweet_log_copy(pos, out, max);
}

void
nami_prof_cmd(const char *s, const char *end)
{
	sweet_prof_cmd(s, end);
}

struct task *
nami_prof_find_task(const char *name, size_t len, int pid,
    int *pid_out, char *name_out, size_t name_len)
{
	return sweet_prof_find_task(name, len, pid, pid_out, name_out, name_len);
}

int
nami_rtc_seconds(uint32_t *secs)
{
	return sweet_rtc_seconds(secs);
}

int
nami_fp_load(bool try_only)
{
	if (try_only) {
		return sweet_fp_try_load();
	}
	sweet_fp_load();
	return 0;
}

int
nami_pm_event(uint32_t ev, int arg)
{
	switch (ev) {
	case NAMI_PM_NOTIFY_DISPLAY:
		sweet_pm_notify_display_changed(arg != 0);
		return 0;
	case NAMI_PM_NOTIFY_EXTERNAL:
		sweet_pm_notify_external_changed(arg);
		return 0;
	case NAMI_PM_REQUEST_SLEEP:
		return sweet_pm_request_sleep();
	case NAMI_PM_WAKE_STAGE:
		sweet_wake_stage(arg);
		return 0;
	case NAMI_PM_BATTERY_KICK:
		sweet_battery_kick();
		return 0;
	case NAMI_PM_BOOTFISH_STOP:
		sweet_bootfish_stop();
		return 0;
	default:
		return EINVAL;
	}
}

/* --------------------------------------------------------------------------
 * 5. HID, motion, sensors, SPU stats, IEEE754 milli helpers
 * -------------------------------------------------------------------------- */

void
nami_hid_key(int key, int down)
{
	sweet_hid_key(key, down);
}

void
nami_hid_touch(int finger, int down, int x, int y)
{
	sweet_hid_touch(finger, down, x, y);
}

int
nami_hid_sensor(const struct sweet_motion_sample *s)
{
	return sweet_hid_sensor(s);
}

void
nami_hid_sensor_batch(struct sweet_motion_batch *b)
{
	sweet_hid_sensor_batch(b);
}

int
nami_hid_sensor_ctl(uint32_t op, const char *name, int64_t i64, void *ptr, uint32_t arg)
{
	switch (op) {
	case NAMI_HID_SENSOR_WANT:
		sweet_hid_sensor_want((struct sweet_motion_want *)ptr);
		return 0;
	case NAMI_HID_SENSOR_KNOB:
		return sweet_hid_sensor_knob(name, i64);
	case NAMI_HID_SENSOR_ALS_CHANGED:
		sweet_hid_als_fix_changed();
		return 0;
	case NAMI_HID_SENSOR_SPU_STATS:
		sweet_spu_get_stats((struct sweet_spu_stats *)ptr);
		return 0;
	case NAMI_HID_SENSOR_DEVMOTION_WANT: {
		uint32_t *out = (uint32_t *)ptr;
		return sweet_hid_devmotion_want_ex(out ? &out[0] : NULL, out ? &out[1] : NULL);
	}
	case NAMI_HID_SENSOR_DEVMOTION_POST:
		sweet_hid_devmotion_post((uint64_t)i64, (const uint8_t *)ptr, arg);
		return 0;
	default:
		return -EINVAL;
	}
}

int64_t
nami_motion_ctl(uint32_t op, int arg0, uint32_t arg1)
{
	switch (op) {
	case NAMI_MOTION_OP_MASK:
		return (int64_t)(uint64_t)sweet_motion_mask();
	case NAMI_MOTION_OP_ROT:
		return (int64_t)sweet_motion_rot(arg0, arg1);
	case NAMI_MOTION_OP_FAKES_STOP:
		sweet_motion_fakes_stop();
		return 0;
	default:
		return -EINVAL;
	}
}

int64_t
nami_f32_to_milli(uint32_t u)
{
	return sweet_f32_to_milli(u);
}

uint32_t
nami_milli_to_f32(int64_t milli)
{
	return sweet_milli_to_f32(milli);
}

/* --------------------------------------------------------------------------
 * 6. Biometric kernel backend
 * -------------------------------------------------------------------------- */

void
nami_bio_kbackend_ctl(uint32_t op, int arg)
{
	switch (op) {
	case NAMI_BIO_KB_ATTACH:
		sweet_mesa_kbackend_attach();
		break;
	case NAMI_BIO_KB_DETACH:
		sweet_mesa_kbackend_detach();
		break;
	case NAMI_BIO_KB_WAKE:
		sweet_mesa_kbackend_wake();
		break;
	case NAMI_BIO_KB_DISPLAY:
		sweet_mesa_display(arg);
		break;
	default:
		break;
	}
}

int
nami_bio_kbackend_io(uint32_t op, struct nami_bio_kbackend_msg *msg)
{
	if (msg == NULL) {
		return EINVAL;
	}
	switch (op) {
	case NAMI_BIO_KB_IO_WAIT:
		return sweet_mesa_kbackend_wait(&msg->seq, &msg->cmd_or_subtype,
		    msg->buf, &msg->len, msg->cap, msg->timeout_ms);
	case NAMI_BIO_KB_IO_REPLY:
		return sweet_mesa_kbackend_reply(msg->seq, msg->status, msg->cbuf, msg->len);
	case NAMI_BIO_KB_IO_EVENT:
		return sweet_mesa_kbackend_event(msg->cmd_or_subtype, msg->cbuf, msg->len);
	default:
		return EINVAL;
	}
}

/* --------------------------------------------------------------------------
 * 7. Cellular ABP/PDP, voice device, BT bridge, NFC/BT/Net IOKit nubs
 * -------------------------------------------------------------------------- */

int
nami_abp_ctl(uint32_t op, bool flag, uint32_t u32, const char *str)
{
	switch (op) {
	case NAMI_ABP_OP_SET_READY:
		sweet_abp_set_ready(flag, str);
		return 0;
	case NAMI_ABP_OP_PUBLISH:
		return SweetABPPublish(flag, str);
	case NAMI_ABP_OP_BASEBAND_MSG:
		SweetABPBasebandMessage(u32);
		return 0;
	default:
		return EINVAL;
	}
}

int
nami_abp_deliver(unsigned pipe, uint32_t sess, const void *data, uint32_t len)
{
	return SweetABPDeliver(pipe, sess, data, len);
}

int
nami_pdp_input(uint32_t unit_or_mux, void *mbuf_ptr)
{
	return sweet_pdp_input(unit_or_mux, (mbuf_t)mbuf_ptr);
}

int
nami_pdp_ctl(uint32_t op, uint32_t u0, uint32_t u1, void *ptr)
{
	switch (op) {
	case NAMI_PDP_OP_LINK:
		return sweet_pdp_link(u0, (int)u1);
	case NAMI_PDP_OP_MUX_UNIT:
		return sweet_pdp_mux_unit(u0);
	case NAMI_PDP_OP_SET_MUX:
		return sweet_pdp_set_mux(u0, u1);
	case NAMI_PDP_OP_SET_OUTPUT:
		sweet_pdp_set_output((sweet_pdp_output_fn)ptr);
		return 0;
	default:
		return -EINVAL;
	}
}

void
nami_voicedev_call(bool up, uint32_t rate, int mode)
{
	sweet_voicedev_call(up, rate, mode);
}

void
nami_voicedev_dl(const int16_t *s, uint32_t n, uint64_t mach)
{
	sweet_voicedev_dl(s, n, mach);
}

void
nami_voicedev_ul(int16_t *out, uint32_t n)
{
	sweet_voicedev_ul(out, n);
}

uint32_t
nami_voicedev_rate_wanted(void)
{
	return sweet_voicedev_rate_wanted();
}

int
nami_btbridge_xfer(uint32_t op, uint8_t *buf, const uint8_t *cbuf, unsigned cap_or_len, unsigned *n_out)
{
	switch (op) {
	case NAMI_BTBRIDGE_KERNEL_ON:
		return sweet_btbridge_kernel_on() ? 1 : 0;
	case NAMI_BTBRIDGE_FROM_HOST:
		return sweet_btbridge_from_host(buf, cap_or_len, n_out);
	case NAMI_BTBRIDGE_TO_HOST:
		sweet_btbridge_to_host(cbuf, cap_or_len);
		return 0;
	default:
		return EINVAL;
	}
}

int
nami_nub_ctl(uint32_t op, bool flag, const char *str)
{
	switch (op) {
	case NAMI_NUB_NET_STACK_START:
		MiniIONetworkStackStart();
		return 0;
	case NAMI_NUB_BT_START:
		SweetBTNubStart();
		return 0;
	case NAMI_NUB_NFC_PUBLISH:
		return SweetNFCPublish(flag, str);
	default:
		return EINVAL;
	}
}

/* --------------------------------------------------------------------------
 * 8. Vendor-neutral audio sink/guard & WLAN net/STA/80211
 * -------------------------------------------------------------------------- */

void
nami_audio_set_sink(const char *name, nami_audio_sink_t sink)
{
	redwood_audio_set_sink(name, (redwood_audio_sink_t)sink);
}

bool
nami_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	return redwood_audio_volume(below, muted, generation);
}

int
nami_guard_ctl(uint32_t op, bool flag, uint32_t u32, uint64_t u64, void *ptr)
{
	switch (op) {
	case NAMI_GUARD_OP_CONFIGURE:
		redwood_guard_configure(flag, u32);
		return 0;
	case NAMI_GUARD_OP_ATTENUATION:
		redwood_guard_attenuation(u32);
		return 0;
	case NAMI_GUARD_OP_DECIBELS:
		return redwood_guard_decibels(u64);
	case NAMI_GUARD_OP_TAKE_REPORT:
		redwood_guard_take_report((struct redwood_guard_report *)ptr);
		return 0;
	default:
		return -EINVAL;
	}
}

void
nami_guard_process(int16_t *frames, uint32_t count)
{
	redwood_guard_process(frames, count);
}

int
nami_wlan_net_ctl(uint32_t op, bool flag, int arg, const char *str, const void *ptr)
{
	switch (op) {
	case NAMI_WLAN_NET_INIT:
		redwood_net_init();
		return 0;
	case NAMI_WLAN_NET_ATTACH:
		return redwood_net_attach((const struct redwood_net_link *)ptr) ? 1 : 0;
	case NAMI_WLAN_NET_LINK_STATE:
		redwood_net_link_state(flag);
		return 0;
	case NAMI_WLAN_AP_CREATE:
		return redwood_ap_net_create(str, (const uint8_t *)ptr);
	case NAMI_WLAN_AP_DELETE:
		redwood_ap_net_delete();
		return 0;
	case NAMI_WLAN_STA_ATTACH:
		redwood_sta_attach((const struct redwood_sta_ops *)ptr);
		return 0;
	case NAMI_WLAN_STA_LOST:
		redwood_sta_lost(arg);
		return 0;
	default:
		return -EINVAL;
	}
}

void
nami_wlan_net_input(bool is_ap, const uint8_t *frame, size_t length)
{
	if (is_ap) {
		redwood_ap_net_input(frame, length);
	} else {
		redwood_net_input(frame, length);
	}
}

int
nami_wlan_80211_ctl(uint32_t op, int a0, int a1, const void *ptr, uint32_t len)
{
	switch (op) {
	case NAMI_WLAN_80211_EVENT:
		redwood_apple80211_event((enum redwood_sta_event)a0, a1);
		return 0;
	case NAMI_WLAN_80211_AP_EVENT:
		redwood_apple80211_ap_event((uint32_t)a0, ptr, len);
		return 0;
	case NAMI_WLAN_80211_SIG:
		return redwood_apple80211_sig();
	case NAMI_WLAN_80211_SIGNAL:
		redwood_apple80211_signal(a0, (unsigned)a1);
		return 0;
	default:
		return -EINVAL;
	}
}

#endif /* KERNEL */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
