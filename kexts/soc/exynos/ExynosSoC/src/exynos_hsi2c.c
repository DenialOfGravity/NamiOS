/*
 * exynos_hsi2c.c — Portable Samsung Exynos5 / Google Tensor (GS101/GS201)
 * High-Speed I2C (USIv2 HSI2C) bus broker registering core/nami_bus.h
 * (`nami_i2c_provider_ops` per FDT phandle + `nami_i2c_ops` fallback) (SYS-78).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * `FROM_MACROS`, zero private Apple exports, zero hardcoded board addresses.
 *
 * AXI/Clock Safety:
 *   - `exynos_hsi2c_init_early()` ONLY parses live FDT nodes and registers
 *     bus descriptors in memory — it NEVER touches HSI2C or SYSREG MMIO during
 *     early boot.
 *   - MMIO mapping, optional USI protocol select (`samsung,usi-phandle` +
 *     `samsung,usi-offset` -> I2C mode `0x4`), USIv2 unreset, and SW_RST happen
 *     lazily on first `open()` with bounded timeouts so a clock-gated or
 *     unpowered bus fails cleanly with `ETIMEDOUT`/`NULL` instead of hanging.
 *
 * Dual-compiles under XNU (`KERNEL`) and standalone host unit tests (`!KERNEL`).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#else
#include <errno.h>
#include <stdio.h>
#include "nami_abi.h"
#include "nami_bus.h"
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#endif

#define EXYNOS_HSI2C_MAX_BUS          16u
#define EXYNOS_HSI2C_MAP_SIZE         0x1000u
#define EXYNOS_HSI2C_DEFAULT_CLK_HZ   200000000u
#define EXYNOS_HSI2C_DEFAULT_KHZ      400u
#define EXYNOS_HSI2C_MIN_KHZ          10u
#define EXYNOS_HSI2C_MAX_KHZ          1000u
#define EXYNOS_HSI2C_SW_RST_US        5000u
#define EXYNOS_HSI2C_IDLE_US          10000u
#define EXYNOS_HSI2C_XFER_TIMEOUT_US  50000u

/* Exynos USIv2 SYSREG protocol select bits [2:0] */
#define EXYNOS_USI_MODE_MASK          0x7u
#define EXYNOS_USI_MODE_I2C           0x4u

/* Samsung Exynos5 / Exynos7 / GS201 HSI2C register map */
#define HSI2C_CTL                     0x00u
#define HSI2C_FIFO_CTL                0x04u
#define HSI2C_TRAILING_CTL            0x08u
#define HSI2C_INT_ENABLE              0x20u
#define HSI2C_INT_STATUS              0x24u
#define HSI2C_FIFO_STAT               0x30u
#define HSI2C_TX_DATA                 0x34u
#define HSI2C_RX_DATA                 0x38u
#define HSI2C_CONF                    0x40u
#define HSI2C_AUTO_CONF               0x44u
#define HSI2C_TIMEOUT                 0x48u
#define HSI2C_TRANS_STATUS            0x50u
#define HSI2C_TIMING_FS1              0x60u
#define HSI2C_TIMING_FS2              0x64u
#define HSI2C_TIMING_FS3              0x68u
#define HSI2C_TIMING_SLA              0x6cu
#define HSI2C_ADDR                    0x70u
#define HSI2C_USI_CON                 0xc4u
#define HSI2C_USI_OPTION              0xc8u

/* HSI2C_CTL (0x00) */
#define HSI2C_CTL_FUNC_MODE_I2C       (1u << 0)
#define HSI2C_CTL_MASTER              (1u << 3)
#define HSI2C_CTL_RXCHON              (1u << 6)
#define HSI2C_CTL_TXCHON              (1u << 7)
#define HSI2C_CTL_SW_RST              (1u << 31)

/* HSI2C_FIFO_CTL (0x04) */
#define HSI2C_FIFO_RX_EN              (1u << 0)
#define HSI2C_FIFO_TX_EN              (1u << 1)
#define HSI2C_FIFO_RX_RST             (1u << 2)
#define HSI2C_FIFO_TX_RST             (1u << 3)
#define HSI2C_FIFO_RX_TRIG(x)         (((uint32_t)(x) & 0x3fu) << 4)
#define HSI2C_FIFO_TX_TRIG(x)         (((uint32_t)(x) & 0x3fu) << 16)

/* HSI2C_INT_ENABLE / HSI2C_INT_STATUS (0x20 / 0x24) */
#define HSI2C_INT_TRAILING            (1u << 6)
#define HSI2C_INT_TRANS_DONE          (1u << 7)
#define HSI2C_INT_TRANS_ABORT_V2      (1u << 8)
#define HSI2C_INT_I2C                 (1u << 9)  /* GS201/Exynos5 INT_I2C (NOT NACK) */
#define HSI2C_INT_NO_DEV              (1u << 10)
#define HSI2C_INT_TIMEOUT             (1u << 11)
#define HSI2C_INT_TRANS_ABORT         (1u << 12)
#define HSI2C_INT_TRANS_DONE_NO_STOP  (1u << 13)
#define HSI2C_INT_POLL_MASK           (HSI2C_INT_TRANS_DONE | HSI2C_INT_NO_DEV | \
                                       HSI2C_INT_TIMEOUT | HSI2C_INT_TRANS_ABORT)

/* HSI2C_FIFO_STAT (0x30) */
#define HSI2C_FIFO_TX_FULL            (1u << 7)
#define HSI2C_FIFO_TX_EMPTY           (1u << 8)
#define HSI2C_FIFO_RX_EMPTY           (1u << 24)

/* HSI2C_CONF (0x40) */
#define HSI2C_CONF_AUTO_MODE          (1u << 31)
#define HSI2C_CONF_FLT_SCL(x)         (((uint32_t)(x) & 0x7u) << 16)
#define HSI2C_CONF_FLT_SDA(x)         (((uint32_t)(x) & 0x7u) << 13)

/* HSI2C_AUTO_CONF (0x44) */
#define HSI2C_AUTO_MASTER_RUN         (1u << 31)
#define HSI2C_AUTO_STOP_AFTER_TRANS   (1u << 17)
#define HSI2C_AUTO_READ_WRITE         (1u << 16)
#define HSI2C_AUTO_LEN_MASK           0xffffu

