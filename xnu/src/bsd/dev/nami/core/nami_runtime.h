/*
 * NamiOS KPI ABI v2 consolidated runtime accessors & vendor-neutral shims (SYS-73).
 *
 * Replaces raw mutable exported globals (_sweet_ubwc_disp, _sweet_bl_nits,
 * _sweet_display_off, _sweet_pm_idle_flags, _sweet_wake_opt, etc.) and legacy
 * _sweet_* / _redwood_* / _Sweet* / _Mini* kernel hooks with a compact,
 * versioned, portable-kext-safe C interface.
 *
 * Legacy symbols remain defined in the base kernel (listed under `[deprecated]`
 * in tools/nami-core.exports) until KPI ABI v3 (SYS-79) so released KPI v2
 * `.kext` binaries continue linking unchanged.
 */
#ifndef _NAMI_RUNTIME_H_
#define _NAMI_RUNTIME_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations so portable kexts need no XNU private headers. */
struct task;
struct sweet_motion_sample;
struct sweet_motion_want;
struct sweet_motion_batch;
struct sweet_spu_stats;
struct redwood_net_link;
struct redwood_sta_ops;
struct redwood_guard_report;

/* --------------------------------------------------------------------------
 * 1. Mutable 32-bit / 64-bit runtime parameters (replaces raw exported globals)
 * -------------------------------------------------------------------------- */
enum nami_rt_param {
	NAMI_RT_DISPLAY_OFF        = 1,  /* volatile int sweet_display_off */
	NAMI_RT_PM_IDLE_FLAGS      = 2,  /* uint32_t sweet_pm_idle_flags */
	NAMI_RT_BL_NITS            = 3,  /* uint32_t sweet_bl_nits */
	NAMI_RT_BL_FIX             = 4,  /* uint32_t sweet_bl_fix */
	NAMI_RT_FB_SLEEP_BLANK     = 5,  /* uint32_t sweet_fb_sleep_blank */
	NAMI_RT_PACE_TRACE         = 6,  /* uint32_t sweet_pace_trace */
	NAMI_RT_UBWC_DISP          = 7,  /* int sweet_ubwc_disp */
	NAMI_RT_CONSOLE_MUTED      = 8,  /* int sweet_console_muted */
	NAMI_RT_FAST_ABSTIME       = 9,  /* int sweet_fast_abstime */
	NAMI_RT_DISPLAY_FIT_X      = 10, /* int sweet_display_fit_x */
	NAMI_RT_DISPLAY_FIT_Y      = 11, /* int sweet_display_fit_y */
	NAMI_RT_DISPLAY_FIT_W      = 12, /* int sweet_display_fit_w */
	NAMI_RT_DISPLAY_FIT_H      = 13, /* int sweet_display_fit_h */
	NAMI_RT_WAKE_OPT           = 14, /* uint32_t sweet_wake_opt */
	NAMI_RT_VSYNC_IDLE_MS      = 15, /* uint32_t sweet_vsync_idle_ms */
	NAMI_RT_VSYNC_IDLE_HELD    = 16, /* uint32_t sweet_vsync_idle_held */
	NAMI_RT_VSYNC_IDLE_PAUSES  = 17, /* uint32_t sweet_vsync_idle_pauses */
	NAMI_RT_VSYNC_IDLE_RESUMES = 18, /* uint32_t sweet_vsync_idle_resumes */
	NAMI_RT_PACE_SCHED         = 19, /* uint32_t sweet_pace_sched */
	NAMI_RT_DEFER_PBIND        = 20, /* int sweet_defer_pbind */
	NAMI_RT_UI_PBIND           = 21, /* int sweet_ui_pbind */
	NAMI_RT_UI_BIGCORE         = 22, /* int sweet_ui_bigcore */
	NAMI_RT_UI_APP_PULL_US     = 23, /* int sweet_ui_app_pull_us */
	NAMI_RT_UI_REBAL           = 24, /* int sweet_ui_rebal */
	NAMI_RT_EDGE_P_BUCKETS     = 25, /* int sweet_edge_p_buckets */
	NAMI_RT_EDGE_P_PIN         = 26, /* int sweet_edge_p_pin */
};

enum nami_rt_param64 {
	NAMI_RT64_PACE_TICK_ABS    = 1,  /* volatile uint64_t sweet_pace_tick_abs */
};

/* Read-only feature/boot-arg flags (replaces sweet_flag_venus_*, sweet_ui90_on). */
enum nami_rt_flag {
	NAMI_RT_FLAG_VENUS_ON        = 1,
	NAMI_RT_FLAG_VENUS_HWRC      = 2,
	NAMI_RT_FLAG_VENUS_RPMH_SOFT = 3,
	NAMI_RT_FLAG_VENUS_HEVC      = 4,
	NAMI_RT_FLAG_UI90_BIT        = 5, /* arg = bitmask */
};

