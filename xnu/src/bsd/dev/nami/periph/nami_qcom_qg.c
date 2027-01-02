/*
 * Qualcomm QPNP QG (PM7250B / SMB5) hardware fuel-gauge backend (SYS-55).
 *
 * Moved out of base-kernel iokit/Kernel/arm/nami/NamiBattery.cpp into the
 * NamiPMICQcom drop-in kext so generic NamiBattery has zero Qualcomm/SPMI
 * dependencies. Registers versioned struct nami_fuelgauge_ops early via
 * NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, ...) before NamiBattery::start().
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <libkern/libkern.h>

#include "nami_battery.h"
#include "nami_battery_profile.h"
#include "nami_charge_model.h"
#include "nami_fdt.h"
#include "nami_regmap.h"
#include "nami_startup.h"
#include <pexpert/arm64/nami_board.h>

#define QG_SAVE_SLOTS    2u
#define QG_SAVE_SLOT_LEN 11u /* sweetbatt::kRecordLen */

static struct {
	bool     probed;
	bool     ready;
	unsigned batt_sid;
	uint32_t batt_phandle;
	nami_regmap_t *batt_rm;
	unsigned qg_base;
	unsigned sdam_base;
	unsigned save_base;
	unsigned chg_sid;
	uint32_t chg_phandle;
	nami_regmap_t *chg_rm;
	unsigned chgr_base;
	unsigned dcdc_base;
	unsigned usb_base;
	unsigned dc_base;
	bool     has_chg;
	bool     has_adc;
	unsigned adc_sid;
	uint32_t adc_phandle;
	nami_regmap_t *adc_rm;
	unsigned adc_base;
	unsigned last_fifo;
	unsigned last_n;
	int64_t  last_sum_i;
	int64_t  last_sum_v;
} qg_hw;

static nami_regmap_t *
qg_find_regmap(uint32_t phandle, unsigned sid)
{
	nami_regmap_t *rm = NULL;
	if (phandle != 0u) {
		rm = nami_regmap_find_by_phandle(phandle);
	}
	if (rm == NULL) {
		char name[24];
		snprintf(name, sizeof(name), "qcom-spmi-sid%u", sid);
		rm = nami_regmap_find_by_name(name);
	}
	return rm;
}

static int
qg_rd8(nami_regmap_t *rm, unsigned addr, uint8_t *out)
{
	uint32_t v = 0;
	if (rm == NULL || nami_regmap_read(rm, addr, &v) != 0) {
		return -1;
	}
	*out = (uint8_t)v;
	return 0;
}

static int
qg_wr8_quiet(nami_regmap_t *rm, unsigned addr, uint8_t val)
{
	if (rm == NULL || nami_regmap_write_flags(rm, addr, val, NAMI_REGMAP_F_QUIET) != 0) {
		return -1;
	}
	return 0;
}

static uint8_t
qg_crc8(const uint8_t *data, unsigned len, uint8_t crc)
{
	while (len--) {
		crc ^= *data++;
		for (unsigned b = 0; b < 8u; ++b) {
			crc = (uint8_t)((crc & 0x80u) ? (crc << 1) ^ 0x31u : (crc << 1));
		}
	}
	return crc;
}

static bool
qg_fdt_pmic_sid(nami_fdt_node_t node, unsigned *out_sid, uint32_t *out_phandle)
{
	for (nami_fdt_node_t cur = nami_fdt_parent(node); cur >= 0; cur = nami_fdt_parent(cur)) {
		if (nami_fdt_node_is_compatible(cur, "qcom,spmi-pmic")) {
			uint32_t sid = 0;
			if (nami_fdt_get_u32_index(cur, "reg", 0, &sid) && sid <= 15u) {
				*out_sid = sid;
				if (out_phandle != NULL) {
					uint32_t ph = 0;
					if (!nami_fdt_get_u32(cur, "phandle", &ph)) {
						(void)nami_fdt_get_u32(cur, "linux,phandle", &ph);
					}
					*out_phandle = ph;
				}
				return true;
			}
		}
	}
	return false;
}