/* HSI2C_TIMEOUT (0x48) */
#define HSI2C_TIMEOUT_EN              (1u << 31)

/* HSI2C_TRANS_STATUS (0x50) */
#define HSI2C_TRANS_DONE              (1u << 0)
#define HSI2C_TRANS_ABORT             (1u << 1)
#define HSI2C_TRANS_NO_DEV_ACK        (1u << 2)
#define HSI2C_TRANS_NO_DEV            (1u << 3)
#define HSI2C_TRANS_TIMEOUT_AUTO      (1u << 4)
#define HSI2C_TRANS_MASTER_BUSY       (1u << 17)
/* Exynos7/GS201 USIv2 master FSM state in TRANS_STATUS[3:0] */
#define HSI2C_MASTER_ST_MASK          0x0fu
#define HSI2C_MASTER_ST_NO_ACK        0x0bu
#define HSI2C_MASTER_ST_LOSE          0x0cu

/* HSI2C_ADDR (0x70) */
#define HSI2C_SLV_ADDR_MAS(addr)      (((uint32_t)(addr) & 0x3ffu) << 10)
#define HSI2C_ADDR_FS_MASTER_ID       (0x7u << 24)

/* USIv2 wrapper registers inside the HSI2C MMIO page */
#define HSI2C_USI_CON_RESET           (1u << 0)
#define HSI2C_USI_OPT_CLKREQ_ON       (1u << 1)
#define HSI2C_USI_OPT_CLKSTOP_ON      (1u << 2)

/* GS201 CMU_PERIC0 / CMU_PERIC1 USI clock-gate offsets (cmucal-sfr.c) */
#define EXYNOS_CMU_MAP_SIZE           0x3000u
#define EXYNOS_CMU_SUBSYS_MASK        (~0x3fffffULL)
#define EXYNOS_CMU_OSCCLK_HZ          24576000u
#define EXYNOS_CMU_USER_MUX_BIT       (1u << 4)
#define EXYNOS_CMU_DIV_MASK           0xfu
#define EXYNOS_CMU_GATE_ENABLE        (3u << 20) /* CG_VAL | MANUAL */

/* PERIC0 USI8 (sysreg usi-offset 0x1c, hsi2c8) */
#define CMU_PERIC0_USI8_OFFSET        0x1cu
#define CMU_PERIC0_USI8_MUX           0x06c0u
#define CMU_PERIC0_USI8_DIV           0x182cu
#define CMU_PERIC0_USI8_IPCLK         0x20a0u
#define CMU_PERIC0_USI8_PCLK          0x20a4u
#define CMU_PERIC0_USI8_RSTNSYNC      0x20e4u

/* PERIC1 USI13 (sysreg usi-offset 0x14, hsi2c13) */
#define CMU_PERIC1_USI13_OFFSET       0x14u
#define CMU_PERIC1_USI13_MUX          0x0660u
#define CMU_PERIC1_USI13_DIV          0x1818u
#define CMU_PERIC1_USI13_IPCLK        0x2050u
#define CMU_PERIC1_USI13_PCLK         0x2054u
#define CMU_PERIC1_USI13_RSTNSYNC     0x2094u

struct exynos_hsi2c_timing {
	uint32_t fs1;
	uint32_t fs2;
	uint32_t fs3;
	uint32_t sla;
	uint32_t actual_khz;
};

struct exynos_hsi2c_bus {
	bool           used;
	bool           opened;
	bool           ready;
	bool           latched_fail;
	bool           is_usi_v2;
	bool           check_transdone_int;
	uint64_t       pa;
	uint32_t       phandle;
	uint64_t       usi_sysreg_pa;
	uint32_t       usi_offset;
	uint32_t       scl_gpio_phandle;
	uint32_t       scl_gpio_pin;
	uint32_t       sda_gpio_phandle;
	uint32_t       sda_gpio_pin;
	uint32_t       pinctrl_func;
	uint32_t       src_clk_hz;
	uint32_t       khz;
	uint32_t       last_status;
	uintptr_t      va;
	uintptr_t      sysreg_va;
#ifdef KERNEL
	nami_kpi_mtx_t lock;
#endif
};

static struct exynos_hsi2c_bus ehsi2c_buses[EXYNOS_HSI2C_MAX_BUS];
#ifdef KERNEL
static nami_kpi_mtx_t ehsi2c_pool_lock;
static uintptr_t ehsi2c_cmu_peric0_va;
static uintptr_t ehsi2c_cmu_peric1_va;
#endif

