/*
 * PWR-21: charge policy of the redfin cell as pure functions, shared by sweet_charger.c and
 * tools/tests/battery_model_test.cpp. Temperatures in centi-degC, current into the battery positive.
 */
#ifndef SWEET_CHARGE_MODEL_H
#define SWEET_CHARGE_MODEL_H
#include <stdint.h>
#include <stdbool.h>
#ifdef KERNEL
#include "nami_battery_profile.h"
#else
#include "bsd/dev/nami/core/nami_battery_profile.h"
#endif

/*
 * Active charge chemistry & thermistor profile (from /chosen/nami-board/battery-profile,
 * or conservative 500 mA / 4.20 V fallback when absent; SYS-17).
 */
static inline const struct nami_battery_profile **
sweet_charge_profile_slot(void)
{
	static const struct nami_battery_profile *s_prof = NULL;
	return &s_prof;
}

static inline void
sweet_charge_set_profile(const struct nami_battery_profile *prof)
{
	*sweet_charge_profile_slot() = (prof && nami_battery_profile_valid(prof)) ? prof : NULL;
}

static inline const struct nami_battery_profile *
sweet_charge_profile(void)
{
	const struct nami_battery_profile *p = *sweet_charge_profile_slot();
	return p ? p : nami_battery_profile_conservative();
}

/* 0 = ok; -1 = outside the table (open, shorted, or unconfigured thermistor). */
static inline int
sweet_therm_c10(int mv, int *c10)
{
	const struct nami_battery_profile *p = sweet_charge_profile();
	if (p->therm_n < 2u) {
		return -1;
	}
	int n = (int)p->therm_n;
	if (mv > (int)p->therm_mv[0] || mv < (int)p->therm_mv[n - 1]) {
		return -1;
	}
	int i = 1;
	while (i < n - 1 && mv < (int)p->therm_mv[i]) {
		i++;
	}
	int hi = (int)p->therm_mv[i - 1], lo = (int)p->therm_mv[i];
	if (hi <= lo) {
		return -1;
	}
	*c10 = p->therm_start_c10 + (i - 1) * p->therm_step_c10 +
	    (hi - mv) * p->therm_step_c10 / (hi - lo);
	return 0;
}

/*
 * Temperature row, -1 = do not charge. A stricter row applies at once; going back toward the
 * normal (highest-current) row needs 1 C of margin, so a cell sitting on a limit does not toggle.
 * `last` = the row in use, -2 = none yet.
 */
static inline int
sweet_chg_row(int c10, int last)
{
	const struct nami_battery_profile *p = sweet_charge_profile();
	int rows = (int)p->chg_rows;
	if (rows < 1 || c10 < p->chg_temp_c10[0] || c10 >= p->chg_temp_c10[rows]) {
		return -1;
	}
	int row = 0;
	while (row < rows - 1 && c10 >= p->chg_temp_c10[row + 1]) {
		row++;
	}
	if (last == -1 && (c10 < p->chg_temp_c10[0] + 100 || c10 >= p->chg_temp_c10[rows] - 100)) {
		return -1;
	}
	int peak_row = 0;
	for (int r = 1; r < rows; r++) {
		if (p->chg_cc_ma[r][0] > p->chg_cc_ma[peak_row][0]) {
			peak_row = r;
		}
	}
	if (last >= 0 && last < row && row <= peak_row && c10 < p->chg_temp_c10[row] + 100) {
		return row - 1;
	}
	if (last > row && row >= peak_row && c10 >= p->chg_temp_c10[row + 1] - 100) {
		return row + 1;
	}
	return row;
}

struct sweet_chg_step {
	int row;                /* -2 = none yet */
	int step;               /* voltage step, -1 = none yet */
	unsigned settle;        /* polls in a row that would allow the next step */
};

struct sweet_chg_want {
	bool enable;
	bool restart;           /* the charger ended a step that was not the last: stop and start it */
	bool final;             /* a termination now means a full battery */
	unsigned fv_mv, ma;     /* valid (safe) even with enable = false */
};

static inline void
sweet_chg_reset(struct sweet_chg_step *s)
{
	s->row = -2;
	s->step = -1;
	s->settle = 0;
}

/*
 * One poll (5 s). The step starts at the first voltage above the battery's and moves up after 3 polls within 30 mV
 * of its voltage with a current the next step allows, or when the charger terminates there. It is chosen again when
 * the temperature row changes, and when the battery has fallen 100 mV below the previous step.
 * The choice uses the voltage without the load on it (130 mOhm): a float voltage under the cell's own makes the
 * charger stand aside and the phone run from the battery with a cable in, and a full cell sags 200 mV at 1.2 A.
 * Without a temperature reading the 10..20 C row is used; the charger's own JEITA stop stays in force.
 */
static inline struct sweet_chg_want
sweet_chg_next(struct sweet_chg_step *s, bool temp_ok, int c10, int mv, int ma, bool terminated, unsigned cap_ma)
{
	const struct nami_battery_profile *p = sweet_charge_profile();
	int steps = (int)p->chg_steps;
	struct sweet_chg_want w = { false, false, false, p->chg_fv_mv[0], 0 };
	int row = temp_ok ? sweet_chg_row(c10, s->row) : (int)p->chg_fallback_row;
	if (row != s->row) {
		s->row = row;
		s->step = -1;
	}
	if (row < 0) {
		s->step = -1;
		w.ma = 500;
		return w;
	}
	int open_mv = ma < 0 ? mv - ma * 130 / 1000 : mv;
	if (s->step < 0 || (s->step > 0 && open_mv < (int)p->chg_fv_mv[s->step - 1] - 100)) {
		s->step = 0;
		s->settle = 0;
	}
	while (s->step < steps - 1 && open_mv > (int)p->chg_fv_mv[s->step] + (ma > 0 ? 15 : 0)) {
		s->step++;      /* 15 mV: the charger regulates to within that of the step it is on */
		s->settle = 0;
	}
	const uint16_t *lim = p->chg_cc_ma[row];
	int next = s->step + 1;
	if (next < steps && lim[next] && lim[s->step]) {
		bool near = mv >= (int)p->chg_fv_mv[s->step] - 30 && ma >= 0 && ma <= (int)lim[next];
		s->settle = near || terminated ? s->settle + 1 : 0;
		if (s->settle >= 3) {
			s->settle = 0;
			s->step = next;
			w.restart = terminated;
		}
	}
	w.fv_mv = p->chg_fv_mv[s->step];
	w.enable = lim[s->step] != 0;
	w.ma = w.enable ? lim[s->step] : 500;
	if (w.ma > cap_ma) {
		w.ma = cap_ma;
	}
	w.final = s->step == steps - 1;
	return w;
}

/*
 * SYS-66: Fuel-gauge learned capacity sanity bound (mAh).
 * When a valid board design capacity (500..20000 mAh) is available, accept
 * 50%..125% of nominal design capacity (clamped to [250, 20000] mAh), so
 * >4500 mAh cells (e.g. barbet 4680 mAh, cheetah 5000 mAh) are accepted while
 * uninitialized/corrupt SDAM values (0, 0xffff) are rejected.
 * When no board battery profile is present (design_mah == 0), fall back to
 * [500, 15000] mAh.
 */
static inline bool
nami_fg_learned_cap_valid(uint32_t learned_mah, uint32_t design_mah)
{
	uint32_t min_mah, max_mah;
	if (design_mah >= 500u && design_mah <= 20000u) {
		min_mah = design_mah / 2u;
		if (min_mah < 250u) {
			min_mah = 250u;
		}
		max_mah = design_mah + (design_mah / 4u);
		if (max_mah > 20000u) {
			max_mah = 20000u;
		}
	} else {
		min_mah = 500u;
		max_mah = 15000u;
	}
	return learned_mah >= min_mah && learned_mah <= max_mah;
}

/*
 * SYS-66: Cluster-count-agnostic BCL CPU frequency cap policy.
 *   - level 0: uncapped (0 kHz) on all domains
 *   - level 1 (warn): efficiency domain 0 uncapped on multi-cluster SoCs,
 *     all performance domains (1..ndom-1, or sole domain when ndom == 1) at 1800 MHz
 *   - level 2 (critical): efficiency domain 0 at 1500 MHz on multi-cluster SoCs,
 *     all performance domains (1..ndom-1, or sole domain when ndom == 1) at 1200 MHz
 * Preserves exact 3-cluster Pixel 5 caps: {0,0,0}, {0,1800,1800}, {1500,1200,1200} MHz.
 */
#define NAMI_BCL_MAX_LEVEL 2

static inline uint32_t
nami_bcl_cap_khz_for_dom(int level, unsigned dom, unsigned ndom)
{
	static const uint32_t kEffKhz[NAMI_BCL_MAX_LEVEL + 1]  = { 0u,       0u,       1500000u };
	static const uint32_t kPerfKhz[NAMI_BCL_MAX_LEVEL + 1] = { 0u, 1800000u,       1200000u };

	if (level <= 0 || ndom == 0 || dom >= ndom) {
		return 0u;
	}
	if (level > NAMI_BCL_MAX_LEVEL) {
		level = NAMI_BCL_MAX_LEVEL;
	}
	if (ndom > 1u && dom == 0u) {
		return kEffKhz[level];
	}
	return kPerfKhz[level];
}

static inline size_t
nami_bcl_format_caps_mhz(int level, unsigned ndom, char *buf, size_t cap)
{
	if (buf == NULL || cap == 0) {
		return 0u;
	}
	size_t off = 0;
	if (ndom == 0) {
		const char *none = "none";
		while (*none != '\0' && off + 1 < cap) {
			buf[off++] = *none++;
		}
		buf[off] = '\0';
		return off;
	}
	for (unsigned d = 0; d < ndom && off + 1 < cap; d++) {
		if (d > 0) {
			buf[off++] = '/';
			if (off + 1 >= cap) {
				break;
			}
		}
		uint32_t mhz = nami_bcl_cap_khz_for_dom(level, d, ndom) / 1000u;
		char tmp[16];
		unsigned n = 0;
		do {
			tmp[n++] = (char)('0' + (mhz % 10u));
			mhz /= 10u;
		} while (mhz != 0 && n < sizeof(tmp));
		while (n > 0 && off + 1 < cap) {
			buf[off++] = tmp[--n];
		}
	}
	buf[off] = '\0';
	return off;
}
#endif /* SWEET_CHARGE_MODEL_H */
