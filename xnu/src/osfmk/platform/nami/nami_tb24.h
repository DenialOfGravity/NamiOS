/*
 * NamiOS generic ARM64 24 MHz timebase virtualization (SYS-55).
 *
 * iOS 27 assumes Apple's 24 MHz timebase (125/3 ns/tick). Non-24 MHz ARM64
 * generic timers are virtualized to 24 MHz:
 *   sweet_tb24 == 0: native 24 MHz (zero overhead, no EL0 traps)
 *   sweet_tb24 == 1: 19.2 MHz Qualcomm QTimer fast path (hw + (hw >> 2), 4/5 dec)
 *   sweet_tb24 == 2: arbitrary CNTFRQ (13/24.576/26/38.4/62.5/100 MHz, etc.)
 *                    via exact overflow-free fixed-point mul/umulh + shift
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_TB24_H_
#define _NAMI_TB24_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_TB24_TARGET_HZ   24000000ULL
#define NAMI_TB24_QCOM_HZ     19200000ULL

extern int      sweet_tb24;
extern int      sweet_fast_abstime;
extern uint64_t sweet_rtclock_base;
extern uint64_t nami_tb24_up_mult;
extern uint32_t nami_tb24_up_shift;
extern uint64_t nami_tb24_dn_mult;
extern uint32_t nami_tb24_dn_shift;
extern uint64_t nami_tb24_hw_hz;

/*
 * Configure timebase scaling parameters for hardware timer frequency `hw_hz`.
 * Sets sweet_tb24 to:
 *   0 if hw_hz == 0 or hw_hz == 24 MHz (native, no scaling)
 *   1 if hw_hz == 19.2 MHz (exact 5/4 fast path)
 *   2 for any other positive hw_hz (generic fixed-point scaling)
 * Returns the configured sweet_tb24 mode.
 */
int nami_tb24_configure(uint64_t hw_hz);

/*
 * Exact fixed-point forward scaling matching osfmk/arm64/locore.s
 * Lsweet_fast_time_gen bit-for-bit:
 *   returns floor(((uint128_t)hw * mult) / 2^shift) for shift in [1, 127].
 */
static inline uint64_t
nami_tb24_scale_up_raw(uint64_t hw, uint64_t mult, uint32_t shift)
{
	__uint128_t prod = (__uint128_t)hw * mult;
	if (shift >= 64u) {
		return (uint64_t)((prod >> 64) >> (shift - 64u));
	}
	uint64_t lo = (uint64_t)prod;
	uint64_t hi = (uint64_t)(prod >> 64);
	return (hi << (64u - shift)) | (lo >> shift);
}

/*
 * Exact fixed-point decrementer scaling: ceil(dec_value * hw_hz / 24000000).
 * Rounds up so hardware timer interrupts never fire before the 24 MHz deadline.
 * Clamps positive values to INT32_MAX (0x7fffffff) so CNTV_TVAL_EL0 never wraps
 * negative on high-frequency timers (e.g. 62.5 MHz QEMU / 100 MHz SoCs).
 */
static inline uint32_t
nami_tb24_scale_dn_raw(uint32_t dec_value, uint64_t mult, uint32_t shift)
{
	if ((int32_t)dec_value <= 0) {
		return dec_value;
	}
	__uint128_t prod  = (__uint128_t)dec_value * mult;
	__uint128_t round = ((__uint128_t)1u << shift) - 1u;
	__uint128_t res   = (prod + round) >> shift;
	if (res > 0x7fffffffULL) {
		return 0x7fffffffu;
	}
	return (uint32_t)res;
}

static inline uint64_t
nami_tb24_up(uint64_t hw)
{
	int mode = sweet_tb24;
	if (__builtin_expect(mode == 1, 1)) {
		return hw + (hw >> 2);
	}
	if (__builtin_expect(mode == 2, 0)) {
		return nami_tb24_scale_up_raw(hw, nami_tb24_up_mult, nami_tb24_up_shift);
	}
	return hw;
}

static inline uint32_t
nami_tb24_dec_to_hw(uint32_t dec_value)
{
	int mode = sweet_tb24;
	if (mode == 1) {
		return (uint32_t)(((uint64_t)dec_value * 4u + 4u) / 5u);
	}
	if (mode == 2) {
		return nami_tb24_scale_dn_raw(dec_value, nami_tb24_dn_mult, nami_tb24_dn_shift);
	}
	return dec_value;
}

static inline uint32_t
nami_tb24_dec_from_hw(uint32_t dec_hw)
{
	if ((int32_t)dec_hw <= 0) {
		return dec_hw;
	}
	int mode = sweet_tb24;
	if (mode == 1) {
		return dec_hw + dec_hw / 4u;
	}
	if (mode == 2) {
		uint64_t v = nami_tb24_scale_up_raw((uint64_t)dec_hw,
		    nami_tb24_up_mult, nami_tb24_up_shift);
		return v > 0x7fffffffULL ? 0x7fffffffu : (uint32_t)v;
	}
	return dec_hw;
}

static inline uint64_t
nami_tb24_wfe_ticks(uint64_t timebase_hz, uint64_t dec_hz)
{
	return sweet_tb24 ? dec_hz : timebase_hz;
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_TB24_H_ */