#ifdef KERNEL
static inline uint32_t
ehsi2c_r32(uintptr_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
ehsi2c_w32(uintptr_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
ehsi2c_delay_us(uint32_t us)
{
	nami_kpi_delay_us(us);
}

static inline uintptr_t
ehsi2c_map_mmio(uint64_t pa, size_t len)
{
	return (uintptr_t)nami_kpi_io_map(pa, len, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
}

#define EHSI2C_LOG(...) printf(__VA_ARGS__)
#define EHSI2C_POOL_LOCK()   do { if (ehsi2c_pool_lock != NULL) nami_kpi_mtx_lock(ehsi2c_pool_lock); } while (0)
#define EHSI2C_POOL_UNLOCK() do { if (ehsi2c_pool_lock != NULL) nami_kpi_mtx_unlock(ehsi2c_pool_lock); } while (0)
#define EHSI2C_BUS_LOCK(b)   do { if ((b)->lock != NULL) nami_kpi_mtx_lock((b)->lock); } while (0)
#define EHSI2C_BUS_UNLOCK(b) do { if ((b)->lock != NULL) nami_kpi_mtx_unlock((b)->lock); } while (0)
#else
/* Host unit-test MMIO/delay hooks (provided by test_sys78_exynos_hsi2c.py harness). */
extern uint32_t  ehsi2c_test_r32(uintptr_t base, uint32_t off);
extern void      ehsi2c_test_w32(uintptr_t base, uint32_t off, uint32_t v);
extern void      ehsi2c_test_delay_us(uint32_t us);
extern uintptr_t ehsi2c_test_map_mmio(uint64_t pa, size_t len);

#define ehsi2c_r32(b, o)     ehsi2c_test_r32((b), (o))
#define ehsi2c_w32(b, o, v)  ehsi2c_test_w32((b), (o), (v))
#define ehsi2c_delay_us(u)   ehsi2c_test_delay_us((u))
#define ehsi2c_map_mmio(p,l) ehsi2c_test_map_mmio((p), (l))
#define EHSI2C_LOG(...)      ((void)0)
#define EHSI2C_POOL_LOCK()   ((void)0)
#define EHSI2C_POOL_UNLOCK() ((void)0)
#define EHSI2C_BUS_LOCK(b)   ((void)0)
#define EHSI2C_BUS_UNLOCK(b) ((void)0)
#endif

static uint32_t
ehsi2c_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
	if (v < lo) {
		return lo;
	}
	if (v > hi) {
		return hi;
	}
	return v;
}

/*
 * Compute Exynos5 HSI2C Fast/Standard-Mode timing registers (FS1/FS2/FS3/SLA)
 * for `src_clk_hz` and `req_khz`, guaranteeing every 8-bit field fits in [1..255].
 */
static void
ehsi2c_compute_timing(uint32_t src_clk_hz, uint32_t req_khz,
    struct exynos_hsi2c_timing *out)
{
	uint32_t clk = src_clk_hz ? src_clk_hz : EXYNOS_HSI2C_DEFAULT_CLK_HZ;
	uint32_t khz = ehsi2c_clamp_u32(req_khz ? req_khz : EXYNOS_HSI2C_DEFAULT_KHZ,
	    EXYNOS_HSI2C_MIN_KHZ, EXYNOS_HSI2C_MAX_KHZ);
	uint32_t bus_hz = khz * 1000u;

	uint32_t total = clk / bus_hz;
	if (total < 16u) {
		total = 16u;
	}

	/* Keep total_cycle (= t_sr_release) <= 255 so every 8-bit timing field fits. */
	uint32_t clk_div = total / 256u;
	if (clk_div > 255u) {
		clk_div = 255u;
	}
	uint32_t t_cycle = total / (clk_div + 1u);
	t_cycle = ehsi2c_clamp_u32(t_cycle, 8u, 255u);

	uint32_t t_scl_l = ehsi2c_clamp_u32(t_cycle / 2u, 4u, 255u);
	uint32_t t_scl_h = ehsi2c_clamp_u32(t_cycle - t_scl_l, 4u, 255u);
	uint32_t t_start_su = t_scl_l;
	uint32_t t_start_hd = t_scl_l;
	uint32_t t_stop_su  = t_scl_l;
	uint32_t t_data_su  = ehsi2c_clamp_u32(t_scl_l / 2u, 2u, 255u);
	uint32_t t_data_hd  = ehsi2c_clamp_u32(t_scl_l / 2u, 2u, 255u);
	uint32_t t_sr_rel   = t_cycle;

	out->fs1 = (t_start_su << 24) | (t_start_hd << 16) | (t_stop_su << 8);
	out->fs2 = (t_data_su << 24) | (t_scl_l << 8) | t_scl_h;
	out->fs3 = (clk_div << 16) | t_sr_rel;
	out->sla = t_data_hd;
	out->actual_khz = (clk / ((clk_div + 1u) * (t_scl_l + t_scl_h))) / 1000u;
}

static void
ehsi2c_fifo_reset_locked(struct exynos_hsi2c_bus *b)
{
	ehsi2c_w32(b->va, HSI2C_FIFO_CTL, HSI2C_FIFO_RX_RST | HSI2C_FIFO_TX_RST);
	ehsi2c_delay_us(5u);
	ehsi2c_w32(b->va, HSI2C_FIFO_CTL,
	    HSI2C_FIFO_RX_EN | HSI2C_FIFO_TX_EN |
	    HSI2C_FIFO_RX_TRIG(32u) | HSI2C_FIFO_TX_TRIG(32u));
}

static void
ehsi2c_program_timing_locked(struct exynos_hsi2c_bus *b, uint32_t khz)
{
	uint32_t clamped_khz = khz ? ehsi2c_clamp_u32(khz, EXYNOS_HSI2C_MIN_KHZ, EXYNOS_HSI2C_MAX_KHZ)
	                           : EXYNOS_HSI2C_DEFAULT_KHZ;
	if (b->is_usi_v2) {
		/*
		 * GS101/GS201 USIv2 HSI2C shift-register timing (matches Linux i2c-exynos5.c):
		 *   fs_div = ipclk / (op_clk * 16)
		 *   n_scl_h = ((9 * ipclk) / 1000000) / ((fs_div + 1) * 10)
		 *   TSCL_H_FS = (~0u >> n_scl_h) << n_scl_h & 0xFF
		 *   TSTART_HD_FS = (~0u >> (n_scl_h - 1)) << (n_scl_h - 1) & 0xFF
		 */
		uint32_t ipclk = b->src_clk_hz ? b->src_clk_hz : EXYNOS_HSI2C_DEFAULT_CLK_HZ;
		uint32_t op_clk = clamped_khz * 1000u;
		uint32_t fs_div = (ipclk / (op_clk * 16u)) & 0xffu;
		uint32_t n_h = (uint32_t)(((uint64_t)ipclk * 9ULL / 1000000ULL) /
		    ((uint64_t)(fs_div + 1u) * 10ULL));
		if (n_h < 1u) {
			n_h = 1u;
		} else if (n_h > 7u) {
			n_h = 7u;
		}
		uint32_t tscl_h = (0xffffffffu << n_h) & 0xffu;
		uint32_t tstart_hd = (0xffffffffu << (n_h - 1u)) & 0xffu;

		uint32_t fs3 = (ehsi2c_r32(b->va, HSI2C_TIMING_FS3) & ~0x00ff0000u) | (fs_div << 16);
		uint32_t fs2 = (ehsi2c_r32(b->va, HSI2C_TIMING_FS2) & ~0x000000ffu) | tscl_h;
		uint32_t fs1 = (ehsi2c_r32(b->va, HSI2C_TIMING_FS1) & ~0x00ff0000u) | (tstart_hd << 16);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS3, fs3);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS2, fs2);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS1, fs1);
	} else {
		struct exynos_hsi2c_timing tm;
		ehsi2c_compute_timing(b->src_clk_hz, clamped_khz, &tm);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS1, tm.fs1);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS2, tm.fs2);
		ehsi2c_w32(b->va, HSI2C_TIMING_FS3, tm.fs3);
		ehsi2c_w32(b->va, HSI2C_TIMING_SLA, tm.sla);
	}
	b->khz = clamped_khz;
}

