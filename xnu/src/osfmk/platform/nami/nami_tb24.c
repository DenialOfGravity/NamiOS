/*
 * NamiOS generic ARM64 24 MHz timebase scaling setup (SYS-55).
 *
 * Computes normalized 64-bit fixed-point multipliers and shifts for arbitrary
 * ARM64 CNTFRQ frequencies using pure integer shift-and-subtract division
 * (zero floating point, zero 128-bit division libcalls).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include "nami_tb24.h"

/* 0 = native 24 MHz, 1 = 19.2 MHz fast path (5/4), 2 = generic CNTFRQ fixed-point (SYS-55) */
int      sweet_tb24 = 0;
/* GPU-26: 1 = answer EL0 mach_absolute_time / mach_continuous_time traps in locore.s */
int      sweet_fast_abstime = 1;
/* USR-08: mirrors rtclock_base_abstime so locore.s keeps fast clock traps active across sleep/wake */
uint64_t sweet_rtclock_base = 0;

uint64_t nami_tb24_up_mult  = 0;
uint32_t nami_tb24_up_shift = 0;
uint64_t nami_tb24_dn_mult  = 0;
uint32_t nami_tb24_dn_shift = 0;
uint64_t nami_tb24_hw_hz    = 0;

static uint64_t
tb24_gcd64(uint64_t a, uint64_t b)
{
	while (b != 0) {
		uint64_t t = a % b;
		a = b;
		b = t;
	}
	return a ? a : 1ULL;
}

/*
 * Compute normalized (mult, shift) with 2^63 <= mult < 2^64 approximating
 * (num / den) * 2^shift:
 *   - round_up == true:  mult = ceil(num * 2^shift / den)
 *     Used for forward scaling (hw -> 24 MHz): gives exact floor(hw * 24M / hw_hz)
 *     for >100 years on every standard crystal frequency and guarantees monotonicity.
 *   - round_up == false: mult = floor(num * 2^shift / den)
 *     Used for decrementer scaling (24 MHz -> hw): combined with +(2^shift - 1)
 *     before >> shift, gives exact ceil(dec * hw_hz / 24M) for all 32-bit dec.
 */
static void
tb24_calc_scale(uint64_t num, uint64_t den, bool round_up,
    uint64_t *mult_out, uint32_t *shift_out)
{
	uint64_t g = tb24_gcd64(num, den);
	num /= g;
	den /= g;

	__uint128_t n128 = num;
	__uint128_t d128 = den;
	int shift = 63;

	while (n128 < d128 && shift < 126) {
		n128 <<= 1;
		shift++;
	}
	while (n128 >= (d128 << 1) && shift > 1) {
		d128 <<= 1;
		shift--;
	}

	uint64_t q = 0;
	for (int bit = 63; bit >= 0; bit--) {
		if (n128 >= d128) {
			n128 -= d128;
			q |= (1ULL << bit);
		}
		if (bit > 0) {
			n128 <<= 1;
		}
	}

	if (round_up && n128 != 0) {
		if (q == UINT64_MAX) {
			q = (1ULL << 63);
			if (shift > 1) {
				shift--;
			}
		} else {
			q++;
		}
	}

	*mult_out  = q;
	*shift_out = (uint32_t)shift;
}

int
nami_tb24_configure(uint64_t hw_hz)
{
	nami_tb24_hw_hz = hw_hz;
	if (hw_hz == 0 || hw_hz == NAMI_TB24_TARGET_HZ) {
		nami_tb24_up_mult  = 0;
		nami_tb24_up_shift = 0;
		nami_tb24_dn_mult  = 0;
		nami_tb24_dn_shift = 0;
		sweet_tb24 = 0;
		return 0;
	}

	/* Always populate generic fixed-point constants (also useful for diagnostics). */
	tb24_calc_scale(NAMI_TB24_TARGET_HZ, hw_hz, true,
	    &nami_tb24_up_mult, &nami_tb24_up_shift);
	tb24_calc_scale(hw_hz, NAMI_TB24_TARGET_HZ, false,
	    &nami_tb24_dn_mult, &nami_tb24_dn_shift);

	if (hw_hz == NAMI_TB24_QCOM_HZ) {
		sweet_tb24 = 1;
		return 1;
	}
	sweet_tb24 = 2;
	return 2;
}

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
