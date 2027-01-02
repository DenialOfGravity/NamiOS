/* Shared C/C++ interface. Init once, on first PMIC consumer. */
#ifndef SWEET_BATTERY_SPMI_H
#define SWEET_BATTERY_SPMI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Peripheral access permissions registered by PMIC drivers at attach time (SYS-14). */
#define NAMI_SPMI_PERM_READ        0x01u
#define NAMI_SPMI_PERM_WRITE       0x02u /* gated by sweet_spmi_write_enabled() */
#define NAMI_SPMI_PERM_WRITE_QUIET 0x04u /* always-on quiet write (gauge/ADC5/etc.) */

/*
 * Qualcomm SPMI PMIC Arbiter v5 / v7 register geometry (SYS-77 Stage 3A).
 * Grounded in upstream Linux drivers/spmi/spmi-pmic-arb.c:
 *   - v5 (SM7150/SM7250/SM8150/SM8250/SM8350): 1 bus, up to 512 APIDs,
 *     core chnl map @ +0x900, cnfg owner table @ +0x700,
 *     obsrvr = 0x10000*ee + 0x80*apid, chnls = 0x10000*apid.
 *   - v7 (SM8450/SM8550/SM8650/X1E80100+): up to 2 buses (spmi0/spmi1),
 *     up to 1024 total APIDs (bus 0 count in FEATURES @ +0x4, bus 1 count in
 *     FEATURES1 @ +0x8 with base_apid = bus0.count), core chnl map @ +0x2000,
 *     per-bus cnfg owner table @ +0x0 + 4*(apid - bus.base_apid),
 *     obsrvr = 0x8000*ee + 0x20*apid, chnls = 0x1000*apid.
 */
#define NAMI_SPMI_ARB_VER_V5_MIN   0x50000000u
#define NAMI_SPMI_ARB_VER_V7_MIN   0x70000000u
#define NAMI_SPMI_ARB_REG_VERSION  0x0000u
#define NAMI_SPMI_ARB_REG_FEATURES 0x0004u
#define NAMI_SPMI_ARB_REG_FEAT1    0x0008u
#define NAMI_SPMI_ARB_PERIPH_MASK  0x07ffu
#define NAMI_SPMI_MAX_BUSES        2u
#define NAMI_SPMI_MAX_APIDS_V5     512u
#define NAMI_SPMI_MAX_APIDS_V7     1024u

struct nami_spmi_arb_geom {
	uint8_t  arb_gen;          /* 5 or 7 */
	uint8_t  max_buses;        /* 1 (v5) or 2 (v7) */
	uint16_t max_apids;        /* 512 (v5) or 1024 (v7) */
	uint32_t chnl_tbl_off;     /* core offset of PMIC_ARB_REG_CHNL0 */
	uint32_t owner_tbl_off;    /* per-bus cnfg offset of ownership table */
	uint32_t obs_ee_stride;    /* obsrvr per-EE stride */
	uint32_t obs_apid_stride;  /* obsrvr per-APID stride */
	uint32_t chnl_apid_stride; /* chnls (RW) per-APID stride */
};

static inline bool
nami_spmi_arb_select(uint32_t hw_version, uint8_t profile_arb_gen,
    struct nami_spmi_arb_geom *out)
{
	if (out == NULL) {
		return false;
	}
	uint8_t gen = 0u;
	if (hw_version != 0u) {
		if (hw_version >= NAMI_SPMI_ARB_VER_V7_MIN) {
			gen = 7u;
		} else if (hw_version >= NAMI_SPMI_ARB_VER_V5_MIN) {
			gen = 5u;
		} else {
			return false;
		}
	} else if (profile_arb_gen == 5u || profile_arb_gen == 7u) {
		gen = profile_arb_gen;
	} else {
		return false;
	}
	if (gen == 5u) {
		out->arb_gen          = 5u;
		out->max_buses        = 1u;
		out->max_apids        = NAMI_SPMI_MAX_APIDS_V5;
		out->chnl_tbl_off     = 0x900u;
		out->owner_tbl_off    = 0x700u;
		out->obs_ee_stride    = 0x10000u;
		out->obs_apid_stride  = 0x80u;
		out->chnl_apid_stride = 0x10000u;
		return true;
	}
	out->arb_gen          = 7u;
	out->max_buses        = NAMI_SPMI_MAX_BUSES;
	out->max_apids        = NAMI_SPMI_MAX_APIDS_V7;
	out->chnl_tbl_off     = 0x2000u;
	out->owner_tbl_off    = 0x0u;
	out->obs_ee_stride    = 0x8000u;
	out->obs_apid_stride  = 0x20u;
	out->chnl_apid_stride = 0x1000u;
	return true;
}

