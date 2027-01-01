/*
 * redfin (SM7250 "lito") temperatures: the two TSENS controllers, read only.
 * Linux: drivers/thermal/tsens2xxx.c (qcom,tsens26xx); addresses and the
 * sensor map from the live DT (thermal-zones, cooling maps):
 *
 *   tsens0 TM 0x0c263000: 0 aoss, 1-6 cpu0-5 (A55), 7-8 cpuss, 9 + 11 gold
 *       (CPU6: cpu-1-0/cpu-1-2 isolate cpu6), 10 + 12 prime (CPU7), 13-14 gpuss
 *   tsens1 TM 0x0c265000: 3 ddr, 6 npu, 7 camera
 *
 * Status of sensor n: TM + 0xa0 + 4n, bits 11:0 signed deci-degC, bit 21
 * valid; TM + 0xe4 bit 3 = first conversion round done. Nothing is written:
 * the boot loader / TZ configured the controllers, we only sample them.
 *
 * Every 5 s: one "SWEET THERMAL:" line; sysctl kern.sweet_temp_* (deci-degC).
 * Once at boot (after 20 s, read only): the PM7250B charger / gauge registers
 * later patches act on ("SWEET BATTERY: boot ...").
 * Boot-arg sweettherm=0: off.
 *
 * 0961: the 5 s tick also prints the "SWEET CPUFREQ:" busy/readback line, and
 * the command server's "w ..." lines land here (sweet_poke.c):
 *   w stat              temperatures + CPU busy/frequency/LMh now
 *   w freq DOM IDX      write a domain's perf state (DOM 0/s silver, 1/g gold, 2/p prime)
 *   w table [DOM]       print the frequency table(s)
 *   w gov 0|1 [MS]      DVFS governor off/on, tick MS (0963)
 *   w chg               charger/gauge registers now
 *   w chg wr ADDR VAL   one allow-listed charger write (hex, sweetchg=1 only; 0967)
 *   w chg apsd          rerun charger detection; w chg pol 0|1 charger policy off/on (0968)
 *   w cap N             force thermal level N (0-4) for a test, "w cap auto" back to the sensors
 *   w gpu N             GPU level cap N (0 = none) through sweet_gpu_level_cap()
 *
 * 0964 / GPU-30 / GPU-54 G4.4 thermal caps, sampled every 1 s (the log stays at 5 s); hot = the hottest
 * of gold, prime, cpuss, camera, and (when tcap bit 2 is set) gpu (die sensors):
 *   level 1 > 75 C (back below 70): gold <= 2.1 GHz (2092), prime <= 2.2 GHz (2188)
 *   level 2 > 80 C (back below 74): gold/prime <= 1.8 GHz (1728/1766)
 *   level 3 > 85 C (back below 78): gold/prime <= 1.2 GHz, silver <= 1.5 GHz, GPU level <= 2 (400 MHz)
 *   level 4 > 100 C (back below 90): gold/prime lowest row, silver <= 1.0 GHz, GPU level 1
 * Each change is logged once ("SWEET THERMAL: level A -> B ..."). Boot-arg namitcap / sweettcap and
 * runtime sysctl nami.power.tcap (default 7): bit 0 = CPU caps, bit 1 = GPU caps, bit 2 = include t_gpu
 * in hot; 0 = log levels only.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_cpufreq.h"
#include "nami_qcom_soc.h"
#include "nami_battery.h"
#include "nami_gpu.h"
#include "nami_kpi.h"
#include "nami_stall.h"    /* 1311 */

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void sweet_cpufreq_log(void);
extern void sweet_ui_bigcore_log(void);         /* 1041: osfmk/kern/sched_prim.c */
extern int sweet_cpufreq_set(unsigned dom, unsigned idx, const char *why);
extern void sweet_cpufreq_table_log(unsigned dom);
extern int sweet_cpufreq_gov(int on, unsigned period_ms);
extern void sweet_cpufreq_manual(unsigned dom);
extern int sweet_cpufreq_cap(unsigned dom, uint32_t max_khz);
void sweet_power_cmd(const char *s, const char *end);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
void sweet_thermal_start(void);

#define TS_SN_STATUS    0xa0u
#define TS_TRDY         0xe4u
#define TS_VALID        (1u << 21)
#define TS_NONE         (-9999)
#define TS_MAX_CTL      4u
#define TS_MAX_GRP_SENS 8u

enum ts_grp_id {
	TS_GRP_AOSS = 0,
	TS_GRP_SILVER,
	TS_GRP_GOLD,
	TS_GRP_PRIME,
	TS_GRP_CPUSS,
	TS_GRP_GPU,
	TS_GRP_DDR,
	TS_GRP_NPU,
	TS_GRP_CAMERA,
	TS_GRP_COUNT
};

struct ts_sensor_ref {
	uint8_t ctl;
	uint8_t id;
};

