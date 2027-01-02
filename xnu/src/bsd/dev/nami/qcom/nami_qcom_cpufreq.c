/*
 * redfin (SM7250 "lito") CPU frequency: the cpufreq-hw (EPSS-less "OSM
 * firmware") block keeps a frequency table per domain and takes a desired
 * table index per domain; voltage (CPR) and the hardware thermal limiter
 * (LMh) stay in hardware. Linux: drivers/cpufreq/qcom-cpufreq-hw.c (redbull),
 * bases from the live DT qcom,cpufreq-hw node:
 *
 *   domain 0 silver CPUs 0-5 0x18323000  qcom,freq-domain <3 0 6>
 *   domain 1 gold   CPU 6    0x18325800  qcom,freq-domain <3 1 2>
 *   domain 2 prime  CPU 7    0x18327800  qcom,freq-domain <3 2 2>
 *
 * Registers: 0x000 enable (bit 0), 0x110 + 32*i LUT row (31:30 source,
 * 18:16 core count, 7:0 L, f = L * 19.2 MHz), 0x114 + 32*i voltage, 0x920
 * perf state (the index we ask for), 0x9c0 cycle counter (DT
 * qcom,no-accumulative-counter: one counter per domain).
 * LMh (limits-dcvs 0x18358800 silver, 0x18350800 gold+prime): +0x704 is the
 * hardware's current frequency ceiling (bits 9:0 * 19.2 MHz).
 *
 * Boot-arg flamecpufreq: 0 leave as is, 1 (default) highest all-core
 * frequency (the old rule: rows with fewer cores than the domain are boost
 * rows), 2 the DVFS governor (0963), N > 2 the highest entry at or below N MHz.
 * 0961: every 5 s (called from sweet_thermal.c) one "SWEET CPUFREQ:" line with
 * per-CPU busy %, the perf-state readback, the cycle-counter MHz and the LMh
 * ceiling; "w freq DOM IDX" writes one domain (bsd/dev/sweet_thermal.c).
 *
 * 0963: flamecpufreq=2 runs a DVFS governor instead of pinning: every 30 ms
 * (w gov 1 MS: 10-200) per domain, utilisation = the busiest CPU's busy share
 * of the tick; target = current frequency * util / 80 % (doubled when util
 * >= 95 %, so a saturated core ramps in a few ticks); the lowest valid row
 * at or above it (skip and boost rows are never chosen). Up at once, down only
 * after 3 ticks in a row want lower (then the highest of those wishes).
 * Floors: silver the lowest row >= 1.1 GHz, gold/prime their lowest row. Only
 * the perf-state register is written (no RPMh). "w gov 0" stops it (clocks stay
 * where they are), "w gov 1" starts it; "w freq" takes that domain out of the
 * governor until the next "w gov 1".
 *
 * 0964: sweet_cpufreq_cap() (from the thermal policy in sweet_thermal.c) puts a
 * ceiling on a domain, in every mode.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <mach/mach_time.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <sys/sysctl.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_stall.h"                /* 1311 */
#include "nami_kpi.h"
#include "nami_qcom_soc.h"

#include "nami_runtime.h"
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
int sweet_cpufreq_gov(int on, unsigned period_ms);
void sweet_cpufreq_manual(unsigned dom);
int sweet_cpufreq_cap(unsigned dom, uint32_t max_khz);
int sweet_cpufreq_bcl_cap(unsigned dom, uint32_t max_khz);
void sweet_cpufreq_init(void);
void sweet_cpufreq_log(void);
int sweet_cpufreq_set(unsigned dom, unsigned idx, const char *why);
void sweet_cpufreq_table_log(unsigned dom);

#define CF_ENABLE       0x000u
#define CF_LUT          0x110u          /* + 32 * index */
#define CF_VOLT         0x114u
#define CF_ROW          32u
#define CF_ROWS         40u
#define CF_PERF         0x920u
#define CF_CYCLES       0x9c0u
#define CF_XO_KHZ       19200u
#define LMH_REQ         0x704u
#define CF_MAX_DOM      4u
#define CF_MAX_CPU      16u

struct cf_dom {
	const char *name;
	uint64_t pa;
	unsigned first, ncpu;
	uint32_t cpu_mask;
	unsigned old_cores;     /* the pre-0961 boost rule (kept for flamecpufreq=1) */
	unsigned max_cores;     /* DT qcom,freq-domain third cell, as Linux */
	uint64_t lmh_pa;
	vm_offset_t base, lmh;
	unsigned n;             /* table rows */
	uint32_t khz[CF_ROWS];
	uint8_t cc[CF_ROWS];
	int skip;               /* Linux "skip" row (core count == max - 1, last one), -1 none */
	unsigned boot_idx;      /* what ABL left */
	unsigned req;           /* last index written (or boot_idx) */
	uint32_t cyc_prev;
	uint64_t cyc_t;
	/* 0963 governor */
	uint8_t ch[CF_ROWS];    /* choosable rows (valid, not the skip row), ascending frequency */
	unsigned nch;
	unsigned floor_pos;     /* position in ch[] */
	unsigned down, wish;    /* consecutive "lower" ticks, highest lower wish (position) */
	bool manual;            /* "w freq" took it out of the governor */
	unsigned changes;
	/* 0964 thermal cap + PWR-10 BCL cap (effective ceiling = min of non-zero caps) */
	uint32_t cap_khz;       /* 0 = none (thermal) */
	uint32_t bcl_cap_khz;   /* 0 = none (PM7250B BCL) */
	bool capped;            /* not governed: req was lowered from pin */
	unsigned pin;           /* the index before the cap */
	/* 0970 big-core policy */
	uint64_t last_up;       /* when the request last went up (the down hold runs from there) */
	uint32_t at_ms[CF_ROWS]; /* time at each row in this log window */
};

static struct cf_dom cf[CF_MAX_DOM];
static unsigned cf_ndom;
static unsigned cf_ncpu;
static int8_t cf_cpu_to_dom[CF_MAX_CPU];
static bool cf_ready;
static volatile int cf_gov_on;
static unsigned cf_gov_ms = 30;
static bool cf_gov_thread;
/* wake_opt via nami_runtime.h */
static volatile bool cf_gov_slow;       /* 1310: the governor is on its 100 ms idle tick */
static int cf_gov_chan;

/*
 * 0970: gold and prime under the governor, when on (boot-arg sweetgov=XXYY, or "w boost 1"; default off = the
 * 0963 rule for every domain). Up at least one step when a core is >= XX % busy (default 40), proportionally
 * further; straight to the top at >= YY % (default 60). Down one step a tick, only XX-10 % or less busy and 100 ms
 * after the last step up. Boost: a touch (down or move, SweetHID) or SwapEnds less than 50 ms apart
 * (SweetFramebuffer) hold both at >= sweetboost=MHZ (default 1800, 0 = none) for sweetboostms=MS (default 200)
 * after the last one. The thermal caps (0964) stay the ceiling. "SWEET GOV:" every 5 s that saw a boost.
 */
static volatile int cf_boost_on;
static unsigned cf_up = 40, cf_jump = 60, cf_boost_ms = 200;
static uint32_t cf_boost_khz = 1800000;
static volatile uint64_t cf_boost_until;
static uint32_t cf_boosts, cf_caphits;
static uint64_t cf_log_t;
static bool cf_boost_seen;

#define NAMI_CPUFREQ_BOOST_TOUCH    0
#define NAMI_CPUFREQ_BOOST_FRAME    1
#define NAMI_CPUFREQ_BOOST_COPY     2
#define NAMI_CPUFREQ_BOOST_GPU_CLPC 3  /* GPU-54 G4.4: bounded GPU burst -> CPU+L3 boost (nami.gpu.clpc_hint=1) */
#define NAMI_CPUFREQ_BOOST_GPU_L3   4  /* GPU-54 Perf #13: bounded GPU burst -> L3 boost only (clpc_hint=0) */

struct cf_l3_state {
	bool        ready;
	uint64_t    pa;
	vm_offset_t base;
	unsigned    n;                  /* LUT rows */
	uint32_t    khz[CF_ROWS];
	uint8_t     ch[CF_ROWS];        /* valid ascending rows */
	unsigned    nch;
	unsigned    boot_idx;           /* ABL baseline row */
	unsigned    req;                /* last requested row */
	bool        boosted;            /* currently above boot_idx */
	unsigned    down_ticks;         /* consecutive quiet ticks before dropping */
	uint32_t    cyc_prev;
	uint64_t    cyc_t;
	uint32_t    cyc_mhz;
	bool        cyc_valid;
	uint64_t    state_t;            /* accounting epoch for active_ms / idle_ms */
	uint64_t    active_ms;
	uint64_t    idle_ms;
	uint64_t    boost_cnt;
};

static struct cf_l3_state cf_l3;
static volatile int cf_l3_boost = 1;            /* Perf #13: 0=off/baseline, 1=dynamic, 2=pin max */
static volatile uint64_t cf_l3_ui_until;
static volatile uint64_t cf_l3_gpu_until;

/* display_off via nami_runtime.h */