/*
 * Keep the proven single-byte observer command. Read two matching whole words
 * to reject most torn ADC samples without writing the QG HOLD bit.
 */
static bool
qg_read_word(unsigned address, uint16_t *value)
{
	uint16_t previous = 0;
	for (unsigned attempt = 0; attempt < 4u; ++attempt) {
		uint8_t lo = 0, hi = 0;
		if (qg_rd8(qg_hw.batt_rm, address, &lo) ||
		    qg_rd8(qg_hw.batt_rm, address + 1u, &hi)) {
			return false;
		}
		uint16_t next = (uint16_t)((unsigned)lo | ((unsigned)hi << 8));
		if (attempt && next == previous) {
			*value = next;
			return true;
		}
		previous = next;
	}
	return false;
}

/* Raw QG current (negative = charging) -> uA, positive = charging, zero error not removed. */
static int
qg_raw_to_ua(int64_t raw)
{
	return (int)(-(raw * 305176LL) / 1000LL);
}

/*
 * The running sums: 24-bit signed current, 24-bit voltage, and how many 0.3 s
 * samples they hold (0..255), with the position of the ring. Read twice until
 * position and count agree around the sums.
 */
static bool
qg_read_gauge(unsigned *fifo, unsigned *n, int64_t *sum_i, int64_t *sum_v)
{
	for (unsigned attempt = 0; attempt < 4u; ++attempt) {
		uint8_t f0 = 0, f1 = 0, b[8], n0 = 0;
		bool ok = !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x0au, &f0) &&
		    !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x8eu, &n0);
		for (unsigned i = 0; ok && i < 8u; ++i) {
			ok = !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x88u + i, &b[i]);
		}
		if (!ok || qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x0au, &f1)) {
			return false;
		}
		if (f0 != f1 || n0 != b[6]) {
			continue;
		}
		*fifo = f0 & 0x0fu;
		*n = b[6] | ((unsigned)b[7] << 8);
		*sum_v = b[0] | ((int64_t)b[1] << 8) | ((int64_t)b[2] << 16);
		int64_t i = b[3] | ((int64_t)b[4] << 8) | ((int64_t)b[5] << 16);
		*sum_i = (i & 0x800000LL) ? (i - 0x1000000LL) : i;
		return true;
	}
	return false;
}

/* Mean of the last `entries` 76.8 s averages of the ring, uA; returns usable count. */
static int
qg_ring_mean(unsigned fifo, unsigned entries, int *ua)
{
	int64_t sum = 0;
	int used = 0;
	for (unsigned i = 0; i < entries && i < 8u; ++i) {
		uint16_t raw = 0;
		unsigned slot = (fifo + 15u - i) % 8u;
		if (qg_read_word(qg_hw.qg_base + 0xa0u + slot * 2u, &raw) && raw != 0x8000u) {
			sum += (int16_t)raw;
			used++;
		}
	}
	if (used) {
		*ua = qg_raw_to_ua(sum) / used;
	}
	return used;
}

static int
qg_probe(void)
{
	if (qg_hw.probed) {
		return qg_hw.ready ? 0 : ENODEV;
	}
	qg_hw.probed = true;
	qg_hw.last_n = ~0u;

	if (!nami_fdt_available()) {
		printf("SWEET BATTERY: no live FDT; static fallback\n");
		return ENODEV;
	}
	nami_fdt_node_t qg = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-qg");
	if (qg == NAMI_FDT_NODE_INVALID) {
		printf("SWEET BATTERY: no qcom,qpnp-qg in FDT; static fallback\n");
		return ENODEV;
	}
	unsigned sid = 0;
	uint32_t batt_ph = 0;
	if (!qg_fdt_pmic_sid(qg, &sid, &batt_ph)) {
		printf("SWEET BATTERY: qcom,qpnp-qg missing SPMI SID in FDT; static fallback\n");
		return ENODEV;
	}
	qg_hw.batt_sid = sid;
	qg_hw.batt_phandle = batt_ph;
	for (nami_fdt_node_t ch = nami_fdt_first_child(qg); ch != NAMI_FDT_NODE_INVALID;
	    ch = nami_fdt_next_sibling(ch)) {
		if (!nami_fdt_node_enabled(ch)) {
			continue;
		}
		uint32_t base = 0;
		if (!nami_fdt_get_u32_index(ch, "reg", 0, &base) || base > 0xff00u) {
			continue;
		}
		if (nami_fdt_node_name_has_prefix(ch, "qcom,qgauge@")) {
			qg_hw.qg_base = base;
		} else if (nami_fdt_node_name_has_prefix(ch, "qcom,qg-sdam@")) {
			qg_hw.sdam_base = base;
			qg_hw.save_base = base + 0xa5u;
		}
	}
	if (qg_hw.qg_base == 0) {
		printf("SWEET BATTERY: qcom,qpnp-qg missing qgauge child in FDT; static fallback\n");
		return ENODEV;
	}

	/* Optional batt-therm ADC5 controller from qg io-channels. */
	int tidx = nami_fdt_stringlist_index(qg, "io-channel-names", "batt-therm");
	if (tidx >= 0) {
		uint32_t adc_ph = 0;
		if (nami_fdt_get_u32_index(qg, "io-channels", (uint32_t)tidx * 2u, &adc_ph)) {
			nami_fdt_node_t adcn = nami_fdt_find_phandle(adc_ph);
			unsigned asid = 0;
			uint32_t apmic_ph = 0;
			uint32_t abase = 0;
			if (adcn != NAMI_FDT_NODE_INVALID && qg_fdt_pmic_sid(adcn, &asid, &apmic_ph) &&
			    nami_fdt_get_u32_index(adcn, "reg", 0, &abase) && abase <= 0xff00u) {
				qg_hw.has_adc = true;
				qg_hw.adc_sid = asid;
				qg_hw.adc_phandle = apmic_ph;
				qg_hw.adc_base = abase;
			}
		}
	}

	/* SMB5 charger bases for external/capable/terminated/zone reads. */
	nami_fdt_node_t smb = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-smb5");
	if (smb != NAMI_FDT_NODE_INVALID && qg_fdt_pmic_sid(smb, &qg_hw.chg_sid, &qg_hw.chg_phandle)) {
		for (nami_fdt_node_t ch = nami_fdt_first_child(smb); ch != NAMI_FDT_NODE_INVALID;
		    ch = nami_fdt_next_sibling(ch)) {
			uint32_t base = 0;
			if (!nami_fdt_get_u32_index(ch, "reg", 0, &base) || base > 0xff00u) {
				continue;
			}
			if (nami_fdt_node_name_has_prefix(ch, "qcom,chgr@")) {
				qg_hw.chgr_base = base;
			} else if (nami_fdt_node_name_has_prefix(ch, "qcom,dcdc@")) {
				qg_hw.dcdc_base = base;
			} else if (nami_fdt_node_name_has_prefix(ch, "qcom,usb@")) {
				qg_hw.usb_base = base;
			} else if (nami_fdt_node_name_has_prefix(ch, "qcom,dc@")) {
				qg_hw.dc_base = base;
			}
		}
		qg_hw.has_chg = (qg_hw.chgr_base != 0 && qg_hw.dcdc_base != 0 && qg_hw.usb_base != 0);
	}

	printf("SWEET BATTERY: FDT bound qg=%u:%#x sdam=%#x chg=%u:%#x/%#x/%#x/%#x adc=%u:%#x\n",
	    qg_hw.batt_sid, qg_hw.qg_base, qg_hw.sdam_base,
	    qg_hw.chg_sid, qg_hw.chgr_base, qg_hw.dcdc_base, qg_hw.usb_base, qg_hw.dc_base,
	    qg_hw.adc_sid, qg_hw.adc_base);

	qg_hw.batt_rm = qg_find_regmap(qg_hw.batt_phandle, qg_hw.batt_sid);
	if (qg_hw.batt_rm == NULL) {
		return ENXIO;
	}
	if (qg_hw.has_chg) {
		qg_hw.chg_rm = qg_find_regmap(qg_hw.chg_phandle, qg_hw.chg_sid);
	}
	if (qg_hw.has_adc) {
		qg_hw.adc_rm = qg_find_regmap(qg_hw.adc_phandle, qg_hw.adc_sid);
	}

	(void)nami_regmap_allow_range(qg_hw.batt_rm, qg_hw.qg_base, qg_hw.qg_base | 0xffu,
	    NAMI_REGMAP_PERM_READ);
	if (qg_hw.sdam_base != 0) {
		(void)nami_regmap_allow_range(qg_hw.batt_rm, qg_hw.sdam_base, qg_hw.sdam_base | 0xffu,
		    NAMI_REGMAP_PERM_READ);
		(void)nami_regmap_allow_range(qg_hw.batt_rm, qg_hw.save_base,
		    qg_hw.save_base + QG_SAVE_SLOTS * QG_SAVE_SLOT_LEN - 1u,
		    NAMI_REGMAP_PERM_WRITE_QUIET);
	}
	if (qg_hw.has_chg && qg_hw.chg_rm != NULL) {
		(void)nami_regmap_allow_range(qg_hw.chg_rm, qg_hw.chgr_base, qg_hw.chgr_base | 0xffu,
		    NAMI_REGMAP_PERM_READ);
		(void)nami_regmap_allow_range(qg_hw.chg_rm, qg_hw.dcdc_base, qg_hw.dcdc_base | 0xffu,
		    NAMI_REGMAP_PERM_READ);
		(void)nami_regmap_allow_range(qg_hw.chg_rm, qg_hw.usb_base, qg_hw.usb_base | 0xffu,
		    NAMI_REGMAP_PERM_READ);
		if (qg_hw.dc_base != 0) {
			(void)nami_regmap_allow_range(qg_hw.chg_rm, qg_hw.dc_base, qg_hw.dc_base | 0xffu,
			    NAMI_REGMAP_PERM_READ);
		}
	}
	if (qg_hw.has_adc && qg_hw.adc_rm != NULL) {
		(void)nami_regmap_allow_range(qg_hw.adc_rm, qg_hw.adc_base, qg_hw.adc_base | 0xffu,
		    NAMI_REGMAP_PERM_READ);
		(void)nami_regmap_allow_range(qg_hw.adc_rm, qg_hw.adc_base + 0x42u, qg_hw.adc_base + 0x47u,
		    NAMI_REGMAP_PERM_WRITE_QUIET);
	}

	uint8_t probe_type = 0;
	if (qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x04u, &probe_type) != 0) {
		return ENXIO;
	}
	qg_hw.ready = true;
	return 0;
}

static int
qg_sample(uint64_t interval_ms, struct nami_fuelgauge_sample *out)
{
	if (!qg_hw.ready || qg_hw.qg_base == 0 || !qg_hw.has_chg || out == NULL) {
		return ENODEV;
	}
	uint8_t type = 0, sub = 0, present = 0, usb = 0, dcin = 0, dcin_il = 0, path = 0, charger = 0, error = 0, zone = 0, icl = 0;
	uint16_t raw_v = 0, raw_i = 0;
	bool valid =
	    !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x04u, &type) && type == 0x0du &&
	    !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x05u, &sub) && sub == 4u &&
	    !qg_rd8(qg_hw.batt_rm, qg_hw.qg_base + 0x08u, &present) && (present & 1u) &&
	    qg_read_word(qg_hw.qg_base + 0xc0u, &raw_v) && raw_v != 0x8000u &&
	    qg_read_word(qg_hw.qg_base + 0xc2u, &raw_i) && raw_i != 0x8000u &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.usb_base + 0x10u, &usb) &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.dcdc_base + 0x0bu, &path) &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.chgr_base + 0x06u, &charger) &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.chgr_base + 0x07u, &error) &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.usb_base + 0x40u, &icl) &&
	    !qg_rd8(qg_hw.chg_rm, qg_hw.chgr_base + 0x0du, &zone);
	if (valid && qg_hw.dc_base != 0) {
		if (qg_rd8(qg_hw.chg_rm, qg_hw.dc_base + 0x10u, &dcin) != 0) {
			dcin = 0;
		}
		if (qg_rd8(qg_hw.chg_rm, qg_hw.dc_base + 0x40u, &dcin_il) != 0) {
			dcin_il = 0;
		}
	}

	int mv = valid ? (int)(((uint64_t)raw_v * 194637ULL) / 1000000ULL) : 0;
	if (!valid || mv < 2800 || mv > 4600) {
		return EIO;
	}

	struct nami_smb5_power_path pp = nami_smb5_eval_power_path(usb, dcin, icl, dcin_il, path);
	bzero(out, sizeof(*out));
	out->mv = mv;
	out->instant_ua = qg_raw_to_ua((int16_t)raw_i);
	out->external = pp.external;
	out->suspended = pp.suspended;
	out->capable = pp.capable;
	out->terminated = out->external && !out->suspended &&
	    (charger & 7u) == 5u && (error & 2u) == 0;
	out->hw_state = charger & 7u;
	/* Charger JEITA zone fallback (smb5-reg.h BAT_TEMP_STATUS: hard 3:2, soft 5:4). */
	out->fallback_temp_c10 = (zone & 0x08u) ? 5500 :
	    (zone & 0x04u) ? 0 :
	    (zone & 0x20u) ? 5000 :
	    (zone & 0x10u) ? 500 : 2500;
	out->flags = NAMI_FG_F_ZERO_CAL;

	/* Sample interval-averaged QG current/voltage from running sums or 76.8 s FIFO ring. */
	unsigned fifo = 0, n = 0;
	int64_t sum_i = 0, sum_v = 0;
	if (!qg_read_gauge(&fifo, &n, &sum_i, &sum_v)) {
		qg_hw.last_n = ~0u;
		return 0;
	}
	int ua = 0;
	bool have = false;
	if (interval_ms > 60000ULL) {
		unsigned entries = (unsigned)((interval_ms + 76800ULL - 1ULL) / 76800ULL);
		have = qg_ring_mean(fifo, entries > 8u ? 8u : entries, &ua) > 0;
	} else {
		bool same = (qg_hw.last_n != ~0u && fifo == qg_hw.last_fifo && n > qg_hw.last_n);
		unsigned dn = same ? (n - qg_hw.last_n) : n;
		if (dn >= 4u) {
			ua = qg_raw_to_ua(same ? (sum_i - qg_hw.last_sum_i) : sum_i) / (int)dn;
			int mean_mv = (int)(((same ? (sum_v - qg_hw.last_sum_v) : sum_v) * 194637LL) /
			    1000000LL / (int)dn);
			if (mean_mv >= 2500 && mean_mv <= 4700) {
				out->mean_mv = mean_mv;
				out->has_mean_mv = true;
				have = true;
			}
		}
	}
	qg_hw.last_fifo = fifo;
	qg_hw.last_n = n;
	qg_hw.last_sum_i = sum_i;
	qg_hw.last_sum_v = sum_v;
	if (have && ua > -12000000 && ua < 8000000) {
		out->mean_ua = ua;
		out->has_mean_ua = true;
	}
	return 0;
}