static uint64_t ts_tm_pa[TS_MAX_CTL];
static vm_offset_t ts_tm[TS_MAX_CTL];
static uint32_t ts_ctl_phandle[TS_MAX_CTL];
static unsigned ts_nctl;
static struct ts_sensor_ref ts_grp[TS_GRP_COUNT][TS_MAX_GRP_SENS];
static unsigned ts_grp_n[TS_GRP_COUNT];
#define TS_TCAP_CPU     (1u << 0)       /* apply CPU domain caps */
#define TS_TCAP_GPU     (1u << 1)       /* apply GPU level cap */
#define TS_TCAP_GPU_HOT (1u << 2)       /* include t_gpu in thermal hot calculation */
#define TS_TCAP_ALL     (TS_TCAP_CPU | TS_TCAP_GPU | TS_TCAP_GPU_HOT)

static unsigned ts_period_ms = 1000;    /* sample (0964 caps); log every 5th */
static unsigned ts_tcap = TS_TCAP_ALL;  /* namitcap / sweettcap / nami.power.tcap (default 7) */
static int ts_level;                    /* 0964/GPU-30 thermal level 0-4 */
static int ts_forced = -1;              /* "w cap N" */
static bool ts_cpu_capped;              /* whether non-zero CPU cap is currently applied */
static unsigned ts_gpu_capped;          /* last applied GPU level cap (0 = none) */
static int ts_gpu_cap_err_lvl = -1;     /* rate-limit GPU cap error logs when GPU kext is absent */
static LCK_GRP_DECLARE(ts_grp_lck, "sweet_thermal");
static LCK_MTX_DECLARE(ts_lock, &ts_grp_lck);   /* sampling + policy: thread vs "w" commands */
static unsigned ts_chg = 1;             /* 0968 charger policy (sweetchgpol=0: off; writes need sweetchg=1) */

/* Published values, deci-degC (TS_NONE = not read). */
static int t_aoss = TS_NONE, t_silver = TS_NONE, t_gold = TS_NONE, t_prime = TS_NONE;
static int t_cpuss = TS_NONE, t_gpu = TS_NONE, t_ddr = TS_NONE, t_npu = TS_NONE;
static int t_camera = TS_NONE, t_max = TS_NONE;

SYSCTL_INT(_nami_power, OID_AUTO, temp_aoss, CTLFLAG_RD | CTLFLAG_LOCKED, &t_aoss, 0, "aoss, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_silver, CTLFLAG_RD | CTLFLAG_LOCKED, &t_silver, 0, "hottest A55, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_gold, CTLFLAG_RD | CTLFLAG_LOCKED, &t_gold, 0, "gold cluster, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_prime, CTLFLAG_RD | CTLFLAG_LOCKED, &t_prime, 0, "prime cluster, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_cpuss, CTLFLAG_RD | CTLFLAG_LOCKED, &t_cpuss, 0, "CPU subsystem, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_gpu, CTLFLAG_RD | CTLFLAG_LOCKED, &t_gpu, 0, "GPU, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_ddr, CTLFLAG_RD | CTLFLAG_LOCKED, &t_ddr, 0, "DDR, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_npu, CTLFLAG_RD | CTLFLAG_LOCKED, &t_npu, 0, "NPU, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_camera, CTLFLAG_RD | CTLFLAG_LOCKED, &t_camera, 0, "camera block, deci-degC");
SYSCTL_INT(_nami_power, OID_AUTO, temp_max, CTLFLAG_RD | CTLFLAG_LOCKED, &t_max, 0, "hottest sensor, deci-degC");

static uint32_t
ts_rd(unsigned ctl, unsigned off)
{
	sweet_mmio_enter("tsens", ts_tm_pa[ctl] + off);     /* 1311 */
	uint32_t v = *(volatile uint32_t *)(ts_tm[ctl] + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	sweet_mmio_exit();
	return v;
}

/* One sensor, deci-degC, or TS_NONE (controller not ready / never valid). */
static int
ts_read(unsigned ctl, unsigned n)
{
	if (ctl >= ts_nctl || !ts_tm[ctl] || !(ts_rd(ctl, TS_TRDY) & (1u << 3))) {
		return TS_NONE;
	}
	uint32_t code = 0, prev = 0xffffffffu;
	for (unsigned i = 0; i < 3; i++) {
		code = ts_rd(ctl, TS_SN_STATUS + 4u * n);
		if (code & TS_VALID) {
			break;
		}
		/* tsens2xxx: no valid bit in three reads -> take two equal samples */
		if ((code & 0xfffu) == (prev & 0xfffu)) {
			break;
		}
		prev = code;
	}
	int v = (int)(code & 0xfffu);
	if (v & 0x800) {
		v -= 0x1000;
	}
	return v;
}

static int
ts_max2(int a, int b)
{
	return a > b ? a : b;
}

static int
ts_read_grp(enum ts_grp_id g)
{
	int m = TS_NONE;
	for (unsigned i = 0; i < ts_grp_n[g]; i++) {
		int v = ts_read(ts_grp[g][i].ctl, ts_grp[g][i].id);
		m = ts_max2(m, v);
	}
	return m;
}

static void
ts_sample(void)
{
	t_aoss   = ts_read_grp(TS_GRP_AOSS);
	t_silver = ts_read_grp(TS_GRP_SILVER);
	t_gold   = ts_read_grp(TS_GRP_GOLD);
	t_prime  = ts_read_grp(TS_GRP_PRIME);
	t_cpuss  = ts_read_grp(TS_GRP_CPUSS);
	t_gpu    = ts_read_grp(TS_GRP_GPU);
	t_ddr    = ts_read_grp(TS_GRP_DDR);
	t_npu    = ts_read_grp(TS_GRP_NPU);
	t_camera = ts_read_grp(TS_GRP_CAMERA);
	int m = TS_NONE;
	const int all[] = { t_aoss, t_silver, t_gold, t_prime, t_cpuss, t_gpu, t_ddr, t_npu, t_camera };
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		m = ts_max2(m, all[i]);
	}
	t_max = m;
}

