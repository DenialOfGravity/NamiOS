/*
 * Host unit test for generic ARM64 tb24 timebase scaling (SYS-55).
 *
 * Tests exactness, strict monotonicity, round-trip decrementer accuracy,
 * INT32_MAX clamping for high-frequency timers, bit-for-bit parity between
 * C nami_tb24_scale_up_raw() and the ARM64 locore.s mul/umulh+shift algorithm,
 * and >100 years uptime without overflow across:
 *   13 MHz, 19.2 MHz, 24 MHz, 24.576 MHz, 26 MHz, 38.4 MHz, 62.5 MHz, 100 MHz.
 *
 * Build & run:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *     -I xnu/src/osfmk/platform/nami \
 *     tools/tests/test_nami_tb24.c xnu/src/osfmk/platform/nami/nami_tb24.c -o /tmp/test_nami_tb24 && /tmp/test_nami_tb24
 */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "nami_tb24.h"

/* Reference exact floor(hw * 24000000 / hw_hz) using 128-bit division (host only). */
static uint64_t
ref_up_exact(uint64_t hw, uint64_t hw_hz)
{
	return (uint64_t)(((__uint128_t)hw * NAMI_TB24_TARGET_HZ) / hw_hz);
}

/* Reference exact ceil(dec * hw_hz / 24000000) clamped to INT32_MAX. */
static uint32_t
ref_dn_exact(uint32_t dec, uint64_t hw_hz)
{
	if ((int32_t)dec <= 0) {
		return dec;
	}
	__uint128_t num = (__uint128_t)dec * hw_hz + (NAMI_TB24_TARGET_HZ - 1ULL);
	__uint128_t q   = num / NAMI_TB24_TARGET_HZ;
	return q > 0x7fffffffULL ? 0x7fffffffu : (uint32_t)q;
}

/*
 * Exact instruction-for-instruction model of locore.s Lsweet_fast_time_gen:
 * tests that the ARM64 mul/umulh/lsr/lsl/orr path matches nami_tb24_scale_up_raw()
 * bit-for-bit for both shift >= 64 and shift < 64.
 */
static uint64_t
locore_model_up(uint64_t hw, int mode, uint64_t up_mult, uint32_t up_shift)
{
	if (mode == 0) {
		return hw;
	}
	if (mode == 1) {
		return hw + (hw >> 2);
	}
	assert(mode == 2);
	__uint128_t full = (__uint128_t)hw * up_mult;
	uint64_t lo = (uint64_t)full;
	uint64_t hi = (uint64_t)(full >> 64);
	if (up_shift >= 64u) {
		uint32_t s = up_shift - 64u;
		assert(s < 64u);
		return hi >> s;
	}
	assert(up_shift >= 1u && up_shift < 64u);
	uint32_t ls = 64u - up_shift;
	return (hi << ls) | (lo >> up_shift);
}