static int
ehsi2c_hw_reset_locked(struct exynos_hsi2c_bus *b)
{
	uint32_t ctl = ehsi2c_r32(b->va, HSI2C_CTL);
	if (ctl == 0xffffffffu) {
		b->last_status = ctl;
		return EIO;
	}

	/*
	 * Samsung Exynos5/GS201 HSI2C_SW_RST (bit 31) is level-sensitive, NOT
	 * self-clearing: software must assert it, wait briefly, and clear it.
	 */
	ehsi2c_w32(b->va, HSI2C_CTL, ctl | HSI2C_CTL_SW_RST);
	ehsi2c_delay_us(10u);
	ctl = ehsi2c_r32(b->va, HSI2C_CTL);
	if (ctl == 0xffffffffu) {
		b->last_status = ctl;
		return EIO;
	}
	ehsi2c_w32(b->va, HSI2C_CTL, ctl & ~HSI2C_CTL_SW_RST);
	ehsi2c_delay_us(10u);

	uint32_t post = ehsi2c_r32(b->va, HSI2C_CTL);
	if (post == 0xffffffffu) {
		b->last_status = post;
		return EIO;
	}
	if ((post & HSI2C_CTL_SW_RST) != 0u) {
		b->last_status = post;
		return ETIMEDOUT;
	}

	ehsi2c_w32(b->va, HSI2C_INT_ENABLE, 0u);
	ehsi2c_w32(b->va, HSI2C_INT_STATUS, 0xffffffffu);
	ehsi2c_program_timing_locked(b, b->khz);
	uint32_t conf = ehsi2c_r32(b->va, HSI2C_CONF);
	ehsi2c_w32(b->va, HSI2C_CONF, conf | HSI2C_CONF_AUTO_MODE);
	ehsi2c_w32(b->va, HSI2C_TRAILING_CTL, 0x00ffffffu);
	uint32_t tout = ehsi2c_r32(b->va, HSI2C_TIMEOUT);
	ehsi2c_w32(b->va, HSI2C_TIMEOUT, tout & ~HSI2C_TIMEOUT_EN);
	ehsi2c_fifo_reset_locked(b);
	ehsi2c_w32(b->va, HSI2C_CTL, HSI2C_CTL_MASTER);
	return 0;
}

static int
ehsi2c_wait_idle_locked(struct exynos_hsi2c_bus *b, uint32_t timeout_us)
{
	for (uint32_t waited = 0u; waited < timeout_us; waited += 10u) {
		uint32_t st = ehsi2c_r32(b->va, HSI2C_TRANS_STATUS);
		b->last_status = st;
		if (st == 0xffffffffu) {
			return EIO;
		}
		if (b->is_usi_v2) {
			uint32_t mst = st & HSI2C_MASTER_ST_MASK;
			if (mst == 0u || mst == 1u) {
				return 0;
			}
		} else if ((st & HSI2C_TRANS_MASTER_BUSY) == 0u) {
			return 0;
		}
		ehsi2c_delay_us(10u);
	}
	return ETIMEDOUT;
}

static inline void
ehsi2c_rmw32(uintptr_t base, uint32_t off, uint32_t clr, uint32_t set)
{
	uint32_t v = ehsi2c_r32(base, off);
	ehsi2c_w32(base, off, (v & ~clr) | set);
}

static void
ehsi2c_ungate_cmu_usi(uintptr_t cmu_va, uint32_t mux_off, uint32_t div_off,
    uint32_t ipclk_off, uint32_t pclk_off, uint32_t rst_off)
{
	/* Select OSCCLK (24.576 MHz), /1 divider, and ungate IPCLK/PCLK/RSTNSYNC. */
	ehsi2c_rmw32(cmu_va, mux_off, EXYNOS_CMU_USER_MUX_BIT, 0u);
	ehsi2c_rmw32(cmu_va, div_off, EXYNOS_CMU_DIV_MASK, 0u);
	ehsi2c_rmw32(cmu_va, ipclk_off, 0u, EXYNOS_CMU_GATE_ENABLE);
	ehsi2c_rmw32(cmu_va, pclk_off, 0u, EXYNOS_CMU_GATE_ENABLE);
	ehsi2c_rmw32(cmu_va, rst_off, 0u, EXYNOS_CMU_GATE_ENABLE);
	ehsi2c_delay_us(100u);
}