/* 1062: for sweet_torch.c without the PMIC temperature alarm: the camera block's tsens, else the hottest; TS_NONE (-9999) = none */
int sweet_thermal_torch_dc(void);
int
sweet_thermal_torch_dc(void)
{
	return t_camera != TS_NONE ? t_camera : t_max;
}

/* "41.3" or "--" */
static const char *
ts_fmt(char *buf, size_t len, int v)
{
	if (v == TS_NONE) {
		snprintf(buf, len, "--");
	} else {
		snprintf(buf, len, "%s%d.%d", v < 0 ? "-" : "", (v < 0 ? -v : v) / 10, (v < 0 ? -v : v) % 10);
	}
	return buf;
}

static void
ts_log(void)
{
	char a[9][12];
	printf("SWEET THERMAL: silver %s gold %s prime %s cpuss %s gpu %s ddr %s cam %s npu %s aoss %s C\n",
	    ts_fmt(a[0], 12, t_silver), ts_fmt(a[1], 12, t_gold), ts_fmt(a[2], 12, t_prime),
	    ts_fmt(a[3], 12, t_cpuss), ts_fmt(a[4], 12, t_gpu), ts_fmt(a[5], 12, t_ddr),
	    ts_fmt(a[6], 12, t_camera), ts_fmt(a[7], 12, t_npu), ts_fmt(a[8], 12, t_aoss));
}

/*
 * PM7250B (SID 2) registers the charger / battery patches depend on, read
 * once through the observer. Names: Linux smb5-reg.h / qg-reg.h.
 */
static const struct {
	uint16_t addr;
	const char *name;
} ts_pmic_regs[] = {
	{ 0x1006, "CHGR_STATUS_1" }, { 0x1007, "CHGR_STATUS_2" }, { 0x100d, "CHGR_STATUS_7" },
	{ 0x1042, "CHARGING_ENABLE_CMD" }, { 0x1061, "FCC_CFG" }, { 0x1070, "FV_CFG" },
	{ 0x1090, "JEITA_EN_CFG" }, { 0x1106, "ICL_MAX_STATUS" }, { 0x1107, "ICL_STATUS" },
	{ 0x1108, "AICL_ICL_STATUS" }, { 0x110a, "AICL_STATUS" }, { 0x110b, "POWER_PATH" },
	{ 0x1307, "APSD_STATUS" }, { 0x1308, "APSD_RESULT" }, { 0x1310, "USBIN_INT_RT" },
	{ 0x1340, "USBIN_CMD_IL" }, { 0x1342, "CMD_ICL_OVERRIDE" }, { 0x1365, "USBIN_LOAD_CFG" },
	{ 0x1366, "USBIN_ICL_OPTIONS" }, { 0x1370, "USBIN_CURRENT_LIMIT_CFG" },
	{ 0x1506, "TYPE_C_SNK_STATUS" }, { 0x1606, "TEMP_RANGE" }, { 0x1607, "DIE_TEMP" },
	{ 0x1609, "CONN_TEMP" }, { 0x1651, "WD_CFG" }, { 0x1653, "SNARL_BARK_BITE_WD_CFG" },
	{ 0x4805, "QG_SUBTYPE" }, { 0x48c6, "QG_BURST_AVG_I_LO" }, { 0x48c7, "QG_BURST_AVG_I_HI" },
	{ 0xb146, "SDAM_VALID" }, { 0xb147, "SDAM_SOC" }, { 0xb148, "SDAM_TEMP_LO" },
	{ 0xb149, "SDAM_TEMP_HI" },
};

/* Prints the table above, 6 registers per line. Also used by "w chg" before the charger patch. */
void sweet_thermal_pmic_dump(const char *why);
void
sweet_thermal_pmic_dump(const char *why)
{
	if (sweet_spmi_init() != 0) {
		printf("SWEET BATTERY: %s regs: SPMI unavailable\n", why);
		return;
	}
	const unsigned n = sizeof(ts_pmic_regs) / sizeof(ts_pmic_regs[0]);
	for (unsigned i = 0; i < n; i += 6) {
		char line[200];
		int len = snprintf(line, sizeof(line), "SWEET BATTERY: %s regs", why);
		for (unsigned j = i; j < n && j < i + 6; j++) {
			uint8_t v = 0;
			int rc = sweet_spmi_read(2, ts_pmic_regs[j].addr, &v);
			if (rc) {
				len += snprintf(line + len, sizeof(line) - len, " %04x=??", ts_pmic_regs[j].addr);
			} else {
				len += snprintf(line + len, sizeof(line) - len, " %04x=%02x", ts_pmic_regs[j].addr, v);
			}
		}
		printf("%s\n", line);
	}
	/* Decoded: the four facts P6-P8 need first. */
	uint8_t fcc = 0, fv = 0, jeita = 0, wd = 0, sbb = 0, icl = 0, valid = 0, soc = 0;
	if (!sweet_spmi_read(2, 0x1061, &fcc) && !sweet_spmi_read(2, 0x1070, &fv) &&
	    !sweet_spmi_read(2, 0x1090, &jeita) && !sweet_spmi_read(2, 0x1651, &wd) &&
	    !sweet_spmi_read(2, 0x1653, &sbb) && !sweet_spmi_read(2, 0x1370, &icl) &&
	    !sweet_spmi_read(2, 0xb146, &valid) && !sweet_spmi_read(2, 0xb147, &soc)) {
		printf("SWEET BATTERY: %s FCC %u mA FV %u mV ICL cfg %u mA JEITA_EN %02x WD_CFG %02x (bark int %d, "
		    "timer on plugin %d) SBB %02x (bite disables charging %d) SDAM valid %u soc %u%%\n",
		    why, fcc * 50u, 3600u + fv * 10u, icl * 50u, jeita, wd, (wd >> 6) & 1, (wd >> 1) & 1, sbb,
		    (sbb >> 7) & 1, valid, soc);
	}
}

