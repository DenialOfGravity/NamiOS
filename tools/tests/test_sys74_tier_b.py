#!/usr/bin/env python3
"""
tools/tests/test_sys74_tier_b.py — Host unit & integration tests for SYS-74:
KPI v2 Tier B: multi-instance phandle-routed providers and NAMI_BUILD_ID_KIND_ABI_HASH = 2.

Covers:
  1. Part 1 — Multi-instance phandle-routed providers (C11 execution + C++20 headers):
       - NAMI_ABI_COPY_SLOTS == 32u shorter-table adoption capacity (24 distinct shorter
         tables adopted at one call site, 33rd fails closed).
       - Overlapping pins/handles/addresses/rails routed by (void *ctx, fdt_phandle)
         across GPIO, I2C, SPI, UART, VREG, PMIC, IOMMU, clk, pd, mbox, and phy.
       - Legacy stateless `nami_<subsys>_register(ops)` default-provider (`ctx=NULL,
         phandle=0`) adapters continue to work unchanged alongside phandle providers.
  2. Part 2 — NAMI_BUILD_ID_KIND_ABI_HASH = 2:
       - Pure-C11 early-boot validator (`core/nami_kext_build_id.h`): SHA-256 parity
         with Python `hashlib.sha256`, `kind=1` UUID accept/reject, `kind=2` ABI_HASH
         accept across LC_UUID change, reject on layout change, reject on missing type,
         reject on unstamped kernel table, and RO-section scanning.
       - End-to-end ARM64 Mach-O `.kext` cross-compilation (`mk-nami-kext.py`) +
         DWARF layout hashing (`nami_abi_hash.py`) + prelinking (`nami-kext-link.py`) +
         `mkimage.collect_and_verify_kexts()`:
           * `kind=2` survives an unrelated base-kernel rebuild (`LC_UUID` changes and
             an unreferenced struct changes).
           * `kind=2` rejects when a referenced struct layout changes (field added/shifted).
           * `kind=2` rejects when the target kernel lacks a stamped `__nami_kabi` table.
           * `kind=1` (`LC_UUID`) backwards compatibility and safe `auto` fallback.
"""
from __future__ import annotations

import hashlib
import importlib.util
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"

UUID_A = "11111111-2222-3333-4444-555555555555"
UUID_B = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
mk = _load("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
nah = _load("nami_abi_hash", TOOLS_DIR / "nami_abi_hash.py")
mkimg = _load("mkimage_sys74", TOOLS_DIR / "agent" / "mkimage.py")

CORE_BROKER_SOURCES = [
    CORE_DIR / "nami_bus.c",
    CORE_DIR / "nami_pmic.c",
    CORE_DIR / "nami_iommu.c",
    CORE_DIR / "nami_clk.c",
    CORE_DIR / "nami_pd.c",
    CORE_DIR / "nami_mbox.c",
    CORE_DIR / "nami_phy.c",
]

C_PART1_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_pmic.h"
#include "nami_iommu.h"
#include "nami_clk.h"
#include "nami_pd.h"
#include "nami_mbox.h"
#include "nami_phy.h"

_Static_assert(NAMI_ABI_COPY_SLOTS == 32u, "NAMI_ABI_COPY_SLOTS must be raised to 32");

/* ---- 1. Test 32-slot NAMI_ABI_ADOPT pool ---- */
struct demo_grow_ops {
	NAMI_ABI_HEADER;
	uint64_t tag;
	uint64_t extra;
};

static const struct demo_grow_ops *
adopt_demo_site(const struct demo_grow_ops *ops)
{
	return NAMI_ABI_ADOPT("demo_grow_ops", ops, 1u);
}

static void
test_copy_slots_32(void)
{
	const struct demo_grow_ops *ptrs[32];
	for (uint32_t i = 0; i < 32u; i++) {
		struct demo_grow_ops s = {
			.abi_version = 1u,
			.struct_size = (uint32_t)offsetof(struct demo_grow_ops, extra),
			.tag = 0x1000ULL + i,
			.extra = 0xdeadbeefULL,
		};
		const struct demo_grow_ops *got = adopt_demo_site(&s);
		assert(got != NULL);
		assert(got->tag == 0x1000ULL + i);
		assert(got->extra == 0ULL);
		ptrs[i] = got;
	}
	/* Re-adopting an identical shorter table reuses its slot cleanly. */
	struct demo_grow_ops dup = {
		.abi_version = 1u,
		.struct_size = (uint32_t)offsetof(struct demo_grow_ops, extra),
		.tag = 0x1005ULL,
		.extra = 0x1234ULL,
	};
	assert(adopt_demo_site(&dup) == ptrs[5]);

	/* 33rd distinct shorter table fails closed (slots-full). */
	struct demo_grow_ops overflow = {
		.abi_version = 1u,
		.struct_size = (uint32_t)offsetof(struct demo_grow_ops, extra),
		.tag = 0x9999ULL,
		.extra = 0ULL,
	};
	assert(adopt_demo_site(&overflow) == NULL);
}

/* ---- 2. Multi-bank GPIO (7 phandle banks + legacy singleton) ---- */
struct gpio_bank_ctx {
	uint32_t bank_id;
	int      pins[8];
};

static bool gb_ready(void *ctx) { (void)ctx; return true; }
static int gb_cfg(void *ctx, uint32_t pin, uint32_t dir, uint32_t pull, uint32_t drv, uint32_t fn) {
	(void)ctx; (void)dir; (void)pull; (void)drv; (void)fn;
	return pin < 8u ? 0 : EINVAL;
}
static int gb_read(void *ctx, uint32_t pin) {
	struct gpio_bank_ctx *b = (struct gpio_bank_ctx *)ctx;
	return pin < 8u ? b->pins[pin] : -EINVAL;
}
static int gb_write(void *ctx, uint32_t pin, int val) {
	struct gpio_bank_ctx *b = (struct gpio_bank_ctx *)ctx;
	if (pin >= 8u) return EINVAL;
	b->pins[pin] = val;
	return 0;
}

static int g_legacy_gpio_pins[8];
static bool lg_ready(void *ctx) { assert(ctx == NULL); return true; }
static int lg_cfg(void *ctx, uint32_t pin, uint32_t d, uint32_t p, uint32_t m, uint32_t f) {
	assert(ctx == NULL); (void)pin; (void)d; (void)p; (void)m; (void)f; return 0;
}
static int lg_read(void *ctx, uint32_t pin) { assert(ctx == NULL); return g_legacy_gpio_pins[pin]; }
static int lg_write(void *ctx, uint32_t pin, int v) { assert(ctx == NULL); g_legacy_gpio_pins[pin] = v; return 0; }

static void
test_gpio_multi_instance(void)
{
	nami_bus_reset_for_test();
	static struct gpio_bank_ctx banks[7];
	static const struct nami_gpio_ops bank_ops = {
		NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
		.name   = "exynos-pinctrl",
		.ready  = gb_ready,
		.config = gb_cfg,
		.read   = gb_read,
		.write  = gb_write,
	};
	for (uint32_t i = 0; i < 7u; i++) {
		memset(&banks[i], 0, sizeof(banks[i]));
		banks[i].bank_id = i;
		assert(nami_gpio_register_provider(&bank_ops, &banks[i], 0x1001u + i) == 0);
	}
	/* Overlapping pin 2 across all 7 banks carries independent state. */
	for (uint32_t i = 0; i < 7u; i++) {
		nami_gpio_ctrl_t *c = nami_gpio_find_by_phandle(0x1001u + i);
		assert(c != NULL);
		assert(nami_gpio_ctrl_write(c, 2u, (int)(10 + i)) == 0);
	}
	for (uint32_t i = 0; i < 7u; i++) {
		nami_gpio_ctrl_t *c = nami_gpio_find_by_phandle(0x1001u + i);
		assert(nami_gpio_ctrl_read(c, 2u) == (int)(10 + i));
		assert(banks[i].pins[2] == (int)(10 + i));
	}

	/* Legacy singleton registers as default (ctx=NULL, phandle=0) without breaking phandle banks. */
	static const struct nami_gpio_ops legacy_ops = {
		NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
		.name   = "legacy-tlmm",
		.ready  = lg_ready,
		.config = lg_cfg,
		.read   = lg_read,
		.write  = lg_write,
	};
	memset(g_legacy_gpio_pins, 0, sizeof(g_legacy_gpio_pins));
	assert(nami_gpio_register(&legacy_ops) == 0);
	assert(nami_gpio_write(2u, 99) == 0);
	assert(nami_gpio_read(2u) == 99);
	assert(nami_gpio_ctrl_read(nami_gpio_find_by_phandle(0u), 2u) == 99);
	assert(nami_gpio_ctrl_read(nami_gpio_find_by_phandle(0x1003u), 2u) == 12);
}

/* ---- 3. Multi-instance I2C / SPI / UART / VREG + legacy adapters ---- */
struct i2c_ctx {
	uint32_t id;
	uint32_t khz;
	uint16_t last_addr;
	uint8_t  last_tx;
	uint32_t xfers;
	bool     closed;
};
static void *mi2c_open(void *ctx, uint64_t pa, uint32_t khz, uint32_t flags) {
	struct i2c_ctx *c = (struct i2c_ctx *)ctx;
	if (pa != 0ULL) return NULL;
	(void)flags;
	c->khz = khz;
	c->closed = false;
	return c;
}
static void mi2c_close(void *ctx, void *bus) { (void)bus; ((struct i2c_ctx *)ctx)->closed = true; }
static int mi2c_xfer(void *ctx, void *bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs) {
	struct i2c_ctx *c = (struct i2c_ctx *)ctx;
	assert(ctx == bus);
	c->last_addr = addr;
	c->xfers++;
	if (nmsgs > 0 && !(msgs[0].flags & NAMI_I2C_M_RD)) c->last_tx = msgs[0].buf[0];
	return 0;
}
static uint32_t mi2c_get_khz(void *ctx, void *bus) { (void)bus; return ((struct i2c_ctx *)ctx)->khz; }
static bool deny_0xff(const uint8_t *tx, unsigned len) { return !(len > 0 && tx[0] == 0xffu); }

static uint32_t g_leg_i2c_xfers;
static void *li2c_open(uint64_t pa, uint32_t khz, uint32_t flags) {
	(void)khz; (void)flags;
	return pa == 0x880000ULL ? (void *)&g_leg_i2c_xfers : NULL;
}
static int li2c_xfer(void *bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs) {
	(void)addr; (void)msgs; (void)nmsgs;
	assert(bus == (void *)&g_leg_i2c_xfers);
	g_leg_i2c_xfers++;
	return 0;
}

struct spi_ctx { uint32_t id; uint32_t xfers; size_t max_b; };
static void *mspi_open(void *ctx, uint64_t pa, uint32_t cs, uint32_t hz, uint32_t fl) {
	if (pa != 0ULL) return NULL;
	(void)cs; (void)hz; (void)fl;
	return ctx;
}
static int mspi_xfer(void *ctx, void *bus, const void *tx, void *rx, size_t len, uint32_t fl) {
	struct spi_ctx *s = (struct spi_ctx *)ctx;
	assert(ctx == bus); (void)tx; (void)fl;
	if (rx) memset(rx, (int)(0xA0u + s->id), len);
	s->xfers++;
	return 0;
}
static size_t mspi_max(void *ctx, void *bus) { (void)bus; return ((struct spi_ctx *)ctx)->max_b; }

static uint32_t g_leg_spi_xfers;
static void *lspi_open(uint64_t pa, uint32_t cs, uint32_t hz, uint32_t fl) {
	(void)cs; (void)hz; (void)fl;
	return pa == 0x990000ULL ? (void *)&g_leg_spi_xfers : NULL;
}
static int lspi_xfer(void *bus, const void *tx, void *rx, size_t len, uint32_t fl) {
	(void)tx; (void)rx; (void)len; (void)fl;
	assert(bus == (void *)&g_leg_spi_xfers);
	g_leg_spi_xfers++;
	return 0;
}

struct uart_ctx { uint32_t id; uint32_t baud; uint8_t last_tx; bool shut; };
static void *muart_open(void *ctx, uint64_t pa, uint32_t baud, uint32_t fl) {
	struct uart_ctx *u = (struct uart_ctx *)ctx;
	if (pa != 0ULL) return NULL;
	(void)fl;
	u->baud = baud;
	u->shut = false;
	return u;
}
static void muart_shut(void *ctx, void *p) { (void)p; ((struct uart_ctx *)ctx)->shut = true; }
static int muart_rd(void *ctx, void *p, uint8_t *buf, size_t cap, size_t *out_n, uint32_t t, uint32_t fl) {
	struct uart_ctx *u = (struct uart_ctx *)ctx;
	assert(ctx == p); (void)t; (void)fl;
	buf[0] = (uint8_t)(0x50u + u->id);
	*out_n = cap > 0 ? 1u : 0u;
	return 0;
}
static int muart_wr(void *ctx, void *p, const uint8_t *buf, size_t len) {
	struct uart_ctx *u = (struct uart_ctx *)ctx;
	assert(ctx == p); (void)len;
	u->last_tx = buf[0];
	return 0;
}
static uint32_t muart_get_baud(void *ctx, void *p) { (void)p; return ((struct uart_ctx *)ctx)->baud; }

struct vreg_ctx { uint32_t id; uint32_t mv; bool on; };
static int mvreg_en(void *ctx, const char *name, uint32_t mv) {
	struct vreg_ctx *v = (struct vreg_ctx *)ctx;
	(void)name;
	v->mv = mv; v->on = true;
	return 0;
}
static int mvreg_dis(void *ctx, const char *name) {
	struct vreg_ctx *v = (struct vreg_ctx *)ctx;
	(void)name;
	v->on = false;
	return 0;
}
static uint32_t g_leg_vreg_mv;
static int lvreg_en(const char *name, uint32_t mv) { (void)name; g_leg_vreg_mv = mv; return 0; }
static int lvreg_dis(const char *name) { (void)name; g_leg_vreg_mv = 0; return 0; }

static void
test_bus_multi_instance(void)
{
	nami_bus_reset_for_test();

	/* I2C */
	struct i2c_ctx ic0 = { .id = 0 }, ic1 = { .id = 1 };
	static const struct nami_i2c_provider_ops i2c_pops = {
		NAMI_OPS_INIT(NAMI_I2C_PROVIDER_OPS_ABI_VERSION, struct nami_i2c_provider_ops),
		.name = "usi-i2c", .open = mi2c_open, .close = mi2c_close,
		.xfer = mi2c_xfer, .get_khz = mi2c_get_khz,
	};
	static const struct nami_i2c_ops leg_i2c = {
		NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
		.name = "legacy-geni-i2c", .open_by_fdt_pa = li2c_open, .xfer = li2c_xfer,
	};
	assert(nami_i2c_register_provider(&i2c_pops, &ic0, 0x2001u) == 0);
	assert(nami_i2c_register_provider(&i2c_pops, &ic1, 0x2002u) == 0);
	assert(nami_i2c_register(&leg_i2c) == 0);

	nami_i2c_bus_t *b0 = nami_i2c_open_by_phandle(0x2001u, 400u, 0u);
	nami_i2c_bus_t *b1 = nami_i2c_open_by_phandle(0x2002u, 1000u, 0u);
	nami_i2c_bus_t *bl = nami_i2c_open_by_fdt_pa(0x880000ULL, 100u, 0u);
	assert(b0 != NULL && b1 != NULL && b0 != b1 && bl != NULL);
	assert(nami_i2c_get_khz(b0) == 400u && nami_i2c_get_khz(b1) == 1000u);

	/* Overlapping slave address 0x50 routed independently + phandle-scoped TX filter */
	assert(nami_i2c_set_tx_filter(b0, 0x50u, deny_0xff) == 0);
	uint8_t bad_b = 0xffu, ok_b0 = 0x11u, ok_b1 = 0xffu;
	assert(nami_i2c_write_read(b0, 0x50u, &bad_b, 1u, NULL, 0u) == EPERM);
	assert(nami_i2c_write_read(b1, 0x50u, &ok_b1, 1u, NULL, 0u) == 0);
	assert(nami_i2c_write_read(b0, 0x50u, &ok_b0, 1u, NULL, 0u) == 0);
	assert(nami_i2c_write_read(bl, 0x50u, &ok_b0, 1u, NULL, 0u) == 0);
	assert(ic0.xfers == 1u && ic0.last_tx == 0x11u);
	assert(ic1.xfers == 1u && ic1.last_tx == 0xffu);
	assert(g_leg_i2c_xfers == 1u);
	nami_i2c_close(b0); nami_i2c_close(b1); nami_i2c_close(bl);
	assert(ic0.closed && ic1.closed);

	/* SPI */
	struct spi_ctx sc0 = { .id = 0, .max_b = 256u }, sc1 = { .id = 1, .max_b = 4096u };
	static const struct nami_spi_provider_ops spi_pops = {
		NAMI_OPS_INIT(NAMI_SPI_PROVIDER_OPS_ABI_VERSION, struct nami_spi_provider_ops),
		.name = "usi-spi", .open = mspi_open, .xfer = mspi_xfer, .max_xfer_bytes = mspi_max,
	};
	static const struct nami_spi_ops leg_spi = {
		NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
		.name = "legacy-geni-spi", .open_by_fdt_pa = lspi_open, .xfer = lspi_xfer,
	};
	assert(nami_spi_register_provider(&spi_pops, &sc0, 0x3001u) == 0);
	assert(nami_spi_register_provider(&spi_pops, &sc1, 0x3002u) == 0);
	assert(nami_spi_register(&leg_spi) == 0);
	nami_spi_bus_t *sb0 = nami_spi_open_by_phandle(0x3001u, 0u, 1000000u, 0u);
	nami_spi_bus_t *sb1 = nami_spi_open_by_phandle(0x3002u, 0u, 1000000u, 0u);
	nami_spi_bus_t *sbl = nami_spi_open_by_fdt_pa(0x990000ULL, 0u, 1000000u, 0u);
	assert(sb0 && sb1 && sbl);
	uint8_t rx0[2] = {0}, rx1[2] = {0};
	assert(nami_spi_xfer(sb0, NULL, rx0, 2u, 0u) == 0 && rx0[0] == 0xA0u);
	assert(nami_spi_xfer(sb1, NULL, rx1, 2u, 0u) == 0 && rx1[0] == 0xA1u);
	assert(nami_spi_xfer(sbl, rx0, NULL, 2u, 0u) == 0 && g_leg_spi_xfers == 1u);
	assert(nami_spi_max_xfer_bytes(sb0) == 256u && nami_spi_max_xfer_bytes(sb1) == 4096u);
	nami_spi_close(sb0); nami_spi_close(sb1); nami_spi_close(sbl);

	/* UART */
	struct uart_ctx uc0 = { .id = 0 }, uc1 = { .id = 1 };
	static const struct nami_uart_provider_ops uart_pops = {
		NAMI_OPS_INIT(NAMI_UART_PROVIDER_OPS_ABI_VERSION, struct nami_uart_provider_ops),
		.name = "usi-uart", .open = muart_open, .shutdown = muart_shut,
		.read = muart_rd, .write = muart_wr, .get_baud = muart_get_baud,
	};
	assert(nami_uart_register_provider(&uart_pops, &uc0, 0x4001u) == 0);
	assert(nami_uart_register_provider(&uart_pops, &uc1, 0x4002u) == 0);
	nami_uart_port_t *up0 = nami_uart_open_by_phandle(0x4001u, 115200u, 0u);
	nami_uart_port_t *up1 = nami_uart_open_by_phandle(0x4002u, 3000000u, 0u);
	assert(up0 && up1 && nami_uart_get_baud(up0) == 115200u && nami_uart_get_baud(up1) == 3000000u);
	uint8_t urx0 = 0, urx1 = 0, utx0 = 0x22u, utx1 = 0x33u;
	size_t n0 = 0, n1 = 0;
	assert(nami_uart_read(up0, &urx0, 1u, &n0, 10u, 0u) == 0 && urx0 == 0x50u);
	assert(nami_uart_read(up1, &urx1, 1u, &n1, 10u, 0u) == 0 && urx1 == 0x51u);
	assert(nami_uart_write(up0, &utx0, 1u) == 0 && uc0.last_tx == 0x22u);
	assert(nami_uart_write(up1, &utx1, 1u) == 0 && uc1.last_tx == 0x33u);
	nami_uart_shutdown(up0);
	assert(uc0.shut && !uc1.shut);
	nami_uart_close(up0); nami_uart_close(up1);

	/* VREG (overlapping rail "ldo1" across 2 phandle PMICs + legacy default) */
	struct vreg_ctx vc0 = { .id = 0 }, vc1 = { .id = 1 };
	static const struct nami_vreg_provider_ops vreg_pops = {
		NAMI_OPS_INIT(NAMI_VREG_PROVIDER_OPS_ABI_VERSION, struct nami_vreg_provider_ops),
		.name = "pmic-vreg", .enable = mvreg_en, .disable = mvreg_dis,
	};
	static const struct nami_vreg_ops leg_vreg = {
		NAMI_OPS_INIT(NAMI_VREG_OPS_ABI_VERSION, struct nami_vreg_ops),
		.name = "legacy-rpmh-vreg", .enable = lvreg_en, .disable = lvreg_dis,
	};
	assert(nami_vreg_register_provider(&vreg_pops, &vc0, 0x5001u) == 0);
	assert(nami_vreg_register_provider(&vreg_pops, &vc1, 0x5002u) == 0);
	assert(nami_vreg_register(&leg_vreg) == 0);
	assert(nami_vreg_enable_by_phandle(0x5001u, "ldo1", 1800u) == 0);
	assert(nami_vreg_enable_by_phandle(0x5002u, "ldo1", 3300u) == 0);
	assert(nami_vreg_enable("ldo1", 1200u) == 0);
	assert(vc0.on && vc0.mv == 1800u);
	assert(vc1.on && vc1.mv == 3300u);
	assert(g_leg_vreg_mv == 1200u);
	assert(nami_vreg_disable_by_phandle(0x5001u, "ldo1") == 0 && !vc0.on && vc1.on);
	assert(nami_vreg_disable("ldo1") == 0 && g_leg_vreg_mv == 0u);
}

/* ---- 4. Multi-instance PMIC + legacy singleton ---- */
struct pmic_ctx { uint32_t id; uint8_t regs[16]; uint8_t reboot; };
static int mpmic_read(void *ctx, unsigned sid, unsigned addr, uint8_t *out) {
	struct pmic_ctx *p = (struct pmic_ctx *)ctx;
	(void)sid;
	*out = p->regs[addr & 0xfu];
	return 0;
}
static int mpmic_write(void *ctx, unsigned sid, unsigned addr, uint8_t val) {
	struct pmic_ctx *p = (struct pmic_ctx *)ctx;
	(void)sid;
	p->regs[addr & 0xfu] = val;
	return 0;
}
static int mpmic_reboot(void *ctx, uint8_t r) { ((struct pmic_ctx *)ctx)->reboot = r; return 0; }

static uint8_t g_leg_pmic_val;
static int lpmic_read(unsigned sid, unsigned addr, uint8_t *out) { (void)sid; (void)addr; *out = g_leg_pmic_val; return 0; }
static int lpmic_write(unsigned sid, unsigned addr, uint8_t v) { (void)sid; (void)addr; g_leg_pmic_val = v; return 0; }

static void
test_pmic_multi_instance(void)
{
	nami_pmic_reset_for_test();
	assert(nami_pmic_default() == NULL);
	assert(nami_pmic_read(0, 0, NULL) == -1);

	struct pmic_ctx pc0 = { .id = 0 }, pc1 = { .id = 1 };
	static const struct nami_pmic_provider_ops pmic_pops = {
		NAMI_OPS_INIT(NAMI_PMIC_PROVIDER_OPS_ABI_VERSION, struct nami_pmic_provider_ops),
		.name = "s2mpg10", .read = mpmic_read, .write = mpmic_write,
		.set_reboot_reason = mpmic_reboot,
	};
	assert(nami_pmic_register_provider(&pmic_pops, &pc0, 0x6001u) == 0);
	assert(nami_pmic_register_provider(&pmic_pops, &pc1, 0x6002u) == 0);
	nami_pmic_dev_t *d0 = nami_pmic_find_by_phandle(0x6001u);
	nami_pmic_dev_t *d1 = nami_pmic_find_by_phandle(0x6002u);
	assert(d0 && d1 && d0 != d1);
	assert(nami_pmic_dev_write(d0, 0u, 0x05u, 0x42u) == 0);
	assert(nami_pmic_dev_write(d1, 0u, 0x05u, 0x77u) == 0);
	uint8_t v0 = 0, v1 = 0, vl = 0;
	assert(nami_pmic_dev_read(d0, 0u, 0x05u, &v0) == 0 && v0 == 0x42u);
	assert(nami_pmic_dev_read(d1, 0u, 0x05u, &v1) == 0 && v1 == 0x77u);
	assert(nami_pmic_dev_set_reboot_reason(d1, 0x09u) == 0 && pc1.reboot == 0x09u && pc0.reboot == 0u);

	/* Legacy singleton registers as default (ctx=NULL, phandle=0) without breaking phandle PMICs. */
	static const struct nami_pmic_ops leg_pmic = {
		NAMI_OPS_INIT(NAMI_PMIC_OPS_ABI_VERSION, struct nami_pmic_ops),
		.read = lpmic_read, .write = lpmic_write,
	};
	assert(nami_pmic_register(&leg_pmic) == 0);
	assert(nami_pmic_write(0u, 0x05u, 0x99u) == 0);
	assert(nami_pmic_read(0u, 0x05u, &vl) == 0 && vl == 0x99u);
	assert(nami_pmic_find_by_phandle(0u) == nami_pmic_default());
	assert(nami_pmic_dev_read(d0, 0u, 0x05u, &v0) == 0 && v0 == 0x42u);
}

/* ---- 5. Multi-instance IOMMU, clk, pd, mbox, phy via unified register_provider + legacy register ---- */
struct tag_ctx { uint32_t id; uint32_t hits; };

static int tiommu_en(void *ctx) { ((struct tag_ctx *)ctx)->hits++; return 0; }
static int tiommu_leg_en(void *ctx) { assert(ctx == NULL); return 0; }

static void *tclk_get(void *ctx, uint32_t id, const char *n) { (void)id; (void)n; return ctx ? ctx : (void *)0x1; }
static int tclk_en(void *ctx, void *p) { if (ctx) ((struct tag_ctx *)ctx)->hits++; else assert(p == (void *)0x1); return 0; }

static void *tpd_get(void *ctx, uint32_t id, const char *n) { (void)id; (void)n; return ctx ? ctx : (void *)0x2; }
static int tpd_on(void *ctx, void *p) { if (ctx) ((struct tag_ctx *)ctx)->hits++; else assert(p == (void *)0x2); return 0; }

static void *tmbox_open(void *ctx, uint32_t c, uint32_t s, const char *n, nami_mbox_rx_fn_t cb, void *arg) {
	(void)c; (void)s; (void)n; (void)cb; (void)arg;
	return ctx ? ctx : (void *)0x3;
}
static int tmbox_send(void *ctx, void *p, const void *m, size_t l, uint32_t t) {
	(void)m; (void)l; (void)t;
	if (ctx) ((struct tag_ctx *)ctx)->hits++; else assert(p == (void *)0x3);
	return 0;
}

static void *tphy_get(void *ctx, uint32_t id, const char *n) { (void)id; (void)n; return ctx ? ctx : (void *)0x4; }
static int tphy_on(void *ctx, void *p) { if (ctx) ((struct tag_ctx *)ctx)->hits++; else assert(p == (void *)0x4); return 0; }

static void
test_soc_brokers_multi_instance(void)
{
	/* IOMMU */
	nami_iommu_reset_for_test();
	struct tag_ctx im0 = { .id = 0 }, im1 = { .id = 1 };
	static const struct nami_iommu_ops im_ops = {
		NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
		.name = "sysmmu", .enable = tiommu_en,
	};
	static const struct nami_iommu_ops im_leg = {
		NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
		.name = "legacy-smmu", .enable = tiommu_leg_en,
	};
	assert(nami_iommu_register_provider(&im_ops, &im0, 0x7001u) == 0);
	assert(nami_iommu_register_provider(&im_ops, &im1, 0x7002u) == 0);
	assert(nami_iommu_register(&im_leg) == 0);
	assert(nami_iommu_enable(nami_iommu_find_by_phandle(0x7001u)) == 0 && im0.hits == 1u && im1.hits == 0u);
	assert(nami_iommu_enable(nami_iommu_find_by_phandle(0x7002u)) == 0 && im1.hits == 1u);
	assert(nami_iommu_enable(nami_iommu_find_by_phandle(0u)) == 0);

	/* clk */
	nami_clk_reset_for_test();
	struct tag_ctx ck0 = { .id = 0 }, ck1 = { .id = 1 };
	static const struct nami_clk_ops ck_ops = {
		NAMI_OPS_INIT(NAMI_CLK_OPS_ABI_VERSION, struct nami_clk_ops),
		.name = "cmu", .get = tclk_get, .enable = tclk_en,
	};
	assert(nami_clk_register_provider(&ck_ops, &ck0, 0x8001u) == 0);
	assert(nami_clk_register_provider(&ck_ops, &ck1, 0x8002u) == 0);
	assert(nami_clk_register(&ck_ops) == 0);
	nami_clk_t *c0 = nami_clk_get(0x8001u, 0u);
	nami_clk_t *c1 = nami_clk_get(0x8002u, 0u);
	nami_clk_t *cl = nami_clk_get(0u, 0u);
	assert(c0 && c1 && cl);
	assert(nami_clk_enable(c0) == 0 && ck0.hits == 1u && ck1.hits == 0u);
	assert(nami_clk_enable(c1) == 0 && ck1.hits == 1u);
	assert(nami_clk_enable(cl) == 0 && ck0.hits == 1u && ck1.hits == 1u);

	/* pd */
	nami_pd_reset_for_test();
	struct tag_ctx pd0 = { .id = 0 }, pd1 = { .id = 1 };
	static const struct nami_pd_ops pd_ops = {
		NAMI_OPS_INIT(NAMI_PD_OPS_ABI_VERSION, struct nami_pd_ops),
		.name = "exynos-pd", .get = tpd_get, .power_on = tpd_on,
	};
	assert(nami_pd_register_provider(&pd_ops, &pd0, 0x9001u) == 0);
	assert(nami_pd_register_provider(&pd_ops, &pd1, 0x9002u) == 0);
	assert(nami_pd_register(&pd_ops) == 0);
	assert(nami_pd_power_on(nami_pd_get(0x9001u, 0u)) == 0 && pd0.hits == 1u && pd1.hits == 0u);
	assert(nami_pd_power_on(nami_pd_get(0x9002u, 0u)) == 0 && pd1.hits == 1u);
	assert(nami_pd_power_on(nami_pd_get(0u, 0u)) == 0);

	/* mbox */
	nami_mbox_reset_for_test();
	struct tag_ctx mb0 = { .id = 0 }, mb1 = { .id = 1 };
	static const struct nami_mbox_ops mb_ops = {
		NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
		.name = "acpm-mbox", .open = tmbox_open, .send = tmbox_send,
	};
	assert(nami_mbox_register_provider(&mb_ops, &mb0, 0xA001u) == 0);
	assert(nami_mbox_register_provider(&mb_ops, &mb1, 0xA002u) == 0);
	assert(nami_mbox_register(&mb_ops) == 0);
	assert(nami_mbox_ring(nami_mbox_open(0xA001u, 1u, 0u, NULL, NULL)) == 0 && mb0.hits == 1u && mb1.hits == 0u);
	assert(nami_mbox_ring(nami_mbox_open(0xA002u, 1u, 0u, NULL, NULL)) == 0 && mb1.hits == 1u);
	assert(nami_mbox_ring(nami_mbox_open(0u, 1u, 0u, NULL, NULL)) == 0);

	/* phy */
	nami_phy_reset_for_test();
	struct tag_ctx ph0 = { .id = 0 }, ph1 = { .id = 1 };
	static const struct nami_phy_ops ph_ops = {
		NAMI_OPS_INIT(NAMI_PHY_OPS_ABI_VERSION, struct nami_phy_ops),
		.name = "exynos-phy", .get = tphy_get, .power_on = tphy_on,
	};
	assert(nami_phy_register_provider(&ph_ops, &ph0, 0xB001u) == 0);
	assert(nami_phy_register_provider(&ph_ops, &ph1, 0xB002u) == 0);
	assert(nami_phy_register(&ph_ops) == 0);
	assert(nami_phy_power_on(nami_phy_get(0xB001u, 0u)) == 0 && ph0.hits == 1u && ph1.hits == 0u);
	assert(nami_phy_power_on(nami_phy_get(0xB002u, 0u)) == 0 && ph1.hits == 1u);
	assert(nami_phy_power_on(nami_phy_get(0u, 0u)) == 0);
}

int
main(void)
{
	test_copy_slots_32();
	test_gpio_multi_instance();
	test_bus_multi_instance();
	test_pmic_multi_instance();
	test_soc_brokers_multi_instance();
	printf("SYS-74 PART 1 MULTI-INSTANCE C11 TESTS PASSED\n");
	return 0;
}
"""

C_BUILD_ID_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_kext.h"
#include "nami_kext_build_id.h"

int
main(void)
{
	/* 1. Verify SHA-256 vector ("abc") matches FIPS 180-4 */
	static const uint8_t want_abc[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
		0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
		0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
	};
	struct nami_sha256_ctx s;
	uint8_t out[32];
	nami_sha256_init(&s);
	nami_sha256_update(&s, (const uint8_t *)"abc", 3u);
	nami_sha256_final(&s, out);
	assert(memcmp(out, want_abc, 32u) == 0);

	/* 2. kind=1 UUID accept/reject */
	uint8_t uuid_a[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
	uint8_t uuid_b[16] = { 16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1 };
	struct nami_build_id_record rec1;
	memset(&rec1, 0, sizeof(rec1));
	memcpy(rec1.magic, NAMI_BUILD_ID_MAGIC, 8u);
	rec1.kind = NAMI_BUILD_ID_KIND_UUID;
	rec1.len = 16u;
	memcpy(rec1.value, uuid_a, 16u);

	const char *reason = NULL;
	assert(nami_kext_verify_build_id(&rec1, uuid_a, true, NULL, NULL, NULL, &reason));
	assert(!nami_kext_verify_build_id(&rec1, uuid_b, true, NULL, NULL, NULL, &reason));
	assert(reason != NULL && strcmp(reason, "uuid-mismatch") == 0);

	/* 3. kind=2 ABI_HASH matching Python compute_abi_hash & surviving LC_UUID change */
	struct nami_kernel_abi_header khdr = {
		.magic = { 'N', 'A', 'M', 'I', 'K', 'A', 'B', 'I' },
		.version = NAMI_KERNEL_ABI_VERSION,
		.count = 3u,
		.max_entries = 8u,
		.flags = 0u,
		.reserved = 0ULL,
	};
	struct nami_kernel_abi_entry kents[3] = {
		{ .type_id = 0x1000ULL, .layout_hash = { 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1 } },
		{ .type_id = 0x2000ULL, .layout_hash = { 2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2 } },
		{ .type_id = 0x3000ULL, .layout_hash = { 3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3 } },
	};
	struct {
		struct nami_abi_deps_header hdr;
		uint64_t type_ids[2];
	} deps = {
		.hdr = { .magic = { 'N','A','M','I','A','B','I','D' }, .version = 1u, .count = 2u },
		.type_ids = { 0x1000ULL, 0x3000ULL },
	};

	/* Expected 32-byte digest injected from Python compute_abi_hash([(0x1000, ...), (0x3000, ...)]) */
	static const uint8_t py_expected[32] = { EXPECTED_PY_HASH_BYTES };
	struct nami_build_id_record rec2;
	memset(&rec2, 0, sizeof(rec2));
	memcpy(rec2.magic, NAMI_BUILD_ID_MAGIC, 8u);
	rec2.kind = NAMI_BUILD_ID_KIND_ABI_HASH;
	rec2.len = 32u;
	memcpy(rec2.value, py_expected, 32u);

	/* Accepts under both uuid_a and uuid_b even when unrelated entry 0x2000 changes! */
	assert(nami_kext_verify_build_id(&rec2, uuid_a, true, &deps.hdr, &khdr, kents, &reason));
	kents[1].layout_hash[0] ^= 0xffu; /* unrelated type 0x2000 changed */
	assert(nami_kext_verify_build_id(&rec2, uuid_b, true, &deps.hdr, &khdr, kents, &reason));

	/* Rejects when referenced type 0x3000 changes layout! */
	kents[2].layout_hash[7] ^= 0x01u;
	assert(!nami_kext_verify_build_id(&rec2, uuid_b, true, &deps.hdr, &khdr, kents, &reason));
	assert(reason != NULL && strcmp(reason, "abi-hash-mismatch") == 0);
	kents[2].layout_hash[7] ^= 0x01u;

	/* Rejects when a referenced type is missing from kernel table */
	deps.type_ids[1] = 0x4000ULL;
	assert(!nami_kext_verify_build_id(&rec2, uuid_b, true, &deps.hdr, &khdr, kents, &reason));
	assert(reason != NULL && strcmp(reason, "abi-hash-missing-type") == 0);
	deps.type_ids[1] = 0x3000ULL;

	/* Rejects when kernel table is unstamped (count=0) */
	khdr.count = 0u;
	assert(!nami_kext_verify_build_id(&rec2, uuid_b, true, &deps.hdr, &khdr, kents, &reason));
	assert(reason != NULL && strcmp(reason, "abi-hash-no-table") == 0);
	khdr.count = 3u;

	/* 4. RO section scanning finds both NAMIBLD1 and NAMIABID */
	uint8_t ro_buf[256];
	memset(ro_buf, 0, sizeof(ro_buf));
	memcpy(ro_buf + 16, &rec2, sizeof(rec2));
	memcpy(ro_buf + 80, &deps, sizeof(deps));
	const struct nami_build_id_record *found_bid = nami_kext_find_build_id_in_ro(ro_buf, sizeof(ro_buf));
	const struct nami_abi_deps_header *found_deps = nami_kext_find_abi_deps_in_ro(ro_buf, sizeof(ro_buf));
	assert(found_bid != NULL && found_bid->kind == NAMI_BUILD_ID_KIND_ABI_HASH);
	assert(found_deps != NULL && found_deps->count == 2u);
	assert(nami_kext_verify_build_id(found_bid, uuid_b, true, found_deps, &khdr, kents, &reason));

	printf("SYS-74 EARLY-BOOT BUILD_ID C11 TESTS PASSED\n");
	return 0;
}
"""


class TestSys74Part1MultiInstance(unittest.TestCase):
    def _cc(self) -> str:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        self.assertIsNotNone(cc, "Need host C compiler")
        return cc  # type: ignore[return-value]

    def _cxx(self) -> str:
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "Need host C++ compiler")
        return cxx  # type: ignore[return-value]

    def test_multi_instance_phandle_and_legacy_adapters_c11(self):
        with tempfile.TemporaryDirectory(prefix="sys74_part1_") as td:
            harness = Path(td) / "harness.c"
            exe = Path(td) / "harness"
            harness.write_text(C_PART1_HARNESS, encoding="utf-8")
            cmd = [
                self._cc(),
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{CORE_DIR}",
                str(harness),
                *(str(s) for s in CORE_BROKER_SOURCES),
                "-o",
                str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"Compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("PASSED", run.stdout)

    def test_cpp20_headers_compile_cleanly(self):
        cpp = r"""
#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_pmic.h"
#include "nami_iommu.h"
#include "nami_clk.h"
#include "nami_pd.h"
#include "nami_mbox.h"
#include "nami_phy.h"
#include "nami_kext.h"
#include "nami_kext_build_id.h"

static_assert(NAMI_ABI_COPY_SLOTS == 32u);
static_assert(sizeof(struct nami_build_id_record) == 48u);
static_assert(sizeof(struct nami_abi_deps_header) == 16u);
static_assert(sizeof(struct nami_kernel_abi_entry) == 24u);
static_assert(sizeof(struct nami_kernel_abi_header) == 32u);
"""
        with tempfile.TemporaryDirectory(prefix="sys74_cpp20_") as td:
            src = Path(td) / "check.cpp"
            obj = Path(td) / "check.o"
            src.write_text(cpp, encoding="utf-8")
            r = subprocess.run(
                [self._cxx(), "-std=gnu++20", "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", "-c", str(src), "-o", str(obj)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")


class TestSys74Part2AbiHash(unittest.TestCase):
    def _cc(self) -> str:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        self.assertIsNotNone(cc, "Need host C compiler")
        return cc  # type: ignore[return-value]

    def test_early_boot_c11_validator_and_sha256_parity(self):
        py_digest = nah.compute_abi_hash([
            (0x1000, bytes([1] * 16)),
            (0x3000, bytes([3] * 16)),
        ])
        byte_list = ", ".join(f"0x{b:02x}u" for b in py_digest)
        code = C_BUILD_ID_HARNESS.replace("EXPECTED_PY_HASH_BYTES", byte_list)
        with tempfile.TemporaryDirectory(prefix="sys74_bid_c11_") as td:
            src = Path(td) / "bid_test.c"
            exe = Path(td) / "bid_test"
            src.write_text(code, encoding="utf-8")
            r = subprocess.run(
                [self._cc(), "-std=gnu11", "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, f"Compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("PASSED", run.stdout)

    def test_abi_hash_end_to_end_accept_reject_and_kind1_compat(self):
        try:
            clang, _ld = mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        if not nah.find_dwarfdump():
            self.skipTest("llvm-dwarfdump not installed")

        with tempfile.TemporaryDirectory(prefix="sys74_e2e_") as td:
            root = Path(td)

            def compile_fake_kernel_table(tag: str, hdr_text: str) -> dict[int, bytes]:
                d = root / tag
                d.mkdir()
                (d / "fake_xnu_priv.h").write_text(hdr_text, encoding="utf-8")
                ksrc = d / "fake_kernel.c"
                ksrc.write_text(
                    '#include "fake_xnu_priv.h"\n'
                    "struct fake_xnu_task g_task;\n"
                    "struct fake_unrelated g_unrel;\n"
                    "enum fake_xnu_mode g_mode;\n"
                    "uint64_t kern_use(struct fake_xnu_task *t) { return t->pid + g_unrel.x + (uint64_t)g_mode; }\n",
                    encoding="utf-8",
                )
                kobj = d / "fake_kernel.o"
                sdk_hdrs = mk.default_xnu_sdk() / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Headers"
                r = subprocess.run(
                    [
                        str(clang), "-target", "arm64-apple-ios26.0", "-nostdinc", "-g", "-O2", "-std=gnu11",
                        "-DKERNEL=1", "-DLP64=1", "-D__arm64__=1",
                        "-I", str(d), "-I", str(sdk_hdrs), "-c", str(ksrc), "-o", str(kobj),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                types, _, conflicts = nah.extract_dwarf_types([kobj], headers_only=True, xnu_headers_only=False)
                self.assertEqual(conflicts, set())
                return {nah.type_key_to_id(k): v for k, v in types.items()}

            hdr_v1 = (
                "#include <stdint.h>\n"
                "enum fake_xnu_mode { MODE_OFF = 0, MODE_ON = 1 };\n"
                "struct fake_xnu_task { uint64_t pid; uint32_t flags; uint32_t gen; };\n"
                "struct fake_unrelated { uint32_t x; };\n"
            )
            # Kernel B: DIFFERENT LC_UUID and DIFFERENT fake_unrelated layout, SAME fake_xnu_task & fake_xnu_mode!
            hdr_v2_unrelated = (
                "#include <stdint.h>\n"
                "enum fake_xnu_mode { MODE_OFF = 0, MODE_ON = 1 };\n"
                "struct fake_xnu_task { uint64_t pid; uint32_t flags; uint32_t gen; };\n"
                "struct fake_unrelated { uint64_t x; uint64_t extra_field; };\n"
            )
            # Kernel C: referenced struct fake_xnu_task layout CHANGED (inserted field shifting flags/gen)!
            hdr_v3_broken = (
                "#include <stdint.h>\n"
                "enum fake_xnu_mode { MODE_OFF = 0, MODE_ON = 1 };\n"
                "struct fake_xnu_task { uint64_t pid; uint64_t inserted; uint32_t flags; uint32_t gen; };\n"
                "struct fake_unrelated { uint32_t x; };\n"
            )

            tbl_a = compile_fake_kernel_table("kern_a", hdr_v1)
            tbl_b = compile_fake_kernel_table("kern_b", hdr_v2_unrelated)
            tbl_c = compile_fake_kernel_table("kern_c", hdr_v3_broken)

            # Build a real ARM64 build-bound kext touching ONLY fake_xnu_task + fake_xnu_mode (NOT fake_unrelated)
            ksrc = root / "bb_abi_kext.c"
            ksrc.write_text(
                '#include "fake_xnu_priv.h"\n'
                '#include "nami_kpi.h"\n'
                "uint32_t bb_read_task(const struct fake_xnu_task *t, enum fake_xnu_mode m) {\n"
                "    return t->flags + (uint32_t)m + nami_kpi_abi_version();\n"
                "}\n",
                encoding="utf-8",
            )
            kext_abi = root / "BBAbiHash.kext"
            info = mk.compile_kext(
                [ksrc],
                kext_abi,
                bundle_meta=("BBAbiHash", "2.0.0"),
                kext_class="build-bound",
                kernel_uuid=UUID_A,
                kernel_abi_table=tbl_a,
                build_id_kind="abi-hash",
                abi_xnu_headers_only=False,
                include_dirs=[root / "kern_a"],
                check_kpi=True,
            )
            self.assertEqual(info["build_id_kind"], 2)
            self.assertIsNotNone(info["abi_hash"])
            self.assertGreaterEqual(info["abi_dep_count"], 2)

            meta = nkl.read_kext_meta(kext_abi)
            self.assertEqual(meta["class"], "build-bound")
            self.assertEqual(meta["build_id_kind"], nkl.NAMI_BUILD_ID_KIND_ABI_HASH)
            self.assertIsNone(meta["kernel_uuid"])
            self.assertEqual(len(meta["abi_hash"]), 64)

            base_syms = {"_nami_kpi_abi_version": 0xFFFFFE0007001100}

            def ksyms(uuid_s: str, abi_tbl: dict[int, bytes] | None):
                return nkl.KernelSymbols(
                    base_syms,
                    exported=set(base_syms),
                    kernel_uuid=uuid_s,
                    build_policy=1,
                    kernel_abi_table=abi_tbl,
                )

            # 1. Accepted on original kernel A (UUID_A, tbl_a)
            _, link_a = nkl.prelink_kexts(
                "<fake>", [kext_abi], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=ksyms(UUID_A, tbl_a),
            )
            self.assertEqual(link_a["count"], 1)

            # 2. ACCEPTED on rebuilt kernel B (DIFFERENT LC_UUID=UUID_B + unrelated struct changed)!
            _, link_b = nkl.prelink_kexts(
                "<fake>", [kext_abi], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=ksyms(UUID_B, tbl_b),
            )
            self.assertEqual(link_b["count"], 1)
            # mkimage.collect_and_verify_kexts also accepts kind=2 under UUID_B + tbl_b
            mp_args, img_mf, _ = mkimg.collect_and_verify_kexts(
                str(kext_abi), image_name="test-b", kernel_uuid=UUID_B,
                mp_dir=str(TOOLS_DIR), build_policy=1, kernel_abi_table=tbl_b,
            )
            self.assertTrue(mp_args)
            self.assertEqual(img_mf["kext_count"], 1)

            # 3. REJECTED on kernel C where referenced struct fake_xnu_task changed layout!
            with self.assertRaises(nkl.KextLinkError) as ctx_c:
                nkl.prelink_kexts(
                    "<fake>", [kext_abi], base_va=0xFFFFFE0008000000, expected_abi=2,
                    kernel_syms=ksyms(UUID_A, tbl_c),
                )
            self.assertIn("ABI_HASH (kind=2)", str(ctx_c.exception))
            self.assertIn("mismatch", str(ctx_c.exception))
            with self.assertRaises(ValueError) as mctx_c:
                mkimg.collect_and_verify_kexts(
                    str(kext_abi), image_name="test-c", kernel_uuid=UUID_A,
                    mp_dir=str(TOOLS_DIR), build_policy=1, kernel_abi_table=tbl_c,
                )
            self.assertIn("ABI_HASH (kind=2)", str(mctx_c.exception))

            # 4. REJECTED when target kernel has no embedded __nami_kabi table
            with self.assertRaises(nkl.KextLinkError) as ctx_none:
                nkl.prelink_kexts(
                    "<fake>", [kext_abi], base_va=0xFFFFFE0008000000, expected_abi=2,
                    kernel_syms=ksyms(UUID_A, None),
                )
            self.assertIn("__nami_kabi", str(ctx_none.exception))

            # 5. kind=1 LC_UUID backwards compatibility & safe `auto` fallback
            kext_uuid = root / "BBKind1Uuid.kext"
            info_u = mk.compile_kext(
                [ksrc],
                kext_uuid,
                bundle_meta=("BBKind1Uuid", "2.0.0"),
                kext_class="build-bound",
                kernel_uuid=UUID_A,
                kernel_abi_table=tbl_a,
                build_id_kind="uuid",
                include_dirs=[root / "kern_a"],
                check_kpi=True,
            )
            self.assertEqual(info_u["build_id_kind"], 1)
            meta_u = nkl.read_kext_meta(kext_uuid)
            self.assertEqual(meta_u["build_id_kind"], nkl.NAMI_BUILD_ID_KIND_UUID)
            self.assertEqual(meta_u["kernel_uuid"], UUID_A)
            # Accepted on UUID_A (even without ABI table), rejected on UUID_B
            _, link_u = nkl.prelink_kexts(
                "<fake>", [kext_uuid], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=ksyms(UUID_A, None),
            )
            self.assertEqual(link_u["count"], 1)
            with self.assertRaises(nkl.KextLinkError):
                nkl.prelink_kexts(
                    "<fake>", [kext_uuid], base_va=0xFFFFFE0008000000, expected_abi=2,
                    kernel_syms=ksyms(UUID_B, tbl_b),
                )

            # Safe `auto` fallback to kind=1 when an uncovered header struct is referenced
            (root / "kern_a" / "uncovered_priv.h").write_text(
                "struct secret_not_in_kernel { int z; };\n", encoding="utf-8"
            )
            ksrc_fb = root / "bb_fallback.c"
            ksrc_fb.write_text(
                '#include "fake_xnu_priv.h"\n'
                '#include "uncovered_priv.h"\n'
                "int use_uncovered(struct secret_not_in_kernel *s) { return s->z; }\n",
                encoding="utf-8",
            )
            kext_fb = root / "BBFallback.kext"
            info_fb = mk.compile_kext(
                [ksrc_fb],
                kext_fb,
                bundle_meta=("BBFallback", "2.0.0"),
                kext_class="build-bound",
                kernel_uuid=UUID_A,
                kernel_abi_table=tbl_a,
                build_id_kind="auto",
                abi_xnu_headers_only=False,
                include_dirs=[root / "kern_a"],
                check_kpi=True,
            )
            self.assertEqual(info_fb["build_id_kind"], 1)
            self.assertIsNotNone(info_fb["build_id_fallback_reason"])
            self.assertIn("secret_not_in_kernel", info_fb["build_id_fallback_reason"])


if __name__ == "__main__":
    unittest.main()
