/*
 * nami_max77759.c — Portable Maxim MAX77759 fuel gauge (0x36) & charger (0x69)
 * kext registering core/nami_battery.h (`nami_fuelgauge_ops` + `nami_charger_ops`) (SYS-78).
 *
 * Adapted from hackios-cheetah-27.2/drivers/board/lynx_battery.c (APSL-2.0).
 * Communicates strictly through core/nami_bus.h (preferring hardware I2C via
 * `nami_i2c_open_by_fdt_pa`, falling back to open-drain GPIO bit-bang on
 * `gpio_peric1` GPP25 pins 0/1) with zero SoC kext dependencies.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_battery.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#define MAX77759_FG_ADDR        0x36u
#define MAX77759_CHG_ADDR       0x69u
#define MAX77759_RSENSE_10UOHM  500     /* 5 mOhm default (maxim,rsense-default = 500) */

/* ModelGauge m5 fuel gauge registers. */
#define FG_REG_STATUS           0x00u
#define FG_REG_REPCAP           0x05u
#define FG_REG_REPSOC           0x06u
#define FG_REG_TEMP             0x08u
#define FG_REG_VCELL            0x09u
#define FG_REG_CURRENT          0x0au
#define FG_REG_AVGCURRENT       0x0bu
#define FG_REG_FULLCAPREP       0x10u
#define FG_REG_AVGVCELL         0x19u
#define FG_REG_DEVNAME          0x21u
#define FG_REG_TASKPERIOD       0x3cu

/* MAX77759 charger status registers. */
#define CHG_REG_INT_OK          0xb4u
#define CHG_REG_DETAILS_01      0xb6u

/* GS201 PERIC1 GPP25 (+0xa0) open-drain bit-bang pins: pin 0 = SCL, pin 1 = SDA. */
#define MAX77759_BB_SCL_PIN     ((0xa0u << 4) | 0u)
#define MAX77759_BB_SDA_PIN     ((0xa0u << 4) | 1u)

static struct {
	bool              probed;
	bool              use_i2c;
	nami_i2c_bus_t   *i2c;
	nami_gpio_ctrl_t *gpio;
	nami_kpi_mtx_t    lock;
	int               cap_lsb;
	bool              have_prev_soc;
	int32_t           prev_soc_h;
	int32_t           last_temp_c10; /* centi-degC (e.g. 2500 = 25.00 C) */
	bool              last_external;
} m77;

/* ---- Open-drain GPIO bit-bang I2C (through core/nami_bus.h) ---- */

static void
bb_delay(void)
{
	nami_kpi_delay_us(5u);
}

static void
bb_line(uint32_t pin, bool high)
{
	if (high) {
		(void)nami_gpio_ctrl_config(m77.gpio, pin, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 0u, 0u);
	} else {
		(void)nami_gpio_ctrl_config(m77.gpio, pin, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_LOW,
		    NAMI_GPIO_PULL_NONE, 0u, 0u);
	}
}

static bool
bb_in(uint32_t pin)
{
	return nami_gpio_ctrl_read(m77.gpio, pin) > 0;
}

static void
bb_scl_high(void)
{
	bb_line(MAX77759_BB_SCL_PIN, true);
	for (int i = 0; i < 200 && !bb_in(MAX77759_BB_SCL_PIN); i++) {
		bb_delay();
	}
}

static void
bb_start(void)
{
	bb_line(MAX77759_BB_SDA_PIN, true);
	bb_scl_high();
	bb_delay();
	bb_line(MAX77759_BB_SDA_PIN, false);
	bb_delay();
	bb_line(MAX77759_BB_SCL_PIN, false);
	bb_delay();
}

static void
bb_stop(void)
{
	bb_line(MAX77759_BB_SDA_PIN, false);
	bb_delay();
	bb_scl_high();
	bb_delay();
	bb_line(MAX77759_BB_SDA_PIN, true);
	bb_delay();
}