#include "nami_gpu.h"
void sweet_cpufreq_boost(int why);
void
sweet_cpufreq_boost(int why)
{
	uint64_t now = mach_absolute_time(), d;
	nanoseconds_to_absolutetime((uint64_t)cf_boost_ms * NSEC_PER_MSEC, &d);

	if (why == NAMI_CPUFREQ_BOOST_GPU_L3) {
		__atomic_store_n(&cf_l3_gpu_until, now + d, __ATOMIC_RELEASE);
		if (cf_l3.ready && __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED) == 1 &&
		    !cf_l3.boosted && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && cf_gov_on) {
			cf_gov_slow = false;
			thread_wakeup((event_t)&cf_gov_chan);
		}
		return;
	}
	if (why == NAMI_CPUFREQ_BOOST_GPU_CLPC) {
		__atomic_store_n(&cf_l3_gpu_until, now + d, __ATOMIC_RELEASE);
		bool wake = false;
		if (cf_l3.ready && __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED) == 1 &&
		    !cf_l3.boosted && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
			wake = true;
		}
		if (cf_boost_on && cf_ready && cf_boost_khz != 0 && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
			bool was = now < cf_boost_until;
			if (now + d > cf_boost_until) {
				cf_boost_until = now + d;
			}
			if (!was) {
				cf_boosts++;
				wake = true;
			}
		}
		if (wake && cf_gov_on) {
			cf_gov_slow = false;
			thread_wakeup((event_t)&cf_gov_chan);
		}
		return;
	}

	nami_gpu_dcvs_boost(why);      /* 1036: the GPU governor takes the same touch / frames-flowing hints */
	__atomic_store_n(&cf_l3_ui_until, now + d, __ATOMIC_RELEASE);
	bool wake_l3 = (cf_l3.ready && __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED) == 1 &&
	    !cf_l3.boosted && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF));
	if (!cf_boost_on || !cf_ready || cf_boost_khz == 0) {
		if (wake_l3 && cf_gov_on) {
			cf_gov_slow = false;
			thread_wakeup((event_t)&cf_gov_chan);
		}
		return;
	}
	bool was = now < cf_boost_until;
	if (now + d > cf_boost_until) {
		cf_boost_until = now + d;
	}
	if (!was || wake_l3) {
		if (!was) {
			cf_boosts++;
		}
		cf_gov_slow = false;
		thread_wakeup((event_t)&cf_gov_chan);   /* the governor acts now, not at its next tick */
	}
}

/*
 * 1037: kern.sweet_gov_framehold PCT (0..100, default 0 = off): after each SwapEnd (SweetFramebuffer swap()) the
 * governor keeps every domain at >= PCT % of its top frequency (the lowest choosable row at or above) for 300 ms,
 * on both the 0963 rule and 0970's gold/prime policy; 0964's caps stay the ceiling. UniXNU sheng-cpufreq=4 holds
 * >= 60 %. Counted in the SWEET GOV 5s line as "hold N" (ticks with the hold raising a domain).
 */
static int cf_framehold = 95;
static volatile uint64_t cf_frame_until;
static uint32_t cf_hold_ticks;

void sweet_cpufreq_frame(void);
void
sweet_cpufreq_frame(void)
{
	if (__improbable(cf_gov_slow)) {
		cf_gov_slow = false;
		thread_wakeup((event_t)&cf_gov_chan);   /* 1310: frames: off the 100 ms idle tick now */
	}
	if (cf_framehold <= 0 || !cf_ready) {
		return;
	}
	uint64_t now = mach_absolute_time(), d;
	nanoseconds_to_absolutetime(300 * NSEC_PER_MSEC, &d);
	bool was = now < cf_frame_until;
	cf_frame_until = now + d;
	if (!was) {
		thread_wakeup((event_t)&cf_gov_chan);   /* up now, not at the next 30 ms tick */
	}
}

/* 1182: for SweetCLPC (osfmk/platform/nami/sweet_clpc.c) */
uint32_t sweet_cpufreq_cur_khz(unsigned dom);
uint32_t
sweet_cpufreq_cur_khz(unsigned dom)
{
	if (!cf_ready || dom >= cf_ndom || !cf[dom].base || cf[dom].req >= cf[dom].n) {
		return 0;
	}
	return cf[dom].khz[cf[dom].req];
}

unsigned sweet_cpufreq_ndom(void);
unsigned
sweet_cpufreq_ndom(void)
{
	return cf_ndom;
}

int sweet_cpufreq_cpu_dom(unsigned cpu);
int
sweet_cpufreq_cpu_dom(unsigned cpu)
{
	if (!cf_ready || cpu >= cf_ncpu) {
		return -1;
	}
	return cf_cpu_to_dom[cpu];
}

uint32_t sweet_cpufreq_cap_khz(unsigned dom);
static uint32_t
cf_eff_cap_khz(const struct cf_dom *d)
{
	uint32_t cap = d->cap_khz;
	if (d->bcl_cap_khz && (!cap || d->bcl_cap_khz < cap)) {
		cap = d->bcl_cap_khz;
	}
	return cap;
}

uint32_t
sweet_cpufreq_cap_khz(unsigned dom)
{
	return (cf_ready && dom < cf_ndom) ? cf_eff_cap_khz(&cf[dom]) : 0;
}

void sweet_cpufreq_kick(void);
void
sweet_cpufreq_kick(void)
{
	if (cf_ready && cf_gov_on) {
		thread_wakeup((event_t)&cf_gov_chan);   /* the governor acts now, not at its next tick */
	}
}

static int
sysctl_sweet_gov_framehold(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, cf_framehold, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 100) {
		return EINVAL;
	}
	cf_framehold = value;
	cf_frame_until = 0;
	printf("SWEET GOV: frame hold %d %% of top for 300 ms after each SwapEnd%s\n", value,
	    cf_gov_on ? "" : " (the governor is off: flamecpufreq=2 / w gov 1)");
	return 0;
}

/*
 * 1041: kern.sweet_ui_bigcore MASK (osfmk/kern/sched_prim.c, choose_processor; 1046: default 1, was 0): 1 threads named
 * com.apple.coreanimation.display* (backboardd's CA display thread), 2 com.apple.coreanimation.render-server*: an idle
 * big core (CPU6/7, sweetbig order), else preempt the big core running the lowest priority below theirs, else the
 * normal choice (never waits). 1121: 32 also tags threads named hakios.metal.defer* (hakios-metal HM_DEFER) as display class.
 * 1164 (interim until AMP): 64 app main class: the main thread of SpringBoard and of the foreground app (darwin role
 * TASK_FOREGROUND_APPLICATION); setting / clearing the bit tags / untags all tasks at once. Line SWEET UI: bigcore 5s every 5 s while tagged threads run (also with 0: baseline).
 */
/* ui_bigcore & ui_appmain_sync via nami_runtime.h */
static int
sysctl_sweet_ui_bigcore(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_rt_param_get(NAMI_RT_UI_BIGCORE), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1023) {
		return EINVAL;
	}
	int old = (int)nami_rt_param_get(NAMI_RT_UI_BIGCORE);
	(void)nami_rt_param_set(NAMI_RT_UI_BIGCORE, (uint32_t)value);
	printf("SWEET UI: bigcore %d (1041: 1 CA display threads, 2 render-server threads on CPU6/7: idle, else preempt lower; "
	    "1106: 4 display gold / render-server prime first, 8 no preempting the other class, 16 preempt equal priority; "
	    "1121: 32 hakios.metal.defer* threads named from now on are display class; "
	    "1164: 64 main thread of SpringBoard / the foreground app, after display, before render-server; "
	    "GPU-09: 128 app main = SpringBoard only, not every darwin-role-foreground task; "
	    "DSP-04: 256 idle-only app main; DSP-06: 512 subordinate app main: idle + untagged preempt + Tier-2 pull, always yields to display/rs)\n",
	    value);
	if ((old ^ value) & (64 | 128)) {
		(void)nami_sched_ui_ctl(NAMI_SCHED_UI_APPMAIN_SYNC, 0, "sysctl");      /* 1164: after the store */
	}
	return 0;
}

/*
 * 1163, interim until native AMP/Edge scheduling; remove with the AMP topology work: kern.sweet_ui_rebal MASK
 * (osfmk/kern/sched_prim.c; boot-arg sweetuirebal=N; default 0 = as before): 1 hold a tagged CA thread (class on in
 * kern.sweet_ui_bigcore) on the idle big core choose_processor gave it (soft bind for one enqueue), 2 pull a tagged
 * thread off an A55 when CPU6/7 is about to idle. Line SWEET UI: rebal 5s every 5 s while not 0.
 */
/* KRN-07: Edge scheduler via nami_runtime.h */
static int
sysctl_sweet_edge_p_buckets(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)nami_rt_param_get(NAMI_RT_EDGE_P_BUCKETS), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) {
		return err;
	}
	if ((v & ~0x3f) != 0) {
		return EINVAL;
	}
	(void)nami_rt_param_set(NAMI_RT_EDGE_P_BUCKETS, (uint32_t)v);
	return 0;
}
static int
sysctl_sweet_edge_p_pin(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)nami_rt_param_get(NAMI_RT_EDGE_P_PIN), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) {
		return err;
	}
	if ((v & ~0xf) != 0) {
		return EINVAL;
	}
	(void)nami_rt_param_set(NAMI_RT_EDGE_P_PIN, (uint32_t)v);
	(void)nami_sched_ui_ctl(NAMI_SCHED_UI_APPMAIN_SYNC, 0, "ppin");
	return 0;
}
static int
sysctl_sweet_edge_psets(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char s[384];
	int n = nami_clpc_format(1, s, sizeof(s));
	return SYSCTL_OUT(req, s, (size_t)MIN(MAX(n, 0), (int)sizeof(s) - 1) + 1);
}
/* KRN-07 SweetCLPC via nami_runtime.h */
static int
sysctl_sweet_clpc(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg2)
	int which = (int)(uintptr_t)arg1;
	int v = nami_clpc_ctl(NAMI_CLPC_OP_GET, which, 0), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) {
		return err;
	}
	return nami_clpc_ctl(NAMI_CLPC_OP_SET, which, v) == 0 ? 0 : EINVAL;
}
static int
sysctl_sweet_clpc_stats(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char s[512];
	int n = nami_clpc_format(0, s, sizeof(s));
	return SYSCTL_OUT(req, s, (size_t)MIN(MAX(n, 0), (int)sizeof(s) - 1) + 1);
}
static int
sysctl_sweet_ui_rebal(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_rt_param_get(NAMI_RT_UI_REBAL), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return nami_sched_ui_ctl(NAMI_SCHED_UI_REBAL_SET, value, "sysctl") == 0 ? 0 : EINVAL;
}

static int
sysctl_sweet_ui_app_pull_us(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_rt_param_get(NAMI_RT_UI_APP_PULL_US), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 50000) {
		return EINVAL;
	}
	(void)nami_rt_param_set(NAMI_RT_UI_APP_PULL_US, (uint32_t)value);
	printf("SWEET UI: app_pull_us %d (DSP-06: min A55 runtime us for Tier-2 subordinate appmain pull; 0 off)\n", value);
	return 0;
}