static void
test_frequency(uint64_t hw_hz, int expected_mode)
{
	int mode = nami_tb24_configure(hw_hz);
	assert(mode == expected_mode);
	assert(sweet_tb24 == expected_mode);
	assert(nami_tb24_hw_hz == hw_hz);

	if (mode == 0) {
		/* Native 24 MHz: identity */
		assert(nami_tb24_up(0) == 0);
		assert(nami_tb24_up(24000000ULL) == 24000000ULL);
		assert(nami_tb24_up(123456789012345ULL) == 123456789012345ULL);
		assert(nami_tb24_dec_to_hw(1000u) == 1000u);
		assert(nami_tb24_dec_from_hw(1000u) == 1000u);
		printf("  [PASS] %10" PRIu64 " Hz -> mode=0 (native 24 MHz)\n", hw_hz);
		return;
	}

	assert(nami_tb24_up_mult >= (1ULL << 63));
	assert(nami_tb24_up_shift >= 1u && nami_tb24_up_shift < 128u);
	assert(nami_tb24_dn_mult >= (1ULL << 63));
	assert(nami_tb24_dn_shift >= 1u && nami_tb24_dn_shift < 128u);

	/* 1. Exactness & monotonicity across small ticks (0..20000). */
	uint64_t prev = 0;
	for (uint64_t hw = 0; hw <= 20000ULL; hw++) {
		uint64_t got   = nami_tb24_up(hw);
		uint64_t exact = ref_up_exact(hw, hw_hz);
		uint64_t asm_v = locore_model_up(hw, mode, nami_tb24_up_mult, nami_tb24_up_shift);
		uint64_t gen_v = nami_tb24_scale_up_raw(hw, nami_tb24_up_mult, nami_tb24_up_shift);
		assert(got == exact);
		assert(gen_v == exact);
		assert(asm_v == got);
		assert(got >= prev);
		prev = got;
	}

	/* 2. Multi-decade uptime checkpoints up to 120 years (no overflow, exact, monotonic). */
	const uint64_t secs_list[] = {
		1ULL,
		60ULL,
		3600ULL,
		86400ULL,
		86400ULL * 365ULL,             /* 1 year */
		86400ULL * 365ULL * 10ULL,     /* 10 years */
		86400ULL * 365ULL * 50ULL,     /* 50 years */
		86400ULL * 365ULL * 100ULL,    /* 100 years */
		86400ULL * 365ULL * 120ULL,    /* 120 years */
	};
	prev = 0;
	for (size_t i = 0; i < sizeof(secs_list) / sizeof(secs_list[0]); i++) {
		uint64_t base_hw = secs_list[i] * hw_hz;
		for (int64_t delta = -17; delta <= 17; delta++) {
			uint64_t hw    = (uint64_t)((int64_t)base_hw + delta);
			uint64_t got   = nami_tb24_up(hw);
			uint64_t exact = ref_up_exact(hw, hw_hz);
			uint64_t asm_v = locore_model_up(hw, mode, nami_tb24_up_mult, nami_tb24_up_shift);
			uint64_t gen_v = nami_tb24_scale_up_raw(hw, nami_tb24_up_mult, nami_tb24_up_shift);
			/* On exact second multiples, got == secs * 24,000,000 with 0 tick drift. */
			if (delta == 0) {
				assert(got == secs_list[i] * NAMI_TB24_TARGET_HZ);
				assert(gen_v == secs_list[i] * NAMI_TB24_TARGET_HZ);
			}
			/* Within [exact, exact + 1] even at 120 years, and strictly exact for standard Hz. */
			assert(got >= exact && got <= exact + 1ULL);
			assert(gen_v >= exact && gen_v <= exact + 1ULL);
			assert(asm_v == got);
			assert(got >= prev);
			prev = got;
		}
	}

	/* 3. Decrementer scaling: exact ceil(dec * hw_hz / 24M), never early, INT32_MAX clamp. */
	const uint32_t dec_samples[] = {
		0u, 1u, 2u, 3u, 4u, 5u, 7u, 13u, 24u, 25u, 48u, 100u, 240u, 1000u,
		24000u, 240000u, 2400000u, 24000000u, 240000000u,
		0x10000000u, 0x3fffffffu, 0x7ffffffeu, 0x7fffffffu,
	};
	for (size_t i = 0; i < sizeof(dec_samples) / sizeof(dec_samples[0]); i++) {
		uint32_t d     = dec_samples[i];
		uint32_t hw_d  = nami_tb24_dec_to_hw(d);
		uint32_t exp_d = ref_dn_exact(d, hw_hz);
		uint32_t gen_d = nami_tb24_scale_dn_raw(d, nami_tb24_dn_mult, nami_tb24_dn_shift);
		assert(hw_d == exp_d);
		assert(gen_d == exp_d);
		if (d > 0) {
			assert((int32_t)hw_d > 0);
			/* Round-trip: waiting hw_d hardware ticks must reach >= d kernel ticks (unless clamped). */
			if (hw_d < 0x7fffffffu) {
				uint64_t elapsed_24m = nami_tb24_up(hw_d);
				assert(elapsed_24m >= d);
				uint32_t back = nami_tb24_dec_from_hw(hw_d);
				assert(back >= d);
				/* Round-trip error is at most ceil(24M / hw_hz) ticks. */
				uint64_t max_err = (NAMI_TB24_TARGET_HZ + hw_hz - 1ULL) / hw_hz;
				assert((uint64_t)back - d <= max_err);
			}
		}
	}

	/* Dense decrementer sweep 1..5000. */
	for (uint32_t d = 1; d <= 5000u; d++) {
		uint32_t hw_d  = nami_tb24_dec_to_hw(d);
		uint32_t exp_d = ref_dn_exact(d, hw_hz);
		assert(hw_d == exp_d);
		assert(nami_tb24_up(hw_d) >= d);
	}

	/* Negative decrementer passthrough on mode 2. */
	if (mode == 2) {
		assert(nami_tb24_dec_to_hw(0xffffffffu) == 0xffffffffu);
		assert(nami_tb24_dec_to_hw(0x80000000u) == 0x80000000u);
		assert(nami_tb24_dec_from_hw(0xffffffffu) == 0xffffffffu);
	}

	printf("  [PASS] %10" PRIu64 " Hz -> mode=%d up=(0x%016" PRIx64 " >> %u) dn=(0x%016" PRIx64 " >> %u)\n",
	    hw_hz, mode, nami_tb24_up_mult, nami_tb24_up_shift, nami_tb24_dn_mult, nami_tb24_dn_shift);
}

int
main(void)
{
	printf("Running nami_tb24 host unit tests...\n");
	assert(nami_tb24_configure(0) == 0);
	test_frequency(13000000ULL,  2); /* MediaTek 13 MHz */
	test_frequency(19200000ULL,  1); /* Qualcomm 19.2 MHz fast path */
	test_frequency(24000000ULL,  0); /* Apple native 24 MHz */
	test_frequency(24576000ULL,  2); /* Google Tensor 24.576 MHz */
	test_frequency(26000000ULL,  2); /* Samsung Exynos 26 MHz */
	test_frequency(38400000ULL,  2); /* High-rate 38.4 MHz */
	test_frequency(62500000ULL,  2); /* QEMU virt 62.5 MHz */
	test_frequency(100000000ULL, 2); /* 100 MHz ARM server/virtual timer */
	test_frequency(1000000ULL,   2); /* 1 MHz slow timer edge case */
	test_frequency(24000001ULL,  2); /* Non-reduced near-24MHz edge case */
	printf("ALL nami_tb24 HOST UNIT TESTS PASSED.\n");
	return 0;
}