static bool
bb_put(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		bb_line(MAX77759_BB_SDA_PIN, ((byte >> bit) & 1u) != 0u);
		bb_delay();
		bb_scl_high();
		bb_delay();
		bb_line(MAX77759_BB_SCL_PIN, false);
	}
	bb_line(MAX77759_BB_SDA_PIN, true);
	bb_delay();
	bb_scl_high();
	bb_delay();
	bool ack = !bb_in(MAX77759_BB_SDA_PIN);
	bb_line(MAX77759_BB_SCL_PIN, false);
	bb_delay();
	return ack;
}

static uint8_t
bb_get(bool ack)
{
	uint8_t byte = 0;
	bb_line(MAX77759_BB_SDA_PIN, true);
	for (int bit = 0; bit < 8; bit++) {
		bb_delay();
		bb_scl_high();
		bb_delay();
		byte = (uint8_t)((byte << 1) | (bb_in(MAX77759_BB_SDA_PIN) ? 1u : 0u));
		bb_line(MAX77759_BB_SCL_PIN, false);
	}
	bb_line(MAX77759_BB_SDA_PIN, !ack);
	bb_delay();
	bb_scl_high();
	bb_delay();
	bb_line(MAX77759_BB_SCL_PIN, false);
	bb_line(MAX77759_BB_SDA_PIN, true);
	bb_delay();
	return byte;
}

static bool
m77_i2c_read_locked(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len)
{
	if (m77.use_i2c && m77.i2c != NULL) {
		return nami_i2c_write_read(m77.i2c, addr, &reg, 1u, buf, len) == 0;
	}
	if (m77.gpio == NULL) {
		return false;
	}
	bb_start();
	bool ok = bb_put((uint8_t)(addr << 1)) && bb_put(reg);
	if (ok) {
		bb_start();
		ok = bb_put((uint8_t)((addr << 1) | 1u));
		for (unsigned i = 0; ok && i < len; i++) {
			buf[i] = bb_get(i + 1u < len);
		}
	}
	bb_stop();
	return ok;
}

static bool
m77_fg_read16_locked(uint8_t reg, uint16_t *out)
{
	uint8_t b[2] = { 0, 0 };
	if (!m77_i2c_read_locked(MAX77759_FG_ADDR, reg, b, 2u)) {
		return false;
	}
	*out = (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
	return true;
}

static uint64_t
m77_resolve_gpio_pa_from_bus(nami_fdt_node_t bus)
{
	uint64_t gpio_pa = 0ULL;
	uint32_t pctl_ph = 0u;
	if (nami_fdt_get_u32_index(bus, "pinctrl-0", 0u, &pctl_ph) && pctl_ph != 0u) {
		nami_fdt_node_t pn = nami_fdt_find_phandle(pctl_ph);
		if (pn != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_get_reg(pn, 0u, &gpio_pa, NULL) || gpio_pa == 0ULL) {
				nami_fdt_node_t gp = nami_fdt_parent(pn);
				if (gp != NAMI_FDT_NODE_INVALID) {
					(void)nami_fdt_get_reg(gp, 0u, &gpio_pa, NULL);
				}
			}
		}
	}
	if (gpio_pa == 0ULL) {
		nami_fdt_node_t gbank = NAMI_FDT_NODE_INVALID;
		uint32_t gpin = 0u, gflags = 0u;
		if (nami_fdt_get_gpio(bus, "gpio_scl", 0u, &gbank, &gpin, &gflags) &&
		    gbank != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_get_reg(gbank, 0u, &gpio_pa, NULL) || gpio_pa == 0ULL) {
				nami_fdt_node_t gp = nami_fdt_parent(gbank);
				if (gp != NAMI_FDT_NODE_INVALID) {
					(void)nami_fdt_get_reg(gp, 0u, &gpio_pa, NULL);
				}
			}
		}
	}
	return gpio_pa;
}

static bool
m77_probe_fg_regs_locked(uint16_t *devname_out, uint16_t *status_out, uint16_t *period_out)
{
	uint16_t devname = 0u, status = 0u, period = 0u;
	bool ok = m77_fg_read16_locked(FG_REG_DEVNAME, &devname) &&
	    m77_fg_read16_locked(FG_REG_STATUS, &status);
	if (!ok) {
		return false;
	}
	m77.cap_lsb = 1;
	if (m77_fg_read16_locked(FG_REG_TASKPERIOD, &period) && period == 0x2d00u) {
		m77.cap_lsb = 2; /* 351 ms task period doubles capacity LSB (max_m5_cap_lsb) */
	}
	if (devname_out != NULL) {
		*devname_out = devname;
	}
	if (status_out != NULL) {
		*status_out = status;
	}
	if (period_out != NULL) {
		*period_out = period;
	}
	return true;
}