static inline bool
nami_spmi_arb_init_bus_apids(const struct nami_spmi_arb_geom *g,
    uint32_t features0, uint32_t features1, unsigned bus_id,
    uint16_t *base_apid_out, uint16_t *count_out)
{
	if (g == NULL || base_apid_out == NULL || count_out == NULL ||
	    bus_id >= g->max_buses) {
		return false;
	}
	uint32_t cnt0 = features0 & NAMI_SPMI_ARB_PERIPH_MASK;
	uint32_t base = 0u;
	uint32_t cnt = 0u;
	if (bus_id == 0u) {
		base = 0u;
		cnt = cnt0;
	} else {
		base = cnt0;
		cnt = features1 & NAMI_SPMI_ARB_PERIPH_MASK;
	}
	if (cnt == 0u || base + cnt > g->max_apids) {
		return false;
	}
	*base_apid_out = (uint16_t)base;
	*count_out = (uint16_t)cnt;
	return true;
}

static inline uint32_t
nami_spmi_arb_chnl_map_off(const struct nami_spmi_arb_geom *g, uint16_t apid)
{
	return g->chnl_tbl_off + 4u * (uint32_t)apid;
}

static inline uint32_t
nami_spmi_arb_owner_off(const struct nami_spmi_arb_geom *g,
    uint16_t bus_base_apid, uint16_t apid)
{
	uint32_t rel = (g->arb_gen >= 7u) ? (uint32_t)(apid - bus_base_apid) : (uint32_t)apid;
	return g->owner_tbl_off + 4u * rel;
}

static inline uint32_t
nami_spmi_arb_obs_off(const struct nami_spmi_arb_geom *g, unsigned ee, uint16_t apid)
{
	return g->obs_ee_stride * ee + g->obs_apid_stride * (uint32_t)apid;
}

static inline uint64_t
nami_spmi_arb_rw_off(const struct nami_spmi_arb_geom *g, uint16_t apid)
{
	return (uint64_t)g->chnl_apid_stride * (uint64_t)apid;
}

static inline uint64_t
nami_spmi_arb_irq_acc_en_off(const struct nami_spmi_arb_geom *g, uint16_t apid)
{
	return 0x100ull + (uint64_t)g->chnl_apid_stride * (uint64_t)apid;
}

static inline uint64_t
nami_spmi_arb_irq_status_off(const struct nami_spmi_arb_geom *g, uint16_t apid)
{
	return 0x104ull + (uint64_t)g->chnl_apid_stride * (uint64_t)apid;
}

static inline uint64_t
nami_spmi_arb_irq_clear_off(const struct nami_spmi_arb_geom *g, uint16_t apid)
{
	return 0x108ull + (uint64_t)g->chnl_apid_stride * (uint64_t)apid;
}

int sweet_spmi_init(void);
/*
 * Register an inclusive 16-bit SPMI register range (periph<<8 | offset) on `sid`
 * owned by a peripheral driver. Safe to call before or after sweet_spmi_init().
 * Returns 0 on success, -1 if invalid or registry is full.
 */
int nami_spmi_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms);
/* Thread context only; 0 success, -1 failure; *out unchanged on failure. */
int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
/*
 * One-byte write through this EE's APID channel, ONLY when sweet_spmi_write_enabled()
 * is true and (sid, addr) is registered with NAMI_SPMI_PERM_WRITE.
 * Thread context. 0 = written and read back equal, -1 refused/failed, -2 read back differs.
 */
int sweet_spmi_write(unsigned sid, unsigned addr, uint8_t val);
int sweet_spmi_write_enabled(void);
/* Quiet one-byte write (no read back) to a range registered with NAMI_SPMI_PERM_WRITE_QUIET. */
int nami_spmi_write_quiet(unsigned sid, unsigned addr, uint8_t val);
void sweet_spmi_write_runtime(int on);       /* 1123: nami.power.chg */
/*
 * 1062: one lock for every SPMI transaction of every sweet driver (keys, torch, camera GPIOs, haptic,
 * CS35L41 GPIOs, battery/charger/thermal/RTC here): command, status and data of one transfer can no
 * longer interleave with another driver's. sweet_spmi_bus_lock() returns whether it took the lock
 * (boot-arg sweetspmilock=0 or sysctl nami.power.spmi_lock=0: no lock, the old behaviour); pass that
 * to sweet_spmi_bus_unlock(). Thread context only (a mutex; the transfers spin up to 1 ms).
 */
int sweet_spmi_bus_lock(void);
void sweet_spmi_bus_unlock(int held);
/* Intra-QcomSoC PON helpers for nami_qcom_platform.c (SYS-79e). */
int sweet_pon_set_reboot_reason(uint8_t reason);
int sweet_pon_set_ps_hold_shutdown(void);
#ifdef __cplusplus
}
#endif
#endif
