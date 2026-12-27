/*
 * nami_battery_profile.h — Declarative battery cell & charge chemistry profile (SYS-17).
 *
 * Packed into /chosen/nami-board/battery-profile by tools/mkadt.py from
 * devices/<codename>/device.toml [battery], parsed once at boot by
 * pexpert/arm/nami_board_dt.c, and consumed by SweetBatteryModel.h,
 * SweetBattery.cpp, sweet_charge_model.h, sweet_charger.c, and host tests.
 *
 * Pure POD header (no kernel headers) so host C/C++ unit tests include it
 * directly. When a board omits [battery], nami_battery_profile_conservative()
 * enforces conservative 500 mA / 4.20 V limits (never fast-charges or
 * over-volts an unknown cell).
 */
#ifndef _NAMI_BATTERY_PROFILE_H_
#define _NAMI_BATTERY_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_BATT_PROFILE_MAGIC     0x4e425031u /* "NBP1" */
#define NAMI_BATT_PROFILE_VERSION   1u

#define NAMI_BATT_OCV_MAX_ROWS      56u
#define NAMI_BATT_TEMP_COLS         5u
#define NAMI_BATT_THERM_MAX         72u
#define NAMI_BATT_CHG_MAX_ROWS      8u
#define NAMI_BATT_CHG_MAX_STEPS     8u

/*
 * Fixed-layout little-endian binary blob packed by tools/mkadt.py.
 * All fields are naturally aligned (total size 1624 bytes).
 */
struct nami_battery_profile {
	uint32_t magic;                                             /* NAMI_BATT_PROFILE_MAGIC */
	uint32_t version;                                           /* NAMI_BATT_PROFILE_VERSION */
	uint32_t total_bytes;                                       /* sizeof(struct nami_battery_profile) */
	uint32_t reserved0;

	/* Scalar cell & safety limits */
	uint32_t design_capacity_mah;                               /* e.g. 4000 */
	uint32_t fcc_max_ma;                                        /* e.g. 2000 */
	uint32_t fcc_hot_ma;                                        /* e.g. 1000 */
	uint32_t fv_max_mv;                                         /* e.g. 4450 */
	uint32_t vbatt_cutoff_mv;                                   /* e.g. 3300 (0% cutoff) */
	uint32_t fvss_vbatt_mv;                                     /* e.g. 3420 (empty scaling entry) */

	/* OCV & ESR tables */
	uint32_t ocv_rows;                                          /* 2..NAMI_BATT_OCV_MAX_ROWS */
	uint32_t reserved1;
	int32_t  ocv_temp_c10[NAMI_BATT_TEMP_COLS];                 /* centi-degC column grid */
	int32_t  rbat_mohm[NAMI_BATT_TEMP_COLS];                    /* cell + board ESR, mOhm */
	uint8_t  ocv_soc_pct[NAMI_BATT_OCV_MAX_ROWS];               /* 0..100 monotonic */
	uint16_t ocv_discharge_mv[NAMI_BATT_OCV_MAX_ROWS][NAMI_BATT_TEMP_COLS];
	uint16_t ocv_charge_mv[NAMI_BATT_OCV_MAX_ROWS][NAMI_BATT_TEMP_COLS];

	/* Thermistor lookup table (decreasing mV as temperature rises) */
	uint32_t therm_n;                                           /* 0..NAMI_BATT_THERM_MAX */
	int32_t  therm_start_c10;                                   /* e.g. -4000 (-40 C) */
	int32_t  therm_step_c10;                                    /* e.g. 200 (+2 C) */
	uint32_t reserved2;
	uint16_t therm_mv[NAMI_BATT_THERM_MAX];

	/* JEITA / step-charging current & float-voltage table */
	uint32_t chg_rows;                                          /* 1..NAMI_BATT_CHG_MAX_ROWS */
	uint32_t chg_steps;                                         /* 1..NAMI_BATT_CHG_MAX_STEPS */
	uint32_t chg_fallback_row;                                  /* row used when temp unreadable */
	uint32_t reserved3;
	int32_t  chg_temp_c10[NAMI_BATT_CHG_MAX_ROWS + 1u];         /* chg_rows + 1 boundaries */
	uint32_t reserved4;
	uint16_t chg_fv_mv[NAMI_BATT_CHG_MAX_STEPS];                /* mV per voltage step */
	uint16_t chg_cc_ma[NAMI_BATT_CHG_MAX_ROWS][NAMI_BATT_CHG_MAX_STEPS];
};

#ifdef __cplusplus
static_assert(sizeof(struct nami_battery_profile) == 1624u, "nami_battery_profile size mismatch");
#else
_Static_assert(sizeof(struct nami_battery_profile) == 1624u, "nami_battery_profile size mismatch");
#endif