/* 0964 / GPU-30: caps per level. silver, gold, prime kHz (0 = none; 1 = lowest row); GPU level (0 = none). */
#define TS_MAX_LEVEL 4
static const struct {
	uint32_t khz[3];
	unsigned gpu;
	int up, down;           /* enter above up, leave below down (deci-degC) */
} ts_levels[TS_MAX_LEVEL + 1] = {
	{ { 0, 0, 0 }, 0, 0, 0 },
	{ { 0, 2100000, 2200000 }, 0, 750, 700 },
	{ { 0, 1800000, 1800000 }, 0, 800, 740 },
	{ { 1500000, 1200000, 1200000 }, 2, 850, 780 },
	{ { 1000000, 1, 1 }, 1, 1000, 900 },
};

static int
ts_hot_calc(void)
{
	int hot = ts_max2(ts_max2(t_gold, t_prime), ts_max2(t_cpuss, t_camera));
	if ((ts_tcap & TS_TCAP_GPU_HOT) && t_gpu != TS_NONE) {
		hot = ts_max2(hot, t_gpu);
	}
	return hot;
}

static void
ts_apply_level_locked(int level, int hot, bool force_sync)
{
	char b[12];
	unsigned want_gpu = (ts_tcap & TS_TCAP_GPU) ? ts_levels[level].gpu : 0u;
	bool gpu_mismatch = (want_gpu != ts_gpu_capped);
	if (level == ts_level && !force_sync && !gpu_mismatch) {
		return;
	}
	if (level != ts_level) {
		printf("SWEET THERMAL: level %d -> %d (hot %s C%s, tcap %u): silver %u gold %u prime %u MHz cap, gpu %u%s\n",
		    ts_level, level, ts_fmt(b, sizeof(b), hot), ts_forced >= 0 ? ", forced" : "", ts_tcap,
		    ts_levels[level].khz[0] / 1000, ts_levels[level].khz[1] / 1000, ts_levels[level].khz[2] / 1000,
		    ts_levels[level].gpu, (ts_tcap & (TS_TCAP_CPU | TS_TCAP_GPU)) ? "" : " (tcap caps off)");
		ts_level = level;
		ts_gpu_cap_err_lvl = -1;
	}
	bool want_cpu = (ts_tcap & TS_TCAP_CPU) != 0;
	if (want_cpu || ts_cpu_capped) {
		unsigned ndom = nami_cpufreq_ndom();
		if (ndom == 0) {
			ndom = 3;
		}
		for (unsigned d = 0; d < ndom; d++) {
			unsigned k = d < 3 ? d : 2;
			(void)sweet_cpufreq_cap(d, want_cpu ? ts_levels[level].khz[k] : 0u);
		}
		ts_cpu_capped = want_cpu &&
		    (ts_levels[level].khz[0] != 0 || ts_levels[level].khz[1] != 0 || ts_levels[level].khz[2] != 0);
	}
	if (gpu_mismatch || (force_sync && want_gpu != 0)) {
		int rc = nami_gpu_level_cap(want_gpu);
		if (rc == 0) {
			ts_gpu_capped = want_gpu;
			ts_gpu_cap_err_lvl = -1;
		} else {
			if (want_gpu == 0) {
				ts_gpu_capped = 0;
			}
			if (ts_gpu_cap_err_lvl != level) {
				ts_gpu_cap_err_lvl = level;
				printf("SWEET THERMAL: gpu cap %u -> %d\n", want_gpu, rc);
			}
		}
	}
}

static void
ts_policy_locked(bool force_sync)
{
	int hot = ts_hot_calc();
	int level = ts_level;
	if (ts_forced >= 0) {
		level = ts_forced;
	} else if (hot == TS_NONE) {
		if (force_sync && level > 0) {
			level = 0;
		} else if (!force_sync) {
			return;
		}
	} else {
		while (level < TS_MAX_LEVEL && hot > ts_levels[level + 1].up) {
			level++;
		}
		while (level > 0 && hot < ts_levels[level].down) {
			level--;
		}
	}
	ts_apply_level_locked(level, hot, force_sync);
}

static void
ts_policy(void)
{
	ts_policy_locked(false);
}

