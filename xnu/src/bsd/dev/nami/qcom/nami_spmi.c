/*
 * Battery-only adaptation of input/sweet_keys.c, observer EXT_READL.
 * PMIC READ ONLY. The only MMIO store issues a one-byte read command.
 * No interrupt clear, peripheral enable, charger config, or PMIC writes.
 * Init is serialized by the single built-in SweetBattery personality.
 * Battery APIDs are disjoint from the existing keys' 008/4c1 APIDs.
 * Also the PM8150 RTC (peripheral 0x60) for the time of day (SweetPlatformExpert.cpp).
 * redfin: the battery blocks are on PM7250B (SID 2), the RTC stays on SID 0.
 *
 * redfin (0967): the one exception to "read only": sweet_spmi_write(), off unless
 * boot-arg sweetchg=1, and then only for the SMB5 charger registers in
 * sp_write_ok[] (FCC 0x1061, FV 0x1070, CMD_APSD 0x1341, CMD_ICL_OVERRIDE
 * 0x1342, USBIN_LOAD_CFG 0x1365, USBIN_ICL_OPTIONS 0x1366,
 * USBIN_CURRENT_LIMIT_CFG 0x1370). Linux spmi-pmic-arb.c v5: the APID's
 * channel at chnls 0x0c600000 + 0x10000 * APID, WDATA0 +0x10, CMD +0x00 =
 * EXT_WRITEL (opcode 0) << 27 | addr[7:0] << 4 | byte count - 1, STATUS +0x08
 * (bit 0 done, 1 failure, 2 denied, 3 dropped); the APID must be owned by EE 0
 * (cnfg 0x0c40a000 + 0x700 + 4 * APID, bits 2:0). Every write is read back
 * through the observer and logged ("SWEET CHG: write ...").
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <pexpert/pexpert.h>
#include "nami_spmi.h"
#include "nami_stall.h"    /* 1311 */
#include <kern/thread.h>      /* 1130 */
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "nami_kpi.h"
#include "nami_startup.h"

/*
 * 1129 (port of Yofuness/ios-flame xnu 0197 + 0201, MIT, "Copyright (c) 2026 dipa-studio"; sunfish PM6150 ->
 * redfin PM8150, SID 0, PON peripheral 0x08): why the PMIC powered the phone on, read once when SPMI comes up
 * (the first RTC read at boot), READ ONLY (observer EXT_READL of 0x800-0x81f and 0x88f; nothing is cleared).
 * One klog line "SWEET PON: ..." and the same text as kern.sweet_pon (RD string). Boot-arg sweetpon=0 skips the
 * reads (line "SWEET PON: off (sweetpon=0)"). Decoding (Linux qpnp-power-on.c, PON gen2 = PMIC5 PM8150):
 *   0x08 PON_REASON1: hard_reset smpl rtc dc_chg usb_chg pon1 cblpwr kpdpwr (bits 0-7)
 *   0x0a WARM_RESET_REASON1, 0x0c/0x0d FAULT_REASON1/2 (gen2 poff/fault: bit 4 mbg, 5 ovlo, 6 uvlo, 7 avdd_rb,
 *   11 fault_n, 12 pbs_watchdog, 13 pbs_nack, 14 restart_pon, 15 otst3), 0x14 S3_RESET_REASON, 0x8f SOFT_RB_SPARE
 *   (the shim/ABL reboot reason, NOTES "Reboot reason"). All bytes are in the line raw, decode is a guide only.
 * smpl / hard_reset / uvlo = a PMIC-level event (rail, brown-out); warm reset reason set = a TZ/watchdog reset.
 */
static char sp_pon_line[448] = "SWEET PON: not read yet";
static void sp_pon_boot(void);
static void sp_crumb_boot(void);   /* 1130 */

/*
 * 1062: the shared SPMI transaction lock (sweet_spmi.h). r5au1f's boot: sweet_keys.c and sweet_torch.c
 * read at the same moment and got each other's bytes (keys pon=0x9 = the temperature alarm's TYPE,
 * torch subtype 0x1): the torch refused to start and keys saw fake presses.
 * kern.sweet_spmi_lock (boot-arg sweetspmilock, default 1): 0 = every driver on its own again.
 * kern.sweet_spmi_lock_waits (RD): transfers that found the lock taken (= would have overlapped).
 */
static nami_kpi_mtx_t sp_bus_mtx;
static int sp_bus_on = -1;
static unsigned sp_bus_waits;
static thread_t sp_bus_owner;

int
sweet_spmi_bus_lock(void)
{
	if (sp_bus_on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("sweetspmilock", &v, sizeof(v));
		sp_bus_on = v != 0;
		printf("SWEET SPMI: shared transaction lock %s (sweetspmilock=%d)\n", sp_bus_on ? "on" : "OFF", v);
	}
	if (!sp_bus_on || sp_bus_mtx == NULL) {
		return 0;
	}
	if (__atomic_load_n(&sp_bus_owner, __ATOMIC_ACQUIRE) == current_thread()) {
		return 0;
	}
	if (!nami_kpi_mtx_trylock(sp_bus_mtx)) {
		__atomic_fetch_add(&sp_bus_waits, 1u, __ATOMIC_RELAXED);
		nami_kpi_mtx_lock(sp_bus_mtx);
	}
	__atomic_store_n(&sp_bus_owner, current_thread(), __ATOMIC_RELEASE);
	return 1;
}

void
sweet_spmi_bus_unlock(int held)
{
	if (held) {
		__atomic_store_n(&sp_bus_owner, (thread_t)NULL, __ATOMIC_RELEASE);
		nami_kpi_mtx_unlock(sp_bus_mtx);
	}
}