struct nami_rt_touch_state {
	uint64_t touch_abs[2]; /* newest, previous */
	uint64_t swipe_abs;
	uint32_t touch_down;
};

uint32_t nami_rt_param_get(uint32_t key);
int      nami_rt_param_set(uint32_t key, uint32_t value);
uint32_t nami_rt_param_add(uint32_t key, int32_t delta);
uint64_t nami_rt_param64_get(uint32_t key);
int      nami_rt_param64_set(uint32_t key, uint64_t value);
int      nami_rt_flag_get(uint32_t flag_id, uint32_t arg);
void     nami_rt_touch_state_get(struct nami_rt_touch_state *out);

/* --------------------------------------------------------------------------
 * 2. Stall watchdog & MMIO breadcrumbs (replaces sweet_stall_*, sweet_mmio_*)
 * -------------------------------------------------------------------------- */
enum nami_stall_op {
	NAMI_STALL_OP_BEAT  = 1,
	NAMI_STALL_OP_IDLE  = 2,
	NAMI_STALL_OP_WHERE = 3,
	NAMI_STALL_OP_START = 4,
};

void nami_stall_ctl(uint32_t op, unsigned id, const char *where);
void nami_mmio_trace(bool enter, const char *tag, uint64_t pa);

/* --------------------------------------------------------------------------
 * 3. Syssleep, CPU idle, CLPC, UI scheduler, & frame pacing
 * -------------------------------------------------------------------------- */
enum nami_syssleep_op {
	NAMI_SYSSLEEP_MODE_GET      = 1,
	NAMI_SYSSLEEP_MODE_SET      = 2,
	NAMI_SYSSLEEP_WAKE_GET      = 3,
	NAMI_SYSSLEEP_WAKE_SET      = 4,
	NAMI_SYSSLEEP_POLL_MS_GET   = 5,
	NAMI_SYSSLEEP_POLL_MS_SET   = 6,
	NAMI_SYSSLEEP_ALARM_REL_GET = 7,
	NAMI_SYSSLEEP_ALARM_REL_SET = 8,
	NAMI_SYSSLEEP_CLEAR_ALARM   = 9,
	NAMI_SYSSLEEP_IDLE_MODE_GET = 10,
	NAMI_SYSSLEEP_IDLE_MODE_SET = 11,
};

enum nami_syssleep_fmt {
	NAMI_SYSSLEEP_FMT_STATS      = 1,
	NAMI_SYSSLEEP_FMT_LOG        = 2,
	NAMI_SYSSLEEP_FMT_IDLE_STATS = 3,
};

int64_t  nami_syssleep_ctl(uint32_t op, uint32_t arg);
uint32_t nami_syssleep_last_wake(uint32_t *sleep_no);
void     nami_syssleep_format(uint32_t which, char *buf, size_t len);

enum nami_clpc_op {
	NAMI_CLPC_OP_GET         = 1, /* arg0 = which */
	NAMI_CLPC_OP_SET         = 2, /* arg0 = which, arg1 = value */
	NAMI_CLPC_OP_FREQ_ACTIVE = 3,
	NAMI_CLPC_OP_P_LOAD      = 4,
};

int      nami_clpc_ctl(uint32_t op, int arg0, int arg1);
uint32_t nami_clpc_need_khz(unsigned dom, uint64_t now);
int      nami_clpc_format(uint32_t which, char *buf, size_t len); /* 0 = clpc_report, 1 = edge_psets */

enum nami_sched_ui_op {
	NAMI_SCHED_UI_APPMAIN_SYNC = 1, /* str = why */
	NAMI_SCHED_UI_BIGCORE_LOG  = 2,
	NAMI_SCHED_UI_REBAL_SET    = 3, /* arg = value, str = why */
	NAMI_SCHED_UI_CPU_IDLE_ABS = 4, /* arg = cpu */
};

int64_t  nami_sched_ui_ctl(uint32_t op, int arg, const char *str);

enum nami_pace_op {
	NAMI_PACE_OP_ACC_READ   = 1, /* ptr = uint64_t out[15] */
	NAMI_PACE_OP_CUR_THREAD = 2, /* ptr = struct nami_pace_thread_info * */
	NAMI_PACE_OP_SET_SB     = 3, /* ptr = struct task * (returns uint64_t) */
	NAMI_PACE_OP_WAKE_READ  = 4, /* ptr = struct nami_pace_wake_info * */
};

struct nami_pace_thread_info {
	uint64_t epoch;
	uint64_t made;
	uint32_t cpu;
	uint32_t cls;
};

struct nami_pace_wake_info {
	uint64_t tick;
	uint64_t on;
	uint32_t cpu;
};