static unsigned
ts_cap_mhz_fmt(uint32_t khz)
{
	if (khz == 0) {
		return 0;
	}
	return khz == 1u ? 1u : (khz / 1000u);
}

static int
sysctl_nami_power_tcap SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)__atomic_load_n(&ts_tcap, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > (int)TS_TCAP_ALL) {
		return EINVAL;
	}
	lck_mtx_lock(&ts_lock);
	unsigned old = ts_tcap;
	ts_tcap = (unsigned)val;
	ts_policy_locked(true);
	lck_mtx_unlock(&ts_lock);
	printf("SWEET THERMAL: tcap %u -> %u (cpu=%u gpu=%u gpu_hot=%u)\n",
	    old, (unsigned)val,
	    ((unsigned)val & TS_TCAP_CPU) ? 1u : 0u,
	    ((unsigned)val & TS_TCAP_GPU) ? 1u : 0u,
	    ((unsigned)val & TS_TCAP_GPU_HOT) ? 1u : 0u);
	return 0;
}
SYSCTL_PROC(_nami_power, OID_AUTO, tcap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_power_tcap, "I",
    "GPU-54 G4.4: thermal cap policy mask (bit 0=CPU caps, bit 1=GPU caps, bit 2=t_gpu in hot; default 7)");

static int
sysctl_nami_power_thermal_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	char bhot[12], bgold[12], bprime[12], bcpuss[12], bgpu[12], bcam[12];
	lck_mtx_lock(&ts_lock);
	int level = ts_level;
	int forced = ts_forced;
	unsigned tcap = ts_tcap;
	int hot = ts_hot_calc();
	int gold = t_gold, prime = t_prime, cpuss = t_cpuss, gpu = t_gpu, cam = t_camera;
	unsigned cpu_s = (tcap & TS_TCAP_CPU) ? ts_cap_mhz_fmt(ts_levels[level].khz[0]) : 0u;
	unsigned cpu_g = (tcap & TS_TCAP_CPU) ? ts_cap_mhz_fmt(ts_levels[level].khz[1]) : 0u;
	unsigned cpu_p = (tcap & TS_TCAP_CPU) ? ts_cap_mhz_fmt(ts_levels[level].khz[2]) : 0u;
	unsigned cap_gpu = (tcap & TS_TCAP_GPU) ? ts_levels[level].gpu : 0u;
	lck_mtx_unlock(&ts_lock);
	snprintf(buf, sizeof(buf),
	    "level=%d forced=%d tcap=%u hot=%s gold=%s prime=%s cpuss=%s gpu=%s cam=%s cap_cpu=%u/%u/%uMHz cap_gpu=%u",
	    level, forced, tcap,
	    ts_fmt(bhot, sizeof(bhot), hot),
	    ts_fmt(bgold, sizeof(bgold), gold),
	    ts_fmt(bprime, sizeof(bprime), prime),
	    ts_fmt(bcpuss, sizeof(bcpuss), cpuss),
	    ts_fmt(bgpu, sizeof(bgpu), gpu),
	    ts_fmt(bcam, sizeof(bcam), cam),
	    cpu_s, cpu_g, cpu_p, cap_gpu);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_power, OID_AUTO, thermal_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_power_thermal_stats, "A",
    "GPU-54 G4.4: thermal policy level, tcap mask, hot/sensor temperatures, and active CPU/GPU caps");