static int
sysctl_sweet_spmi_lock(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	if (sp_bus_on < 0) {
		sweet_spmi_bus_unlock(sweet_spmi_bus_lock());   /* boot-arg default, logged once */
	}
	int value = sp_bus_on, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	sp_bus_on = value;      /* a holder still unlocks with its own "held" */
	printf("SWEET SPMI: shared transaction lock %s (sysctl)\n", value ? "on" : "OFF");
	return 0;
}

#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_qcom_pmic_profile.h"

static const struct nami_qcom_pmic_profile *sp_pmic_prof;
static const char *sp_pmic_owner = "none";

static const struct nami_qcom_pmic_profile *
sp_get_pmic_profile(void)
{
	if (sp_pmic_prof != NULL) {
		return sp_pmic_prof;
	}
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *p =
	    nami_qcom_pmic_profile_lookup(nami_board_codename(), nami_board_soc(), &pinfo);
	if (p != NULL) {
		sp_pmic_prof = p;
		sp_pmic_owner = (pinfo.owner != NULL && pinfo.owner[0] != '\0') ? pinfo.owner : "profile";
	}
	return sp_pmic_prof;
}

#define SP_NO_APID    0xffffu
#define SP_MAX_APIDS  1024u
#define SP_MAX_RANGES 64u

struct sp_range {
	uint16_t start;
	uint16_t end;
	uint8_t  sid;
	uint8_t  perms;
};

static struct sp_range sp_ranges[SP_MAX_RANGES];
static unsigned sp_range_n;
static unsigned sp_range_lock;

int
nami_spmi_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms)
{
	if (sid > 15u || start_addr > end_addr || end_addr > 0xffffu || (perms & 0x07u) == 0) {
		return -1;
	}
	while (__atomic_exchange_n(&sp_range_lock, 1u, __ATOMIC_ACQUIRE)) {
		nami_kpi_delay_us(1);
	}
	unsigned n = __atomic_load_n(&sp_range_n, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < n; ++i) {
		if (sp_ranges[i].sid == (uint8_t)sid &&
		    sp_ranges[i].start == (uint16_t)start_addr &&
		    sp_ranges[i].end == (uint16_t)end_addr) {
			uint8_t merged = (uint8_t)(sp_ranges[i].perms | (perms & 0x07u));
			__atomic_store_n(&sp_ranges[i].perms, merged, __ATOMIC_RELEASE);
			__atomic_store_n(&sp_range_lock, 0u, __ATOMIC_RELEASE);
			return 0;
		}
	}
	if (n >= SP_MAX_RANGES) {
		__atomic_store_n(&sp_range_lock, 0u, __ATOMIC_RELEASE);
		printf("SWEET SPMI: range table full (%u); cannot register %u:%04x-%04x\n",
		    SP_MAX_RANGES, sid, start_addr, end_addr);
		return -1;
	}
	sp_ranges[n].sid = (uint8_t)sid;
	sp_ranges[n].start = (uint16_t)start_addr;
	sp_ranges[n].end = (uint16_t)end_addr;
	sp_ranges[n].perms = (uint8_t)(perms & 0x07u);
	__atomic_store_n(&sp_range_n, n + 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&sp_range_lock, 0u, __ATOMIC_RELEASE);
	return 0;
}

static bool
sp_range_allowed(unsigned sid, unsigned addr, unsigned perm)
{
	if (sid > 15u || addr > 0xffffu) {
		return false;
	}
	unsigned n = __atomic_load_n(&sp_range_n, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; ++i) {
		if (sp_ranges[i].sid == (uint8_t)sid &&
		    addr >= sp_ranges[i].start && addr <= sp_ranges[i].end &&
		    (__atomic_load_n(&sp_ranges[i].perms, __ATOMIC_ACQUIRE) & perm) != 0) {
			return true;
		}
	}
	return false;
}

struct sp_bus {
	vm_offset_t cfg_va;
	uint64_t    cfg_pa;
	uint16_t    base_apid;
	uint16_t    apid_count;
};

static uint64_t sp_obs_pa, sp_chnl_pa;

static vm_offset_t sp_core, sp_obs;
static struct sp_bus sp_buses[NAMI_SPMI_MAX_BUSES];
static unsigned sp_bus_count;
static struct nami_spmi_arb_geom sp_geom;
static nami_kpi_mtx_t sp_lock;
static unsigned sp_count;
static unsigned sp_ee;
static volatile uint32_t sp_init_state; /* 0=uninit, 1=initing, 2=done */
static bool sp_ready;
/* A timed-out command may complete late: never reuse that lane this boot. */
static bool sp_poisoned[SP_MAX_APIDS];