/* Read Android QG SDAM health: learned capacity, 8 cycle buckets, live state sig & SOC/RTC. */
static int
qg_read_health(struct nami_fuelgauge_health *out)
{
	if (!qg_hw.ready || qg_hw.sdam_base == 0 || out == NULL) {
		return ENODEV;
	}
	bzero(out, sizeof(*out));
	uint8_t live[18], b[18];
	for (unsigned i = 0; i < sizeof(live); ++i) {
		live[i] = 0;
		(void)qg_rd8(qg_hw.batt_rm, qg_hw.sdam_base + 0x46u + i, &live[i]);
	}
	out->vendor_sig = qg_crc8(live, (unsigned)sizeof(live), 0xffu);

	/* Android's last SOC + RTC timestamp (SDAM+0x46 valid, +0x47 SOC %, +0x54..0x57 RTC). */
	if (live[0] == 1u && live[1] <= 100u) {
		uint32_t rtc = (uint32_t)live[14] | ((uint32_t)live[15] << 8) |
		    ((uint32_t)live[16] << 16) | ((uint32_t)live[17] << 24);
		out->has_vendor_soc = true;
		out->vendor_soc_pct = live[1];
		out->vendor_rtc = rtc;
	}

	for (unsigned i = 0; i < sizeof(b); ++i) {
		if (qg_rd8(qg_hw.batt_rm, qg_hw.sdam_base + 0x58u + i, &b[i])) {
			return 0;
		}
	}
	if (live[0] != 1u) {
		return 0;
	}
	/* SDAM+0x68: learned capacity, mAh (scaled from board design capacity when available). */
	unsigned learned = b[16] | ((unsigned)b[17] << 8);
	const struct nami_battery_profile *bp = nami_board_battery_profile();
	uint32_t design_mah = (bp != NULL && nami_battery_profile_valid(bp)) ?
	    bp->design_capacity_mah : 0u;
	if (nami_fg_learned_cap_valid(learned, design_mah)) {
		out->learned_cap_mah = learned;
	}
	/* SDAM+0x58..0x67: 8 cycle buckets (0xffff = never written). */
	unsigned sum = 0;
	for (unsigned i = 0; i < 8u; ++i) {
		unsigned v = b[2u * i] | ((unsigned)b[2u * i + 1u] << 8);
		if (v == 0xffffu) {
			return 0;
		}
		sum += v;
	}
	out->android_cycles = sum;
	out->health_known = true;
	return 0;
}