static void
ts_thread(void *arg __unused, wait_result_t wr __unused)
{
	static int ts_chan;
	unsigned elapsed = 0, ticks = 0;
	bool dumped = false;
	for (;;) {
		sweet_stall_beat(SWEET_STALL_TS, "ts:lock");     /* 1311 */
		lck_mtx_lock(&ts_lock);
		SWEET_WHERE(SWEET_STALL_TS, "ts:sample");
		ts_sample();
		SWEET_WHERE(SWEET_STALL_TS, "ts:policy");
		ts_policy();
		lck_mtx_unlock(&ts_lock);
		/* KRN-18: run PM7250B BCL brownout polling at 1 s cadence independently of charger/boot-dump gates */
		SWEET_WHERE(SWEET_STALL_TS, "ts:bcl_tick");
		nami_bcl_tick();
		if ((ticks++ % 5) != 0) {
			goto next_tick;
		}
		SWEET_WHERE(SWEET_STALL_TS, "ts:log");
		ts_log();
		SWEET_WHERE(SWEET_STALL_TS, "ts:cpufreq_log");
		sweet_cpufreq_log();
		SWEET_WHERE(SWEET_STALL_TS, "ts:bigcore_log");
		sweet_ui_bigcore_log();         /* 1041 */
		if (!dumped && elapsed >= 20000) {
			dumped = true;
			SWEET_WHERE(SWEET_STALL_TS, "ts:pmic_dump");
			sweet_thermal_pmic_dump("boot");
		}
		if (dumped && ts_chg) {
			SWEET_WHERE(SWEET_STALL_TS, "ts:charger_tick");
			nami_charger_tick();   /* 0968, after the boot register dump */
		}
next_tick:;
		SWEET_WHERE(SWEET_STALL_TS, "ts:sleep");
		uint64_t deadline;
		clock_interval_to_deadline(ts_period_ms, NSEC_PER_MSEC, &deadline);
		(void)assert_wait_deadline(&ts_chan, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
		elapsed += ts_period_ms;
	}
}

/* "w ..." command parsing */
static bool
pc_word(const char **p, const char *end, char *out, size_t len)
{
	const char *s = *p;
	while (s < end && (*s == ' ' || *s == '\t')) {
		s++;
	}
	size_t n = 0;
	while (s < end && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r' && *s) {
		if (n + 1 < len) {
			out[n++] = *s;
		}
		s++;
	}
	out[n] = 0;
	*p = s;
	return n > 0;
}

static bool
pc_num(const char **p, const char *end, unsigned *out)
{
	char w[16];
	if (!pc_word(p, end, w, sizeof(w)) || w[0] < '0' || w[0] > '9') {
		return false;
	}
	unsigned v = 0;
	for (const char *c = w; *c >= '0' && *c <= '9'; c++) {
		v = v * 10 + (unsigned)(*c - '0');
	}
	*out = v;
	return true;
}

/* hex with or without 0x */
static unsigned
pc_hex(const char *w)
{
	unsigned v = 0;
	if (w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) {
		w += 2;
	}
	for (; *w; w++) {
		unsigned c = (unsigned char)*w;
		unsigned d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
		    c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
		if (d > 15) {
			break;
		}
		v = v * 16 + d;
	}
	return v;
}

/* DOM: 0/1/2 or s(ilver)/g(old)/p(rime) */
static bool
pc_dom(const char **p, const char *end, unsigned *out)
{
	char w[16];
	if (!pc_word(p, end, w, sizeof(w))) {
		return false;
	}
	switch (w[0]) {
	case '0': case 's': *out = 0; return true;
	case '1': case 'g': *out = 1; return true;
	case '2': case 'p': *out = 2; return true;
	default: return false;
	}
}

static bool
pc_is(const char *w, const char *name)
{
	return strncmp(w, name, strlen(name) + 1) == 0;
}

void
sweet_power_cmd(const char *s, const char *end)
{
	char w[16];
	unsigned dom = 0, idx = 0;
	if (!pc_word(&s, end, w, sizeof(w))) {
		return;
	}
	if (pc_is(w, "stat") || pc_is(w, "temp")) {
		if (ts_tm[0]) {
			ts_sample();
			ts_log();
		}
		sweet_cpufreq_log();
	} else if (pc_is(w, "freq")) {
		if (!pc_dom(&s, end, &dom) || !pc_num(&s, end, &idx)) {
			printf("SWEET POWER: usage: w freq DOM(0-2|s|g|p) IDX\n");
			return;
		}
		sweet_cpufreq_manual(dom);
		if (sweet_cpufreq_set(dom, idx, "w freq") < 0) {
			printf("SWEET POWER: w freq %u %u refused (no such domain/index)\n", dom, idx);
		}
	} else if (pc_is(w, "table")) {
		if (pc_dom(&s, end, &dom)) {
			sweet_cpufreq_table_log(dom);
		} else {
			unsigned ndom = nami_cpufreq_ndom();
			if (ndom == 0) {
				ndom = 3;
			}
			for (unsigned d = 0; d < ndom; d++) {
				sweet_cpufreq_table_log(d);
			}
		}
	} else if (pc_is(w, "gov")) {
		unsigned on = 0, ms = 0;
		if (!pc_num(&s, end, &on)) {
			printf("SWEET POWER: usage: w gov 0|1 [MS]\n");
			return;
		}
		(void)pc_num(&s, end, &ms);
		if (sweet_cpufreq_gov(on != 0, ms) < 0) {
			printf("SWEET POWER: governor unavailable\n");
		}
	} else if (pc_is(w, "boost")) {
		/* 0970: w boost 0|1: the big-core policy and the touch/animation boost */
		extern void sweet_cpufreq_boost_set(int on);
		unsigned on = 0;
		if (!pc_num(&s, end, &on)) {
			printf("SWEET POWER: usage: w boost 0|1\n");
			return;
		}
		sweet_cpufreq_boost_set(on != 0);
	} else if (pc_is(w, "cap")) {
		unsigned n = 0;
		lck_mtx_lock(&ts_lock);
		if (pc_num(&s, end, &n) && n <= TS_MAX_LEVEL) {
			ts_forced = (int)n;
		} else {
			ts_forced = -1;
		}
		ts_sample();
		ts_policy_locked(true);
		int lvl = ts_level;
		int forced = ts_forced;
		lck_mtx_unlock(&ts_lock);
		printf("SWEET POWER: thermal level %d (%s)\n", lvl, forced >= 0 ? "forced" : "sensors");
	} else if (pc_is(w, "gpu")) {
		unsigned n = 0;
		(void)pc_num(&s, end, &n);
		printf("SWEET POWER: gpu level cap %u -> %d\n", n, nami_gpu_level_cap(n));
	} else if (pc_is(w, "chg")) {
		char sub[8];
		if (pc_word(&s, end, sub, sizeof(sub)) && pc_is(sub, "wr")) {
			char a[12], v[8];
			if (!pc_word(&s, end, a, sizeof(a)) || !pc_word(&s, end, v, sizeof(v))) {
				printf("SWEET POWER: usage: w chg wr ADDR VAL (hex)\n");
				return;
			}
			unsigned addr = pc_hex(a), val = pc_hex(v);
			printf("SWEET POWER: w chg wr %04x %02x -> %d\n", addr, val, sweet_spmi_write(2, addr, (uint8_t)val));
			return;
		}
		if (pc_is(sub, "apsd")) {
			nami_charger_apsd();
			return;
		}
		if (pc_is(sub, "pol")) {
			unsigned n = 1;
			(void)pc_num(&s, end, &n);
			ts_chg = n;
			printf("SWEET POWER: charger policy %s\n", n ? "on" : "off");
			return;
		}
		nami_charger_dump();
	} else {
		printf("SWEET POWER: unknown \"w %s\" (stat, freq, table, gov, boost, cap, gpu, chg)\n", w);
	}
}

static void
ts_grp_add(enum ts_grp_id g, uint8_t ctl, uint8_t id)
{
	for (unsigned i = 0; i < ts_grp_n[g]; i++) {
		if (ts_grp[g][i].ctl == ctl && ts_grp[g][i].id == id) {
			return;
		}
	}
	if (ts_grp_n[g] < TS_MAX_GRP_SENS) {
		ts_grp[g][ts_grp_n[g]].ctl = ctl;
		ts_grp[g][ts_grp_n[g]].id = id;
		ts_grp_n[g]++;
	}
}

static bool
ts_ends_with(const char *s, const char *suf)
{
	size_t sl = strlen(s), fl = strlen(suf);
	return sl >= fl && strcmp(s + sl - fl, suf) == 0;
}

static bool
ts_discover_fdt(void)
{
	if (!nami_fdt_available()) {
		return false;
	}
	ts_nctl = 0;
	int depth = 0;
	nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
	while ((n = nami_fdt_next_node(n, &depth)) != NAMI_FDT_NODE_INVALID && ts_nctl < TS_MAX_CTL) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_compatible_has_prefix(n, "qcom,tsens")) {
			continue;
		}
		uint64_t pa = 0;
		if (!nami_fdt_get_reg_by_name(n, "tsens_tm_physical", &pa, NULL) &&
		    !nami_fdt_get_reg_by_name(n, "tm", &pa, NULL) &&
		    !nami_fdt_get_reg(n, 1, &pa, NULL)) {
			continue;
		}
		uint32_t ph = 0;
		(void)nami_fdt_get_u32(n, "phandle", &ph);
		ts_tm_pa[ts_nctl] = pa;
		ts_ctl_phandle[ts_nctl] = ph;
		ts_nctl++;
	}
	if (ts_nctl == 0) {
		return false;
	}
	nami_fdt_node_t tz = nami_fdt_find_path("/thermal-zones");
	if (tz == NAMI_FDT_NODE_INVALID) {
		tz = nami_fdt_find_path("/soc/thermal-zones");
	}
	if (tz == NAMI_FDT_NODE_INVALID) {
		return false;
	}
	/* First pass: check whether cpu-2-* zones exist (distinguishes 3-name vs SM7250 even/odd cpu-1-* layout). */
	bool has_cpu2 = false;
	for (nami_fdt_node_t z = nami_fdt_first_child(tz); z != NAMI_FDT_NODE_INVALID; z = nami_fdt_next_sibling(z)) {
		const char *nm = nami_fdt_node_name(z);
		if (nm && strncmp(nm, "cpu-2-", 6) == 0) {
			has_cpu2 = true;
			break;
		}
	}
	unsigned mapped = 0;
	for (nami_fdt_node_t z = nami_fdt_first_child(tz); z != NAMI_FDT_NODE_INVALID; z = nami_fdt_next_sibling(z)) {
		const char *nm = nami_fdt_node_name(z);
		if (!nm || ts_ends_with(nm, "-step") || ts_ends_with(nm, "-lowf") ||
		    ts_ends_with(nm, "-lowc") || ts_ends_with(nm, "-pop")) {
			continue;
		}
		if (nami_fdt_u32_count(z, "thermal-sensors") < 2) {
			continue;
		}
		uint32_t ph = 0, sid = 0;
		if (!nami_fdt_get_u32_index(z, "thermal-sensors", 0, &ph) ||
		    !nami_fdt_get_u32_index(z, "thermal-sensors", 1, &sid) || sid >= 16u) {
			continue;
		}
		int ctl = -1;
		for (unsigned c = 0; c < ts_nctl; c++) {
			if (ts_ctl_phandle[c] != 0 && ts_ctl_phandle[c] == ph) {
				ctl = (int)c;
				break;
			}
		}
		if (ctl < 0) {
			continue;
		}
		enum ts_grp_id g = TS_GRP_COUNT;
		if (strncmp(nm, "aoss0", 5) == 0 || strncmp(nm, "aoss-0", 6) == 0) {
			g = TS_GRP_AOSS;
		} else if (strncmp(nm, "cpu-0-", 6) == 0) {
			g = TS_GRP_SILVER;
		} else if (strncmp(nm, "cpu-2-", 6) == 0) {
			g = TS_GRP_PRIME;
		} else if (strncmp(nm, "cpu-1-", 6) == 0) {
			if (has_cpu2) {
				g = TS_GRP_GOLD;
			} else {
				unsigned idx = (nm[6] >= '0' && nm[6] <= '9') ? (unsigned)(nm[6] - '0') : 0u;
				g = (idx & 1u) ? TS_GRP_PRIME : TS_GRP_GOLD;
			}
		} else if (strncmp(nm, "cpuss", 5) == 0) {
			g = TS_GRP_CPUSS;
		} else if (strncmp(nm, "gpuss", 5) == 0 || strncmp(nm, "gpu-", 4) == 0) {
			g = TS_GRP_GPU;
		} else if (strncmp(nm, "ddr", 3) == 0) {
			g = TS_GRP_DDR;
		} else if (strncmp(nm, "npu", 3) == 0 || strncmp(nm, "nsp", 3) == 0) {
			g = TS_GRP_NPU;
		} else if (strncmp(nm, "camera", 6) == 0 || strncmp(nm, "cam-", 4) == 0) {
			g = TS_GRP_CAMERA;
		}
		if (g != TS_GRP_COUNT) {
			ts_grp_add(g, (uint8_t)ctl, (uint8_t)sid);
			mapped++;
		}
	}
	return mapped > 0;
}