static uint32_t
sp_rd(vm_offset_t base, unsigned off)
{
	uint32_t value = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static uint16_t
sp_find_apid_in_bus(const struct sp_bus *bus, unsigned ppid, unsigned *owner_out)
{
	if (bus == NULL || bus->cfg_va == 0 || bus->apid_count == 0) {
		return SP_NO_APID;
	}
	uint16_t found = SP_NO_APID;
	unsigned found_owner = 7u;
	uint16_t end = (uint16_t)(bus->base_apid + bus->apid_count);
	for (uint16_t i = bus->base_apid; i < end; ++i) {
		uint32_t map = sp_rd(sp_core, nami_spmi_arb_chnl_map_off(&sp_geom, i));
		if (!map || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		unsigned owner = sp_rd(bus->cfg_va,
		    nami_spmi_arb_owner_off(&sp_geom, bus->base_apid, i)) & 7u;
		if (found == SP_NO_APID || owner == sp_ee) {
			found = i;
			found_owner = owner;
		}
	}
	if (owner_out != NULL) {
		*owner_out = found_owner;
	}
	return found;
}

static uint16_t
sp_find_apid_with_owner(unsigned ppid, unsigned *owner_out)
{
	for (unsigned b = 0; b < sp_bus_count; ++b) {
		unsigned owner = 7u;
		uint16_t apid = sp_find_apid_in_bus(&sp_buses[b], ppid, &owner);
		if (apid != SP_NO_APID) {
			if (owner_out != NULL) {
				*owner_out = owner;
			}
			return apid;
		}
	}
	if (owner_out != NULL) {
		*owner_out = 7u;
	}
	return SP_NO_APID;
}

static uint16_t
sp_find_apid(unsigned ppid)
{
	return sp_find_apid_with_owner(ppid, NULL);
}

static bool
sp_fdt_find_v7_bus_cnfg(nami_fdt_node_t ctrl_node, unsigned bus_idx, uint64_t *pa_out)
{
	if (ctrl_node == NAMI_FDT_NODE_INVALID || pa_out == NULL) {
		return false;
	}
	unsigned seen = 0u;
	for (nami_fdt_node_t ch = nami_fdt_first_child(ctrl_node);
	    ch != NAMI_FDT_NODE_INVALID;
	    ch = nami_fdt_next_sibling(ch)) {
		if (!nami_fdt_node_enabled(ch) || !nami_fdt_node_name_has_prefix(ch, "spmi")) {
			continue;
		}
		if (seen == bus_idx) {
			uint64_t sz = 0;
			return nami_fdt_get_reg_by_name(ch, "cnfg", pa_out, &sz);
		}
		seen++;
	}
	return false;
}

int
sweet_spmi_init(void)
{
	uint32_t st = __atomic_load_n(&sp_init_state, __ATOMIC_ACQUIRE);
	if (st == 2u) {
		return sp_ready ? 0 : -1;
	}
	uint32_t expected = 0u;
	if (!__atomic_compare_exchange_n(&sp_init_state, &expected, 1u, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		while (__atomic_load_n(&sp_init_state, __ATOMIC_ACQUIRE) != 2u) {
			nami_kpi_delay_us(100);
		}
		return sp_ready ? 0 : -1;
	}
	sp_lock = nami_kpi_mtx_alloc("sweet_spmi");
	if (!sp_lock) {
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	const struct nami_qcom_pmic_profile *prof = sp_get_pmic_profile();
	uint64_t core_pa = 0, cfg_pa = 0;
	if (!nami_soc_pa(NAMI_PA_SPMI_CORE, &core_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_CNFG, &cfg_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_OBS, &sp_obs_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_CHNLS, &sp_chnl_pa)) {
		printf("SWEET BATTERY: missing spmi board address, skipping\n");
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	sp_ee = (prof != NULL && prof->spmi_ee < 16u) ? prof->spmi_ee : 0u;
	nami_fdt_node_t fdt_ctrl = NAMI_FDT_NODE_INVALID;
	if (nami_fdt_available()) {
		fdt_ctrl = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,spmi-pmic-arb");
		if (fdt_ctrl == NAMI_FDT_NODE_INVALID) {
			fdt_ctrl = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID,
			    "qcom,x1e80100-spmi-pmic-arb");
		}
		uint32_t ee = 0;
		if (fdt_ctrl != NAMI_FDT_NODE_INVALID &&
		    nami_fdt_get_u32(fdt_ctrl, "qcom,ee", &ee) && ee < 16u) {
			sp_ee = ee;
		}
	}
	sp_core = nami_kpi_io_map(core_pa, 0x4000, NAMI_IO_MAP_DEVICE);
	if (!sp_core) {
		printf("SWEET BATTERY: SPMI core mapping failed\n");
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	uint32_t arb_version = sp_rd(sp_core, NAMI_SPMI_ARB_REG_VERSION);
	uint32_t feat0 = sp_rd(sp_core, NAMI_SPMI_ARB_REG_FEATURES);
	uint32_t feat1 = 0u;
	uint8_t prof_gen = (prof != NULL) ? prof->arb_gen : 0u;
	if (!nami_spmi_arb_select(arb_version, prof_gen, &sp_geom)) {
		printf("SWEET BATTERY: unsupported SPMI arb=%#x (profile gen=%u)\n",
		    arb_version, prof_gen);
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	if (prof_gen != 0u && prof_gen != sp_geom.arb_gen) {
		printf("SWEET BATTERY: SPMI profile arb_gen=%u differs from hw v%u (%#x); using hw\n",
		    prof_gen, sp_geom.arb_gen, arb_version);
	}
	if (sp_geom.arb_gen >= 7u) {
		feat1 = sp_rd(sp_core, NAMI_SPMI_ARB_REG_FEAT1);
	}
	uint16_t b0_base = 0u, b0_cnt = 0u;
	if (!nami_spmi_arb_init_bus_apids(&sp_geom, feat0, feat1, 0u, &b0_base, &b0_cnt)) {
		printf("SWEET BATTERY: unsupported SPMI arb=%#x APIDs=%u\n",
		    arb_version, feat0 & NAMI_SPMI_ARB_PERIPH_MASK);
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	memset(sp_buses, 0, sizeof(sp_buses));
	sp_buses[0].cfg_pa = cfg_pa;
	sp_buses[0].base_apid = b0_base;
	sp_buses[0].apid_count = b0_cnt;
	sp_bus_count = 1u;
	sp_count = b0_cnt;

	/* Optional secondary bus (spmi1) on PMIC Arbiter v7 dual-bus controllers. */
	if (sp_geom.arb_gen >= 7u) {
		uint16_t b1_base = 0u, b1_cnt = 0u;
		uint64_t bus1_cfg_pa = 0;
		if (nami_spmi_arb_init_bus_apids(&sp_geom, feat0, feat1, 1u, &b1_base, &b1_cnt) &&
		    sp_fdt_find_v7_bus_cnfg(fdt_ctrl, 1u, &bus1_cfg_pa) && bus1_cfg_pa != 0) {
			vm_size_t cfg1_sz = ((sp_geom.owner_tbl_off + 4u * b1_cnt + 0xfffu) & ~0xfffu);
			if (cfg1_sz < 0x1000u) {
				cfg1_sz = 0x1000u;
			}
			vm_offset_t cfg1_va = nami_kpi_io_map(bus1_cfg_pa, cfg1_sz, NAMI_IO_MAP_DEVICE);
			if (cfg1_va != 0) {
				sp_buses[1].cfg_pa = bus1_cfg_pa;
				sp_buses[1].cfg_va = cfg1_va;
				sp_buses[1].base_apid = b1_base;
				sp_buses[1].apid_count = b1_cnt;
				sp_bus_count = 2u;
				sp_count = (unsigned)b1_base + (unsigned)b1_cnt;
			}
		}
	}

	vm_size_t cfg_sz = ((sp_geom.owner_tbl_off + 4u * sp_buses[0].apid_count + 0xfffu) & ~0xfffu);
	vm_size_t obs_sz = ((sp_geom.obs_ee_stride * sp_ee + sp_geom.obs_apid_stride * sp_count + 0xfffu) & ~0xfffu);
	if (cfg_sz < 0x1000u) {
		cfg_sz = 0x1000u;
	}
	if (obs_sz < 0x10000u) {
		obs_sz = 0x10000u;
	}
	sp_buses[0].cfg_va = nami_kpi_io_map(sp_buses[0].cfg_pa, cfg_sz, NAMI_IO_MAP_DEVICE);
	sp_obs = nami_kpi_io_map(sp_obs_pa, obs_sz, NAMI_IO_MAP_DEVICE);
	if (!sp_buses[0].cfg_va || !sp_obs) {
		printf("SWEET BATTERY: SPMI mapping failed\n");
		__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
		return -1;
	}
	if (prof != NULL && prof->pon_sid != NAMI_QCOM_PMIC_SID_NONE && prof->pon_base != 0) {
		(void)nami_spmi_register_range(prof->pon_sid, prof->pon_base,
		    (unsigned)(prof->pon_base | 0xffu), NAMI_SPMI_PERM_READ);
	}
	sp_ready = true;
	__atomic_store_n(&sp_init_state, 2u, __ATOMIC_RELEASE);
	printf("SWEET BATTERY: SPMI arb=%#x (v%u buses=%u) ee=%u APIDs=%u pmic_profile=%s(%s)\n",
	    arb_version, sp_geom.arb_gen, sp_bus_count, sp_ee, sp_count,
	    prof ? prof->name : "none", sp_pmic_owner);
	sp_pon_boot();          /* 1129 */
	sp_crumb_boot();        /* 1130 */
	return 0;
}

/*
 * 1130 (port of Yofuness/ios-flame xnu 0269 "watchdog pet crumb", MIT, "Copyright (c) 2026 dipa-studio"): a klog
 * line every N seconds, "SWEET CRUMB: t SEC.MS n COUNT cpu C", so after a silent reset the last crumb in the
 * rescued klog (0x... uncached mirror, sweet_ufs.c) says when the kernel was last alive. On sunfish it rode on the
 * watchdog pet; redfin's ABL leaves the APSS WDT off (NOTES "Watchdog"), so here it is its own thread.
 * kern.sweet_crumb (RW int, seconds 0-3600) / boot-arg sweetcrumb=N; 0 (default) = no lines, no thread. The
 * thread starts at the first nonzero value and then idles (1 s checks) while the value is 0.
 */
static int sp_crumb_s;
static int sp_crumb_started;

static void
sp_crumb_thread(__unused void *arg, __unused wait_result_t wr)
{
	unsigned n = 0;
	for (;;) {
		int s = sp_crumb_s;
		if (s <= 0) {
			nami_kpi_sleep_ms(1000);
			continue;
		}
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		printf("SWEET CRUMB: t %llu.%03llu n %u cpu %d\n", ns / NSEC_PER_SEC, (ns / NSEC_PER_MSEC) % 1000, n++,
		    nami_kpi_cpu_number());
		nami_kpi_sleep_ms((uint32_t)s * 1000);
	}
}

static void
sp_crumb_start(void)
{
	thread_t thread;
	if (sp_crumb_s <= 0 || __atomic_exchange_n(&sp_crumb_started, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	if (kernel_thread_start(sp_crumb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		printf("SWEET CRUMB: every %d s (kern.sweet_crumb)\n", sp_crumb_s);
	} else {
		__atomic_store_n(&sp_crumb_started, 0, __ATOMIC_RELEASE);
	}
}

static void
sp_crumb_boot(void)
{
	int s = 0;
	if (PE_parse_boot_argn("sweetcrumb", &s, sizeof(s)) && s > 0 && s <= 3600) {
		sp_crumb_s = s;
		sp_crumb_start();
	}
}

static int
sysctl_sweet_crumb(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int v = sp_crumb_s, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) {
		return err;
	}
	if (v < 0 || v > 3600) {
		return EINVAL;
	}
	sp_crumb_s = v;
	sp_crumb_start();
	return 0;
}

/* 1129: see the comment at the top (sweet_pon). Runs once, from sweet_spmi_init (thread context). */
static void
sp_pon_boot(void)
{
	int on = 1;
	(void)PE_parse_boot_argn("sweetpon", &on, sizeof(on));
	if (!on) {
		strlcpy(sp_pon_line, "SWEET PON: off (sweetpon=0)", sizeof(sp_pon_line));
		printf("%s\n", sp_pon_line);
		return;
	}
	const struct nami_qcom_pmic_profile *prof = sp_get_pmic_profile();
	if (prof == NULL || prof->pon_sid == NAMI_QCOM_PMIC_SID_NONE || prof->pon_base == 0) {
		snprintf(sp_pon_line, sizeof(sp_pon_line),
		    "SWEET PON: no pmic.qcom profile loaded for %s; skipping PON forensics",
		    nami_board_soc());
		printf("%s\n", sp_pon_line);
		return;
	}
	unsigned pon_sid = prof->pon_sid;
	unsigned pon_base = prof->pon_base;
	uint8_t r[0x20], spare = 0;
	unsigned bad = 0;
	for (unsigned i = 0; i < sizeof(r); ++i) {
		if (sweet_spmi_read(pon_sid, pon_base + i, &r[i]) != 0) {
			r[i] = 0xee;
			bad++;
			if (i < 4) {
				break;  /* no APID / timeout: do not walk the rest */
			}
		}
	}
	if (bad && sweet_spmi_read(pon_sid, pon_base, &r[0]) != 0) {
		snprintf(sp_pon_line, sizeof(sp_pon_line),
		    "SWEET PON: read failed (no observer APID for %u:%#x?)",
		    pon_sid, pon_base >> 8);
		printf("%s\n", sp_pon_line);
		return;
	}
	bool spare_ok = sweet_spmi_read(pon_sid, pon_base + prof->pon_soft_rb_spare, &spare) == 0;
	static const char *const why[8] = { "hard_reset", "smpl", "rtc", "dc_chg", "usb_chg", "pon1", "cblpwr", "kpdpwr" };
	static const char *const flt[16] = { "gp0", "gp1", "gp2", "gp3", "mbg", "ovlo", "uvlo", "avdd_rb", "b8", "b9",
		                               "b10", "fault_n", "pbs_wdog", "pbs_nack", "restart_pon", "otst3" };
	char dec[96] = "", fdec[96] = "";
	for (unsigned b = 0; b < 8; ++b) {
		if (r[8] & (1u << b)) {
			strlcat(dec, dec[0] ? "|" : "", sizeof(dec));
			strlcat(dec, why[b], sizeof(dec));
		}
	}
	unsigned fb = r[0x0c] | (unsigned)r[0x0d] << 8;
	for (unsigned b = 0; b < 16; ++b) {
		if (fb & (1u << b)) {
			strlcat(fdec, fdec[0] ? "|" : "", sizeof(fdec));
			strlcat(fdec, flt[b], sizeof(fdec));
		}
	}
	char raw[3 * 0x20 + 1];
	for (unsigned i = 0; i < 0x20; ++i) {
		snprintf(raw + 3 * i, 4, "%02x%s", r[i], i == 0x1f ? "" : " ");
	}
	snprintf(sp_pon_line, sizeof(sp_pon_line), "SWEET PON: reason %s | warm %#x | fault %s (%#x) | s3 %#x | spare88f %s%#x |"
	    " type %02x/%02x | 800-81f: %s%s", dec[0] ? dec : "none", r[0x0a], fdec[0] ? fdec : "none", fb, r[0x14],
	    spare_ok ? "" : "?", spare, r[4], r[5], raw, bad ? " (some reads failed: ee)" : "");
	if (prof->pon_gen3_reason != 0) {
		uint8_t g[0x10];
		char graw[3 * 0x10 + 1];
		for (unsigned i = 0; i < sizeof(g); ++i) {
			if (sweet_spmi_read(pon_sid, pon_base + prof->pon_gen3_reason + i, &g[i]) != 0) {
				g[i] = 0xee;
			}
			snprintf(graw + 3 * i, 4, "%02x%s", g[i], i == 0xf ? "" : " ");
		}
		size_t n = strlen(sp_pon_line);
		snprintf(sp_pon_line + n, sizeof(sp_pon_line) - n, " | 8c0-8cf: %s", graw);
	}
	printf("%s\n", sp_pon_line);
}

int
sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out)
{
	unsigned peripheral = addr >> 8;
	if (!sp_ready || !out || addr > 0xffffu || !sp_range_allowed(sid, addr, NAMI_SPMI_PERM_READ)) {
		return -1;
	}
	nami_kpi_mtx_lock(sp_lock);
	uint16_t apid = sp_find_apid((sid << 8) | peripheral);
	if (apid == SP_NO_APID || sp_poisoned[apid]) {
		nami_kpi_mtx_unlock(sp_lock);
		return -1;
	}
	unsigned off = nami_spmi_arb_obs_off(&sp_geom, sp_ee, apid);
	uint32_t cmd = (1u << 27) | ((addr & 0xffu) << 4);
	int bus = sweet_spmi_bus_lock();        /* 1062 (lock order: sp_lock, then the bus lock) */
	nami_mmio_enter("spmi_rd", sp_obs_pa + off);    /* 1311: command + status poll + data */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(sp_obs + off) = cmd; /* EXT_READL, BC=0 */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		uint32_t status = sp_rd(sp_obs, off + 0x08u);
		if (status & 1u) {
			if (status & 0x0eu) {
				nami_mmio_exit();
				sweet_spmi_bus_unlock(bus);
				nami_kpi_mtx_unlock(sp_lock);
				return -1;
			}
			*out = (uint8_t)sp_rd(sp_obs, off + 0x18u);
			nami_mmio_exit();
			sweet_spmi_bus_unlock(bus);
			nami_kpi_mtx_unlock(sp_lock);
			return 0;
		}
		nami_kpi_delay_us(1);
	}
	nami_mmio_exit();
	sweet_spmi_bus_unlock(bus);
	sp_poisoned[apid] = true;
	printf("SWEET BATTERY: SPMI timeout sid=%u addr=%#x APID=%u disabled\n",
	    sid, addr, apid);
	nami_kpi_mtx_unlock(sp_lock);
	return -1;
}
/* ---- Driver-registered SPMI write path ---- */
static int sp_wr_enabled = -1;
static struct {
	uint16_t apid;
	vm_offset_t va;
} sp_chnl[16];

/* 1123: nami.power.chg=1 opens the driver-registered write path at run time; 0 closes it again. */
static int sp_wr_runtime;

void
sweet_spmi_write_runtime(int on)
{
	sp_wr_runtime = on != 0;
	printf("SWEET CHG: SPMI charger writes %s at run time (nami.power.chg)\n", sp_wr_runtime ? "ENABLED" : "off");
}

int
sweet_spmi_write_enabled(void)
{
	if (sp_wr_enabled < 0) {
		unsigned v = 0;
		PE_parse_boot_argn("sweetchg", &v, sizeof(v));
		sp_wr_enabled = v == 1;
		printf("SWEET CHG: SPMI charger writes %s (sweetchg=%u)\n", sp_wr_enabled ? "ENABLED" : "off", v);
	}
	return sp_wr_enabled || sp_wr_runtime;
}

static vm_offset_t
sp_chnl_va(uint16_t apid)
{
	for (unsigned i = 0; i < sizeof(sp_chnl) / sizeof(sp_chnl[0]); ++i) {
		if (sp_chnl[i].va && sp_chnl[i].apid == apid) {
			return sp_chnl[i].va;
		}
	}
	for (unsigned i = 0; i < sizeof(sp_chnl) / sizeof(sp_chnl[0]); ++i) {
		if (!sp_chnl[i].va) {
			sp_chnl[i].va = nami_kpi_io_map(sp_chnl_pa + nami_spmi_arb_rw_off(&sp_geom, apid), 0x1000, NAMI_IO_MAP_DEVICE);
			sp_chnl[i].apid = apid;
			return sp_chnl[i].va;
		}
	}
	return 0;
}

/* The transfer itself: 0 = done, -1 = refused or failed. Callers check their allow-list first. */
static int
sp_write_byte(unsigned sid, unsigned addr, uint8_t val)
{
	unsigned peripheral = addr >> 8;
	if (!sp_ready) {
		return -1;
	}
	nami_kpi_mtx_lock(sp_lock);
	unsigned owner = 7u;
	uint16_t apid = sp_find_apid_with_owner((sid << 8) | peripheral, &owner);
	vm_offset_t ch = (apid == SP_NO_APID || owner != sp_ee || sp_poisoned[apid]) ? 0 : sp_chnl_va(apid);
	if (!ch) {
		nami_kpi_mtx_unlock(sp_lock);
		printf("SWEET CHG: write %u:%04x refused: APID %u owner EE %u (want %u)%s\n", sid, addr, apid, owner,
		    sp_ee, apid != SP_NO_APID && sp_poisoned[apid] ? " (poisoned)" : "");
		return -1;
	}
	uint32_t status = 0;
	unsigned t;
	int bus = sweet_spmi_bus_lock();        /* 1062 */
	nami_mmio_enter("spmi_wr", sp_chnl_pa + nami_spmi_arb_rw_off(&sp_geom, apid));    /* 1311 */
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(ch + 0x10u) = val;                       /* WDATA0 */
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(ch + 0x00u) = ((addr & 0xffu) << 4);     /* EXT_WRITEL (0), BC = 0 */
	__asm__ volatile ("dsb osh" ::: "memory");
	for (t = 0; t < 1000; ++t) {
		status = sp_rd(ch, 0x08u);
		if (status & 1u) {
			break;
		}
		nami_kpi_delay_us(1);
	}
	nami_mmio_exit();
	sweet_spmi_bus_unlock(bus);
	if (!(status & 1u)) {
		sp_poisoned[apid] = true;
	}
	nami_kpi_mtx_unlock(sp_lock);
	if (!(status & 1u) || (status & 0x0eu)) {
		printf("SWEET CHG: write %u:%04x = %02x FAILED: status %x after %u us%s\n", sid, addr, val, status, t,
		    (status & 1u) ? "" : " (APID disabled)");
		return -1;
	}
	return 0;
}

int
sweet_spmi_write(unsigned sid, unsigned addr, uint8_t val)
{
	if (!sweet_spmi_write_enabled() || !sp_range_allowed(sid, addr, NAMI_SPMI_PERM_WRITE)) {
		printf("SWEET CHG: write %u:%04x = %02x refused (%s)\n", sid, addr, val,
		    (sp_wr_enabled > 0 || sp_wr_runtime) ? "not registered by a driver" : "sweetchg=0, nami.power.chg=0");
		return -1;
	}
	uint8_t before = 0, after = 0;
	if (sweet_spmi_read(sid, addr, &before) != 0) {
		printf("SWEET CHG: write %u:%04x = %02x refused (cannot read it first)\n", sid, addr, val);
		return -1;
	}
	if (sp_write_byte(sid, addr, val) != 0) {
		return -1;
	}
	int rb = sweet_spmi_read(sid, addr, &after);
	bool same = rb == 0 && after == val;
	printf("SWEET CHG: write %u:%04x = %02x (was %02x) -> reads %02x %s\n", sid, addr, val, before, after,
	    same ? "ok" : "MISMATCH");
	return same ? 0 : -2;
}

int
nami_spmi_write_quiet(unsigned sid, unsigned addr, uint8_t val)
{
	if (!sp_range_allowed(sid, addr, NAMI_SPMI_PERM_WRITE_QUIET)) {
		return -1;
	}
	return sp_write_byte(sid, addr, val);
}
/*
 * 1640 (PWR-06): PM8150 PON helpers for clean UI Shutdown (kPEHaltCPU) and Restart (kPERestartCPU).
 * - kern.sweet_reboot_fastboot (default 1, boot-arg sweetrebootfb):
 *     1 = UI Restart keeps PON_REASON_BOOTLOADER + IMEM cookie so ABL enters fastboot (current RAM-boot default).
 *     0 = UI Restart clears PON_SOFT_RB_SPARE[7:1] + IMEM cookie for normal PC-less reboot into boot_a.
 */
#define SWEET_PON_RESET_EN      0x80u
#define SWEET_PON_SHUTDOWN      0x4u

/* sweet_reboot_fastboot + nami.power.reboot_fastboot live in core/nami_pmic.c */

static int
sp_pon_write_reg(const struct nami_qcom_pmic_profile *prof, unsigned off, uint8_t val)
{
	if (prof == NULL || prof->pon_sid == NAMI_QCOM_PMIC_SID_NONE || prof->pon_base == 0) {
		return -1;
	}
	if (off != prof->pon_ps_hold_ctl && off != prof->pon_ps_hold_ctl2 && off != prof->pon_soft_rb_spare) {
		return -1;
	}
	if (!sp_ready) {
		return -1;
	}
	unsigned ppid = ((unsigned)prof->pon_sid << 8) | ((unsigned)prof->pon_base >> 8);
	unsigned owner = 7u;
	uint16_t apid = sp_find_apid_with_owner(ppid, &owner);
	vm_offset_t ch = (apid == SP_NO_APID || owner != sp_ee || sp_poisoned[apid]) ? 0 : sp_chnl_va(apid);
	if (!ch) {
		return -1;
	}
	uint32_t status = 0;
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(ch + 0x10u) = val;
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(ch + 0x00u) = ((off & 0xffu) << 4);
	__asm__ volatile ("dsb osh" ::: "memory");
	for (unsigned t = 0; t < 1000; ++t) {
		status = sp_rd(ch, 0x08u);
		if (status & 1u) {
			break;
		}
		nami_kpi_delay_us(1);
	}
	return (!(status & 1u) || (status & 0x0eu)) ? -1 : 0;
}

int sweet_pon_set_reboot_reason(uint8_t reason);
int
sweet_pon_set_reboot_reason(uint8_t reason)
{
	const struct nami_qcom_pmic_profile *prof = sp_get_pmic_profile();
	if (prof == NULL || prof->pon_sid == NAMI_QCOM_PMIC_SID_NONE || prof->pon_base == 0) {
		return -1;
	}
	uint8_t cur = 0;
	if (sweet_spmi_read(prof->pon_sid, prof->pon_base + prof->pon_soft_rb_spare, &cur) != 0) {
		return -1;
	}
	return sp_pon_write_reg(prof, prof->pon_soft_rb_spare,
	    (uint8_t)((cur & 1u) | ((reason & 0x7fu) << 1)));
}

int sweet_pon_set_ps_hold_shutdown(void);
int
sweet_pon_set_ps_hold_shutdown(void)
{
	const struct nami_qcom_pmic_profile *prof = sp_get_pmic_profile();
	if (prof == NULL || prof->pon_sid == NAMI_QCOM_PMIC_SID_NONE || prof->pon_base == 0) {
		return -1;
	}
	uint8_t ctl = 0, ctl2 = 0;
	if (sweet_spmi_read(prof->pon_sid, prof->pon_base + prof->pon_ps_hold_ctl, &ctl) != 0 ||
	    sweet_spmi_read(prof->pon_sid, prof->pon_base + prof->pon_ps_hold_ctl2, &ctl2) != 0) {
		return -1;
	}
	int rc = sp_pon_write_reg(prof, prof->pon_ps_hold_ctl2, (uint8_t)(ctl2 & ~SWEET_PON_RESET_EN));
	nami_kpi_delay_us(1000);
	rc |= sp_pon_write_reg(prof, prof->pon_ps_hold_ctl, (uint8_t)((ctl & ~0x0fu) | SWEET_PON_SHUTDOWN));
	rc |= sp_pon_write_reg(prof, prof->pon_ps_hold_ctl2, (uint8_t)(ctl2 | SWEET_PON_RESET_EN));
	return rc;
}

#include "nami_regmap.h"

#define SP_MAX_SIDS 16u

struct spmi_regmap_ctx {
	uint8_t sid;
	char    name[20];
};

static struct spmi_regmap_ctx sp_rm_ctxs[SP_MAX_SIDS];

static int
spmi_rm_read(void *ctx, uint32_t reg, uint32_t *val_out, uint32_t flags)
{
	(void)flags;
	struct spmi_regmap_ctx *sctx = (struct spmi_regmap_ctx *)ctx;
	if (sctx == NULL || val_out == NULL || reg > 0xffffu) {
		return EINVAL;
	}
	if (!sp_ready && sweet_spmi_init() != 0) {
		return ENODEV;
	}
	uint8_t v = 0;
	if (sweet_spmi_read(sctx->sid, reg, &v) != 0) {
		return EIO;
	}
	*val_out = v;
	return 0;
}

static int
spmi_rm_write(void *ctx, uint32_t reg, uint32_t val, uint32_t flags)
{
	struct spmi_regmap_ctx *sctx = (struct spmi_regmap_ctx *)ctx;
	if (sctx == NULL || reg > 0xffffu || val > 0xffu) {
		return EINVAL;
	}
	if (!sp_ready && sweet_spmi_init() != 0) {
		return ENODEV;
	}
	int rc;
	if ((flags & NAMI_REGMAP_F_QUIET) != 0u) {
		rc = nami_spmi_write_quiet(sctx->sid, reg, (uint8_t)val);
	} else {
		rc = sweet_spmi_write(sctx->sid, reg, (uint8_t)val);
	}
	return rc == 0 ? 0 : EIO;
}

static int
spmi_rm_update_bits(void *ctx, uint32_t reg, uint32_t mask, uint32_t val, uint32_t flags)
{
	uint32_t cur = 0;
	int err = spmi_rm_read(ctx, reg, &cur, flags);
	if (err != 0) {
		return err;
	}
	uint32_t next = (cur & ~mask) | (val & mask);
	return spmi_rm_write(ctx, reg, next, flags);
}

static int
spmi_rm_lock(void *ctx)
{
	(void)ctx;
	(void)sweet_spmi_bus_lock();
	return 0;
}

static void
spmi_rm_unlock(void *ctx)
{
	(void)ctx;
	if (__atomic_load_n(&sp_bus_owner, __ATOMIC_ACQUIRE) == current_thread()) {
		sweet_spmi_bus_unlock(1);
	}
}

static int
spmi_rm_allow_range(void *ctx, uint32_t start_reg, uint32_t end_reg, uint32_t perms)
{
	struct spmi_regmap_ctx *sctx = (struct spmi_regmap_ctx *)ctx;
	if (sctx == NULL || start_reg > end_reg || end_reg > 0xffffu) {
		return EINVAL;
	}
	unsigned sp_perms = 0;
	if (perms & NAMI_REGMAP_PERM_READ) {
		sp_perms |= NAMI_SPMI_PERM_READ;
	}
	if (perms & NAMI_REGMAP_PERM_WRITE) {
		sp_perms |= NAMI_SPMI_PERM_WRITE;
	}
	if (perms & NAMI_REGMAP_PERM_WRITE_QUIET) {
		sp_perms |= NAMI_SPMI_PERM_WRITE_QUIET;
	}
	if (sp_perms == 0u) {
		return EINVAL;
	}
	return nami_spmi_register_range(sctx->sid, start_reg, end_reg, sp_perms) == 0 ? 0 : EINVAL;
}

static bool
spmi_rm_write_allowed(void *ctx)
{
	(void)ctx;
	return sweet_spmi_write_enabled() != 0;
}

static int
spmi_rm_set_write_allowed(void *ctx, bool allow)
{
	(void)ctx;
	sweet_spmi_write_runtime(allow ? 1 : 0);
	return 0;
}

static const struct nami_regmap_ops qcom_spmi_regmap_ops = {
	NAMI_OPS_INIT(NAMI_REGMAP_OPS_ABI_VERSION, struct nami_regmap_ops),
	.name              = "qcom-spmi",
	.reg_bits          = 16u,
	.val_bits          = 8u,
	.read              = spmi_rm_read,
	.write             = spmi_rm_write,
	.update_bits       = spmi_rm_update_bits,
	.lock              = spmi_rm_lock,
	.unlock            = spmi_rm_unlock,
	.allow_range       = spmi_rm_allow_range,
	.write_allowed     = spmi_rm_write_allowed,
	.set_write_allowed = spmi_rm_set_write_allowed,
};

static void
sweet_spmi_register_regmaps(void)
{
	uint32_t sid_phandle[SP_MAX_SIDS];
	memset(sid_phandle, 0, sizeof(sid_phandle));

	if (nami_fdt_available()) {
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_next_node(n, NULL)) != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_node_enabled(n) ||
			    !nami_fdt_node_is_compatible(n, "qcom,spmi-pmic")) {
				continue;
			}
			uint32_t sid = 0;
			if (!nami_fdt_get_u32_index(n, "reg", 0, &sid) || sid >= SP_MAX_SIDS) {
				continue;
			}
			uint32_t ph = 0;
			if (!nami_fdt_get_u32(n, "phandle", &ph)) {
				(void)nami_fdt_get_u32(n, "linux,phandle", &ph);
			}
			if (ph != 0u && sid_phandle[sid] == 0u) {
				sid_phandle[sid] = ph;
			}
		}
	}

	for (unsigned sid = 0; sid < SP_MAX_SIDS; sid++) {
		sp_rm_ctxs[sid].sid = (uint8_t)sid;
		snprintf(sp_rm_ctxs[sid].name, sizeof(sp_rm_ctxs[sid].name), "qcom-spmi-sid%u", sid);
		(void)nami_regmap_register_named(&qcom_spmi_regmap_ops, &sp_rm_ctxs[sid],
		    sid_phandle[sid], sp_rm_ctxs[sid].name);
	}
}
static void
sweet_spmi_startup(void)
{
	sp_bus_mtx = nami_kpi_mtx_alloc("sweet_spmi_bus");
	(void)nami_kpi_sysctl_add_string("power", "pon", NAMI_SYSCTL_RD,
	    sp_pon_line, sizeof(sp_pon_line),
	    "1129: PM8150 PON reason registers at boot (read only)");
	(void)nami_kpi_sysctl_add_proc("power", "spmi_lock", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_sweet_spmi_lock,
	    "1062: one lock for all sweet SPMI transfers (0 = off)");
	(void)nami_kpi_sysctl_add_uint("power", "spmi_lock_waits", NAMI_SYSCTL_RD,
	    &sp_bus_waits, "1062: SPMI transfers that waited for another driver's");
	(void)nami_kpi_sysctl_add_proc("power", "crumb", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_sweet_crumb, "1130: klog crumb every N s (0 = off)");
	sweet_spmi_register_regmaps();
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "qcom-spmi", sweet_spmi_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */
