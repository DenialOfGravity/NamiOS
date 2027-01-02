#!/usr/bin/env python3
"""Host unit tests for SYS-78 Track 1: Exynos5/GS201 HSI2C, MAX77759, DECON0, and shim UFS."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
HSI2C_SRC = REPO / "kexts/soc/exynos/ExynosSoC/src/exynos_hsi2c.c"
EXYNOS_SOC_TOML = REPO / "kexts/soc/exynos/ExynosSoC/kext.toml"
MAX77759_SRC = REPO / "kexts/periph/pmic/NamiPMICMax77759/src/nami_max77759.c"
DECON_SRC = REPO / "kexts/soc/exynos/ExynosDisplayDECON/src/exynos_decon.c"
SHIM_UFS_SRC = REPO / "shim/ufs.c"
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"


def _cc() -> str:
    for c in ("clang", "cc", "gcc"):
        p = shutil.which(c)
        if p:
            return p
    raise RuntimeError("No host C compiler found")


class TestSys78ExynosHsi2c(unittest.TestCase):
    def test_hsi2c_register_protocol_and_safety(self) -> None:
        """Compile exynos_hsi2c.c + nami_bus.c on host and verify USI, timing, TX/RX, NACK, and timeouts."""
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_bus.h"

/* Include exynos_hsi2c.c directly so static helpers & ops tables are testable under ASan/UBSan. */
#include "exynos_hsi2c.c"

struct fake_hsi2c {
	uint32_t regs[0x100 / 4];
	uint32_t sysreg[0x100 / 4];
	uint32_t cmu[0x3000 / 4];
	bool     stuck_sw_rst;
	bool     dead_bus;
	bool     force_nack;
	bool     force_timeout;
	uint8_t  last_tx[64];
	uint32_t last_tx_len;
	uint32_t last_addr;
	uint32_t last_auto_conf[4];
	uint32_t xfer_count;
	uint8_t  rx_queue[64];
	uint32_t rx_len;
	uint32_t rx_pos;
	uint32_t map_count;
	uint32_t delay_us_total;
};

static struct fake_hsi2c g_hw;
static const uintptr_t FAKE_HSI2C_VA  = 0x10000000u;
static const uintptr_t FAKE_SYSREG_VA = 0x20000000u;
static const uintptr_t FAKE_CMU_VA    = 0x30000000u;

static void
fake_reset(void)
{
	memset(&g_hw, 0, sizeof(g_hw));
	g_hw.regs[HSI2C_USI_CON / 4]  = HSI2C_USI_CON_RESET;
	g_hw.regs[HSI2C_USI_OPTION / 4] = HSI2C_USI_OPT_CLKSTOP_ON;
	g_hw.regs[HSI2C_FIFO_STAT / 4] = HSI2C_FIFO_TX_EMPTY | HSI2C_FIFO_RX_EMPTY;
	g_hw.sysreg[0x1c / 4] = 0x1u; /* initially UART mode, expect switch to 0x4 (I2C) */
}

uintptr_t
ehsi2c_test_map_mmio(uint64_t pa, size_t len)
{
	(void)len;
	g_hw.map_count++;
	if (pa == 0x10821000ULL) {
		return FAKE_SYSREG_VA;
	}
	return FAKE_HSI2C_VA;
}

void
ehsi2c_test_delay_us(uint32_t us)
{
	g_hw.delay_us_total += us;
}

uint32_t
ehsi2c_test_r32(uintptr_t base, uint32_t off)
{
	if (base == FAKE_CMU_VA) {
		assert(off < EXYNOS_CMU_MAP_SIZE && (off & 3u) == 0u);
		return g_hw.cmu[off / 4u];
	}
	assert(off < 0x100u && (off & 3u) == 0u);
	if (base == FAKE_SYSREG_VA) {
		return g_hw.sysreg[off / 4u];
	}
	if (g_hw.dead_bus) {
		return 0xffffffffu;
	}
	if (off == HSI2C_RX_DATA) {
		if (g_hw.rx_pos < g_hw.rx_len) {
			uint8_t b = g_hw.rx_queue[g_hw.rx_pos++];
			if (g_hw.rx_pos >= g_hw.rx_len) {
				g_hw.regs[HSI2C_FIFO_STAT / 4u] |= HSI2C_FIFO_RX_EMPTY;
			}
			return b;
		}
		return 0u;
	}
	return g_hw.regs[off / 4u];
}

void
ehsi2c_test_w32(uintptr_t base, uint32_t off, uint32_t v)
{
	if (base == FAKE_CMU_VA) {
		assert(off < EXYNOS_CMU_MAP_SIZE && (off & 3u) == 0u);
		g_hw.cmu[off / 4u] = v;
		return;
	}
	assert(off < 0x100u && (off & 3u) == 0u);
	if (base == FAKE_SYSREG_VA) {
		g_hw.sysreg[off / 4u] = v;
		return;
	}
	if (g_hw.dead_bus) {
		return;
	}
	if (off == HSI2C_CTL) {
		if (g_hw.stuck_sw_rst && ((g_hw.regs[off / 4u] | v) & HSI2C_CTL_SW_RST)) {
			g_hw.regs[off / 4u] = v | HSI2C_CTL_SW_RST;
		} else {
			g_hw.regs[off / 4u] = v;
		}
		return;
	}
	if (off == HSI2C_INT_STATUS) {
		g_hw.regs[off / 4u] &= ~v;
		return;
	}
	if (off == HSI2C_TX_DATA) {
		if (g_hw.last_tx_len < sizeof(g_hw.last_tx)) {
			g_hw.last_tx[g_hw.last_tx_len++] = (uint8_t)(v & 0xffu);
		}
		uint32_t want_len = g_hw.regs[HSI2C_AUTO_CONF / 4u] & HSI2C_AUTO_LEN_MASK;
		if (g_hw.last_tx_len >= want_len) {
			g_hw.regs[HSI2C_FIFO_STAT / 4u] |= HSI2C_FIFO_TX_EMPTY;
			if (!g_hw.force_timeout) {
				g_hw.regs[HSI2C_TRANS_STATUS / 4u] = HSI2C_TRANS_DONE;
				g_hw.regs[HSI2C_INT_STATUS / 4u] = HSI2C_INT_TRANS_DONE;
			}
		}
		return;
	}
	if (off == HSI2C_AUTO_CONF && (v & HSI2C_AUTO_MASTER_RUN)) {
		g_hw.regs[off / 4u] = v;
		if (g_hw.xfer_count < 4u) {
			g_hw.last_auto_conf[g_hw.xfer_count] = v;
		}
		g_hw.xfer_count++;
		g_hw.last_addr = (g_hw.regs[HSI2C_ADDR / 4u] >> 10) & 0x3ffu;
		if (g_hw.force_nack) {
			g_hw.regs[HSI2C_TRANS_STATUS / 4u] = HSI2C_MASTER_ST_NO_ACK;
			g_hw.regs[HSI2C_INT_STATUS / 4u] = HSI2C_INT_NO_DEV;
			return;
		}
		if (g_hw.force_timeout) {
			g_hw.regs[HSI2C_TRANS_STATUS / 4u] = HSI2C_TRANS_MASTER_BUSY;
			g_hw.regs[HSI2C_INT_STATUS / 4u] = 0u;
			return;
		}
		if (v & HSI2C_AUTO_READ_WRITE) {
			g_hw.rx_pos = 0u;
			g_hw.regs[HSI2C_FIFO_STAT / 4u] &= ~HSI2C_FIFO_RX_EMPTY;
			g_hw.regs[HSI2C_TRANS_STATUS / 4u] = HSI2C_TRANS_DONE;
			g_hw.regs[HSI2C_INT_STATUS / 4u] = HSI2C_INT_TRANS_DONE;
		} else {
			g_hw.last_tx_len = 0u;
			g_hw.regs[HSI2C_FIFO_STAT / 4u] &= ~HSI2C_FIFO_TX_FULL;
			g_hw.regs[HSI2C_TRANS_STATUS / 4u] = HSI2C_TRANS_MASTER_BUSY;
		}
		return;
	}
	g_hw.regs[off / 4u] = v;
}

int
main(void)
{
	/* 1. Timing calculation invariants across GS201 200 MHz and 24.576 MHz clocks. */
	struct exynos_hsi2c_timing tm;
	ehsi2c_compute_timing(200000000u, 400u, &tm);
	assert((tm.fs3 >> 16) == 1u);
	assert(((tm.fs2 >> 8) & 0xffu) == 125u);
	assert((tm.fs2 & 0xffu) == 125u);
	assert(tm.actual_khz == 400u);

	ehsi2c_compute_timing(200000000u, 100u, &tm);
	assert((tm.fs3 >> 16) == 7u);
	assert(tm.actual_khz == 100u);

	ehsi2c_compute_timing(24576000u, 400u, &tm);
	assert((tm.fs3 >> 16) == 0u);
	assert(tm.actual_khz >= 390u && tm.actual_khz <= 410u);

	/* 2. Lazy phandle registration -> zero MMIO until opened, then USI select + write_read. */
	nami_bus_reset_for_test();
	memset(ehsi2c_buses, 0, sizeof(ehsi2c_buses));
	fake_reset();

	struct exynos_hsi2c_bus *slot = &ehsi2c_buses[0];
	slot->used = true;
	slot->pa = 0x10970000ULL;
	slot->phandle = 0x28au;
	slot->usi_sysreg_pa = 0x10821000ULL;
	slot->usi_offset = 0x1cu;
	slot->src_clk_hz = 200000000u;
	slot->khz = 400u;
	slot->is_usi_v2 = true;

	assert(nami_i2c_register_provider(&exynos_hsi2c_prov_ops, slot, slot->phandle) == 0);
	assert(nami_i2c_register(&exynos_hsi2c_ops) == 0);
	assert(g_hw.map_count == 0u); /* AXI safety: zero MMIO at registration */

	nami_i2c_bus_t *bus = nami_i2c_open_by_phandle(0x28au, 400u, 0u);
	assert(bus != NULL);
	assert(nami_i2c_ready(bus));
	assert(nami_i2c_get_khz(bus) == 400u);
	assert((g_hw.sysreg[0x1c / 4u] & 0x7u) == EXYNOS_USI_MODE_I2C);
	assert((g_hw.regs[HSI2C_USI_CON / 4u] & HSI2C_USI_CON_RESET) == 0u);
	assert((g_hw.regs[HSI2C_USI_OPTION / 4u] & HSI2C_USI_OPT_CLKREQ_ON) != 0u);
	assert((g_hw.regs[HSI2C_USI_OPTION / 4u] & HSI2C_USI_OPT_CLKSTOP_ON) == 0u);

	/* Combined 2-message write-then-read (CS40L26 DEVID read style). */
	uint8_t tx[4] = { 0x00, 0x00, 0x00, 0x00 };
	uint8_t rx[4] = { 0 };
	g_hw.rx_queue[0] = 0x00; g_hw.rx_queue[1] = 0x04; g_hw.rx_queue[2] = 0x0a; g_hw.rx_queue[3] = 0x26;
	g_hw.rx_len = 4u;
	assert(nami_i2c_write_read(bus, 0x43u, tx, 4u, rx, 4u) == 0);
	assert(g_hw.last_addr == 0x43u);
	assert(g_hw.xfer_count == 2u);
	/* First message must NOT send STOP (repeated START); second message MUST send STOP + READ. */
	assert((g_hw.last_auto_conf[0] & HSI2C_AUTO_STOP_AFTER_TRANS) == 0u);
	assert((g_hw.last_auto_conf[0] & HSI2C_AUTO_READ_WRITE) == 0u);
	assert((g_hw.last_auto_conf[1] & HSI2C_AUTO_STOP_AFTER_TRANS) != 0u);
	assert((g_hw.last_auto_conf[1] & HSI2C_AUTO_READ_WRITE) != 0u);
	assert(rx[0] == 0x00 && rx[1] == 0x04 && rx[2] == 0x0a && rx[3] == 0x26);

	/* 3. NACK returns ENXIO cleanly. */
	g_hw.force_nack = true;
	uint8_t reg = 0x21u, out2[2] = { 0 };
	assert(nami_i2c_write_read(bus, 0x36u, &reg, 1u, out2, 2u) == ENXIO);
	g_hw.force_nack = false;

	/* 4. Hung transfer returns ETIMEDOUT cleanly (bounded wait). */
	g_hw.force_timeout = true;
	g_hw.delay_us_total = 0u;
	assert(nami_i2c_write_read(bus, 0x36u, &reg, 1u, out2, 2u) == ETIMEDOUT);
	assert(g_hw.delay_us_total >= EXYNOS_HSI2C_XFER_TIMEOUT_US);
	g_hw.force_timeout = false;

	/* 5. Clock-gated bus (SW_RST never clears) returns NULL on open and latches fail. */
	fake_reset();
	g_hw.stuck_sw_rst = true;
	nami_i2c_bus_t *gated = nami_i2c_open_by_fdt_pa(0x10d60000ULL, 400u, NAMI_I2C_OPEN_LATCH_FAIL);
	assert(gated == NULL);
	/* Even after clearing stuck_sw_rst, latch_fail stays latched. */
	g_hw.stuck_sw_rst = false;
	assert(nami_i2c_open_by_fdt_pa(0x10d60000ULL, 400u, NAMI_I2C_OPEN_LATCH_FAIL) == NULL);

	/* 6. Unpowered bus returning 0xffffffff fails cleanly with NULL. */
	fake_reset();
	g_hw.dead_bus = true;
	assert(nami_i2c_open_by_fdt_pa(0x10910000ULL, 400u, 0u) == NULL);

	/* 7. CMU USI8 / USI13 clock ungate helper clears USER mux bit4, sets div=/1, sets gate bits. */
	fake_reset();
	g_hw.cmu[CMU_PERIC0_USI8_MUX / 4u] = EXYNOS_CMU_USER_MUX_BIT;
	g_hw.cmu[CMU_PERIC0_USI8_DIV / 4u] = 0x7u;
	ehsi2c_ungate_cmu_usi(FAKE_CMU_VA,
	    CMU_PERIC0_USI8_MUX, CMU_PERIC0_USI8_DIV,
	    CMU_PERIC0_USI8_IPCLK, CMU_PERIC0_USI8_PCLK, CMU_PERIC0_USI8_RSTNSYNC);
	assert((g_hw.cmu[CMU_PERIC0_USI8_MUX / 4u] & EXYNOS_CMU_USER_MUX_BIT) == 0u);
	assert((g_hw.cmu[CMU_PERIC0_USI8_DIV / 4u] & EXYNOS_CMU_DIV_MASK) == 0u);
	assert((g_hw.cmu[CMU_PERIC0_USI8_IPCLK / 4u] & EXYNOS_CMU_GATE_ENABLE) == EXYNOS_CMU_GATE_ENABLE);
	assert((g_hw.cmu[CMU_PERIC0_USI8_PCLK / 4u] & EXYNOS_CMU_GATE_ENABLE) == EXYNOS_CMU_GATE_ENABLE);
	assert((g_hw.cmu[CMU_PERIC0_USI8_RSTNSYNC / 4u] & EXYNOS_CMU_GATE_ENABLE) == EXYNOS_CMU_GATE_ENABLE);

	printf("EXYNOS_HSI2C_TEST_OK\n");
	return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys78-hsi2c-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            exe = p / "h"
            cmd = [
                _cc(),
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                f"-I{CORE_DIR}",
                f"-I{HSI2C_SRC.parent}",
                str(p / "h.c"),
                str(CORE_DIR / "nami_bus.c"),
                "-o",
                str(exe),
            ]
            subprocess.run(cmd, check=True)
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("EXYNOS_HSI2C_TEST_OK", r.stdout)

    def test_track1_contracts(self) -> None:
        """Verify ExynosSoC manifest, MAX77759 temp/fallback, DECON0 autorefresh, and shim UFS guards."""
        toml = EXYNOS_SOC_TOML.read_text(encoding="utf-8")
        self.assertIn('"nami_i2c_ops"', toml)
        self.assertIn('"src/exynos_hsi2c.c"', toml)

        m77 = MAX77759_SRC.read_text(encoding="utf-8")
        self.assertIn("* 100 / 256", m77)
        self.assertIn("m77.last_temp_c10 = 2500", m77)
        self.assertIn("gpio-bb fallback", m77)
        self.assertIn("nami_i2c_open_by_phandle", m77)

        decon = DECON_SRC.read_text(encoding="utf-8")
        self.assertIn("DECON_HW_SW_TRIG_CONTROL", decon)
        self.assertIn("DECON_SHADOW_UPDATE_REQ", decon)
        self.assertIn("active ? (1u << 31) : 0u", decon)

        ufs = SHIM_UFS_SRC.read_text(encoding="utf-8")
        self.assertIn("UIC_DME_HIBER_EXIT", ufs)
        self.assertIn("EXYNOS_VS_UTRL_NEXUS_TYPE", ufs)
        self.assertIn("is_exynos ? 1u : ~1u", ufs)
        self.assertIn("#ifdef SHIM_NO_UFS_WRITE", ufs)


if __name__ == "__main__":
    unittest.main()