uint64_t nami_pace_ctl(uint32_t op, void *ptr);

/* --------------------------------------------------------------------------
 * 4. VFS compat, kernel log, profiler, RTC, FairPlay, PM, wake, battery, bootfish
 * -------------------------------------------------------------------------- */
enum nami_vfs_op_kind {
	NAMI_VFS_OP_MKDIR  = 1, /* path0, mode */
	NAMI_VFS_OP_RENAME = 2, /* path0 = from, path1 = to */
	NAMI_VFS_OP_RMDIR  = 3, /* path0 */
	NAMI_VFS_OP_UNLINK = 4, /* path0 */
};

int      nami_vfs_op(uint32_t op, const char *path0, const char *path1, int mode);
uint64_t nami_log_read(uint64_t *pos, char *out, uint32_t max); /* out==NULL => position */
void     nami_prof_cmd(const char *s, const char *end);
struct task *nami_prof_find_task(const char *name, size_t len, int pid,
    int *pid_out, char *name_out, size_t name_len);
int      nami_rtc_seconds(uint32_t *secs);
int      nami_fp_load(bool try_only);

enum nami_pm_event {
	NAMI_PM_NOTIFY_DISPLAY  = 1, /* arg = off (0/1) */
	NAMI_PM_NOTIFY_EXTERNAL = 2, /* arg = external */
	NAMI_PM_REQUEST_SLEEP   = 3,
	NAMI_PM_WAKE_STAGE      = 4, /* arg = stage */
	NAMI_PM_BATTERY_KICK    = 5,
	NAMI_PM_BOOTFISH_STOP   = 6,
};

int      nami_pm_event(uint32_t ev, int arg);

/* --------------------------------------------------------------------------
 * 5. HID, motion, sensors, SPU stats, IEEE754 milli helpers
 * -------------------------------------------------------------------------- */
void     nami_hid_key(int key, int down);
void     nami_hid_touch(int finger, int down, int x, int y);
int      nami_hid_sensor(const struct sweet_motion_sample *s);
void     nami_hid_sensor_batch(struct sweet_motion_batch *b);

enum nami_hid_sensor_op {
	NAMI_HID_SENSOR_WANT        = 1, /* ptr = struct sweet_motion_want * */
	NAMI_HID_SENSOR_KNOB        = 2, /* name = knob, i64 = value */
	NAMI_HID_SENSOR_ALS_CHANGED = 3,
	NAMI_HID_SENSOR_SPU_STATS   = 4, /* ptr = struct sweet_spu_stats * */
	NAMI_HID_SENSOR_DEVMOTION_WANT = 5, /* ptr = uint32_t out[2] (interval, batch) */
	NAMI_HID_SENSOR_DEVMOTION_POST = 6, /* i64 = ts, ptr = data, arg = len */
};

int      nami_hid_sensor_ctl(uint32_t op, const char *name, int64_t i64, void *ptr, uint32_t arg);

enum nami_motion_op {
	NAMI_MOTION_OP_MASK       = 1,
	NAMI_MOTION_OP_ROT        = 2, /* arg0 = orient, arg1 = secs */
	NAMI_MOTION_OP_FAKES_STOP = 3,
};

int64_t  nami_motion_ctl(uint32_t op, int arg0, uint32_t arg1);
int64_t  nami_f32_to_milli(uint32_t u);
uint32_t nami_milli_to_f32(int64_t milli);

/* --------------------------------------------------------------------------
 * 6. Biometric kernel backend (replaces sweet_mesa_*)
 * -------------------------------------------------------------------------- */
enum nami_bio_kbackend_op {
	NAMI_BIO_KB_ATTACH  = 1,
	NAMI_BIO_KB_DETACH  = 2,
	NAMI_BIO_KB_WAKE    = 3,
	NAMI_BIO_KB_DISPLAY = 4, /* arg = off (0/1) */
};

enum nami_bio_kbackend_io_op {
	NAMI_BIO_KB_IO_WAIT  = 1,
	NAMI_BIO_KB_IO_REPLY = 2,
	NAMI_BIO_KB_IO_EVENT = 3,
};

struct nami_bio_kbackend_msg {
	uint32_t       seq;
	uint32_t       cmd_or_subtype;
	int32_t        status;
	uint32_t       len;
	uint32_t       cap;
	uint32_t       timeout_ms;
	uint8_t       *buf;
	const uint8_t *cbuf;
};

void     nami_bio_kbackend_ctl(uint32_t op, int arg);
int      nami_bio_kbackend_io(uint32_t op, struct nami_bio_kbackend_msg *msg);

/* --------------------------------------------------------------------------
 * 7. Cellular ABP/PDP, voice device, BT bridge, NFC/BT/Net IOKit nubs
 * -------------------------------------------------------------------------- */