static int
m77_probe(void)
{
	if (m77.probed) {
		return 0;
	}

	uint64_t i2c_pa = 0ULL, gpio_pa = 0ULL;
	uint32_t bus_phandle = 0u;
	if (nami_fdt_available()) {
		nami_fdt_node_t fn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "maxim,max77759");
		if (fn == NAMI_FDT_NODE_INVALID) {
			fn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "maxim,max77759chrg");
		}
		if (fn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(fn)) {
			nami_fdt_node_t bus = nami_fdt_parent(fn);
			if (bus != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_reg(bus, 0u, &i2c_pa, NULL);
				(void)nami_fdt_get_u32(bus, "phandle", &bus_phandle);
				gpio_pa = m77_resolve_gpio_pa_from_bus(bus);
			}
		}
	}
	if (i2c_pa == 0ULL) {
		(void)nami_board_prop_u64("chg_i2c", &i2c_pa);
	}
	if (gpio_pa == 0ULL) {
		(void)nami_board_prop_u64("gpio_peric1", &gpio_pa);
	}

	if (m77.lock == NULL) {
		m77.lock = nami_kpi_mtx_alloc("nami_max77759");
	}

	uint16_t devname = 0u, status = 0u, period = 0u;
	bool ok = false;

	/* 1. Prefer hardware I2C (phandle first, then FDT/board PA). */
	if (bus_phandle != 0u) {
		m77.i2c = nami_i2c_open_by_phandle(bus_phandle, 400u, 0u);
	}
	if (m77.i2c == NULL && i2c_pa != 0ULL) {
		m77.i2c = nami_i2c_open_by_fdt_pa(i2c_pa, 400u, 0u);
	}
	if (m77.i2c != NULL) {
		m77.use_i2c = true;
		if (m77.lock != NULL) {
			nami_kpi_mtx_lock(m77.lock);
		}
		ok = m77_probe_fg_regs_locked(&devname, &status, &period);
		if (m77.lock != NULL) {
			nami_kpi_mtx_unlock(m77.lock);
		}
		if (!ok) {
			printf("NAMI MAX77759: hw i2c %#llx (ph=%#x) fuel gauge 0x36 no answer, trying gpio-bb fallback\n",
			    (unsigned long long)i2c_pa, bus_phandle);
			nami_i2c_close(m77.i2c);
			m77.i2c = NULL;
			m77.use_i2c = false;
		}
	}

	/* 2. Fall back to open-drain GPIO bit-bang on PERIC1 GPP25[0..1]. */
	if (!ok) {
		if (gpio_pa != 0ULL) {
			m77.gpio = nami_gpio_find_by_pa(gpio_pa);
		}
		if (m77.gpio == NULL) {
			printf("NAMI MAX77759: no transport available (i2c_pa=%#llx ph=%#x gpio_pa=%#llx)\n",
			    (unsigned long long)i2c_pa, bus_phandle, (unsigned long long)gpio_pa);
			return ENODEV;
		}
		if (m77.lock != NULL) {
			nami_kpi_mtx_lock(m77.lock);
		}
		bb_line(MAX77759_BB_SCL_PIN, true);
		bb_line(MAX77759_BB_SDA_PIN, true);
		nami_kpi_sleep_ms(1u);
		bool scl = bb_in(MAX77759_BB_SCL_PIN);
		bool sda = bb_in(MAX77759_BB_SDA_PIN);
		if (!scl || !sda) {
			if (m77.lock != NULL) {
				nami_kpi_mtx_unlock(m77.lock);
			}
			printf("NAMI MAX77759: gpio-bb (%#llx) lines not pulled up (SCL=%d SDA=%d), skipping\n",
			    (unsigned long long)gpio_pa, scl ? 1 : 0, sda ? 1 : 0);
			return ENXIO;
		}
		ok = m77_probe_fg_regs_locked(&devname, &status, &period);
		if (m77.lock != NULL) {
			nami_kpi_mtx_unlock(m77.lock);
		}
	}

	if (!ok) {
		printf("NAMI MAX77759: fuel gauge 0x36 did not respond (i2c_pa=%#llx gpio_pa=%#llx)\n",
		    (unsigned long long)i2c_pa, (unsigned long long)gpio_pa);
		return ENODEV;
	}
	m77.probed = true;
	m77.last_temp_c10 = 2500; /* 25.00 C in centi-degC */
	printf("NAMI MAX77759: ready via %s (DevName=%#x Status=%#x TaskPeriod=%#x cap_x%d)\n",
	    m77.use_i2c ? "i2c" : "gpio-bb", devname, status, period, m77.cap_lsb);
	return 0;
}