static int
qg_read_record(uint32_t slot, uint8_t *buf, size_t len)
{
	if (!qg_hw.ready || qg_hw.save_base == 0 || slot >= QG_SAVE_SLOTS ||
	    buf == NULL || len == 0 || len > QG_SAVE_SLOT_LEN) {
		return EINVAL;
	}
	unsigned base = qg_hw.save_base + slot * QG_SAVE_SLOT_LEN;
	for (size_t i = 0; i < len; ++i) {
		if (qg_rd8(qg_hw.batt_rm, base + (unsigned)i, &buf[i])) {
			return EIO;
		}
	}
	return 0;
}

static int
qg_write_record(uint32_t slot, const uint8_t *buf, size_t len)
{
	if (!qg_hw.ready || qg_hw.save_base == 0 || slot >= QG_SAVE_SLOTS ||
	    buf == NULL || len == 0 || len > QG_SAVE_SLOT_LEN) {
		return EINVAL;
	}
	unsigned base = qg_hw.save_base + slot * QG_SAVE_SLOT_LEN;
	for (size_t i = 0; i < len; ++i) {
		if (qg_wr8_quiet(qg_hw.batt_rm, base + (unsigned)i, buf[i])) {
			return EIO;
		}
	}
	return 0;
}

static const struct nami_fuelgauge_ops nami_qcom_qg_ops = {
	NAMI_OPS_INIT(NAMI_FUELGAUGE_OPS_ABI_VERSION, struct nami_fuelgauge_ops),
	.name         = "PM7250B / counted SOC",
	.probe        = qg_probe,
	.sample       = qg_sample,
	.read_health  = qg_read_health,
	.read_record  = qg_read_record,
	.write_record = qg_write_record,
};

static void
nami_qcom_qg_register_early(void)
{
	(void)nami_fuelgauge_register(&nami_qcom_qg_ops);
}
NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "qcom-qg", nami_qcom_qg_register_early);

#endif /* ARM64_BOARD_CONFIG_NAMI */