static bool
ts_discover_board_fallback(void)
{
	ts_nctl = 0;
	if (!nami_soc_pa(NAMI_PA_TSENS0_TM, &ts_tm_pa[0])) {
		return false;
	}
	ts_nctl = 1;
	if (nami_soc_pa(NAMI_PA_TSENS1_TM, &ts_tm_pa[1])) {
		ts_nctl = 2;
	}
	ts_grp_add(TS_GRP_AOSS, 0, 0);
	for (uint8_t i = 1; i <= 6; i++) {
		ts_grp_add(TS_GRP_SILVER, 0, i);
	}
	ts_grp_add(TS_GRP_CPUSS, 0, 7);
	ts_grp_add(TS_GRP_CPUSS, 0, 8);
	ts_grp_add(TS_GRP_GOLD, 0, 9);
	ts_grp_add(TS_GRP_GOLD, 0, 11);
	ts_grp_add(TS_GRP_PRIME, 0, 10);
	ts_grp_add(TS_GRP_PRIME, 0, 12);
	ts_grp_add(TS_GRP_GPU, 0, 13);
	ts_grp_add(TS_GRP_GPU, 0, 14);
	if (ts_nctl > 1) {
		ts_grp_add(TS_GRP_DDR, 1, 3);
		ts_grp_add(TS_GRP_NPU, 1, 6);
		ts_grp_add(TS_GRP_CAMERA, 1, 7);
	}
	return true;
}