static uint32_t cf_silver_floor_khz = 576000u;
static uint32_t cf_silver_sleep_khz = 300000u;

void sweet_cpufreq_display_changed(void);
void
sweet_cpufreq_display_changed(void)
{
	if (!nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
		thread_wakeup(&cf_gov_chan);
	}
	nami_gpu_bus_pm_tick();
}

static int
sysctl_sweet_silver_floor(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)cf_silver_floor_khz, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 300000 || val > 1804800) {
		return EINVAL;
	}
	cf_silver_floor_khz = (uint32_t)val;
	thread_wakeup(&cf_gov_chan);
	return 0;
}

static int
sysctl_sweet_silver_sleep(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)cf_silver_sleep_khz, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 300000 || val > 1804800) {
		return EINVAL;
	}
	cf_silver_sleep_khz = (uint32_t)val;
	thread_wakeup(&cf_gov_chan);
	return 0;
}

static int
sysctl_sweet_idle(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)nami_syssleep_ctl(NAMI_SYSSLEEP_IDLE_MODE_GET, 0), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	int rc = (int)nami_syssleep_ctl(NAMI_SYSSLEEP_IDLE_MODE_SET, (uint32_t)val);
	return rc == 0 ? 0 : (rc == -2 ? ENXIO : EINVAL);
}

static int
sysctl_sweet_idle_stats(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	nami_syssleep_format(NAMI_SYSSLEEP_FMT_IDLE_STATS, buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* PWR-09: System sleep (AP suspend) controls and telemetry (default 0 = off). */
static int
sysctl_sweet_syssleep(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)nami_syssleep_ctl(NAMI_SYSSLEEP_MODE_GET, 0), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	return nami_syssleep_ctl(NAMI_SYSSLEEP_MODE_SET, (uint32_t)val) == 0 ? 0 : EINVAL;
}

static int
sysctl_sweet_syssleep_wake(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	uint32_t val = (uint32_t)nami_syssleep_ctl(NAMI_SYSSLEEP_WAKE_GET, 0);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, (int)val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	return nami_syssleep_ctl(NAMI_SYSSLEEP_WAKE_SET, val) == 0 ? 0 : EINVAL;
}

static int
sysctl_sweet_syssleep_poll_ms(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)nami_syssleep_ctl(NAMI_SYSSLEEP_POLL_MS_GET, 0), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	return nami_syssleep_ctl(NAMI_SYSSLEEP_POLL_MS_SET, (uint32_t)val) == 0 ? 0 : EINVAL;
}

static int
sysctl_sweet_syssleep_alarm_s(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)nami_syssleep_ctl(NAMI_SYSSLEEP_ALARM_REL_GET, 0), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 86400) {
		return EINVAL;
	}
	if (val == 0) {
		(void)nami_syssleep_ctl(NAMI_SYSSLEEP_CLEAR_ALARM, 0);
	} else {
		(void)nami_syssleep_ctl(NAMI_SYSSLEEP_ALARM_REL_SET, (uint32_t)val);
	}
	return 0;
}

static int
sysctl_sweet_syssleep_stats(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[512];
	nami_syssleep_format(NAMI_SYSSLEEP_FMT_STATS, buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* syssleep_log via nami_runtime.h */
static int
sysctl_sweet_syssleep_log(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	const size_t len = 4096;
	char *buf = nami_kpi_alloc(len);
	if (buf == NULL) {
		return ENOMEM;
	}
	nami_syssleep_format(NAMI_SYSSLEEP_FMT_LOG, buf, len);
	int err = SYSCTL_OUT(req, buf, strlen(buf) + 1);
	nami_kpi_free(buf, len);
	return err;
}

/* PWR-20: sweet_sleep_on_ac / sweet_sleep_on_ac_end / nami.sched.sleep_on_ac moved to core/nami_cpufreq.c (SYS-12 step 5). */

/* pm_request_sleep via nami_runtime.h */
static int
sysctl_sweet_syssleep_now(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed || val == 0) {
		return err;
	}
	return nami_pm_event(NAMI_PM_REQUEST_SLEEP, 0);
}

/* 1037: the lowest choosable position at or above PCT % of the top (0 = no hold) */
static unsigned
cf_hold_pos(const struct cf_dom *d, int pct)
{
	if (pct <= 0 || d->nch == 0) {
		return 0;
	}
	uint64_t want = (uint64_t)d->khz[d->ch[d->nch - 1]] * (unsigned)pct / 100;
	unsigned p = 0;
	while (p + 1 < d->nch && d->khz[d->ch[p]] < want) {
		p++;
	}
	return p;
}

/*
 * 1182: SweetCLPC (osfmk/kern/sched_clutch.c, kern.sweet_clpc FREQ): a frame-driven floor per domain from
 * CA work_interval_instance finishes (need kHz, held kern.sweet_clpc_hold_ms after the last frame) and
 * Edge's P-cluster load metric (threads waiting: gold/prime util counted as at least the step-up level).
 * While FREQ is set it replaces 0970's touch boost and 1037's frame hold; 0964's caps stay the ceiling.
 * Counted in the SWEET GOV 5s line as "| clpc N load M" (ticks the floor / the load raised a domain).
 */
#if defined(SWEET_AMP)
static inline uint32_t cf_clpc_need_khz(unsigned dom, uint64_t now) { return nami_clpc_need_khz(dom, now); }
static inline int cf_clpc_freq_active(void) { return nami_clpc_ctl(NAMI_CLPC_OP_FREQ_ACTIVE, 0, 0); }
static inline uint32_t cf_clpc_p_load(void) { return (uint32_t)nami_clpc_ctl(NAMI_CLPC_OP_P_LOAD, 0, 0); }
#else
static inline uint32_t cf_clpc_need_khz(unsigned dom __unused, uint64_t now __unused) { return 0; }
static inline int cf_clpc_freq_active(void) { return 0; }
static inline uint32_t cf_clpc_p_load(void) { return 0; }
#endif
static uint32_t cf_clpc_ticks, cf_clpc_load;

/* lowest choosable position at or above khz (the top if none) */
static unsigned
cf_khz_pos(const struct cf_dom *d, uint32_t khz)
{
	unsigned p = 0;
	while (p + 1 < d->nch && d->khz[d->ch[p]] < khz) {
		p++;
	}
	return p;
}

static nami_kpi_mtx_t cf_lock;

static uint64_t
cf_pa(vm_offset_t base, uint32_t off)     /* 1311: for the MMIO breadcrumb */
{
	for (unsigned i = 0; i < cf_ndom; ++i) {
		if (cf[i].base == base) {
			return (uint64_t)cf[i].pa + off;
		}
		if (cf[i].lmh == base) {
			return (uint64_t)cf[i].lmh_pa + off;
		}
	}
	if (cf_l3.base && cf_l3.base == base) {
		return cf_l3.pa + off;
	}
	return base + off;
}

static uint32_t
cf_rd(vm_offset_t base, uint32_t off)
{
	nami_mmio_enter("cpufreq", cf_pa(base, off));    /* 1311 */
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	nami_mmio_exit();
	return v;
}

/* Linux qcom_cpufreq_hw_read_lut(): valid rows have core count == max or max - 1. */
static bool
cf_valid(const struct cf_dom *d, unsigned i)
{
	return i < d->n && (d->cc[i] == d->max_cores || d->cc[i] + 1u == d->max_cores);
}

static void
cf_read_lut(struct cf_dom *d)
{
	uint32_t prev_khz = 0;
	unsigned prev_cc = 0;
	d->skip = -1;
	d->n = 0;
	for (unsigned i = 0; i < CF_ROWS; ++i) {
		uint32_t data = cf_rd(d->base, CF_LUT + i * CF_ROW);
		unsigned src = data >> 30, lval = data & 0xffu, cores = (data >> 16) & 7u;
		uint32_t khz = src ? CF_XO_KHZ * lval : 300000u;
		/* two equal frequencies with equal core counts end the table (Linux) */
		if (i > 0 && khz == prev_khz && cores == prev_cc) {
			break;
		}
		d->khz[i] = khz;
		d->cc[i] = (uint8_t)cores;
		d->n = i + 1;
		if (cores + 1u == d->max_cores) {
			d->skip = (int)i;
		}
		prev_khz = khz;
		prev_cc = cores;
	}
}

void
sweet_cpufreq_table_log(unsigned dom)
{
	if (dom >= cf_ndom || !cf[dom].base) {
		return;
	}
	struct cf_dom *d = &cf[dom];
	char line[400];
	int len = snprintf(line, sizeof(line), "SWEET CPUFREQ: %s table (idx:MHz, ~=skip row, *=boost):", d->name);
	for (unsigned i = 0; i < d->n && len < (int)sizeof(line) - 16; ++i) {
		len += snprintf(line + len, sizeof(line) - len, " %u:%u%s", i, d->khz[i] / 1000,
		    !cf_valid(d, i) ? "*" : (int)i == d->skip ? "~" : "");
	}
	printf("%s\n", line);
}

/* Write one domain's perf state; returns the readback (or -1). Linux: writing the skip row writes the next. */
int
sweet_cpufreq_set(unsigned dom, unsigned idx, const char *why)
{
	if (!cf_ready || dom >= cf_ndom || !cf[dom].base || idx >= cf[dom].n) {
		return -1;
	}
	struct cf_dom *d = &cf[dom];
	nami_kpi_mtx_lock(cf_lock);
	nami_mmio_enter("cpufreq_set", (uint64_t)d->pa + CF_PERF);      /* 1311 */
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(d->base + CF_PERF) = idx;
	__asm__ volatile ("dsb osh" ::: "memory");
	nami_mmio_exit();
	d->req = idx;
	int rb = (int)cf_rd(d->base, CF_PERF);
	nami_kpi_mtx_unlock(cf_lock);
	if (why) {
		printf("SWEET CPUFREQ: %s index %u (%u MHz) [%s], reads back %d\n", d->name, idx,
		    d->khz[idx] / 1000, why, rb);
	}
	return rb;
}

/* Choosable rows sorted by frequency (normally the LUT is already ascending). */
static void
cf_build_choices(struct cf_dom *d)
{
	d->nch = 0;
	for (unsigned i = 0; i < d->n; ++i) {
		if (!cf_valid(d, i) || (int)i == d->skip) {
			continue;
		}
		unsigned j = d->nch++;
		while (j > 0 && d->khz[d->ch[j - 1]] > d->khz[i]) {
			d->ch[j] = d->ch[j - 1];
			j--;
		}
		d->ch[j] = (uint8_t)i;
	}
	uint32_t floor_khz = d->first == 0 ? cf_silver_floor_khz : 0;
	d->floor_pos = 0;
	while (d->floor_pos + 1 < d->nch && d->khz[d->ch[d->floor_pos]] < floor_khz) {
		d->floor_pos++;
	}
}

/* Highest position the governor may pick (0964: at or below the thermal cap). */
static unsigned
cf_ceiling(const struct cf_dom *d)
{
	uint32_t eff = cf_eff_cap_khz(d);
	unsigned c = d->nch ? d->nch - 1 : 0;
	while (c > 0 && eff && d->khz[d->ch[c]] > eff) {
		c--;
	}
	return c;
}

/* Position of the current request in ch[] (the nearest frequency at or below it). */
static unsigned
cf_pos(const struct cf_dom *d)
{
	unsigned p = 0;
	uint32_t cur = d->req < d->n ? d->khz[d->req] : 0;
	for (unsigned k = 0; k < d->nch; ++k) {
		if (d->khz[d->ch[k]] <= cur) {
			p = k;
		}
	}
	return p;
}

/* Per-CPU busy % since the previous call with the same state. */
struct cf_load {
	uint64_t idle[CF_MAX_CPU];
	uint64_t t;
};

static void
cf_busy(struct cf_load *ld, unsigned busy[CF_MAX_CPU])
{
	uint64_t now = mach_absolute_time();
	uint64_t dt = now - ld->t;
	for (unsigned c = 0; c < cf_ncpu; ++c) {
		uint64_t idle = (uint64_t)nami_sched_ui_ctl(NAMI_SCHED_UI_CPU_IDLE_ABS, (int)c, NULL);
		uint64_t di = idle - ld->idle[c];
		/* idle 0: no such CPU (cpus=N) or not started yet: not busy */
		busy[c] = (idle && ld->t && dt && di <= dt) ? (unsigned)(100 - (di * 100) / dt) : 0;
		ld->idle[c] = idle;
	}
	ld->t = now;
}

void
sweet_cpufreq_log(void)
{
	static struct cf_load ld;
	if (!cf_ready || cf_ndom == 0) {
		return;
	}
	unsigned busy[CF_MAX_CPU] = { 0 };
	cf_busy(&ld, busy);
	char line[480];
	int len = snprintf(line, sizeof(line), "SWEET CPUFREQ: busy");
	for (unsigned i = 0; i < cf_ndom && len < (int)sizeof(line) - 32; ++i) {
		if (i > 0) {
			len += snprintf(line + len, sizeof(line) - len, " |");
		}
		for (unsigned c = 0; c < cf_ncpu && len < (int)sizeof(line) - 16; ++c) {
			if (cf[i].cpu_mask & (1u << c)) {
				len += snprintf(line + len, sizeof(line) - len, " %u", busy[c]);
			}
		}
	}
	len += snprintf(line + len, sizeof(line) - len, " %%;");
	uint64_t now = mach_absolute_time();
	for (unsigned i = 0; i < cf_ndom && len < (int)sizeof(line) - 64; ++i) {
		struct cf_dom *d = &cf[i];
		if (!d->base) {
			continue;
		}
		uint32_t idx = cf_rd(d->base, CF_PERF), cyc = cf_rd(d->base, CF_CYCLES);
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(now - d->cyc_t, &ns);
		unsigned cyc_mhz = (d->cyc_t && ns) ? (unsigned)((uint64_t)(uint32_t)(cyc - d->cyc_prev) * 1000 / ns) : 0;
		d->cyc_prev = cyc;
		d->cyc_t = now;
		unsigned lmh = d->lmh ? (cf_rd(d->lmh, 0) & 0x3ffu) * CF_XO_KHZ / 1000 : 0;
		len += snprintf(line + len, sizeof(line) - len, " %s %u=%u MHz (cyc %u, lmh %u)", d->name, idx,
		    idx < d->n ? d->khz[idx] / 1000 : 0, cyc_mhz, lmh);
	}
	if (cf_gov_thread && len < (int)sizeof(line) - 40) {
		len += snprintf(line + len, sizeof(line) - len, "; gov %s ", cf_gov_on ? "on" : "off");
		for (unsigned i = 0; i < cf_ndom && len < (int)sizeof(line) - 16; ++i) {
			len += snprintf(line + len, sizeof(line) - len, "%s%u", i ? "/" : "", cf[i].changes);
		}
		len += snprintf(line + len, sizeof(line) - len, " changes");
	}
	{
		char idle[120];
		nami_syssleep_format(NAMI_SYSSLEEP_FMT_IDLE_STATS, idle, sizeof(idle));
		len += snprintf(line + len, sizeof(line) - len, "; %s", idle);
	}
	printf("%s\n", line);
}

/* 0970: gold/prime position for this tick (see above). */
static unsigned
cf_big_want(struct cf_dom *d, unsigned util, unsigned cur, unsigned ceil, uint64_t now, bool boost)
{
	unsigned want = cur, top = d->nch - 1;
	if (util >= cf_jump) {
		want = top;
	} else if (util >= cf_up) {
		uint64_t target = (uint64_t)d->khz[d->ch[cur]] * util / cf_up;
		want = cur < top ? cur + 1 : cur;
		while (want < top && d->khz[d->ch[want]] < target) {
			want++;
		}
	} else if (util + 10 < cf_up && cur > d->floor_pos) {
		uint64_t hold;
		nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &hold);
		if (now - d->last_up >= hold) {
			want = cur - 1;
		}
	}
	if (boost) {
		unsigned b = 0;
		while (b < top && d->khz[d->ch[b]] < cf_boost_khz) {
			b++;
		}
		want = want < b ? b : want;
	}
	if (want > ceil) {
		cf_caphits++;
		want = ceil;
	}
	if (want > cur) {
		d->last_up = now;
	}
	return want;
}