#ifdef KERNEL
static void
ehsi2c_prepare_cmu_and_pins_locked(struct exynos_hsi2c_bus *b)
{
	uint64_t subsys = b->pa & EXYNOS_CMU_SUBSYS_MASK;
	uint64_t cmu0_pa = 0ULL, cmu1_pa = 0ULL;
	(void)nami_board_prop_u64("cmu_peric0", &cmu0_pa);
	(void)nami_board_prop_u64("cmu_peric1", &cmu1_pa);

	if (cmu0_pa != 0ULL && subsys == (cmu0_pa & EXYNOS_CMU_SUBSYS_MASK) &&
	    b->usi_offset == CMU_PERIC0_USI8_OFFSET) {
		if (ehsi2c_cmu_peric0_va == 0) {
			ehsi2c_cmu_peric0_va = ehsi2c_map_mmio(cmu0_pa, EXYNOS_CMU_MAP_SIZE);
		}
		if (ehsi2c_cmu_peric0_va != 0) {
			ehsi2c_ungate_cmu_usi(ehsi2c_cmu_peric0_va,
			    CMU_PERIC0_USI8_MUX, CMU_PERIC0_USI8_DIV,
			    CMU_PERIC0_USI8_IPCLK, CMU_PERIC0_USI8_PCLK,
			    CMU_PERIC0_USI8_RSTNSYNC);
			b->src_clk_hz = EXYNOS_CMU_OSCCLK_HZ;
		}
	} else if (cmu1_pa != 0ULL && subsys == (cmu1_pa & EXYNOS_CMU_SUBSYS_MASK) &&
	    b->usi_offset == CMU_PERIC1_USI13_OFFSET) {
		if (ehsi2c_cmu_peric1_va == 0) {
			ehsi2c_cmu_peric1_va = ehsi2c_map_mmio(cmu1_pa, EXYNOS_CMU_MAP_SIZE);
		}
		if (ehsi2c_cmu_peric1_va != 0) {
			ehsi2c_ungate_cmu_usi(ehsi2c_cmu_peric1_va,
			    CMU_PERIC1_USI13_MUX, CMU_PERIC1_USI13_DIV,
			    CMU_PERIC1_USI13_IPCLK, CMU_PERIC1_USI13_PCLK,
			    CMU_PERIC1_USI13_RSTNSYNC);
			b->src_clk_hz = EXYNOS_CMU_OSCCLK_HZ;
		}
	}

	/* Route FDT-declared SCL/SDA pins to their hardware HSI2C alt-function. */
	if (b->pinctrl_func >= 2u) {
		if (b->scl_gpio_phandle != 0u) {
			nami_gpio_ctrl_t *g = nami_gpio_find_by_phandle(b->scl_gpio_phandle);
			if (g != NULL) {
				(void)nami_gpio_ctrl_config(g, b->scl_gpio_pin,
				    NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 0u, b->pinctrl_func);
			}
		}
		if (b->sda_gpio_phandle != 0u) {
			nami_gpio_ctrl_t *g = nami_gpio_find_by_phandle(b->sda_gpio_phandle);
			if (g != NULL) {
				(void)nami_gpio_ctrl_config(g, b->sda_gpio_pin,
				    NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 0u, b->pinctrl_func);
			}
		}
	}
}
#endif

static int
ehsi2c_init_hw_locked(struct exynos_hsi2c_bus *b, uint32_t khz)
{
	if (b->va == 0) {
		b->va = ehsi2c_map_mmio(b->pa, EXYNOS_HSI2C_MAP_SIZE);
		if (b->va == 0) {
			return ENOMEM;
		}
	}

#ifdef KERNEL
	ehsi2c_prepare_cmu_and_pins_locked(b);
#endif

	/*
	 * Configure USI protocol select (`samsung,usi-phandle` + `samsung,usi-offset`)
	 * to I2C (0x4) before unresetting the USIv2 HSI2C wrapper.
	 */
	if (b->usi_sysreg_pa != 0ULL && b->usi_offset + 4u <= EXYNOS_HSI2C_MAP_SIZE) {
		if (b->sysreg_va == 0) {
			b->sysreg_va = ehsi2c_map_mmio(b->usi_sysreg_pa, EXYNOS_HSI2C_MAP_SIZE);
		}
		if (b->sysreg_va != 0) {
			uint32_t cur = ehsi2c_r32(b->sysreg_va, b->usi_offset);
			if (cur != 0xffffffffu && (cur & EXYNOS_USI_MODE_MASK) != EXYNOS_USI_MODE_I2C) {
				ehsi2c_w32(b->sysreg_va, b->usi_offset,
				    (cur & ~EXYNOS_USI_MODE_MASK) | EXYNOS_USI_MODE_I2C);
				ehsi2c_delay_us(10u);
			}
		}
	}

	if (b->is_usi_v2) {
		uint32_t usi_con = ehsi2c_r32(b->va, HSI2C_USI_CON);
		if (usi_con == 0xffffffffu) {
			b->last_status = usi_con;
			return EIO;
		}
		if (usi_con & HSI2C_USI_CON_RESET) {
			ehsi2c_w32(b->va, HSI2C_USI_CON, usi_con & ~HSI2C_USI_CON_RESET);
			ehsi2c_delay_us(10u);
		}
		uint32_t usi_opt = ehsi2c_r32(b->va, HSI2C_USI_OPTION);
		if (usi_opt != 0xffffffffu) {
			uint32_t want = (usi_opt | HSI2C_USI_OPT_CLKREQ_ON) & ~HSI2C_USI_OPT_CLKSTOP_ON;
			if (want != usi_opt) {
				ehsi2c_w32(b->va, HSI2C_USI_OPTION, want);
			}
		}
	}

	if (khz != 0u) {
		b->khz = ehsi2c_clamp_u32(khz, EXYNOS_HSI2C_MIN_KHZ, EXYNOS_HSI2C_MAX_KHZ);
	} else if (b->khz == 0u) {
		b->khz = EXYNOS_HSI2C_DEFAULT_KHZ;
	}

	int err = ehsi2c_hw_reset_locked(b);
	if (err != 0) {
		return err;
	}
	b->opened = true;
	b->ready  = true;
	return 0;
}

static struct exynos_hsi2c_bus *
ehsi2c_find_or_alloc_by_pa(uint64_t ctrl_pa)
{
	struct exynos_hsi2c_bus *free_slot = NULL;
	for (uint32_t i = 0; i < EXYNOS_HSI2C_MAX_BUS; i++) {
		if (ehsi2c_buses[i].used && ehsi2c_buses[i].pa == ctrl_pa) {
			return &ehsi2c_buses[i];
		}
		if (!ehsi2c_buses[i].used && free_slot == NULL) {
			free_slot = &ehsi2c_buses[i];
		}
	}
	if (free_slot == NULL) {
		return NULL;
	}
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->used       = true;
	free_slot->pa         = ctrl_pa;
	free_slot->src_clk_hz = EXYNOS_HSI2C_DEFAULT_CLK_HZ;
	free_slot->khz        = EXYNOS_HSI2C_DEFAULT_KHZ;
	free_slot->is_usi_v2  = true;
#ifdef KERNEL
	free_slot->lock = nami_kpi_mtx_alloc("exynos_hsi2c");
#endif
	return free_slot;
}