void
sweet_thermal_start(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweettherm", &on, sizeof(on));
	PE_parse_boot_argn("sweettcap", &ts_tcap, sizeof(ts_tcap));
	PE_parse_boot_argn("namitcap", &ts_tcap, sizeof(ts_tcap));
	ts_tcap &= TS_TCAP_ALL;
	PE_parse_boot_argn("sweetchgpol", &ts_chg, sizeof(ts_chg));
	if (!on) {
		printf("SWEET THERMAL: off (sweettherm=0)\n");
		return;
	}
	bool from_fdt = ts_discover_fdt();
	if (!from_fdt && !ts_discover_board_fallback()) {
		printf("SWEET THERMAL: no TSENS controllers discovered (FDT/board), skipping\n");
		return;
	}
	unsigned mapped_ctl = 0;
	for (unsigned c = 0; c < ts_nctl; c++) {
		ts_tm[c] = ml_io_map((vm_offset_t)ts_tm_pa[c], 0x1000);
		if (ts_tm[c]) {
			mapped_ctl++;
		}
	}
	if (mapped_ctl == 0) {
		printf("SWEET THERMAL: map failed\n");
		return;
	}
	printf("SWEET THERMAL: %u/%u controllers from %s (groups: aoss=%u sil=%u gld=%u prm=%u cpuss=%u gpu=%u ddr=%u npu=%u cam=%u)\n",
	    mapped_ctl, ts_nctl, from_fdt ? "fdt" : "board",
	    ts_grp_n[TS_GRP_AOSS], ts_grp_n[TS_GRP_SILVER], ts_grp_n[TS_GRP_GOLD], ts_grp_n[TS_GRP_PRIME],
	    ts_grp_n[TS_GRP_CPUSS], ts_grp_n[TS_GRP_GPU], ts_grp_n[TS_GRP_DDR], ts_grp_n[TS_GRP_NPU],
	    ts_grp_n[TS_GRP_CAMERA]);
	thread_t t;
	if (kernel_thread_start(ts_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

#include <kern/startup.h>
#include "nami_thermal.h"

static const struct nami_thermal_ops sweet_thermal_ops = {
	NAMI_OPS_INIT(NAMI_THERMAL_OPS_ABI_VERSION, struct nami_thermal_ops),
	.torch_dc = sweet_thermal_torch_dc,
};

static void
sweet_thermal_register_ops(void)
{
	(void)nami_thermal_register(&sweet_thermal_ops);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, sweet_thermal_register_ops);

#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
#include "nami_startup.h"
static void
sweet_thermal_register_poke(void)
{
	nami_poke_register_op('w', true, sweet_power_cmd);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_PLATFORM, "thermal_poke", sweet_thermal_register_poke);
#endif
#endif /* ARM64_BOARD_CONFIG_NAMI */