static inline bool
nami_battery_profile_valid(const struct nami_battery_profile *p)
{
	if (!p || p->magic != NAMI_BATT_PROFILE_MAGIC ||
	    p->version != NAMI_BATT_PROFILE_VERSION ||
	    p->total_bytes != sizeof(*p)) {
		return false;
	}
	if (p->design_capacity_mah < 500u || p->design_capacity_mah > 20000u ||
	    p->fcc_max_ma < 100u || p->fcc_max_ma > 10000u ||
	    p->fcc_hot_ma < 100u || p->fcc_hot_ma > p->fcc_max_ma ||
	    p->fv_max_mv < 3800u || p->fv_max_mv > 4550u ||
	    p->vbatt_cutoff_mv < 2800u || p->fvss_vbatt_mv <= p->vbatt_cutoff_mv) {
		return false;
	}
	if (p->ocv_rows < 2u || p->ocv_rows > NAMI_BATT_OCV_MAX_ROWS ||
	    p->therm_n > NAMI_BATT_THERM_MAX ||
	    p->chg_rows < 1u || p->chg_rows > NAMI_BATT_CHG_MAX_ROWS ||
	    p->chg_steps < 1u || p->chg_steps > NAMI_BATT_CHG_MAX_STEPS ||
	    p->chg_fallback_row >= p->chg_rows) {
		return false;
	}
	if (p->therm_n >= 2u && p->therm_step_c10 <= 0) {
		return false;
	}
	for (uint32_t i = 1u; i < NAMI_BATT_TEMP_COLS; i++) {
		if (p->ocv_temp_c10[i] <= p->ocv_temp_c10[i - 1u]) {
			return false;
		}
	}
	for (uint32_t r = 1u; r < p->ocv_rows; r++) {
		if (p->ocv_soc_pct[r] <= p->ocv_soc_pct[r - 1u]) {
			return false;
		}
		for (uint32_t c = 0u; c < NAMI_BATT_TEMP_COLS; c++) {
			if (p->ocv_discharge_mv[r][c] < p->ocv_discharge_mv[r - 1u][c] ||
			    p->ocv_charge_mv[r][c] < p->ocv_charge_mv[r - 1u][c]) {
				return false;
			}
		}
	}
	for (uint32_t i = 1u; i < p->therm_n; i++) {
		if (p->therm_mv[i] >= p->therm_mv[i - 1u]) {
			return false;
		}
	}
	for (uint32_t i = 0u; i < p->chg_rows; i++) {
		if (p->chg_temp_c10[i + 1u] <= p->chg_temp_c10[i]) {
			return false;
		}
	}
	for (uint32_t i = 0u; i < p->chg_steps; i++) {
		if (p->chg_fv_mv[i] < 3600u || p->chg_fv_mv[i] > p->fv_max_mv) {
			return false;
		}
	}
	return true;
}

/*
 * Safe conservative fallback profile when a board omits [battery] from device.toml:
 * generic 3000 mAh Li-ion curve, 500 mA max FCC, 4.20 V max FV, 10..40 C charge window,
 * and therm_n = 0 (unmapped thermistor; relies on hardware JEITA).
 * Never fast-charges or over-volts an unknown cell.
 */
static inline const struct nami_battery_profile *
nami_battery_profile_conservative(void)
{
	static const struct nami_battery_profile kConservative = {
		.magic               = NAMI_BATT_PROFILE_MAGIC,
		.version             = NAMI_BATT_PROFILE_VERSION,
		.total_bytes         = (uint32_t)sizeof(struct nami_battery_profile),
		.reserved0           = 0u,
		.design_capacity_mah = 3000u,
		.fcc_max_ma          = 500u,
		.fcc_hot_ma          = 500u,
		.fv_max_mv           = 4200u,
		.vbatt_cutoff_mv     = 3300u,
		.fvss_vbatt_mv       = 3420u,
		.ocv_rows            = 11u,
		.reserved1           = 0u,
		.ocv_temp_c10        = { 0, 1000, 2500, 4000, 5000 },
		.rbat_mohm           = { 180, 160, 150, 145, 145 },
		.ocv_soc_pct         = { 0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 },
		.ocv_discharge_mv    = {
			{ 3300, 3300, 3300, 3300, 3300 },
			{ 3600, 3600, 3600, 3600, 3600 },
			{ 3690, 3690, 3690, 3690, 3690 },
			{ 3740, 3740, 3740, 3740, 3740 },
			{ 3780, 3780, 3780, 3780, 3780 },
			{ 3820, 3820, 3820, 3820, 3820 },
			{ 3870, 3870, 3870, 3870, 3870 },
			{ 3930, 3930, 3930, 3930, 3930 },
			{ 4010, 4010, 4010, 4010, 4010 },
			{ 4100, 4100, 4100, 4100, 4100 },
			{ 4200, 4200, 4200, 4200, 4200 },
		},
		.ocv_charge_mv       = {
			{ 3300, 3300, 3300, 3300, 3300 },
			{ 3620, 3620, 3620, 3620, 3620 },
			{ 3710, 3710, 3710, 3710, 3710 },
			{ 3760, 3760, 3760, 3760, 3760 },
			{ 3800, 3800, 3800, 3800, 3800 },
			{ 3840, 3840, 3840, 3840, 3840 },
			{ 3890, 3890, 3890, 3890, 3890 },
			{ 3950, 3950, 3950, 3950, 3950 },
			{ 4030, 4030, 4030, 4030, 4030 },
			{ 4120, 4120, 4120, 4120, 4120 },
			{ 4200, 4200, 4200, 4200, 4200 },
		},
		.therm_n             = 0u,
		.therm_start_c10     = -4000,
		.therm_step_c10      = 200,
		.reserved2           = 0u,
		.therm_mv            = { 0 },
		.chg_rows            = 1u,
		.chg_steps           = 1u,
		.chg_fallback_row    = 0u,
		.reserved3           = 0u,
		.chg_temp_c10        = { 1000, 4000 },
		.reserved4           = 0u,
		.chg_fv_mv           = { 4200u },
		.chg_cc_ma           = { { 500u } },
	};
	return &kConservative;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_BATTERY_PROFILE_H_ */