static void *
ehsi2c_open_slot(struct exynos_hsi2c_bus *b, uint32_t khz, uint32_t flags)
{
	if (b == NULL || b->pa == 0ULL) {
		return NULL;
	}
	EHSI2C_BUS_LOCK(b);
	if (b->latched_fail) {
		EHSI2C_BUS_UNLOCK(b);
		return NULL;
	}
	if (b->ready) {
		if (khz != 0u && khz != b->khz) {
			ehsi2c_program_timing_locked(b, khz);
		}
		EHSI2C_BUS_UNLOCK(b);
		return b;
	}
	int err = ehsi2c_init_hw_locked(b, khz);
	if (err != 0) {
		if (flags & NAMI_I2C_OPEN_LATCH_FAIL) {
			b->latched_fail = true;
		}
		EHSI2C_LOG("NAMI EXYNOS HSI2C: open %#llx failed (err=%d status=%#x; clock-gated?)\n",
		    (unsigned long long)b->pa, err, b->last_status);
		EHSI2C_BUS_UNLOCK(b);
		return NULL;
	}
	EHSI2C_LOG("NAMI EXYNOS HSI2C: opened %#llx (%u kHz, src=%u Hz, usi_v2=%d, phandle=%#x)\n",
	    (unsigned long long)b->pa, b->khz, b->src_clk_hz, b->is_usi_v2 ? 1 : 0, b->phandle);
	EHSI2C_BUS_UNLOCK(b);
	return b;
}

static void *
ehsi2c_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	if (ctrl_pa == 0ULL) {
		return NULL;
	}
	EHSI2C_POOL_LOCK();
	struct exynos_hsi2c_bus *b = ehsi2c_find_or_alloc_by_pa(ctrl_pa);
	EHSI2C_POOL_UNLOCK();
	return ehsi2c_open_slot(b, khz, flags);
}

static void *
ehsi2c_prov_open(void *ctx, uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)ctx;
	if (b == NULL || !b->used) {
		return NULL;
	}
	if (ctrl_pa != 0ULL && b->pa != ctrl_pa) {
		return NULL;
	}
	return ehsi2c_open_slot(b, khz, flags);
}

static bool
ehsi2c_ready(void *bus)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)bus;
	return b != NULL && b->used && b->ready && !b->latched_fail && b->va != 0;
}

static int
ehsi2c_set_khz(void *bus, uint32_t khz)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)bus;
	if (!ehsi2c_ready(b)) {
		return ENODEV;
	}
	if (khz < EXYNOS_HSI2C_MIN_KHZ || khz > EXYNOS_HSI2C_MAX_KHZ) {
		return EINVAL;
	}
	EHSI2C_BUS_LOCK(b);
	ehsi2c_program_timing_locked(b, khz);
	EHSI2C_BUS_UNLOCK(b);
	return 0;
}

static uint32_t
ehsi2c_get_khz(void *bus)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)bus;
	return (b != NULL && b->used) ? b->khz : 0u;
}

static uint32_t
ehsi2c_last_status(void *bus)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)bus;
	return (b != NULL && b->used) ? b->last_status : 0u;
}

static int
ehsi2c_xfer_msg_locked(struct exynos_hsi2c_bus *b, uint16_t addr,
    const struct nami_i2c_msg *msg, bool send_stop)
{
	if (msg->len == 0u || msg->buf == NULL) {
		return EINVAL;
	}
	bool is_read = (msg->flags & NAMI_I2C_M_RD) != 0u;

	ehsi2c_w32(b->va, HSI2C_INT_STATUS, 0xffffffffu);
	uint32_t trig = (msg->len < 8u) ? msg->len : 8u;
	if (trig < 1u) {
		trig = 1u;
	}
	ehsi2c_w32(b->va, HSI2C_FIFO_CTL,
	    HSI2C_FIFO_RX_EN | HSI2C_FIFO_TX_EN |
	    HSI2C_FIFO_RX_TRIG(trig) | HSI2C_FIFO_TX_TRIG(trig));

	uint32_t ctl = HSI2C_CTL_MASTER |
	    (is_read ? HSI2C_CTL_RXCHON : HSI2C_CTL_TXCHON);
	ehsi2c_w32(b->va, HSI2C_ADDR, HSI2C_ADDR_FS_MASTER_ID | HSI2C_SLV_ADDR_MAS(addr));
	ehsi2c_w32(b->va, HSI2C_CTL, ctl);
	ehsi2c_w32(b->va, HSI2C_INT_ENABLE, HSI2C_INT_POLL_MASK);

	uint32_t auto_conf = ((uint32_t)msg->len & HSI2C_AUTO_LEN_MASK) |
	    (is_read ? HSI2C_AUTO_READ_WRITE : 0u) |
	    (send_stop ? HSI2C_AUTO_STOP_AFTER_TRANS : 0u);
	ehsi2c_w32(b->va, HSI2C_AUTO_CONF, auto_conf);
	ehsi2c_w32(b->va, HSI2C_AUTO_CONF, auto_conf | HSI2C_AUTO_MASTER_RUN);

	uint32_t pos = 0u;
	uint32_t len = msg->len;
	int err = ETIMEDOUT;

	for (uint32_t waited = 0u; waited < EXYNOS_HSI2C_XFER_TIMEOUT_US; ) {
		uint32_t fstat = ehsi2c_r32(b->va, HSI2C_FIFO_STAT);
		uint32_t tstat = ehsi2c_r32(b->va, HSI2C_TRANS_STATUS);
		uint32_t istat = ehsi2c_r32(b->va, HSI2C_INT_STATUS);
		b->last_status = tstat;

		if (fstat == 0xffffffffu || tstat == 0xffffffffu) {
			err = EIO;
			break;
		}

		if (is_read) {
			while (pos < len && (fstat & HSI2C_FIFO_RX_EMPTY) == 0u) {
				msg->buf[pos++] = (uint8_t)(ehsi2c_r32(b->va, HSI2C_RX_DATA) & 0xffu);
				fstat = ehsi2c_r32(b->va, HSI2C_FIFO_STAT);
			}
		} else {
			while (pos < len && (fstat & HSI2C_FIFO_TX_FULL) == 0u) {
				ehsi2c_w32(b->va, HSI2C_TX_DATA, (uint32_t)msg->buf[pos++]);
				fstat = ehsi2c_r32(b->va, HSI2C_FIFO_STAT);
			}
		}

		bool nack = ((istat & HSI2C_INT_NO_DEV) != 0u);
		bool abort = ((istat & HSI2C_INT_TRANS_ABORT) != 0u);
		if (b->is_usi_v2) {
			uint32_t mst = tstat & HSI2C_MASTER_ST_MASK;
			if (mst == HSI2C_MASTER_ST_NO_ACK) {
				nack = true;
			} else if (mst == HSI2C_MASTER_ST_LOSE) {
				abort = true;
			}
		} else {
			if ((tstat & (HSI2C_TRANS_NO_DEV | HSI2C_TRANS_NO_DEV_ACK)) != 0u) {
				nack = true;
			}
			if ((tstat & HSI2C_TRANS_ABORT) != 0u) {
				abort = true;
			}
		}
		if (nack) {
			err = ENXIO;
			break;
		}
		if (abort) {
			err = EIO;
			break;
		}
		if ((istat & HSI2C_INT_TIMEOUT) != 0u ||
		    (!b->is_usi_v2 && (tstat & HSI2C_TRANS_TIMEOUT_AUTO) != 0u)) {
			err = ETIMEDOUT;
			break;
		}

		bool done_flag = ((istat & (HSI2C_INT_TRANS_DONE | HSI2C_INT_TRANS_DONE_NO_STOP)) != 0u) ||
		    (!b->is_usi_v2 && (tstat & HSI2C_TRANS_DONE) != 0u);
		if (is_read) {
			if (done_flag && pos < len) {
				fstat = ehsi2c_r32(b->va, HSI2C_FIFO_STAT);
				while (pos < len && (fstat & HSI2C_FIFO_RX_EMPTY) == 0u) {
					msg->buf[pos++] = (uint8_t)(ehsi2c_r32(b->va, HSI2C_RX_DATA) & 0xffu);
					fstat = ehsi2c_r32(b->va, HSI2C_FIFO_STAT);
				}
			}
			if (pos == len) {
				err = 0;
				break;
			}
		} else {
			bool bus_idle = b->is_usi_v2
			    ? ((tstat & HSI2C_MASTER_ST_MASK) <= 1u)
			    : ((tstat & HSI2C_TRANS_MASTER_BUSY) == 0u);
			if (pos == len && (fstat & HSI2C_FIFO_TX_EMPTY) != 0u &&
			    (done_flag || (bus_idle && (!send_stop || waited >= 20u)))) {
				err = 0;
				break;
			}
		}

		ehsi2c_delay_us(10u);
		waited += 10u;
	}

	if (err == ETIMEDOUT) {
		EHSI2C_LOG("NAMI EXYNOS HSI2C: xfer timeout %#llx addr=%#x rd=%d stop=%d pos=%u/%u fstat=%#x tstat=%#x istat=%#x\n",
		    (unsigned long long)b->pa, addr, is_read ? 1 : 0, send_stop ? 1 : 0,
		    pos, len, ehsi2c_r32(b->va, HSI2C_FIFO_STAT),
		    ehsi2c_r32(b->va, HSI2C_TRANS_STATUS), ehsi2c_r32(b->va, HSI2C_INT_STATUS));
	}
	ehsi2c_w32(b->va, HSI2C_INT_ENABLE, 0u);
	ehsi2c_w32(b->va, HSI2C_INT_STATUS, 0xffffffffu);
	return err;
}