static int
m77_sample(__unused uint64_t interval_ms, struct nami_fuelgauge_sample *out)
{
	if (out == NULL) {
		return EINVAL;
	}
	if (!m77.probed && m77_probe() != 0) {
		return ENODEV;
	}

	if (m77.lock != NULL) {
		nami_kpi_mtx_lock(m77.lock);
	}

	uint16_t soc = 0, vcell = 0, avg_vcell = 0, curr = 0, avg_curr = 0, temp = 0;
	uint8_t chg_ok = 0, chg_dtls = 0;
	bool chg_valid = m77_i2c_read_locked(MAX77759_CHG_ADDR, CHG_REG_INT_OK, &chg_ok, 1u) &&
	    m77_i2c_read_locked(MAX77759_CHG_ADDR, CHG_REG_DETAILS_01, &chg_dtls, 1u);

	bool fg_ok = false;
	for (unsigned attempt = 0; attempt < 3u; attempt++) {
		if (m77_fg_read16_locked(FG_REG_REPSOC, &soc) &&
		    m77_fg_read16_locked(FG_REG_VCELL, &vcell) &&
		    m77_fg_read16_locked(FG_REG_AVGVCELL, &avg_vcell) &&
		    m77_fg_read16_locked(FG_REG_CURRENT, &curr) &&
		    m77_fg_read16_locked(FG_REG_AVGCURRENT, &avg_curr) &&
		    m77_fg_read16_locked(FG_REG_TEMP, &temp)) {
			int32_t mv = (int32_t)((uint32_t)vcell * 625u / 8000u);
			int32_t soc_h = (int32_t)soc * 100 / 256;
			int32_t diff = soc_h - m77.prev_soc_h;
			if (diff < 0) {
				diff = -diff;
			}
			bool sane = (mv >= 2800 && mv <= 4600 && soc_h <= 10050 &&
			    !(soc_h < 200 && mv > 3450) &&
			    (!m77.have_prev_soc || diff <= 1500));
			if (sane) {
				m77.have_prev_soc = true;
				m77.prev_soc_h = soc_h;
				fg_ok = true;
				break;
			}
		}
		nami_kpi_sleep_ms(50u);
	}

	if (m77.lock != NULL) {
		nami_kpi_mtx_unlock(m77.lock);
	}

	if (!fg_ok) {
		return EIO;
	}

	memset(out, 0, sizeof(*out));
	out->mv                = (int32_t)((uint32_t)vcell * 625u / 8000u);
	out->mean_mv           = (int32_t)((uint32_t)avg_vcell * 625u / 8000u);
	out->has_mean_mv       = true;
	out->instant_ua        = (int32_t)((int64_t)(int16_t)curr * 156250 / MAX77759_RSENSE_10UOHM);
	out->mean_ua           = (int32_t)((int64_t)(int16_t)avg_curr * 156250 / MAX77759_RSENSE_10UOHM);
	out->has_mean_ua       = true;
	/* ModelGauge m5 TEMP is signed 8.8 degC; NamiBattery expects centi-degC (100/degC). */
	m77.last_temp_c10      = (int32_t)((int16_t)temp) * 100 / 256;
	out->fallback_temp_c10 = m77.last_temp_c10;

	if (chg_valid) {
		uint32_t dtls = chg_dtls & 0xfu;
		out->external   = ((chg_ok >> 6) & 1u) != 0u; /* CHGIN_OK */
		out->capable    = out->external;
		out->terminated = out->external && (dtls == 4u);
		out->hw_state   = ((uint32_t)chg_ok << 8) | chg_dtls;
	} else {
		out->external   = out->instant_ua > 0;
		out->capable    = out->external;
	}
	m77.last_external = out->external;
	return 0;
}