enum nami_abp_op {
	NAMI_ABP_OP_SET_READY    = 1, /* flag = v, str = why */
	NAMI_ABP_OP_PUBLISH      = 2, /* flag = on, str = why */
	NAMI_ABP_OP_BASEBAND_MSG = 3, /* u32 = code */
};

int      nami_abp_ctl(uint32_t op, bool flag, uint32_t u32, const char *str);
int      nami_abp_deliver(unsigned pipe, uint32_t sess, const void *data, uint32_t len);

enum nami_pdp_op {
	NAMI_PDP_OP_LINK       = 1, /* u0 = unit, u1 = up */
	NAMI_PDP_OP_MUX_UNIT   = 2, /* u0 = mux */
	NAMI_PDP_OP_SET_MUX    = 3, /* u0 = unit, u1 = mux */
	NAMI_PDP_OP_SET_OUTPUT = 4, /* ptr = sweet_pdp_output_fn */
};

int      nami_pdp_input(uint32_t unit_or_mux, void *mbuf_ptr);
int      nami_pdp_ctl(uint32_t op, uint32_t u0, uint32_t u1, void *ptr);

void     nami_voicedev_call(bool up, uint32_t rate, int mode);
void     nami_voicedev_dl(const int16_t *s, uint32_t n, uint64_t mach);
void     nami_voicedev_ul(int16_t *out, uint32_t n);
uint32_t nami_voicedev_rate_wanted(void);

enum nami_btbridge_op {
	NAMI_BTBRIDGE_KERNEL_ON = 1,
	NAMI_BTBRIDGE_FROM_HOST = 2, /* buf = out, cap, *n_out */
	NAMI_BTBRIDGE_TO_HOST   = 3, /* cbuf = in, len */
};

int      nami_btbridge_xfer(uint32_t op, uint8_t *buf, const uint8_t *cbuf, unsigned cap_or_len, unsigned *n_out);

enum nami_nub_op {
	NAMI_NUB_NET_STACK_START = 1,
	NAMI_NUB_BT_START        = 2,
	NAMI_NUB_NFC_PUBLISH     = 3, /* flag = on, str = why */
};

int      nami_nub_ctl(uint32_t op, bool flag, const char *str);

/* --------------------------------------------------------------------------
 * 8. Vendor-neutral audio sink/guard & WLAN net/STA/80211 (replaces redwood_*)
 * -------------------------------------------------------------------------- */
typedef uint32_t (*nami_audio_sink_t)(const int16_t *frames, uint32_t count);

void     nami_audio_set_sink(const char *name, nami_audio_sink_t sink);
bool     nami_audio_volume(uint32_t *below, bool *muted, uint32_t *generation);

enum nami_guard_op {
	NAMI_GUARD_OP_CONFIGURE   = 1, /* flag = hpf, u32 = gain */
	NAMI_GUARD_OP_ATTENUATION = 2, /* u32 = below */
	NAMI_GUARD_OP_DECIBELS    = 3, /* u64 = ratio -> returns tenths dB */
	NAMI_GUARD_OP_TAKE_REPORT = 4, /* ptr = struct redwood_guard_report * */
};

int      nami_guard_ctl(uint32_t op, bool flag, uint32_t u32, uint64_t u64, void *ptr);
void     nami_guard_process(int16_t *frames, uint32_t count);

enum nami_wlan_net_op {
	NAMI_WLAN_NET_INIT       = 1,
	NAMI_WLAN_NET_ATTACH     = 2, /* ptr = const struct redwood_net_link * */
	NAMI_WLAN_NET_LINK_STATE = 3, /* flag = up */
	NAMI_WLAN_AP_CREATE      = 4, /* str = ifname, ptr = const uint8_t mac[6] */
	NAMI_WLAN_AP_DELETE      = 5,
	NAMI_WLAN_STA_ATTACH     = 6, /* ptr = const struct redwood_sta_ops * */
	NAMI_WLAN_STA_LOST       = 7, /* arg = error */
};

int      nami_wlan_net_ctl(uint32_t op, bool flag, int arg, const char *str, const void *ptr);
void     nami_wlan_net_input(bool is_ap, const uint8_t *frame, size_t length);

enum nami_wlan_80211_op {
	NAMI_WLAN_80211_EVENT    = 1, /* a0 = event, a1 = status */
	NAMI_WLAN_80211_AP_EVENT = 2, /* a0 = code, ptr = data, len = length */
	NAMI_WLAN_80211_SIG      = 3, /* returns sig mask */
	NAMI_WLAN_80211_SIGNAL   = 4, /* a0 = rssi, a1 = tx_rate */
};

int      nami_wlan_80211_ctl(uint32_t op, int a0, int a1, const void *ptr, uint32_t len);

#ifndef KERNEL
void     nami_runtime_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_RUNTIME_H_ */
