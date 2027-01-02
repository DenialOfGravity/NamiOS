#pragma once
/*
 * Samsung S3C2410 / Exynos / Google Tensor (GS101/GS201) cluster watchdog
 * register helpers for the NamiOS ARM64 boot shim (SYS-84).
 *
 * Pure freestanding inline helpers (zero static data / zero R_AARCH64_ABS64)
 * so both shim/shim.c and host unit tests execute the exact same timeout math
 * and MMIO programming sequence.
 */
#include <stdint.h>

#define EXYNOS_WTCON                 0x00u
#define EXYNOS_WTDAT                 0x04u
#define EXYNOS_WTCNT                 0x08u
#define EXYNOS_WTCLRINT              0x0cu

#define EXYNOS_WTCON_RSTEN           (1u << 0)
#define EXYNOS_WTCON_INTEN           (1u << 2)
#define EXYNOS_WTCON_CLKSEL_SHIFT    3u
#define EXYNOS_WTCON_CLKSEL_DIV128   (3u << 3)
#define EXYNOS_WTCON_ENABLE          (1u << 5)
#define EXYNOS_WTCON_PRESCALER_SHIFT 8u
#define EXYNOS_WTCON_PRESCALER_MAX   255u

#define EXYNOS_WDT_DEFAULT_CLK_HZ    24576000ULL	/* GS201 OSCCLK / fin_pll */
#define EXYNOS_WDT_MAX_DIV           32768ULL		/* (255 + 1) * 128 */
#define EXYNOS_WDT_COUNT_MAX         0xffffu

/*
 * Compute WTCON and 16-bit WTDAT/WTCNT reload value for `timeout_s` seconds.
 *
 * With PRESCALER=255 (/256) and CLKSEL=3 (/128), total divider = 32768:
 *   - GS201 24.576 MHz -> 750 Hz exact (30 s -> 22500 = 0x57e4, max 87.38 s)
 *   - 26.000 MHz       -> 793.46 Hz   (30 s -> 23804 = 0x5cfc, max 82.59 s)
 * Clamps count into [1, 0xffff] so 0 never triggers immediate reset and large
 * timeouts never wrap modulo 65536.
 */
static inline void exynos_wdt_calc_params(uint64_t clk_hz, uint32_t timeout_s,
					  uint32_t *out_wtcon, uint32_t *out_count)
{
	if (clk_hz < 1000000ULL || clk_hz > 1000000000ULL)
		clk_hz = EXYNOS_WDT_DEFAULT_CLK_HZ;
	if (timeout_s == 0u)
		timeout_s = 1u;

	uint64_t ticks = (clk_hz * (uint64_t)timeout_s + (EXYNOS_WDT_MAX_DIV / 2ULL)) / EXYNOS_WDT_MAX_DIV;
	if (ticks < 1ULL)
		ticks = 1ULL;
	if (ticks > EXYNOS_WDT_COUNT_MAX)
		ticks = EXYNOS_WDT_COUNT_MAX;

	uint32_t wtcon = (EXYNOS_WTCON_PRESCALER_MAX << EXYNOS_WTCON_PRESCALER_SHIFT) |
			 EXYNOS_WTCON_CLKSEL_DIV128 |
			 EXYNOS_WTCON_ENABLE |
			 EXYNOS_WTCON_RSTEN;
	if (out_wtcon)
		*out_wtcon = wtcon;
	if (out_count)
		*out_count = (uint32_t)ticks;
}

static inline void exynos_wdt_disarm_regs(volatile uint32_t *regs)
{
	if (!regs)
		return;
	uint32_t c = regs[EXYNOS_WTCON / 4u];
	regs[EXYNOS_WTCON / 4u] = c & ~(EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_INTEN | EXYNOS_WTCON_RSTEN);
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static inline void exynos_wdt_arm_regs(volatile uint32_t *regs, uint64_t clk_hz, uint32_t timeout_s,
				       uint32_t *out_wtcon, uint32_t *out_count)
{
	if (!regs)
		return;
	uint32_t wtcon = 0, count = 0;
	exynos_wdt_calc_params(clk_hz, timeout_s, &wtcon, &count);
	/* Stop first while updating prescaler/clksel, WTDAT, and WTCNT. */
	regs[EXYNOS_WTCON / 4u] = wtcon & ~(EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_INTEN | EXYNOS_WTCON_RSTEN);
	regs[EXYNOS_WTDAT / 4u] = count;
	regs[EXYNOS_WTCNT / 4u] = count;
	regs[EXYNOS_WTCLRINT / 4u] = 1u;
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");
#endif
	regs[EXYNOS_WTCON / 4u] = wtcon;
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");
#endif
	if (out_wtcon)
		*out_wtcon = wtcon;
	if (out_count)
		*out_count = count;
}