static int
ehsi2c_xfer(void *bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	struct exynos_hsi2c_bus *b = (struct exynos_hsi2c_bus *)bus;
	if (!ehsi2c_ready(b)) {
		return ENODEV;
	}
	if (msgs == NULL || nmsgs == 0u) {
		return EINVAL;
	}

	EHSI2C_BUS_LOCK(b);
	int err = ehsi2c_wait_idle_locked(b, EXYNOS_HSI2C_IDLE_US);
	if (err != 0) {
		/* Attempt one bounded controller reset before continuing. */
		uint32_t stuck_st = b->last_status;
		(void)stuck_st;
		int rerr = ehsi2c_hw_reset_locked(b);
		if (rerr != 0) {
			EHSI2C_BUS_UNLOCK(b);
			return rerr;
		}
		if (!b->is_usi_v2) {
			err = ehsi2c_wait_idle_locked(b, EXYNOS_HSI2C_IDLE_US);
			if (err != 0) {
				EHSI2C_LOG("NAMI EXYNOS HSI2C: wait_idle timeout %#llx st=%#x->%#x\n",
				    (unsigned long long)b->pa, stuck_st, b->last_status);
				EHSI2C_BUS_UNLOCK(b);
				return err;
			}
		}
	}

	for (unsigned i = 0u; i < nmsgs; i++) {
		bool send_stop = (i + 1u == nmsgs) && ((msgs[i].flags & NAMI_I2C_M_NOSTOP) == 0u);
		err = ehsi2c_xfer_msg_locked(b, addr, &msgs[i], send_stop);
		if (err != 0) {
			(void)ehsi2c_hw_reset_locked(b);
			EHSI2C_BUS_UNLOCK(b);
			return err;
		}
	}

	if ((msgs[nmsgs - 1u].flags & NAMI_I2C_M_NOSTOP) == 0u) {
		(void)ehsi2c_wait_idle_locked(b, 2000u);
	}
	EHSI2C_BUS_UNLOCK(b);
	return 0;
}

static int
ehsi2c_prov_xfer(__unused void *ctx, void *bus, uint16_t addr,
    const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	return ehsi2c_xfer(bus, addr, msgs, nmsgs);
}

static bool
ehsi2c_prov_ready(__unused void *ctx, void *bus)
{
	return ehsi2c_ready(bus);
}

static int
ehsi2c_prov_set_khz(__unused void *ctx, void *bus, uint32_t khz)
{
	return ehsi2c_set_khz(bus, khz);
}

static uint32_t
ehsi2c_prov_get_khz(__unused void *ctx, void *bus)
{
	return ehsi2c_get_khz(bus);
}

static uint32_t
ehsi2c_prov_last_status(__unused void *ctx, void *bus)
{
	return ehsi2c_last_status(bus);
}

static const struct nami_i2c_ops exynos_hsi2c_ops = {
	NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
	.name           = "exynos-hsi2c",
	.open_by_fdt_pa = ehsi2c_open_by_fdt_pa,
	.xfer           = ehsi2c_xfer,
	.ready          = ehsi2c_ready,
	.set_khz        = ehsi2c_set_khz,
	.get_khz        = ehsi2c_get_khz,
	.last_status    = ehsi2c_last_status,
};