static void
cf_gov_log(uint64_t now)
{
	uint64_t win;
	nanoseconds_to_absolutetime(5ULL * NSEC_PER_SEC, &win);
	if (cf_log_t == 0) {
		cf_log_t = now;
	}
	if (now - cf_log_t < win) {
		return;
	}
	if ((cf_boost_on || cf_framehold > 0) && cf_boost_seen) {
		char line[400];
		int len = snprintf(line, sizeof(line), "SWEET GOV: 5s: boosts %u capped %u hold %u |", cf_boosts, cf_caphits,
		    cf_hold_ticks);     /* 1037: hold */
		for (unsigned i = 1; i < cf_ndom; ++i) {
			len += snprintf(line + len, sizeof(line) - len, " %s", cf[i].name);
			for (unsigned r = 0; r < cf[i].n && len < (int)sizeof(line) - 16; ++r) {
				if (cf[i].at_ms[r]) {
					len += snprintf(line + len, sizeof(line) - len, " %u:%u", cf[i].khz[r] / 1000, cf[i].at_ms[r]);
				}
			}
			len += snprintf(line + len, sizeof(line) - len, " ms%s", i + 1 < cf_ndom ? " |" : "");
		}
		if ((cf_clpc_freq_active() || cf_clpc_ticks || cf_clpc_load) && len < (int)sizeof(line) - 40) {
			len += snprintf(line + len, sizeof(line) - len, " | clpc %u load %u", cf_clpc_ticks, cf_clpc_load);  /* 1182 */
		}
		printf("%s\n", line);
	}
	for (unsigned i = 0; i < cf_ndom; ++i) {
		bzero(cf[i].at_ms, sizeof(cf[i].at_ms));
	}
	cf_boosts = cf_caphits = 0;
	cf_hold_ticks = 0;
	cf_clpc_ticks = cf_clpc_load = 0;       /* 1182 */
	cf_boost_seen = false;
	cf_log_t = now;
}

/*
 * Perf #13 (GPU-54 Step 4): OSM L3 cache clock domain scaling.
 * Reads L3 PA from /chosen/nami-board (`cpufreq_l3` via NAMI_PA_CPUFREQ_L3 or board prop fallback)
 * or live FDT (`osm-l3`), maps +0x000/+0x110/+0x920/+0x9c0, and scales dynamically on UI bursts,
 * high Gold/Prime demand, and active GPU bursts while restoring baseline when idle.
 */
static void
cf_l3_account_locked(uint64_t now)
{
	if (!cf_l3.ready) {
		return;
	}
	if (cf_l3.state_t == 0) {
		cf_l3.state_t = now;
	} else if (now > cf_l3.state_t) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(now - cf_l3.state_t, &ns);
		uint64_t ms = ns / NSEC_PER_MSEC;
		if (ms > 0) {
			if (cf_l3.boosted) {
				cf_l3.active_ms += ms;
			} else {
				cf_l3.idle_ms += ms;
			}
			uint64_t step_abs = 0;
			nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &step_abs);
			cf_l3.state_t += step_abs;
		}
	}
	if (cf_l3.cyc_t != 0 && now > cf_l3.cyc_t) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(now - cf_l3.cyc_t, &ns);
		if (ns >= 50ULL * NSEC_PER_MSEC) {
			uint32_t cyc = cf_rd(cf_l3.base, CF_CYCLES);
			uint32_t dc = (uint32_t)(cyc - cf_l3.cyc_prev);
			if (dc != 0) {
				cf_l3.cyc_valid = true;
				cf_l3.cyc_mhz = (uint32_t)(((uint64_t)dc * 1000ULL) / ns);
			} else if (cf_l3.cyc_valid) {
				cf_l3.cyc_mhz = 0;
			}
			cf_l3.cyc_prev = cyc;
			cf_l3.cyc_t = now;
		}
	}
}