static int
m77_read_health(struct nami_fuelgauge_health *out)
{
	if (out == NULL) {
		return EINVAL;
	}
	if (!m77.probed && m77_probe() != 0) {
		return ENODEV;
	}
	uint16_t full = 0, soc = 0;
	if (m77.lock != NULL) {
		nami_kpi_mtx_lock(m77.lock);
	}
	bool ok = m77_fg_read16_locked(FG_REG_FULLCAPREP, &full) &&
	    m77_fg_read16_locked(FG_REG_REPSOC, &soc);
	if (m77.lock != NULL) {
		nami_kpi_mtx_unlock(m77.lock);
	}
	if (!ok) {
		return EIO;
	}
	memset(out, 0, sizeof(*out));
	/* 0.5 mAh per LSB / RSENSE(5 mOhm) * cap_lsb */
	out->learned_cap_mah = (uint32_t)(((uint64_t)full * 500u / MAX77759_RSENSE_10UOHM) * (uint64_t)m77.cap_lsb);
	uint32_t pct = (uint32_t)soc / 256u;
	if (pct > 100u) {
		pct = 100u;
	}
	out->vendor_soc_pct = (uint8_t)pct;
	out->has_vendor_soc = true;
	out->health_known   = (out->learned_cap_mah > 0u);
	return 0;
}

static int
m77_chg_get_adapter(unsigned *ma, unsigned *vbus_mv, uint32_t *family, const char **desc)
{
	if (!m77.last_external) {
		if (ma) *ma = 0u;
		if (vbus_mv) *vbus_mv = 0u;
		if (family) *family = 0u;
		if (desc) *desc = "none";
		return 0;
	}
	if (ma) *ma = 1500u;
	if (vbus_mv) *vbus_mv = 5000u;
	if (family) *family = 1u;
	if (desc) *desc = "USB";
	return 0;
}

static int
m77_chg_temperature(int *c10)
{
	if (c10 == NULL) {
		return EINVAL;
	}
	*c10 = (int)m77.last_temp_c10;
	return 0;
}

static const struct nami_fuelgauge_ops nami_max77759_fg_ops = {
	NAMI_OPS_INIT(NAMI_FUELGAUGE_OPS_ABI_VERSION, struct nami_fuelgauge_ops),
	.name        = "max77759-fg",
	.probe       = m77_probe,
	.sample      = m77_sample,
	.read_health = m77_read_health,
};

static const struct nami_charger_ops nami_max77759_chg_ops = {
	NAMI_OPS_INIT(NAMI_CHARGER_OPS_ABI_VERSION, struct nami_charger_ops),
	.get_adapter = m77_chg_get_adapter,
	.temperature = m77_chg_temperature,
};

static void
nami_max77759_register_early(void)
{
	bool present = false;
	if (nami_fdt_available()) {
		if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "maxim,max77759") != NAMI_FDT_NODE_INVALID ||
		    nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "maxim,max77759chrg") != NAMI_FDT_NODE_INVALID) {
			present = true;
		}
	}
	if (!present) {
		uint64_t pa = 0;
		if (nami_board_prop_u64("chg_i2c", &pa) && pa != 0) {
			present = true;
		}
	}
	if (!present) {
		return;
	}
	(void)nami_fuelgauge_register(&nami_max77759_fg_ops);
	(void)nami_charger_register(&nami_max77759_chg_ops);
	printf("NAMI MAX77759: registered fuelgauge & charger ops (needs sweetbattery=1 to activate)\n");
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "pmic-max77759", nami_max77759_register_early);