static const struct nami_i2c_provider_ops exynos_hsi2c_prov_ops = {
	NAMI_OPS_INIT(NAMI_I2C_PROVIDER_OPS_ABI_VERSION, struct nami_i2c_provider_ops),
	.name        = "exynos-hsi2c",
	.open        = ehsi2c_prov_open,
	.xfer        = ehsi2c_prov_xfer,
	.ready       = ehsi2c_prov_ready,
	.set_khz     = ehsi2c_prov_set_khz,
	.get_khz     = ehsi2c_prov_get_khz,
	.last_status = ehsi2c_prov_last_status,
};

#ifdef KERNEL
static bool
ehsi2c_match_node(nami_fdt_node_t n)
{
	return nami_fdt_node_is_compatible(n, "samsung,exynos5-hsi2c") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos7-hsi2c") ||
	    nami_fdt_node_is_compatible(n, "google,gs101-hsi2c") ||
	    nami_fdt_node_is_compatible(n, "google,gs201-hsi2c");
}

/*
 * Rank-1 startup: pure FDT discovery and nami_bus registration ONLY.
 * Zero MMIO accesses so unclocked/unpowered HSI2C blocks can never hang boot.
 */
static void
exynos_hsi2c_init_early(void)
{
	uint32_t count = 0u;
	ehsi2c_pool_lock = nami_kpi_mtx_alloc("exynos_hsi2c_pool");

	if (nami_fdt_available()) {
		for (nami_fdt_node_t n = nami_fdt_root();
		    n != NAMI_FDT_NODE_INVALID && count < EXYNOS_HSI2C_MAX_BUS;
		    n = nami_fdt_next_node(n, NULL)) {
			if (!nami_fdt_node_enabled(n) || !ehsi2c_match_node(n)) {
				continue;
			}
			uint64_t pa = 0ULL;
			if (!nami_fdt_get_reg(n, 0u, &pa, NULL) || pa == 0ULL) {
				continue;
			}

			struct exynos_hsi2c_bus *b = &ehsi2c_buses[count++];
			memset(b, 0, sizeof(*b));
			b->used                = true;
			b->pa                  = pa;
			b->src_clk_hz          = EXYNOS_HSI2C_DEFAULT_CLK_HZ;
			b->khz                 = EXYNOS_HSI2C_DEFAULT_KHZ;
			b->is_usi_v2           = (nami_fdt_get_prop(n, "samsung,usi-i2c-v2", NULL) != NULL);
			b->check_transdone_int = (nami_fdt_get_prop(n, "samsung,check-transdone-int", NULL) != NULL);
			b->lock                = nami_kpi_mtx_alloc("exynos_hsi2c");

			(void)nami_fdt_get_u32(n, "phandle", &b->phandle);
			uint32_t freq_hz = 0u;
			if (nami_fdt_get_u32(n, "clock-frequency", &freq_hz) && freq_hz >= 10000u) {
				b->khz = ehsi2c_clamp_u32(freq_hz / 1000u,
				    EXYNOS_HSI2C_MIN_KHZ, EXYNOS_HSI2C_MAX_KHZ);
			}
			uint32_t def_clk = 0u;
			if (nami_fdt_get_u32(n, "default-clk", &def_clk) && def_clk >= 1000000u) {
				b->src_clk_hz = def_clk;
			}
			uint32_t usi_ph = 0u;
			if (nami_fdt_get_u32(n, "samsung,usi-phandle", &usi_ph) && usi_ph != 0u) {
				nami_fdt_node_t un = nami_fdt_find_phandle(usi_ph);
				if (un != NAMI_FDT_NODE_INVALID) {
					(void)nami_fdt_get_reg(un, 0u, &b->usi_sysreg_pa, NULL);
				}
				uint32_t uoff = 0u;
				if (nami_fdt_get_u32(n, "samsung,usi-offset", &uoff) &&
				    uoff + 4u <= EXYNOS_HSI2C_MAP_SIZE) {
					b->usi_offset = uoff;
				}
			}

			/* Capture FDT pinctrl function + SCL/SDA bank phandles for lazy HW open. */
			uint32_t pctl_ph = 0u;
			if (nami_fdt_get_u32_index(n, "pinctrl-0", 0u, &pctl_ph) && pctl_ph != 0u) {
				nami_fdt_node_t pn = nami_fdt_find_phandle(pctl_ph);
				if (pn != NAMI_FDT_NODE_INVALID) {
					uint32_t fn = 0u;
					if (nami_fdt_get_u32(pn, "samsung,pin-function", &fn)) {
						b->pinctrl_func = fn;
					}
				}
			}
			nami_fdt_node_t gnode = NAMI_FDT_NODE_INVALID;
			uint32_t gpin = 0u, gflags = 0u;
			if (nami_fdt_get_gpio(n, "gpio_scl", 0u, &gnode, &gpin, &gflags) &&
			    gnode != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_u32(gnode, "phandle", &b->scl_gpio_phandle);
				b->scl_gpio_pin = gpin;
			}
			gnode = NAMI_FDT_NODE_INVALID;
			if (nami_fdt_get_gpio(n, "gpio_sda", 0u, &gnode, &gpin, &gflags) &&
			    gnode != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_u32(gnode, "phandle", &b->sda_gpio_phandle);
				b->sda_gpio_pin = gpin;
			}

			if (b->phandle != 0u) {
				(void)nami_i2c_register_provider(&exynos_hsi2c_prov_ops, b, b->phandle);
			}
		}
	}

	bool have_board_i2c = false;
	if (count == 0u) {
		static const char *const board_keys[] = { "haptic_i2c", "chg_i2c", "nfc_i2c" };
		for (size_t i = 0; i < sizeof(board_keys) / sizeof(board_keys[0]); i++) {
			uint64_t pa = 0ULL;
			if (nami_board_prop_u64(board_keys[i], &pa) && pa != 0ULL) {
				have_board_i2c = true;
				break;
			}
		}
	}
	if (count == 0u && !have_board_i2c) {
		return;
	}

	(void)nami_i2c_register(&exynos_hsi2c_ops);
	printf("NAMI EXYNOS HSI2C: registered %u FDT bus(es) + PA fallback (lazy MMIO)\n", count);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-hsi2c", exynos_hsi2c_init_early);
#endif /* KERNEL */