static void
cf_l3_set_locked(unsigned idx, uint64_t now)
{
	if (!cf_l3.ready || !cf_l3.base || cf_l3.n == 0) {
		return;
	}
	if (idx >= cf_l3.n) {
		idx = cf_l3.n - 1u;
	}
	cf_l3_account_locked(now);
	if (idx == cf_l3.req) {
		return;
	}
	nami_mmio_enter("cpufreq_l3_set", cf_l3.pa + CF_PERF);
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(cf_l3.base + CF_PERF) = idx;
	__asm__ volatile ("dsb osh" ::: "memory");
	nami_mmio_exit();
	(void)cf_rd(cf_l3.base, CF_PERF);
	bool was = cf_l3.boosted;
	cf_l3.req = idx;
	cf_l3.boosted = (cf_l3.khz[idx] > cf_l3.khz[cf_l3.boot_idx]);
	if (!was && cf_l3.boosted) {
		cf_l3.boost_cnt++;
	}
}

static bool
cf_l3_discover_pa(uint64_t *out_pa)
{
	uint64_t pa = 0;
#ifdef NAMI_PA_HAS_CPUFREQ_L3
	if (nami_soc_pa(NAMI_PA_CPUFREQ_L3, &pa) && pa != 0) {
		*out_pa = pa;
		return true;
	}
#endif
	if (nami_board_prop_u64("cpufreq_l3", &pa) && pa != 0) {
		*out_pa = pa;
		return true;
	}
	if (nami_fdt_available()) {
		int depth = 0;
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_next_node(n, &depth)) != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_node_enabled(n) || !nami_fdt_node_compatible_contains(n, "osm-l3")) {
				continue;
			}
			if (nami_fdt_get_reg(n, 0, &pa, NULL) && pa != 0) {
				*out_pa = pa;
				return true;
			}
		}
	}
	return false;
}

static void
cf_l3_init(void)
{
	int boot_mode = 1;
	if (PE_parse_boot_argn("namil3boost", &boot_mode, sizeof(boot_mode)) &&
	    boot_mode >= 0 && boot_mode <= 2) {
		__atomic_store_n(&cf_l3_boost, boot_mode, __ATOMIC_RELAXED);
	}
	uint64_t pa = 0;
	if (!cf_l3_discover_pa(&pa)) {
		printf("SWEET CPUFREQ: L3 OSM unavailable (no cpufreq_l3), L3 boost disabled\n");
		return;
	}
	vm_offset_t base = nami_kpi_io_map(pa, 0x1000, NAMI_IO_MAP_DEVICE);
	if (!base) {
		printf("SWEET CPUFREQ: L3 OSM map failed (%#llx), L3 boost disabled\n", pa);
		return;
	}
	cf_l3.pa = pa;
	cf_l3.base = base;
	uint32_t en = cf_rd(base, CF_ENABLE);
	if (!(en & 1u)) {
		printf("SWEET CPUFREQ: L3 OSM at %#llx disabled (enable=%#x), L3 boost disabled\n", pa, en);
		cf_l3.base = 0;
		return;
	}
	uint32_t prev_khz = 0;
	cf_l3.n = 0;
	cf_l3.nch = 0;
	for (unsigned i = 0; i < CF_ROWS; ++i) {
		uint32_t data = cf_rd(base, CF_LUT + i * CF_ROW);
		unsigned src = data >> 30, lval = data & 0xffu;
		uint32_t khz = src ? (CF_XO_KHZ * lval) : 300000u;
		if (khz == 0 || (i > 0 && khz == prev_khz)) {
			break;
		}
		cf_l3.khz[i] = khz;
		cf_l3.n = i + 1u;
		prev_khz = khz;
		if (khz >= 300000u && khz <= 3000000u) {
			bool dup = false;
			for (unsigned k = 0; k < cf_l3.nch; ++k) {
				if (cf_l3.khz[cf_l3.ch[k]] == khz) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				unsigned j = cf_l3.nch++;
				while (j > 0 && cf_l3.khz[cf_l3.ch[j - 1]] > khz) {
					cf_l3.ch[j] = cf_l3.ch[j - 1];
					j--;
				}
				cf_l3.ch[j] = (uint8_t)i;
			}
		}
	}
	if (cf_l3.n == 0 || cf_l3.nch == 0) {
		printf("SWEET CPUFREQ: L3 OSM at %#llx empty LUT, L3 boost disabled\n", pa);
		cf_l3.base = 0;
		return;
	}
	uint32_t perf = cf_rd(base, CF_PERF);
	cf_l3.boot_idx = (perf < cf_l3.n) ? perf : cf_l3.ch[0];
	cf_l3.req = cf_l3.boot_idx;
	cf_l3.boosted = false;
	cf_l3.down_ticks = 0;
	cf_l3.cyc_prev = cf_rd(base, CF_CYCLES);
	cf_l3.cyc_t = cf_l3.state_t = mach_absolute_time();
	cf_l3.ready = true;

	char line[384];
	int len = snprintf(line, sizeof(line), "SWEET CPUFREQ: l3 table (idx:MHz):");
	for (unsigned i = 0; i < cf_l3.n && len < (int)sizeof(line) - 20; ++i) {
		len += snprintf(line + len, sizeof(line) - (size_t)len, " %u:%u", i, cf_l3.khz[i] / 1000u);
	}
	unsigned max_idx = cf_l3.ch[cf_l3.nch - 1u];
	printf("%s (boot %u=%u MHz, min %u MHz, max %u=%u MHz, l3_boost=%d)\n", line,
	    cf_l3.boot_idx, cf_l3.khz[cf_l3.boot_idx] / 1000u,
	    cf_l3.khz[cf_l3.ch[0]] / 1000u,
	    max_idx, cf_l3.khz[max_idx] / 1000u,
	    __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED));

	if (__atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED) == 2) {
		nami_kpi_mtx_lock(cf_lock);
		cf_l3_set_locked(max_idx, mach_absolute_time());
		nami_kpi_mtx_unlock(cf_lock);
	}
}

static bool
cf_l3_gov_tick(uint64_t now, bool ui_active, unsigned big_util, bool big_high, bool thermal_throttled)
{
	if (!cf_l3.ready || cf_l3.nch == 0) {
		return false;
	}
	int mode = __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED);
	unsigned base_idx = cf_l3.boot_idx;
	unsigned max_idx = cf_l3.ch[cf_l3.nch - 1u];
	bool keep_fast = false;

	nami_kpi_mtx_lock(cf_lock);
	if (mode == 0) {
		cf_l3.down_ticks = 0;
		cf_l3_set_locked(base_idx, now);
	} else if (mode == 2) {
		cf_l3.down_ticks = 0;
		cf_l3_set_locked(max_idx, now);
	} else {
		bool gpu_burst = (now < __atomic_load_n(&cf_l3_gpu_until, __ATOMIC_ACQUIRE));
		bool ui_burst = ui_active || (now < __atomic_load_n(&cf_l3_ui_until, __ATOMIC_ACQUIRE));
		bool want = !nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && !thermal_throttled &&
		    (ui_burst || big_util >= cf_up || big_high || gpu_burst);
		if (want) {
			cf_l3.down_ticks = 0;
			cf_l3_set_locked(max_idx, now);
			keep_fast = true;
		} else if (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) || thermal_throttled || ++cf_l3.down_ticks >= 3u) {
			cf_l3.down_ticks = 0;
			cf_l3_set_locked(base_idx, now);
		} else {
			cf_l3_account_locked(now);
			keep_fast = cf_l3.boosted;
		}
	}
	nami_kpi_mtx_unlock(cf_lock);
	return keep_fast;
}

static int
sysctl_nami_power_l3_boost(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 2) {
		return EINVAL;
	}
	__atomic_store_n(&cf_l3_boost, val, __ATOMIC_RELEASE);
	if (cf_l3.ready && cf_l3.nch > 0) {
		uint64_t now = mach_absolute_time();
		nami_kpi_mtx_lock(cf_lock);
		cf_l3.down_ticks = 0;
		if (val == 0) {
			cf_l3_set_locked(cf_l3.boot_idx, now);
		} else if (val == 2) {
			cf_l3_set_locked(cf_l3.ch[cf_l3.nch - 1u], now);
		} else if (!cf_gov_on) {
			cf_l3_set_locked(cf_l3.boot_idx, now);
		}
		nami_kpi_mtx_unlock(cf_lock);
		if (cf_gov_on) {
			cf_gov_slow = false;
			thread_wakeup((event_t)&cf_gov_chan);
		}
	}
	printf("SWEET CPUFREQ: l3_boost %d (%s)%s\n", val,
	    val == 0 ? "off/baseline" : (val == 1 ? "dynamic" : "pin max"),
	    cf_l3.ready ? "" : " (L3 OSM unavailable)");
	return 0;
}

