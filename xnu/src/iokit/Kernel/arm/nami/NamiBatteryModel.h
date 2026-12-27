/*
 * PWR-21: the arithmetic of the redfin fuel gauge (SweetBattery.cpp), free of kernel calls so that
 * tools/tests/battery_model_test.cpp runs the same code on the host. Integers only.
 *
 * Charge is counted by the PM7250B QG hardware and corrected from the resting voltage. Units: soc in centi-percent
 * (0..10000), temperature in centi-degC, current in mA (positive = into the battery).
 */
#ifndef SWEET_BATTERY_MODEL_H
#define SWEET_BATTERY_MODEL_H
#include <stdint.h>
#ifdef KERNEL
#include "nami_battery_profile.h"
#else
#include "bsd/dev/nami/core/nami_battery_profile.h"
#endif

namespace sweetbatt {

/*
 * Active battery cell profile (loaded from /chosen/nami-board/battery-profile at boot,
 * or safe conservative defaults when a board omits [battery] from device.toml; SYS-17).
 */
static inline const struct nami_battery_profile *&
profileSlot(void)
{
	static const struct nami_battery_profile *sProfile = NULL;
	return sProfile;
}

static inline void
setProfile(const struct nami_battery_profile *prof)
{
	profileSlot() = (prof && nami_battery_profile_valid(prof)) ? prof : NULL;
}

static inline const struct nami_battery_profile *
activeProfile(void)
{
	const struct nami_battery_profile *p = profileSlot();
	return p ? p : nami_battery_profile_conservative();
}

static inline unsigned
designCapacityMah(void)
{
	return activeProfile()->design_capacity_mah;
}

static inline int
clampi(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static inline int
absi(int v)
{
	return v < 0 ? -v : v;
}

static inline uint32_t
isqrt(uint64_t v)
{
	uint64_t r = 0, bit = 1ull << 62;
	while (bit > v) {
		bit >>= 2;
	}
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

/* One table cell row, interpolated over temperature. */
static inline int
ocvRow(const struct nami_battery_profile *p, const uint16_t table[NAMI_BATT_OCV_MAX_ROWS][NAMI_BATT_TEMP_COLS],
    unsigned row, int tempC10)
{
	if (tempC10 <= p->ocv_temp_c10[0]) {
		return table[row][0];
	}
	for (unsigned c = 1; c < NAMI_BATT_TEMP_COLS; ++c) {
		if (tempC10 <= p->ocv_temp_c10[c]) {
			int v0 = table[row][c - 1], v1 = table[row][c];
			return v0 + (v1 - v0) * (tempC10 - p->ocv_temp_c10[c - 1]) /
			       (p->ocv_temp_c10[c] - p->ocv_temp_c10[c - 1]);
		}
	}
	return table[row][NAMI_BATT_TEMP_COLS - 1];
}

/* Open-circuit voltage -> state of charge, centi-percent. */
static inline int
socFromOcv(int mv, int tempC10, bool charging)
{
	const struct nami_battery_profile *p = activeProfile();
	const uint16_t (*table)[NAMI_BATT_TEMP_COLS] = charging ? p->ocv_charge_mv : p->ocv_discharge_mv;
	int prev = ocvRow(p, table, 0, tempC10);
	if (mv <= prev) {
		return 0;
	}
	for (unsigned i = 1; i < p->ocv_rows; ++i) {
		int cur = ocvRow(p, table, i, tempC10);
		if (mv < cur) {
			int ds = (p->ocv_soc_pct[i] - p->ocv_soc_pct[i - 1]) * 100;
			return p->ocv_soc_pct[i - 1] * 100 + (mv - prev) * ds / (cur - prev);
		}
		prev = cur;
	}
	return 10000;
}

/* Cell + board resistance, mOhm (pc-temp-z1-lut). */
static inline int
rbatMohm(int tempC10)
{
	const struct nami_battery_profile *p = activeProfile();
	if (tempC10 <= p->ocv_temp_c10[0]) {
		return p->rbat_mohm[0];
	}
	for (unsigned i = 1; i < NAMI_BATT_TEMP_COLS; ++i) {
		if (tempC10 <= p->ocv_temp_c10[i]) {
			return p->rbat_mohm[i - 1] + (p->rbat_mohm[i] - p->rbat_mohm[i - 1]) *
			       (tempC10 - p->ocv_temp_c10[i - 1]) / (p->ocv_temp_c10[i] - p->ocv_temp_c10[i - 1]);
		}
	}
	return p->rbat_mohm[NAMI_BATT_TEMP_COLS - 1];
}

/*
 * Polarisation: after the current changes the cell's voltage moves on for the better part of an hour (up while
 * charging, down on battery) beyond current x resistance. Two running means of the current show how much of that is
 * still to come. Measured on this phone (PWR-23): unplugged after charging at 1.2 A, the voltage said 67 mV (6 %) too
 * much, 5 minutes later 40 mV, 30 minutes later 5 mV.
 */
struct Polar {
	int fast, slow;         /* mean current, mA: 3 and 15 minutes */
	int unknown;            /* mA: what may have flowed before the first poll, fading over 15 minutes */

	void reset(void)
	{
		fast = slow = 0;
		unknown = 600;
	}
	void update(int ma, uint64_t ms)
	{
		int64_t dt = ms > 7200000 ? 7200000 : (int64_t)ms;
		fast += (int)((ma - fast) * dt / (180000 + dt));
		int64_t d = (ma - slow) * dt, step = d / (900000 + dt);
		slow += step ? (int)step : d > 0 ? 1 : d < 0 ? -1 : 0;
		unknown -= (int)((unknown * dt + 899999) / (900000 + dt));
		unknown = unknown < 0 ? 0 : unknown;
	}
	/* mV the voltage may still be off */
	int mv(int ma) const
	{
		return (absi(fast - ma) * 25 + absi(slow - ma) * 40 + unknown * 40) / 1000;
	}
};

/*
 * How far a voltage estimate may be off (1 sigma, centi-percent): 8 mV of table and ADC error, 30 mOhm of doubt about
 * the resistance, the polarisation still to come (see above) and 10 mV more until the cell has rested for 10 minutes,
 * 12 mV for the charge/discharge hysteresis, through the local slope of the curve. On the plateau near 40 % that is
 * several percent; near 85 % about one.
 */
static inline int
ocvSigma(int ocvMv, int ma, int polarMv, unsigned restSec, int tempC10, bool charging)
{
	int64_t ir = (int64_t)absi(ma) * 30 / 1000;
	int64_t relax = polarMv + (restSec >= 600 ? 0 : 10);
	int mvSigma = (int)isqrt((uint64_t)(8 * 8 + 12 * 12 + ir * ir + relax * relax));
	int up = socFromOcv(ocvMv + mvSigma, tempC10, charging);
	int down = socFromOcv(ocvMv - mvSigma, tempC10, charging);
	int sigma = (up - down) / 2;
	if (up >= 10000) {
		/* the table ends 15..30 mV below a full cell's resting voltage: up there it only says "nearly full" */
		int below = socFromOcv(ocvMv, tempC10, charging) - down;
		sigma = below < 250 ? 250 : below;
	}
	return sigma < 60 ? 60 : sigma;
}

/* State of charge with its uncertainty; the coulomb count moves it, voltage corrects it when that helps. */
struct Gauge {
	int64_t uah;            /* charge now */
	int64_t capUah;         /* full charge */
	int sigma;              /* 1 sigma, centi-percent */
	int64_t noise;          /* sigma^2 growth not yet folded in, centi-percent^2 / 1000 */
	unsigned disagree;      /* consecutive voltage checks far outside the claimed uncertainty */

	int soc(void) const
	{
		return (int)((uah * 10000 + capUah / 2) / capUah);
	}
	void set(int socCenti, int sigmaCenti)
	{
		uah = capUah * clampi(socCenti, 0, 10000) / 10000;
		sigma = clampi(sigmaCenti, 20, 3000);
		noise = 0;
		disagree = 0;
	}
	/* mA for ms. The doubt grows by 6 % of the charge moved (the capacity may be off) and by 4 mA of current offset. */
	void count(int ma, uint64_t ms)
	{
		int64_t moved = (int64_t)ma * (int64_t)ms / 3600;
		uah += moved;
		if (uah < 0) {
			uah = 0;
		} else if (uah > capUah) {
			uah = capUah;
		}
		int64_t a = moved < 0 ? -moved : moved;
		int64_t doubt = a * 60 / 1000 + (int64_t)(ms * 4 / 3600);       /* uAh */
		noise += doubt * 10000 * 1000 / capUah;                         /* centi-percent / 1000 */
		if (noise >= 1000) {
			sigma = clampi(sigma + (int)(noise / 1000), 20, 3000);  /* errors of one sign: they add */
			noise %= 1000;
		}
	}
	/*
	 * A voltage estimate of `v` +- `vs`. Used only when it says more than the count already does, so a biased
	 * curve cannot drag a good count: one update, then not again until the count is the worse of the two.
	 * A count that stays more than 3 sigma away for 10 checks was wrong: its claimed accuracy is dropped.
	 * While the cell's voltage still has more than 25 mV to settle (`polarMv`), only a count that knows nothing
	 * (8 % or worse) is corrected: such an estimate is off to one side, which weighing it by its size does not cure.
	 * Returns true when the charge was changed.
	 */
	bool voltage(int v, int vs, int polarMv)
	{
		if (polarMv > 25 && sigma < 800) {
			return false;
		}
		int diff = v - soc();
		int both = (int)isqrt((uint64_t)((int64_t)sigma * sigma + (int64_t)vs * vs));
		if (absi(diff) > 3 * both) {
			if (++disagree >= 10) {
				sigma = clampi(absi(diff), sigma, 3000);
				disagree = 0;
			}
		} else {
			disagree = 0;
		}
		if (sigma <= vs) {
			return false;
		}
		int64_t p = (int64_t)sigma * sigma, r = (int64_t)vs * vs;
		int next = soc() + (int)((int64_t)diff * p / (p + r));
		int s = (int)isqrt((uint64_t)(p * r / (p + r)));
		set(next, s);
		return true;
	}
};

/*
 * The empty end, from the stock limits: qcom,vbatt-cutoff-mv 3300 (0 %), qcom,fvss-vbatt-mv 3420. On battery, below
 * 3420 mV the shown value is scaled to reach 0 at 3300 mV whatever the count says; above it a count of 0 shows 1 %,
 * so only a really empty cell can show 0. `critical` (SpringBoard powers off at once) needs 4 polls in a row (20 s)
 * at 0 below 3300 mV, no external power and a resting voltage below 3450 mV: a load dip on a healthy cell fails that.
 */
struct Empty {
	int entry;              /* shown value when the voltage fell below 3420 mV, -1 = above */
	unsigned lowPolls;
	bool critical;

	void reset(void)
	{
		entry = -1;
		lowPolls = 0;
		critical = false;
	}
	int apply(int shown, int mv, int ocvMv, bool external)
	{
		const struct nami_battery_profile *p = activeProfile();
		const int cutoff = (int)p->vbatt_cutoff_mv;
		const int fvss = (int)p->fvss_vbatt_mv;
		const int span = fvss - cutoff;
		if (external || mv >= fvss) {
			reset();
			return shown < 1 ? 1 : shown;
		}
		if (entry < 0) {
			entry = shown < 1 ? 1 : shown;
		}
		int scaled = mv <= cutoff ? 0 : (entry * (mv - cutoff) + span - 1) / span;
		shown = scaled < shown ? scaled : shown;
		bool empty = shown <= 0 && mv < cutoff && ocvMv < cutoff + 150;
		if (!empty) {
			lowPolls = 0;
			critical = false;
			return shown < 1 ? 1 : shown;
		}
		if (++lowPolls >= 4) {
			critical = true;
		}
		return critical ? 0 : 1;
	}
};

/*
 * What survives a reset: 11 bytes, two copies written in turn. Little endian:
 * 0-1 charge in centi-percent | sequence << 14, 2 its uncertainty / 20, 3-5 RTC seconds / 4, 6 checksum of Android's
 * own state, 7-8 charge taken in since we count it, in percent of a full one (100 = one cycle), 9 measured capacity
 * (0 = none, else 2000 + 10 * (n - 1) mAh), 10 CRC-8. The first format (PWR-21) had 'S', the sequence, and no cycles.
 */
struct Record {
	unsigned soc, sigma, rtc, cycles, capMah;
	uint8_t seq, android;
};
static const unsigned kRecordLen = 11;

static inline uint8_t
crc8(const uint8_t *data, unsigned len, uint8_t crc)
{
	while (len--) {
		crc ^= *data++;
		for (unsigned b = 0; b < 8; ++b) {
			crc = (uint8_t)((crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1);
		}
	}
	return crc;
}

static inline void
recordPack(const Record *r, uint8_t *b)
{
	unsigned word = (r->soc > 10000 ? 10000 : r->soc) | (unsigned)(r->seq & 3) << 14, rtc = r->rtc >> 2;
	unsigned cycles = r->cycles > 0xffff ? 0xffff : r->cycles;
	b[0] = (uint8_t)word;
	b[1] = (uint8_t)(word >> 8);
	b[2] = (uint8_t)(r->sigma / 20 > 255 ? 255 : r->sigma / 20);
	b[3] = (uint8_t)rtc;
	b[4] = (uint8_t)(rtc >> 8);
	b[5] = (uint8_t)(rtc >> 16);
	b[6] = r->android;
	b[7] = (uint8_t)cycles;
	b[8] = (uint8_t)(cycles >> 8);
	b[9] = r->capMah < 2000 || r->capMah > 4540 ? 0 : (uint8_t)((r->capMah - 2000) / 10 + 1);
	b[10] = crc8(b, 10, 0x5a);
}

/* `now`: RTC seconds, for the bits of the time that are not stored. */
static inline bool
recordParse(const uint8_t *b, uint32_t now, Record *r)
{
	if (crc8(b, 10, 0x5a) == b[10]) {
		unsigned word = b[0] | (unsigned)b[1] << 8;
		r->soc = word & 0x3fff;
		r->seq = (uint8_t)(word >> 14);
		r->sigma = b[2] * 20u;
		uint32_t low = (b[3] | (uint32_t)b[4] << 8 | (uint32_t)b[5] << 16) << 2;
		r->rtc = low ? (now & 0xfc000000u) | low : 0;
		if (r->rtc > now && r->rtc >= 0x04000000u) {
			r->rtc -= 0x04000000u;
		}
		r->android = b[6];
		r->cycles = b[7] | (unsigned)b[8] << 8;
		r->capMah = b[9] ? 2000 + (b[9] - 1u) * 10 : 0;
		return r->soc <= 10000;
	}
	if (b[0] == 'S' && crc8(b, 10, 0xff) == b[10]) {
		r->seq = b[1] & 3;
		r->soc = b[2] | (unsigned)b[3] << 8;
		r->sigma = b[4] * 20u;
		r->rtc = b[5] | (uint32_t)b[6] << 8 | (uint32_t)b[7] << 16 | (uint32_t)b[8] << 24;
		r->android = b[9];
		r->cycles = r->capMah = 0;
		return r->soc <= 10000;
	}
	return false;
}

} /* namespace sweetbatt */
#endif /* SWEET_BATTERY_MODEL_H */