static int
sysctl_nami_power_l3_stats(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int mode = __atomic_load_n(&cf_l3_boost, __ATOMIC_RELAXED);
	if (!cf_l3.ready || cf_l3.nch == 0) {
		snprintf(buf, sizeof(buf), "ready=0 mode=%d reason=unavailable", mode);
		return SYSCTL_OUT(req, buf, strlen(buf) + 1);
	}
	uint64_t now = mach_absolute_time();
	nami_kpi_mtx_lock(cf_lock);
	cf_l3_account_locked(now);
	unsigned cur = cf_rd(cf_l3.base, CF_PERF);
	uint32_t cur_mhz = (cur < cf_l3.n) ? (cf_l3.khz[cur] / 1000u) : 0u;
	unsigned base = cf_l3.boot_idx;
	uint32_t base_mhz = (base < cf_l3.n) ? (cf_l3.khz[base] / 1000u) : 0u;
	uint32_t min_mhz = cf_l3.khz[cf_l3.ch[0]] / 1000u;
	uint32_t max_mhz = cf_l3.khz[cf_l3.ch[cf_l3.nch - 1u]] / 1000u;
	uint64_t boosts = cf_l3.boost_cnt;
	uint64_t active_ms = cf_l3.active_ms;
	uint64_t idle_ms = cf_l3.idle_ms;
	bool cyc_valid = cf_l3.cyc_valid;
	uint32_t cyc_mhz = cf_l3.cyc_mhz;
	nami_kpi_mtx_unlock(cf_lock);
	if (cyc_valid) {
		snprintf(buf, sizeof(buf),
		    "ready=1 mode=%d cur=%u(%uMHz) base=%u(%uMHz) min=%uMHz max=%uMHz boosts=%llu active_ms=%llu idle_ms=%llu cyc=%uMHz",
		    mode, cur, cur_mhz, base, base_mhz, min_mhz, max_mhz, boosts, active_ms, idle_ms, cyc_mhz);
	} else {
		snprintf(buf, sizeof(buf),
		    "ready=1 mode=%d cur=%u(%uMHz) base=%u(%uMHz) min=%uMHz max=%uMHz boosts=%llu active_ms=%llu idle_ms=%llu cyc=n/a",
		    mode, cur, cur_mhz, base, base_mhz, min_mhz, max_mhz, boosts, active_ms, idle_ms);
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* returns the busiest CPU's % of this tick (1310) */
static unsigned
cf_gov_tick(struct cf_load *ld)
{
	unsigned busy[CF_MAX_CPU] = { 0 }, maxbusy = 0;
	unsigned big_util = 0;
	bool big_high = false;
	bool big_throttled = false;
	uint64_t now = mach_absolute_time(), tick_ms = 0;
	if (ld->t) {
		absolutetime_to_nanoseconds(now - ld->t, &tick_ms);
		tick_ms /= NSEC_PER_MSEC;
	}
	SWEET_WHERE(SWEET_STALL_GOV, "gov:busy");       /* 1311 */
	cf_busy(ld, busy);
	for (unsigned c = 0; c < cf_ncpu; ++c) {
		maxbusy = busy[c] > maxbusy ? busy[c] : maxbusy;
	}
	bool boost = cf_boost_on && now < cf_boost_until;
	int hold = cf_framehold > 0 && now < cf_frame_until ? cf_framehold : 0;      /* 1037 */
	SWEET_WHERE(SWEET_STALL_GOV, "gov:clpc");       /* 1311 */
	bool clpc = cf_clpc_freq_active() != 0;     /* 1182: frames and Edge load instead of boost / hold */
	uint32_t pload = 0;
	if (clpc) {
		boost = false;
		hold = 0;
		pload = cf_clpc_p_load();
	}
	cf_boost_seen |= boost;
	cf_boost_seen |= hold != 0;
	for (unsigned i = 0; i < cf_ndom; ++i) {
		struct cf_dom *d = &cf[i];
		if (!d->base || d->nch == 0 || d->manual) {
			continue;
		}
		unsigned util = 0;
		for (unsigned c = 0; c < cf_ncpu; ++c) {
			if ((d->cpu_mask & (1u << c)) && busy[c] > util) {
				util = busy[c];
			}
		}
		unsigned cur = cf_pos(d), ceil = cf_ceiling(d);
		if (i > 0) {
			if (util > big_util) {
				big_util = util;
			}
			uint32_t eff = cf_eff_cap_khz(d);
			if (eff != 0 && eff <= 1800000u) {
				big_throttled = true;
			}
		}
		if (d->req < d->n) {
			d->at_ms[d->req] += (uint32_t)tick_ms;
		}
		uint32_t need = clpc ? cf_clpc_need_khz(i, now) : 0;        /* 1182 */
		unsigned np = need ? cf_khz_pos(d, need) : 0;
		np = np > ceil ? ceil : np;
		cf_boost_seen |= need != 0;
		if (cf_boost_on && i > 0) {
			/* 0970 */
			if (pload && util < cf_up) {
				util = cf_up;           /* 1182: threads wait on the P cluster */
				cf_clpc_load++;
			}
			unsigned bw = cf_big_want(d, util, cur, ceil, now, boost);
			if (need && np > bw) {
				bw = np;                /* 1182 */
				cf_clpc_ticks++;
				if (bw > cur) {
					d->last_up = now;
				}
			}
			unsigned hp = cf_hold_pos(d, hold);     /* 1037 */
			if (hp > bw) {
				bw = hp > ceil ? ceil : hp;
				cf_hold_ticks++;
				if (bw > cur) {
					d->last_up = now;
				}
			}
			if (d->ch[bw] != d->req) {
				SWEET_WHERE(SWEET_STALL_GOV, "gov:set");        /* 1311 */
				(void)sweet_cpufreq_set(i, d->ch[bw], NULL);
				d->changes++;
			}
			if (d->khz[d->ch[bw]] * 5ULL >= d->khz[d->ch[d->nch - 1u]] * 4ULL) {
				big_high = true;
			}
			continue;
		}
		uint64_t target = (uint64_t)d->khz[d->ch[cur]] * util / 80;
		if (util >= 95) {
			target *= 2;            /* saturated: the real demand is unknown, ramp fast */
		}
		uint32_t fl_khz = (i == 0) ? (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) ? cf_silver_sleep_khz : cf_silver_floor_khz) : 0;
		unsigned fl_pos = fl_khz ? cf_khz_pos(d, fl_khz) : d->floor_pos;
		unsigned want = fl_pos < ceil ? fl_pos : ceil;
		while (want < ceil && d->khz[d->ch[want]] < target) {
			want++;
		}
		if (want > ceil) {
			want = ceil;
		}
		if (hold) {
			unsigned hp = cf_hold_pos(d, hold);     /* 1037 */
			hp = hp > ceil ? ceil : hp;
			if (hp > want) {
				want = hp;
				cf_hold_ticks++;
			}
		}
		if (need && np > want) {
			want = np;                      /* 1182 */
			cf_clpc_ticks++;
		}
		if (cur > ceil) {
			d->down = 0;            /* above the ceiling (a new cap): down now */
		} else if (want < cur) {
			d->wish = (d->down == 0 || want > d->wish) ? want : d->wish;
			if (++d->down < 3) {
				continue;
			}
			want = d->wish;
			d->down = 0;
		} else {
			d->down = 0;
		}
		if (d->ch[want] != d->req) {
			SWEET_WHERE(SWEET_STALL_GOV, "gov:set");        /* 1311 */
			(void)sweet_cpufreq_set(i, d->ch[want], NULL);
			d->changes++;
		}
		if (i > 0 && d->khz[d->ch[want]] * 5ULL >= d->khz[d->ch[d->nch - 1u]] * 4ULL) {
			big_high = true;
		}
	}
	bool l3_active = cf_l3_gov_tick(now, boost || hold != 0, big_util, big_high, big_throttled);
	SWEET_WHERE(SWEET_STALL_GOV, "gov:log");        /* 1311 */
	cf_gov_log(now);	/* 0970 */
	return (boost || hold || l3_active) ? 100 : maxbusy;
}

static void
cf_gov_thread_fn(void *arg __unused, wait_result_t wr __unused)
{
	struct cf_load ld = { { 0 }, 0 };
	for (;;) {
		if (!cf_gov_on) {
			nami_stall_idle(SWEET_STALL_GOV, "gov:off");  /* 1311: not watched while off */
			assert_wait((event_t)&cf_gov_on, THREAD_UNINT);
			if (!cf_gov_on) {
				thread_block(THREAD_CONTINUE_NULL);
			} else {
				nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			}
			ld.t = 0;
			continue;
		}
		nami_stall_beat(SWEET_STALL_GOV, "gov:tick");  /* 1311 */
		unsigned maxbusy = cf_gov_tick(&ld);
		SWEET_WHERE(SWEET_STALL_GOV, "gov:sleep");
		uint64_t deadline;
		unsigned g_ms = (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && (nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) & 1u)) ? 100u : cf_gov_ms;
		/* 1310: every CPU < 10 % busy (no boost / frame hold): 100 ms; the next busier tick, a swap or a boost: back */
		cf_gov_slow = (nami_rt_param_get(NAMI_RT_WAKE_OPT) & 0x20u) && maxbusy < 10 && g_ms < 100u;
		if (cf_gov_slow) {
			g_ms = 100u;
		}
		clock_interval_to_deadline(g_ms, NSEC_PER_MSEC, &deadline);
		(void)assert_wait_deadline(&cf_gov_chan, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* on: 0 stop, 1 start (and give "w freq" domains back); period_ms 0 = keep. Returns 0 or -1. */
int
sweet_cpufreq_gov(int on, unsigned period_ms)
{
	if (!cf_ready) {
		return -1;
	}
	if (period_ms >= 10 && period_ms <= 200) {
		cf_gov_ms = period_ms;
	}
	if (on) {
		for (unsigned i = 0; i < cf_ndom; ++i) {
			cf[i].manual = false;
			cf[i].down = 0;
		}
	}
	if (on && !cf_gov_thread) {
		thread_t t;
		if (kernel_thread_start(cf_gov_thread_fn, NULL, &t) != KERN_SUCCESS) {
			return -1;
		}
		thread_deallocate(t);
		cf_gov_thread = true;
	}
	cf_gov_on = on ? 1 : 0;
	thread_wakeup((event_t)&cf_gov_on);
	printf("SWEET CPUFREQ: governor %s, %u ms\n", on ? "on" : "off", cf_gov_ms);
	return 0;
}

/*
 * 0964: thermal cap for one domain (max_khz 0 = none). The governor honours it on
 * its next tick; otherwise (pinned, kept, "w freq") the request is lowered here
 * and put back when the cap goes.
 */
static int
cf_apply_cap(unsigned dom, const char *why)
{
	struct cf_dom *d = &cf[dom];
	uint32_t eff = cf_eff_cap_khz(d);
	if (cf_gov_on && !d->manual) {
		d->capped = false;
		sweet_cpufreq_kick();
		return 0;
	}
	uint32_t cur = d->req < d->n ? d->khz[d->req] : 0;
	if (eff && cur > eff) {
		if (!d->capped) {
			d->pin = d->req;
			d->capped = true;
		}
		(void)sweet_cpufreq_set(dom, d->ch[cf_ceiling(d)], why);
	} else if (d->capped && (!eff || d->khz[d->pin] <= eff)) {
		d->capped = false;
		(void)sweet_cpufreq_set(dom, d->pin, "cap released");
	} else if (d->capped && d->khz[d->ch[cf_ceiling(d)]] > cur) {
		(void)sweet_cpufreq_set(dom, d->ch[cf_ceiling(d)], "cap eased");
	}
	return 0;
}

int
sweet_cpufreq_cap(unsigned dom, uint32_t max_khz)
{
	if (!cf_ready || dom >= cf_ndom || !cf[dom].base || cf[dom].nch == 0) {
		return -1;
	}
	cf[dom].cap_khz = max_khz;
	return cf_apply_cap(dom, "thermal cap");
}

int
sweet_cpufreq_bcl_cap(unsigned dom, uint32_t max_khz)
{
	if (!cf_ready || dom >= cf_ndom || !cf[dom].base || cf[dom].nch == 0) {
		return -1;
	}
	cf[dom].bcl_cap_khz = max_khz;
	return cf_apply_cap(dom, "bcl cap");
}

/* 0970: "w boost 0|1" (sweetgov's thresholds, or 40/60). */
void sweet_cpufreq_boost_set(int on);
void
sweet_cpufreq_boost_set(int on)
{
	cf_boost_on = on ? 1 : 0;
	cf_boost_until = 0;
	for (unsigned i = 0; i < cf_ndom; ++i) {
		cf[i].down = 0;
	}
	printf("SWEET GOV: big-core policy and boost %s (up %u %%, top %u %%, boost %u MHz %u ms)%s\n", on ? "on" : "off",
	    cf_up, cf_jump, cf_boost_khz / 1000, cf_boost_ms, cf_gov_on ? "" : "; the governor is off (w gov 1)");
}

/* "w freq": the governor leaves this domain alone until the next "w gov 1". */
void
sweet_cpufreq_manual(unsigned dom)
{
	if (dom < cf_ndom) {
		cf[dom].manual = true;
	}
}

static bool
cf_discover_fdt(void)
{
	if (!nami_fdt_available()) {
		return false;
	}
	nami_fdt_node_t hw = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,cpufreq-hw");
	if (hw == NAMI_FDT_NODE_INVALID) {
		return false;
	}
	uint32_t hw_phandle = 0;
	(void)nami_fdt_get_u32(hw, "phandle", &hw_phandle);
	uint32_t fd_cells = 1;
	(void)nami_fdt_get_u32(hw, "#freq-domain-cells", &fd_cells);

	unsigned ndom = 0;
	for (unsigned i = 0; i < CF_MAX_DOM; ++i) {
		uint64_t pa = 0;
		if (!nami_fdt_get_reg(hw, i, &pa, NULL) || pa == 0) {
			break;
		}
		bzero(&cf[ndom], sizeof(cf[ndom]));
		cf[ndom].pa = pa;
		cf[ndom].first = CF_MAX_CPU;
		ndom++;
	}
	if (ndom == 0) {
		return false;
	}
	for (unsigned c = 0; c < CF_MAX_CPU; ++c) {
		cf_cpu_to_dom[c] = -1;
	}

	nami_fdt_node_t cpus = nami_fdt_find_path("/cpus");
	unsigned ncpu = 0;
	if (cpus != NAMI_FDT_NODE_INVALID) {
		for (nami_fdt_node_t n = nami_fdt_first_child(cpus);
		    n != NAMI_FDT_NODE_INVALID && ncpu < CF_MAX_CPU;
		    n = nami_fdt_next_sibling(n)) {
			const char *dt = nami_fdt_get_string(n, "device_type");
			if (!dt || strcmp(dt, "cpu") != 0) {
				continue;
			}
			unsigned cpu_idx = ncpu++;
			uint32_t cells = nami_fdt_u32_count(n, "qcom,freq-domain");
			if (cells >= 2) {
				uint32_t ph = 0, dom = 0, mcores = 0;
				if (nami_fdt_get_u32_index(n, "qcom,freq-domain", 0, &ph) &&
				    nami_fdt_get_u32_index(n, "qcom,freq-domain", 1, &dom) &&
				    (hw_phandle == 0 || ph == hw_phandle) && dom < ndom) {
					if (fd_cells >= 2 && cells >= 3) {
						(void)nami_fdt_get_u32_index(n, "qcom,freq-domain", 2, &mcores);
					}
					cf_cpu_to_dom[cpu_idx] = (int8_t)dom;
					cf[dom].cpu_mask |= (1u << cpu_idx);
					if (cpu_idx < cf[dom].first) {
						cf[dom].first = cpu_idx;
					}
					cf[dom].ncpu++;
					if (mcores > cf[dom].max_cores) {
						cf[dom].max_cores = mcores;
					}
					uint32_t lmh_ph = 0;
					if (cf[dom].lmh_pa == 0 && nami_fdt_get_u32(n, "qcom,lmh-dcvs", &lmh_ph)) {
						nami_fdt_node_t ln = nami_fdt_find_phandle(lmh_ph);
						uint64_t lpa = 0;
						if (ln != NAMI_FDT_NODE_INVALID &&
						    nami_fdt_get_reg(ln, 0, &lpa, NULL) && lpa != 0) {
							cf[dom].lmh_pa = lpa + LMH_REQ;
						}
					}
				}
			}
		}
	}
	if (ncpu == 0) {
		return false;
	}
	static const char *const names3[3] = { "silver", "gold", "prime" };
	static const char *const names4[4] = { "dom0", "dom1", "dom2", "dom3" };
	for (unsigned d = 0; d < ndom; ++d) {
		if (cf[d].first >= CF_MAX_CPU) {
			cf[d].first = 0;
		}
		if (cf[d].max_cores == 0) {
			cf[d].max_cores = cf[d].ncpu ? cf[d].ncpu : 1u;
		}
		/* 1-core top/prime domain sharing a multi-core boost group treats every row as normal under flamecpufreq=1. */
		if (cf[d].ncpu == 1u && cf[d].max_cores > 1u && d + 1u == ndom) {
			cf[d].old_cores = 1u;
		} else {
			cf[d].old_cores = cf[d].max_cores;
		}
		cf[d].name = (ndom <= 3u) ? names3[d] : names4[d];
	}
	cf_ndom = ndom;
	cf_ncpu = ncpu;
	return true;
}

static void
cf_discover_board_fallback(void)
{
	static const struct {
		const char *name;
		nami_pa_id_t pa_id, lmh_id;
		unsigned first, ncpu, old_cores, max_cores;
	} def[3] = {
		{ "silver", NAMI_PA_CPUFREQ_SILVER, NAMI_PA_LMH_SILVER, 0, 6, 6, 6 },
		{ "gold",   NAMI_PA_CPUFREQ_GOLD,   NAMI_PA_LMH_GOLD,   6, 1, 2, 2 },
		{ "prime",  NAMI_PA_CPUFREQ_PRIME,  NAMI_PA_LMH_GOLD,   7, 1, 1, 2 },
	};
	for (unsigned c = 0; c < CF_MAX_CPU; ++c) {
		cf_cpu_to_dom[c] = -1;
	}
	cf_ndom = 0;
	cf_ncpu = 0;
	for (unsigned i = 0; i < 3; ++i) {
		uint64_t pa = 0, lmh_base = 0;
		if (!nami_soc_pa(def[i].pa_id, &pa)) {
			continue;
		}
		struct cf_dom *d = &cf[cf_ndom];
		bzero(d, sizeof(*d));
		d->name = def[i].name;
		d->pa = pa;
		d->lmh_pa = nami_soc_pa(def[i].lmh_id, &lmh_base) ? (lmh_base + LMH_REQ) : 0;
		d->first = def[i].first;
		d->ncpu = def[i].ncpu;
		d->old_cores = def[i].old_cores;
		d->max_cores = def[i].max_cores;
		for (unsigned c = d->first; c < d->first + d->ncpu && c < CF_MAX_CPU; ++c) {
			d->cpu_mask |= (1u << c);
			cf_cpu_to_dom[c] = (int8_t)cf_ndom;
			if (c + 1u > cf_ncpu) {
				cf_ncpu = c + 1u;
			}
		}
		cf_ndom++;
	}
}

void
sweet_cpufreq_init(void)
{
	unsigned want = 1;
	{
		int rb = 0;      /* 1163: sweetuirebal=N sets kern.sweet_ui_rebal at boot */
		if (PE_parse_boot_argn("sweetuirebal", &rb, sizeof(rb)) && nami_sched_ui_ctl(NAMI_SCHED_UI_REBAL_SET, rb, "boot-arg sweetuirebal") != 0) {
			printf("SWEET UI: sweetuirebal=%d ignored (0..7)\n", rb);
		}
	}
	(void)PE_parse_boot_argn("flamecpufreq", &want, sizeof(want));
	{
		/* 0970: sweetgov=XXYY (e.g. 4060), sweetboost=MHZ, sweetboostms=MS */
		unsigned g = 0, mhz = 1800, ms = 200;
		(void)PE_parse_boot_argn("sweetgov", &g, sizeof(g));
		(void)PE_parse_boot_argn("sweetboost", &mhz, sizeof(mhz));
		(void)PE_parse_boot_argn("sweetboostms", &ms, sizeof(ms));
		cf_boost_khz = mhz * 1000;
		cf_boost_ms = ms >= 20 && ms <= 2000 ? ms : 200;
		if (g / 100 >= 5 && g / 100 < g % 100 && g % 100 <= 99) {
			cf_up = g / 100;
			cf_jump = g % 100;
		}
		if (g) {
			cf_boost_on = 1;
			printf("SWEET GOV: sweetgov=%u: up %u %%, top %u %%, boost %u MHz %u ms\n", g, cf_up, cf_jump, mhz, cf_boost_ms);
		}
	}
	bool from_fdt = cf_discover_fdt();
	if (!from_fdt) {
		cf_discover_board_fallback();
	}
	if (cf_ndom == 0) {
		printf("SWEET CPUFREQ: no cpufreq-hw domains discovered (FDT/board), skipping\n");
		return;
	}
	printf("SWEET CPUFREQ: discovered %u domains (%u CPUs) from %s\n", cf_ndom, cf_ncpu, from_fdt ? "fdt" : "board");
	for (unsigned c = 0; c < cf_ndom; ++c) {
		struct cf_dom *d = &cf[c];
		if (!d->pa) {
			continue;
		}
		d->base = nami_kpi_io_map(d->pa, 0x1000, NAMI_IO_MAP_DEVICE);
		if (!d->base) {
			printf("SWEET CPUFREQ: %s: map failed\n", d->name);
			continue;
		}
		d->lmh = 0;
		if (d->lmh_pa != 0) {
			for (unsigned p = 0; p < c; ++p) {
				if (cf[p].lmh_pa == d->lmh_pa && cf[p].lmh) {
					d->lmh = cf[p].lmh;
					break;
				}
			}
			if (!d->lmh) {
				d->lmh = nami_kpi_io_map(d->lmh_pa, 4, NAMI_IO_MAP_DEVICE);
			}
		}
		cf_read_lut(d);
		d->boot_idx = d->req = cf_rd(d->base, CF_PERF);
		d->cyc_prev = cf_rd(d->base, CF_CYCLES);
		d->cyc_t = mach_absolute_time();
		cf_ready = true;
		cf_build_choices(d);
		sweet_cpufreq_table_log(c);
		printf("SWEET CPUFREQ: %s (cpus %#x max=%u) enable %x perf %u volt[0] %x lmh raw %x (%u MHz) skip %d\n",
		    d->name, d->cpu_mask, d->max_cores, cf_rd(d->base, CF_ENABLE), d->boot_idx,
		    cf_rd(d->base, CF_VOLT), d->lmh ? cf_rd(d->lmh, 0) : 0,
		    d->lmh ? (cf_rd(d->lmh, 0) & 0x3ffu) * CF_XO_KHZ / 1000 : 0, d->skip);

		/* The pre-0961 selection, unchanged: highest non-boost row (old core rule) under the cap. */
		unsigned best = d->boot_idx, best_khz = 0, old_n = d->n;
		for (unsigned i = 1; i < d->n; ++i) {
			if (d->khz[i] == d->khz[i - 1]) {
				old_n = i;      /* the old rule: any repeated frequency ends the table */
				break;
			}
		}
		for (unsigned i = 0; i < old_n; ++i) {
			bool boost = d->cc[i] < d->old_cores;
			if (boost || (want > 2 && d->khz[i] / 1000 > want)) {
				continue;
			}
			if (d->khz[i] > best_khz) {
				best_khz = d->khz[i];
				best = i;
			}
		}
		if (want == 0 || want == 2 || best_khz == 0 || best >= d->n) {
			printf("SWEET CPUFREQ: %s index %u kept\n", d->name, d->boot_idx);
			continue;
		}
		(void)sweet_cpufreq_set(c, best, want == 1 ? "boot max" : "boot cap");
	}
	cf_l3_init();
	if (want == 2) {
		(void)sweet_cpufreq_gov(1, 0);
	}
	nami_stall_ctl(NAMI_STALL_OP_START, 0, NULL);    /* 1311: stall detector, osfmk/arm64/sweet_stall.c (arms itself 15 s later) */
	/* SYS-72: QcomThermal self-starts via NAMI_STARTUP_ENTRY(NAMI_PHASE_PLATFORM, "thermal", ...). */
}

#include "nami_cpufreq.h"
#include "nami_startup.h"
static const struct nami_cpufreq_ops sweet_cpufreq_ops = {
	NAMI_OPS_INIT(NAMI_CPUFREQ_OPS_ABI_VERSION, struct nami_cpufreq_ops),
	.cur_khz = sweet_cpufreq_cur_khz,
	.kick    = sweet_cpufreq_kick,
	.ndom    = sweet_cpufreq_ndom,
	.cpu_dom = sweet_cpufreq_cpu_dom,
	.boost   = sweet_cpufreq_boost,
	.bcl_cap = sweet_cpufreq_bcl_cap,
};

static void
sweet_cpufreq_register_sysctls(void)
{
	(void)nami_kpi_sysctl_add_proc("sched", "gov_framehold", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_gov_framehold, "SWEET GOV: % of each domain's top held 300 ms after a SwapEnd (0 off)");
	(void)nami_kpi_sysctl_add_proc("sched", "ui_bigcore", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_ui_bigcore, "SWEET UI: CA threads on the big cores (1 display, 2 render-server; 0 off; 1106: 4 split, 8 no cross, 16 equal pri; 1121: 32 hakios.metal.defer* as display; 1164: 64 SpringBoard / foreground app main thread; GPU-09: 128 with 64: SpringBoard only; DSP-04: 256 idle-only app main, no rs contention)");
	(void)nami_kpi_sysctl_add_proc("sched", "edge_p_buckets", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_edge_p_buckets, "KRN-07: sched buckets that prefer the P cluster (0..0x3f: bit 0 FIXPRI, 1 FG, 2 IN, 3 DF, 4 UT, 5 BG)");
	(void)nami_kpi_sysctl_add_proc("sched", "edge_p_pin", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_edge_p_pin, "GPU-22/GPU-25/SYS-09: 1=guard P->E dst_load==0 spill, 2=pin backboardd UI threads to P, 4=pin SpringBoard/app main thread to P, 8=pin InputUI main thread to P");
	(void)nami_kpi_sysctl_add_proc("sched", "edge_psets", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_sweet_edge_psets, "KRN-07: scheduler psets (type, cluster, cpus)");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc", NAMI_SYSCTL_RW, "I", (void *)0, 0,
	    sysctl_sweet_clpc, "KRN-07 SweetCLPC mask: 1 diag, 2 place (UI groups P), 4 freq (frame floors)");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_other", NAMI_SYSCTL_RW, "I", (void *)1, 0,
	    sysctl_sweet_clpc, "KRN-07: buckets of non-UI user groups that prefer P (bit = TH_BUCKET_*: 0 FIXPRI 1 FG 2 IN 3 DF 4 UT 5 BG)");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_uitypes", NAMI_SYSCTL_RW, "I", (void *)2, 0,
	    sysctl_sweet_clpc, "KRN-07: work interval types that make a group UI (bit = type: 2 CA render server, 3 CA client, 4 HID, 7 frame compositor)");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_ut", NAMI_SYSCTL_RW, "I", (void *)3, 0,
	    sysctl_sweet_clpc, "KRN-07: UT bucket of UI groups on P too");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_target", NAMI_SYSCTL_RW, "I", (void *)4, 0,
	    sysctl_sweet_clpc, "KRN-07: FREQ: % of the frame budget a frame should use");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_hold_ms", NAMI_SYSCTL_RW, "I", (void *)5, 0,
	    sysctl_sweet_clpc, "KRN-07: FREQ: floor hold after the last frame");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_dump", NAMI_SYSCTL_RW, "I", (void *)6, 0,
	    sysctl_sweet_clpc, "KRN-07: write 1: klog the work interval table and UI groups");
	(void)nami_kpi_sysctl_add_proc("sched", "clpc_stats", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_sweet_clpc_stats, "KRN-07: SweetCLPC groups and counters");
	(void)nami_kpi_sysctl_add_proc("sched", "ui_rebal", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_ui_rebal, "SWEET UI 1163/DSP-04: 1 hold on idle big core, 2 pull off A55 when CPU6/7 idles, 4 hold on preempt-target running big core (default 7, 0 off)");
	(void)nami_kpi_sysctl_add_proc("sched", "ui_app_pull_us", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_ui_app_pull_us, "SWEET UI DSP-06: min A55 runtime (us) for Tier-2 subordinate appmain pull (0 off, default 2000)");
	(void)nami_kpi_sysctl_add_proc("sched", "silver_floor_khz", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_silver_floor, "Silver active idle DVFS floor in kHz (300000..1804800)");
	(void)nami_kpi_sysctl_add_proc("sched", "silver_sleep_khz", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_silver_sleep, "Silver display-off DVFS floor in kHz (300000..1804800)");
	(void)nami_kpi_sysctl_add_proc("sched", "idle", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_idle, "PSCI CPU_SUSPEND idle: 0 off, 1 pc, 2 rail-pc (1-7), 3 +CPU0, 4 +cluster(0x41002244), 5 +AOSS(0x4100c244)");
	(void)nami_kpi_sysctl_add_proc("sched", "idle_stats", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_sweet_idle_stats, "1621: PSCI CPU/cluster idle collapse counters");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_syssleep, "PWR-09: AP system sleep mode (0=off, 1=WFI, 2=PSCI cluster 0x41002244, 3=PSCI AOSS 0x4100c244)");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_wake", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_syssleep_wake, "PWR-09: wake source mask (1=pwrkey, 2=alarm, 4=modem IPCC, 8=USB DWC3, 16=WLAN CE; default 0x1f)");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_poll_ms", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_syssleep_poll_ms, "PWR-09: power-key poll interval during AP sleep in ms (0 = the PMIC interrupt only, default; 200 is used when it is not live)");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_alarm_s", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_syssleep_alarm_s, "PWR-09: arm/clear relative wake alarm in seconds from next AP sleep entry");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_stats", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_sweet_syssleep_stats, "PWR-09: AP system sleep counters, wake reasons, and PSCI/CPU/RPMh telemetry");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_log", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_sweet_syssleep_log, "PWR-20: the last 16 AP sleeps: length, wake reason, and how long each stage took until the panel was lit");
	(void)nami_kpi_sysctl_add_proc("sched", "syssleep_now", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_sweet_syssleep_now, "PWR-09: write 1 to request immediate IOPMrootDomain::sleepSystem() (requires kern.sweet_syssleep != 0)");
	(void)nami_kpi_sysctl_add_proc("power", "l3_boost", NAMI_SYSCTL_RW, "I", NULL, 0,
	    sysctl_nami_power_l3_boost, "Perf #13: L3 OSM clock boost (0=off/baseline, 1=dynamic on UI/big-core/GPU bursts, 2=pin max)");
	(void)nami_kpi_sysctl_add_proc("power", "l3_stats", NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_nami_power_l3_stats, "Perf #13: L3 OSM clock state, min/max MHz, boost count, active/idle ms, and cycle counter MHz");
}

static void
sweet_cpufreq_startup(void)
{
	cf_lock = nami_kpi_mtx_alloc("sweet_cpufreq");
	sweet_cpufreq_register_sysctls();
	nami_cpufreq_register(&sweet_cpufreq_ops);
	sweet_cpufreq_init();
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_PLATFORM, "cpufreq", sweet_cpufreq_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */
