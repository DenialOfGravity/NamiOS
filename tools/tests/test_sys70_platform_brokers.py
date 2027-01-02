#!/usr/bin/env python3
"""
tools/tests/test_sys70_platform_brokers.py — Host unit tests for SYS-70:
Vendor-neutral IOMMU, UART, clk, pd, mbox, and phy brokers in core/.

Covers:
  1. Pure C11 execution of core/nami_{iommu,bus,clk,pd,mbox,phy}.{h,c}:
       - Absent-provider fail-closed behavior (NULL/ENODEV/false, never crashes)
       - NAMI_ABI_ADOPT rejection on NULL, bad abi_version, oversized/unaligned
         struct_size, and shorter-table backward compatibility
       - IOMMU broker: domain lookup by kind (O(1) lock-free), name, ctrl_pa,
         and phandle; dynamic video domain (attach, alloc_map, map_surface,
         map_phys, map_pin, sync, unmap, reset, detach, get_status); fast-path
         display cached-slot domain (enable/disable/active, acquire_surface
         RO/RW, release_slot, reap, faults, log_status)
       - UART broker (nami_uart_* in core/nami_bus.h): open_by_fdt_pa,
         read/write, baud, flow control, drain, flush, oversampling/sideband
         params, shutdown (abort pending I/O without releasing handle), close
       - Clock broker (nami_clk_*): phandle/PA/name lookup, enable/disable,
         set_rate/get_rate, reset, put
       - Power-domain broker (nami_pd_*): phandle/PA/name lookup, power_on/off,
         is_on, perf level get/set, put
       - Mailbox broker (nami_mbox_*): phandle/PA/name open, doorbell ring,
         payload send + rx callback, ready, close
       - PHY broker (nami_phy_*): phandle/PA/name lookup, init/exit,
         power_on/off, set_mode, calibrate, reset, put
  2. C++20 (-std=gnu++20) compilation of all 6 core headers with NAMI_OPS_INIT().
  3. KPI v2 layer-boundary static assertions:
       - core/nami_iommu.h documents the 3-layer boundary (NamiSurface/Coh vs
         NamiVideoMMU nami_kpi_dma_* vs core/nami_iommu.h) and stays free of
         XNU-private / Qualcomm-private headers.
       - No NAMI_KPI_ABI_VERSION bump past 2.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"

CORE_SOURCES = [
    CORE_DIR / "nami_iommu.c",
    CORE_DIR / "nami_bus.c",
    CORE_DIR / "nami_clk.c",
    CORE_DIR / "nami_pd.c",
    CORE_DIR / "nami_mbox.c",
    CORE_DIR / "nami_phy.c",
]

C_TEST_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_iommu.h"
#include "nami_bus.h"
#include "nami_clk.h"
#include "nami_pd.h"
#include "nami_mbox.h"
#include "nami_phy.h"

_Static_assert(offsetof(struct nami_iommu_ops, abi_version) == 0, "iommu abi_version");
_Static_assert(offsetof(struct nami_iommu_ops, struct_size) == 4, "iommu struct_size");
_Static_assert(offsetof(struct nami_uart_ops, abi_version) == 0, "uart abi_version");
_Static_assert(offsetof(struct nami_uart_ops, struct_size) == 4, "uart struct_size");
_Static_assert(offsetof(struct nami_clk_ops, abi_version) == 0, "clk abi_version");
_Static_assert(offsetof(struct nami_clk_ops, struct_size) == 4, "clk struct_size");
_Static_assert(offsetof(struct nami_pd_ops, abi_version) == 0, "pd abi_version");
_Static_assert(offsetof(struct nami_pd_ops, struct_size) == 4, "pd struct_size");
_Static_assert(offsetof(struct nami_mbox_ops, abi_version) == 0, "mbox abi_version");
_Static_assert(offsetof(struct nami_mbox_ops, struct_size) == 4, "mbox struct_size");
_Static_assert(offsetof(struct nami_phy_ops, abi_version) == 0, "phy abi_version");
_Static_assert(offsetof(struct nami_phy_ops, struct_size) == 4, "phy struct_size");

/* ---- Mock IOMMU domains ---- */
struct mock_vmmu {
	bool     attached;
	uint32_t cb;
	uint64_t l1;
	uint32_t maps;
	uint64_t bytes;
	uint32_t faults;
	uint32_t syncs;
	uint32_t resets;
	uint64_t next_iova;
	uint8_t  fake_buf[4096];
};
static struct mock_vmmu g_mvmmu;

static int
mvmmu_attach(void *ctx, const struct nami_iommu_attach_cfg *cfg)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	m->attached = true;
	m->cb = cfg->context_id;
	m->l1 = cfg->table_pa;
	m->next_iova = 0x40000000ULL;
	return 0;
}

static void
mvmmu_detach(void *ctx)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	m->attached = false;
	m->maps = 0;
	m->bytes = 0;
}

static void
mvmmu_reset(void *ctx, const char *reason)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)reason;
	m->resets++;
	m->maps = 0;
	m->bytes = 0;
}

static int
mvmmu_alloc_map(void *ctx, uint64_t size, uint64_t fixed_iova, uint32_t prot,
    void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)prot;
	if (!m->attached) return ENXIO;
	uint64_t iova = fixed_iova ? fixed_iova : m->next_iova;
	m->next_iova = iova + ((size + 0xfffULL) & ~0xfffULL) + 0x10000ULL;
	m->maps++;
	m->bytes += size;
	if (kva_out) *kva_out = m->fake_buf;
	*iova_out = iova;
	if (mapped_len_out) *mapped_len_out = (size + 0xfffULL) & ~0xfffULL;
	return 0;
}

static int
mvmmu_map_surface(void *ctx, uint32_t surf_id, uint64_t fixed_iova, uint32_t prot,
    uint64_t *iova_out, uint64_t *mapped_len_out, struct nami_iommu_surface_info *info_out)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)surf_id; (void)prot;
	if (!m->attached) return ENXIO;
	uint64_t iova = fixed_iova ? fixed_iova : m->next_iova;
	m->next_iova = iova + 0x20000ULL;
	m->maps++;
	m->bytes += 0x10000ULL;
	*iova_out = iova;
	if (mapped_len_out) *mapped_len_out = 0x10000ULL;
	if (info_out) {
		info_out->width = 1920u;
		info_out->height = 1080u;
		info_out->bytes_per_row = 1920u;
		info_out->pixel_format = 0x34323076u;
	}
	return 0;
}

static int
mvmmu_map_phys(void *ctx, uint64_t pa, uint64_t len, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)pa; (void)prot;
	if (!m->attached) return ENXIO;
	*iova_out = fixed_iova ? fixed_iova : m->next_iova;
	m->maps++;
	m->bytes += len;
	return 0;
}

static int
mvmmu_map_pin(void *ctx, void *pin, uint64_t len, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)pin; (void)prot;
	if (!m->attached) return ENXIO;
	*iova_out = fixed_iova ? fixed_iova : m->next_iova;
	m->maps++;
	m->bytes += len;
	return 0;
}

static int
mvmmu_unmap(void *ctx, uint64_t iova)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)iova;
	if (m->maps == 0) return ENOENT;
	m->maps--;
	return 0;
}

static int
mvmmu_sync(void *ctx, uint64_t iova, uint64_t off, uint64_t len, uint32_t op)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	(void)iova; (void)off; (void)len; (void)op;
	m->syncs++;
	return 0;
}

static int
mvmmu_status(void *ctx, struct nami_iommu_status *out)
{
	struct mock_vmmu *m = (struct mock_vmmu *)ctx;
	out->active = m->attached;
	out->context_id = m->cb;
	out->maps = m->maps;
	out->mapped_bytes = m->bytes;
	out->faults = m->faults;
	out->last_sid = 0x1380u;
	return 0;
}

struct mock_mdp {
	bool     on;
	uint32_t refs;
	uint32_t reaps;
	uint32_t faults;
	uint32_t last_prot;
	uint32_t log_calls;
};
static struct mock_mdp g_mmdp;

static int mmdp_enable(void *ctx) { ((struct mock_mdp *)ctx)->on = true; return 0; }
static int mmdp_disable(void *ctx) {
	struct mock_mdp *m = (struct mock_mdp *)ctx;
	if (m->refs != 0) return EBUSY;
	m->on = false;
	return 0;
}
static bool mmdp_active(void *ctx) { return ((struct mock_mdp *)ctx)->on; }
static int
mmdp_acquire(void *ctx, uint32_t surf_id, uint64_t mem_key, uint32_t prot,
    uint64_t *iova_out, int *slot_out)
{
	struct mock_mdp *m = (struct mock_mdp *)ctx;
	(void)surf_id; (void)mem_key;
	m->on = true;
	m->refs++;
	m->last_prot = prot;
	*iova_out = 0x44000000ULL;
	*slot_out = 1;
	return 0;
}
static void mmdp_release(void *ctx, int slot) {
	struct mock_mdp *m = (struct mock_mdp *)ctx;
	if (slot == 1 && m->refs > 0) m->refs--;
}
static void mmdp_reap(void *ctx, bool all_idle) {
	(void)all_idle;
	((struct mock_mdp *)ctx)->reaps++;
}
static int mmdp_status(void *ctx, struct nami_iommu_status *out) {
	struct mock_mdp *m = (struct mock_mdp *)ctx;
	out->active = m->on;
	out->faults = m->faults;
	return 0;
}
static void mmdp_log(void *ctx) { ((struct mock_mdp *)ctx)->log_calls++; }

/* ---- Mock UART provider ---- */
struct mock_uart {
	uint64_t pa;
	uint32_t baud;
	uint32_t flow;
	uint32_t os;
	uint32_t sideband;
	bool     open;
	bool     shutdown_called;
	bool     close_called;
	uint32_t drains;
	uint32_t flushes;
	uint8_t  last_tx[32];
	size_t   last_tx_len;
};
static struct mock_uart g_muart;

static void *
muart_open(uint64_t ctrl_pa, uint32_t baud, uint32_t flags)
{
	if (ctrl_pa != 0x894000ULL) return NULL;
	memset(&g_muart, 0, sizeof(g_muart));
	g_muart.pa = ctrl_pa;
	g_muart.baud = baud ? baud : 115200u;
	g_muart.flow = flags;
	g_muart.os = 16u;
	g_muart.sideband = 1u;
	g_muart.open = true;
	return &g_muart;
}
static void muart_shutdown(void *p) { ((struct mock_uart *)p)->shutdown_called = true; ((struct mock_uart *)p)->open = false; }
static void muart_close(void *p) { ((struct mock_uart *)p)->close_called = true; ((struct mock_uart *)p)->open = false; }
static int muart_read(void *p, uint8_t *buf, size_t cap, size_t *out_n, uint32_t timeout_ms, uint32_t flags) {
	struct mock_uart *u = (struct mock_uart *)p;
	(void)timeout_ms; (void)flags;
	if (!u->open) return ESHUTDOWN;
	size_t n = cap < 4u ? cap : 4u;
	for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(0x10u + i);
	*out_n = n;
	return 0;
}
static int muart_write(void *p, const uint8_t *buf, size_t len) {
	struct mock_uart *u = (struct mock_uart *)p;
	if (!u->open) return ENXIO;
	size_t n = len < sizeof(u->last_tx) ? len : sizeof(u->last_tx);
	memcpy(u->last_tx, buf, n);
	u->last_tx_len = n;
	return 0;
}
static int muart_set_baud(void *p, uint32_t baud) { ((struct mock_uart *)p)->baud = baud; return 0; }
static uint32_t muart_get_baud(void *p) { return ((struct mock_uart *)p)->baud; }
static int muart_set_flow(void *p, uint32_t fl) { ((struct mock_uart *)p)->flow = fl; return 0; }
static int muart_drain(void *p, uint32_t ms) { (void)ms; ((struct mock_uart *)p)->drains++; return 0; }
static int muart_flush(void *p, uint32_t fl) { (void)fl; ((struct mock_uart *)p)->flushes++; return 0; }
static int muart_set_param(void *p, uint32_t k, uint32_t v) {
	struct mock_uart *u = (struct mock_uart *)p;
	if (k == NAMI_UART_PARAM_OVERSAMPLING) { u->os = v; return 0; }
	return ENOTSUP;
}
static int muart_get_param(void *p, uint32_t k, uint32_t *out) {
	struct mock_uart *u = (struct mock_uart *)p;
	if (k == NAMI_UART_PARAM_OVERSAMPLING) { *out = u->os; return 0; }
	if (k == NAMI_UART_PARAM_SIDEBAND_PIN) { *out = u->sideband; return 0; }
	return ENOTSUP;
}
static bool muart_ready(void *p) { return ((struct mock_uart *)p)->open; }

/* ---- Mock clk / pd / mbox / phy providers ---- */
struct mock_clk_inst { uint32_t id; bool on; uint64_t hz; bool in_reset; };
static struct mock_clk_inst g_mclk;
static void *mclk_get(void *ctx, uint32_t id, const char *name) {
	(void)ctx;
	if (name && strcmp(name, "core_clk") != 0) return NULL;
	g_mclk.id = id;
	return &g_mclk;
}
static int mclk_enable(void *ctx, void *p) { (void)ctx; ((struct mock_clk_inst *)p)->on = true; return 0; }
static int mclk_disable(void *ctx, void *p) { (void)ctx; ((struct mock_clk_inst *)p)->on = false; return 0; }
static bool mclk_is_en(void *ctx, void *p) { (void)ctx; return ((struct mock_clk_inst *)p)->on; }
static int mclk_set_rate(void *ctx, void *p, uint64_t hz) { (void)ctx; ((struct mock_clk_inst *)p)->hz = hz; return 0; }
static uint64_t mclk_get_rate(void *ctx, void *p) { (void)ctx; return ((struct mock_clk_inst *)p)->hz; }
static int mclk_reset(void *ctx, void *p, bool a) { (void)ctx; ((struct mock_clk_inst *)p)->in_reset = a; return 0; }

struct mock_pd_inst { uint32_t id; bool on; uint32_t perf; };
static struct mock_pd_inst g_mpd;
static void *mpd_get(void *ctx, uint32_t id, const char *name) {
	(void)ctx;
	if (name && strcmp(name, "venus_gdsc") != 0) return NULL;
	g_mpd.id = id;
	return &g_mpd;
}
static int mpd_on(void *ctx, void *p) { (void)ctx; ((struct mock_pd_inst *)p)->on = true; return 0; }
static int mpd_off(void *ctx, void *p) { (void)ctx; ((struct mock_pd_inst *)p)->on = false; return 0; }
static bool mpd_is_on(void *ctx, void *p) { (void)ctx; return ((struct mock_pd_inst *)p)->on; }
static int mpd_set_perf(void *ctx, void *p, uint32_t lvl) { (void)ctx; ((struct mock_pd_inst *)p)->perf = lvl; return 0; }
static uint32_t mpd_get_perf(void *ctx, void *p) { (void)ctx; return ((struct mock_pd_inst *)p)->perf; }

struct mock_mbox_inst {
	uint32_t client_id, signal_id;
	nami_mbox_rx_fn_t rx_cb;
	void *rx_arg;
	uint32_t rings, sends, xfers;
};
static struct mock_mbox_inst g_mmbox;
static uint32_t g_rx_seen;
static void test_mbox_rx(void *arg, const void *msg, size_t len) {
	(void)arg; (void)msg;
	g_rx_seen += (uint32_t)len;
}
static void *mmbox_open(void *ctx, uint32_t cid, uint32_t sid, const char *name,
    nami_mbox_rx_fn_t rx_cb, void *rx_arg) {
	(void)ctx;
	if (name && strcmp(name, "aop-qmp") != 0) return NULL;
	g_mmbox.client_id = cid;
	g_mmbox.signal_id = sid;
	g_mmbox.rx_cb = rx_cb;
	g_mmbox.rx_arg = rx_arg;
	return &g_mmbox;
}
static int mmbox_send(void *ctx, void *p, const void *msg, size_t len, uint32_t tmo) {
	struct mock_mbox_inst *m = (struct mock_mbox_inst *)p;
	(void)ctx; (void)tmo;
	if (msg == NULL && len == 0) {
		m->rings++;
	} else {
		m->sends++;
		if (m->rx_cb) m->rx_cb(m->rx_arg, msg, len);
	}
	return 0;
}
static int mmbox_xfer(void *ctx, void *p, const void *tx_msg, size_t tx_len,
    void *rx_buf, size_t rx_cap, size_t *rx_len_out, uint32_t tmo) {
	struct mock_mbox_inst *m = (struct mock_mbox_inst *)p;
	(void)ctx; (void)tmo;
	if (tx_len != 16u) return EINVAL;
	if (rx_buf != NULL && rx_cap < 16u) return EMSGSIZE;
	m->xfers++;
	if (rx_buf != NULL) {
		const uint32_t *in = (const uint32_t *)tx_msg;
		uint32_t *out = (uint32_t *)rx_buf;
		for (size_t i = 0; i < 4u; i++) out[i] = in[i] ^ 0xA5A50000u;
		if (rx_len_out != NULL) *rx_len_out = 16u;
	}
	return 0;
}

struct mock_phy_inst { bool inited, on; uint32_t mode, submode, cals, resets; };
static struct mock_phy_inst g_mphy;
static void *mphy_get(void *ctx, uint32_t id, const char *name) {
	(void)ctx; (void)id;
	if (name && strcmp(name, "usb3-qmp") != 0) return NULL;
	return &g_mphy;
}
static int mphy_init(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->inited = true; return 0; }
static int mphy_exit(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->inited = false; return 0; }
static int mphy_on(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->on = true; return 0; }
static int mphy_off(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->on = false; return 0; }
static int mphy_mode(void *ctx, void *p, uint32_t m, uint32_t sm) {
	(void)ctx;
	((struct mock_phy_inst *)p)->mode = m;
	((struct mock_phy_inst *)p)->submode = sm;
	return 0;
}
static int mphy_cal(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->cals++; return 0; }
static int mphy_rst(void *ctx, void *p) { (void)ctx; ((struct mock_phy_inst *)p)->resets++; return 0; }

static void
test_iommu(void)
{
	nami_iommu_reset_for_test();
	/* Absent fail-closed */
	assert(nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY) == NULL);
	assert(nami_iommu_find(NAMI_IOMMU_DOMAIN_VIDEO) == NULL);
	assert(nami_iommu_find(NAMI_IOMMU_DOMAIN_MAX) == NULL);
	assert(nami_iommu_enable(NULL) == ENODEV);
	assert(!nami_iommu_active(NULL));
	assert(nami_iommu_faults(NULL) == 0u);

	/* ABI rejection checks */
	struct nami_iommu_ops bad_ver = {
		NAMI_OPS_INIT(99u, struct nami_iommu_ops),
		.name = "bad", .enable = mmdp_enable,
	};
	assert(nami_iommu_register_domain(&bad_ver, &g_mmdp, NAMI_IOMMU_DOMAIN_DISPLAY, "disp", 0, 0) == EINVAL);
	struct nami_iommu_ops bad_sz = {
		.abi_version = NAMI_IOMMU_OPS_ABI_VERSION,
		.struct_size = (uint32_t)sizeof(struct nami_iommu_ops) + 8u,
		.name = "bad", .enable = mmdp_enable,
	};
	assert(nami_iommu_register_domain(&bad_sz, &g_mmdp, NAMI_IOMMU_DOMAIN_DISPLAY, "disp", 0, 0) == EINVAL);

	/* Shorter-table compatibility (NAMI_ABI_ADOPT zero-extension) */
	struct short_iommu_ops {
		NAMI_ABI_HEADER;
		const char *name;
		int (*enable)(void *ctx);
	} short_ops = {
		.abi_version = NAMI_IOMMU_OPS_ABI_VERSION,
		.struct_size = (uint32_t)sizeof(struct short_iommu_ops),
		.name = "short-iommu",
		.enable = mmdp_enable,
	};
	assert(nami_iommu_register_domain((const struct nami_iommu_ops *)&short_ops, &g_mmdp,
	    NAMI_IOMMU_DOMAIN_CAMERA, "cam-short", 0x15000000ULL, 0x42u) == 0);
	nami_iommu_domain_t *cdom = nami_iommu_find(NAMI_IOMMU_DOMAIN_CAMERA);
	assert(cdom != NULL);
	assert(nami_iommu_enable(cdom) == 0);
	assert(nami_iommu_disable(cdom) == ENOTSUP); /* zero-extended absent op */

	/* Register full video & display domains */
	static const struct nami_iommu_ops vmmu_ops = {
		NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
		.name        = "mock-vmmu",
		.attach      = mvmmu_attach,
		.detach      = mvmmu_detach,
		.reset       = mvmmu_reset,
		.alloc_map   = mvmmu_alloc_map,
		.map_surface = mvmmu_map_surface,
		.map_phys    = mvmmu_map_phys,
		.map_pin     = mvmmu_map_pin,
		.unmap       = mvmmu_unmap,
		.sync        = mvmmu_sync,
		.get_status  = mvmmu_status,
	};
	static const struct nami_iommu_ops mdp_ops = {
		NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
		.name            = "mock-mdpmmu",
		.enable          = mmdp_enable,
		.disable         = mmdp_disable,
		.active          = mmdp_active,
		.acquire_surface = mmdp_acquire,
		.release_slot    = mmdp_release,
		.reap            = mmdp_reap,
		.get_status      = mmdp_status,
		.log_status      = mmdp_log,
	};
	memset(&g_mvmmu, 0, sizeof(g_mvmmu));
	memset(&g_mmdp, 0, sizeof(g_mmdp));
	g_mmdp.faults = 2u;

	assert(nami_iommu_register_domain(&vmmu_ops, &g_mvmmu, NAMI_IOMMU_DOMAIN_VIDEO, "venus-vmmu", 0x15000000ULL, 0x10u) == 0);
	assert(nami_iommu_register_domain(&mdp_ops, &g_mmdp, NAMI_IOMMU_DOMAIN_DISPLAY, "mdss-mdp", 0x15000000ULL, 0x11u) == 0);

	nami_iommu_domain_t *vdom = nami_iommu_find(NAMI_IOMMU_DOMAIN_VIDEO);
	nami_iommu_domain_t *ddom = nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
	assert(vdom != NULL && ddom != NULL);
	assert(nami_iommu_find_by_name("venus-vmmu") == vdom);
	assert(nami_iommu_find_by_phandle(0x11u) == ddom);
	assert(strcmp(nami_iommu_domain_name(ddom), "mdss-mdp") == 0);

	/* Exercise video domain */
	struct nami_iommu_attach_cfg cfg = { .context_id = 3u, .flags = 0u, .table_pa = 0xa29fe000ULL };
	assert(nami_iommu_attach(vdom, &cfg) == 0);
	void *kva = NULL;
	uint64_t iova = 0, mlen = 0;
	assert(nami_iommu_alloc_map(vdom, 0x4000ULL, 0ULL, NAMI_IOMMU_PROT_RW, &kva, &iova, &mlen) == 0);
	assert(kva == g_mvmmu.fake_buf && iova == 0x40000000ULL && mlen == 0x4000ULL);
	assert(nami_iommu_sync(vdom, iova, 0, mlen, NAMI_IOMMU_SYNC_TO_DEVICE) == 0);
	assert(nami_iommu_sync(vdom, iova, 0, mlen, 99u) == EINVAL);

	uint64_t siova = 0, slen = 0;
	struct nami_iommu_surface_info sinfo = { 0 };
	assert(nami_iommu_map_surface(vdom, 77u, 0ULL, NAMI_IOMMU_PROT_READ, &siova, &slen, &sinfo) == 0);
	assert(sinfo.width == 1920u && sinfo.height == 1080u);

	uint64_t piova = 0;
	assert(nami_iommu_map_phys(vdom, 0x90000000ULL, 0x8000ULL, 0x10000000ULL, NAMI_IOMMU_PROT_RW, &piova) == 0);
	assert(piova == 0x10000000ULL);
	int dummy_pin = 1;
	uint64_t piniova = 0;
	assert(nami_iommu_map_pin(vdom, &dummy_pin, 0x2000ULL, 0ULL, NAMI_IOMMU_PROT_RW, &piniova) == 0);
	assert(nami_iommu_unmap(vdom, iova) == 0);

	struct nami_iommu_status vst;
	assert(nami_iommu_get_status(vdom, &vst) == 0);
	assert(vst.active && vst.context_id == 3u && vst.maps == 3u && vst.last_sid == 0x1380u);
	nami_iommu_reset(vdom, "test-reset");
	assert(g_mvmmu.resets == 1u && g_mvmmu.maps == 0u);
	nami_iommu_detach(vdom);
	assert(!g_mvmmu.attached);

	/* Exercise display cached-slot domain */
	assert(!nami_iommu_active(ddom));
	uint64_t diova = 0;
	int dslot = -1;
	assert(nami_iommu_acquire_surface(ddom, 12u, 0xdeadbeefULL, NAMI_IOMMU_PROT_READ, &diova, &dslot) == 0);
	assert(nami_iommu_active(ddom) && diova == 0x44000000ULL && dslot == 1);
	assert(nami_iommu_disable(ddom) == EBUSY);
	nami_iommu_release_slot(ddom, dslot);
	nami_iommu_reap(ddom, true);
	assert(g_mmdp.reaps == 1u);
	assert(nami_iommu_faults(ddom) == 2u);
	nami_iommu_log_status(ddom);
	assert(g_mmdp.log_calls == 1u);
	assert(nami_iommu_disable(ddom) == 0 && !nami_iommu_active(ddom));
}

static void
test_uart(void)
{
	nami_bus_reset_for_test();
	assert(nami_uart_open_by_fdt_pa(0x894000ULL, 115200u, NAMI_UART_FLOW_RTS_CTS) == NULL);
	assert(nami_uart_write(NULL, (const uint8_t *)"x", 1u) == ENODEV);

	struct nami_uart_ops bad = { NAMI_OPS_INIT(9u, struct nami_uart_ops), .open_by_fdt_pa = muart_open, .read = muart_read, .write = muart_write };
	assert(nami_uart_register(&bad) == EINVAL);

	static const struct nami_uart_ops uops = {
		NAMI_OPS_INIT(NAMI_UART_OPS_ABI_VERSION, struct nami_uart_ops),
		.name           = "mock-geni-uart",
		.open_by_fdt_pa = muart_open,
		.shutdown       = muart_shutdown,
		.close          = muart_close,
		.read           = muart_read,
		.write          = muart_write,
		.set_baud       = muart_set_baud,
		.get_baud       = muart_get_baud,
		.set_flow       = muart_set_flow,
		.drain          = muart_drain,
		.flush          = muart_flush,
		.set_param      = muart_set_param,
		.get_param      = muart_get_param,
		.ready          = muart_ready,
	};
	assert(nami_uart_register(&uops) == 0);
	nami_uart_port_t *p = nami_uart_open_by_fdt_pa(0x894000ULL, 115200u, NAMI_UART_FLOW_RTS_CTS);
	assert(p != NULL && nami_uart_ready(p) && nami_uart_get_baud(p) == 115200u);
	assert(nami_uart_set_baud(p, 3200000u) == 0 && nami_uart_get_baud(p) == 3200000u);
	assert(nami_uart_set_flow(p, NAMI_UART_FLOW_NONE) == 0 && g_muart.flow == NAMI_UART_FLOW_NONE);
	uint32_t os = 0, sb = 0;
	assert(nami_uart_get_param(p, NAMI_UART_PARAM_OVERSAMPLING, &os) == 0 && os == 16u);
	assert(nami_uart_set_param(p, NAMI_UART_PARAM_OVERSAMPLING, 32u) == 0);
	assert(nami_uart_get_param(p, NAMI_UART_PARAM_OVERSAMPLING, &os) == 0 && os == 32u);
	assert(nami_uart_get_param(p, NAMI_UART_PARAM_SIDEBAND_PIN, &sb) == 0 && sb == 1u);

	const uint8_t tx[3] = { 0x01, 0x03, 0x0c };
	uint8_t rx[8] = { 0 };
	size_t got = 0;
	assert(nami_uart_write(p, tx, sizeof(tx)) == 0 && g_muart.last_tx_len == 3u);
	assert(nami_uart_read(p, rx, sizeof(rx), &got, 100u, 0u) == 0 && got == 4u && rx[0] == 0x10u);
	assert(nami_uart_drain(p, 100u) == 0 && g_muart.drains == 1u);
	assert(nami_uart_flush(p, NAMI_UART_FLUSH_RX) == 0 && g_muart.flushes == 1u);

	/* Shutdown aborts pending reads without invalidating handle */
	nami_uart_shutdown(p);
	assert(g_muart.shutdown_called && !nami_uart_ready(p));
	assert(nami_uart_read(p, rx, sizeof(rx), &got, 100u, 0u) == ESHUTDOWN);
	nami_uart_close(p);
	assert(g_muart.close_called);
}

static void
test_soc_primitives(void)
{
	/* clk */
	nami_clk_reset_for_test();
	assert(nami_clk_get(0x100u, 5u) == NULL);
	assert(nami_clk_enable(NULL) == ENODEV);
	static const struct nami_clk_ops cops = {
		NAMI_OPS_INIT(NAMI_CLK_OPS_ABI_VERSION, struct nami_clk_ops),
		.name = "mock-gcc", .get = mclk_get, .enable = mclk_enable, .disable = mclk_disable,
		.is_enabled = mclk_is_en, .set_rate = mclk_set_rate, .get_rate = mclk_get_rate, .reset = mclk_reset,
	};
	assert(nami_clk_register_controller(&cops, NULL, 0x100000ULL, 0x100u) == 0);
	nami_clk_t *c = nami_clk_get(0x100u, 42u);
	assert(c != NULL && g_mclk.id == 42u);
	assert(nami_clk_enable(c) == 0 && nami_clk_is_enabled(c));
	assert(nami_clk_set_rate(c, 300000000ULL) == 0 && nami_clk_get_rate(c) == 300000000ULL);
	assert(nami_clk_reset(c, true) == 0 && g_mclk.in_reset);
	assert(nami_clk_disable(c) == 0 && !nami_clk_is_enabled(c));
	nami_clk_put(c);

	/* pd */
	nami_pd_reset_for_test();
	assert(nami_pd_get_by_name("venus_gdsc") == NULL);
	assert(nami_pd_power_on(NULL) == ENODEV);
	static const struct nami_pd_ops pops = {
		NAMI_OPS_INIT(NAMI_PD_OPS_ABI_VERSION, struct nami_pd_ops),
		.name = "mock-pd", .get = mpd_get, .power_on = mpd_on, .power_off = mpd_off,
		.is_on = mpd_is_on, .set_perf_level = mpd_set_perf, .get_perf_level = mpd_get_perf,
	};
	assert(nami_pd_register_controller(&pops, NULL, 0xab00000ULL, 0x200u) == 0);
	nami_pd_t *pd = nami_pd_get_by_name("venus_gdsc");
	assert(pd != NULL);
	assert(nami_pd_power_on(pd) == 0 && nami_pd_is_on(pd));
	assert(nami_pd_set_perf_level(pd, 384u) == 0 && nami_pd_get_perf_level(pd) == 384u);
	assert(nami_pd_power_off(pd) == 0 && !nami_pd_is_on(pd));
	nami_pd_put(pd);

	/* mbox */
	nami_mbox_reset_for_test();
	memset(&g_mmbox, 0, sizeof(g_mmbox));
	assert(nami_mbox_open(0x300u, 2u, 1u, NULL, NULL) == NULL);
	assert(nami_mbox_ring(NULL) == ENODEV);
	assert(nami_mbox_xfer(NULL, NULL, 0u, NULL, 0u, NULL, 0u) == ENODEV);

	/* Shorter pre-SYS-85 mbox ops table (omitting .xfer) adopts cleanly -> ENOTSUP on xfer */
	struct short_mbox_ops {
		NAMI_ABI_HEADER;
		const char *name;
		void *(*open)(void *ctx, uint32_t client_id, uint32_t signal_id,
		          const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg);
		void  (*close)(void *ctx, void *chan_priv);
		int   (*send)(void *ctx, void *chan_priv, const void *msg, size_t len,
		          uint32_t timeout_ms);
		bool  (*ready)(void *ctx, void *chan_priv);
	} short_mops = {
		.abi_version = NAMI_MBOX_OPS_ABI_VERSION,
		.struct_size = (uint32_t)sizeof(struct short_mbox_ops),
		.name = "legacy-ipcc",
		.open = mmbox_open,
		.send = mmbox_send,
	};
	assert(nami_mbox_register_controller((const struct nami_mbox_ops *)&short_mops, NULL, 0x400000ULL, 0x300u) == 0);
	g_rx_seen = 0;
	nami_mbox_chan_t *ch = nami_mbox_open(0x300u, 2u, 7u, test_mbox_rx, NULL);
	assert(ch != NULL && nami_mbox_ready(ch));
	assert(nami_mbox_ring(ch) == 0 && g_mmbox.rings == 1u);
	const char msg[] = "{class: clock, res: qdss, val: 1}";
	assert(nami_mbox_send(ch, msg, sizeof(msg) - 1u, 50u) == 0 && g_mmbox.sends == 1u && g_rx_seen == sizeof(msg) - 1u);
	uint32_t req4[4] = { 1u, 2u, 3u, 4u }, rep4[4] = { 0 };
	size_t rlen = 99u;
	assert(nami_mbox_xfer(ch, req4, sizeof(req4), rep4, sizeof(rep4), &rlen, 50u) == ENOTSUP && rlen == 0u);
	nami_mbox_close(ch);

	/* Full SYS-85 mbox ops table with synchronous xfer() */
	static const struct nami_mbox_ops mops = {
		NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
		.name = "mock-acpm", .open = mmbox_open, .send = mmbox_send, .xfer = mmbox_xfer,
	};
	assert(nami_mbox_register_controller(&mops, NULL, 0x18210000ULL, 0x301u) == 0);
	nami_mbox_chan_t *xch = nami_mbox_open_by_pa(0x18210000ULL, 0u, 2u, NULL, NULL);
	assert(xch != NULL && nami_mbox_ready(xch));
	assert(nami_mbox_xfer(xch, NULL, 16u, rep4, sizeof(rep4), &rlen, 50u) == EINVAL);
	assert(nami_mbox_xfer(xch, req4, sizeof(req4), NULL, 16u, &rlen, 50u) == EINVAL);
	assert(nami_mbox_xfer(xch, req4, sizeof(req4), rep4, 8u, &rlen, 50u) == EMSGSIZE);
	assert(nami_mbox_xfer(xch, req4, sizeof(req4), rep4, sizeof(rep4), &rlen, 50u) == 0);
	assert(g_mmbox.xfers == 1u && rlen == 16u && rep4[0] == (1u ^ 0xA5A50000u) && rep4[3] == (4u ^ 0xA5A50000u));
	nami_mbox_close(xch);

	/* phy */
	nami_phy_reset_for_test();
	assert(nami_phy_get_by_name("usb3-qmp") == NULL);
	assert(nami_phy_power_on(NULL) == ENODEV);
	static const struct nami_phy_ops phops = {
		NAMI_OPS_INIT(NAMI_PHY_OPS_ABI_VERSION, struct nami_phy_ops),
		.name = "mock-qmp-phy", .get = mphy_get, .init = mphy_init, .exit = mphy_exit,
		.power_on = mphy_on, .power_off = mphy_off, .set_mode = mphy_mode,
		.calibrate = mphy_cal, .reset = mphy_rst,
	};
	assert(nami_phy_register_controller(&phops, NULL, 0x88e9000ULL, 0x400u) == 0);
	nami_phy_t *phy = nami_phy_get_by_name("usb3-qmp");
	assert(phy != NULL);
	assert(nami_phy_init(phy) == 0 && g_mphy.inited);
	assert(nami_phy_set_mode(phy, NAMI_PHY_MODE_USB_HOST, 1u) == 0 && g_mphy.mode == NAMI_PHY_MODE_USB_HOST);
	assert(nami_phy_power_on(phy) == 0 && g_mphy.on);
	assert(nami_phy_calibrate(phy) == 0 && g_mphy.cals == 1u);
	assert(nami_phy_reset(phy) == 0 && g_mphy.resets == 1u);
	assert(nami_phy_power_off(phy) == 0 && !g_mphy.on);
	assert(nami_phy_exit(phy) == 0 && !g_mphy.inited);
	nami_phy_put(phy);
}

int
main(void)
{
	test_iommu();
	test_uart();
	test_soc_primitives();
	printf("SYS-70 platform brokers C11 host tests PASSED\n");
	return 0;
}
"""

CPP_COMPILE_CHECK = r"""
#include "nami_iommu.h"
#include "nami_bus.h"
#include "nami_clk.h"
#include "nami_pd.h"
#include "nami_mbox.h"
#include "nami_phy.h"

static int dummy_en(void *) { return 0; }
static void *dummy_open(uint64_t, uint32_t, uint32_t) { return nullptr; }
static int dummy_rd(void *, uint8_t *, size_t, size_t *, uint32_t, uint32_t) { return 0; }
static int dummy_wr(void *, const uint8_t *, size_t) { return 0; }
static void *dummy_get(void *, uint32_t, const char *) { return nullptr; }
static int dummy_op2(void *, void *) { return 0; }
static void *dummy_mopen(void *, uint32_t, uint32_t, const char *, nami_mbox_rx_fn_t, void *) { return nullptr; }
static int dummy_msend(void *, void *, const void *, size_t, uint32_t) { return 0; }
static int dummy_mxfer(void *, void *, const void *, size_t, void *, size_t, size_t *, uint32_t) { return 0; }

extern const struct nami_iommu_ops cpp_iommu_ops;
const struct nami_iommu_ops cpp_iommu_ops = {
	NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
	.name = "cpp-iommu",
	.enable = dummy_en,
};
extern const struct nami_uart_ops cpp_uart_ops;
const struct nami_uart_ops cpp_uart_ops = {
	NAMI_OPS_INIT(NAMI_UART_OPS_ABI_VERSION, struct nami_uart_ops),
	.name = "cpp-uart",
	.open_by_fdt_pa = dummy_open,
	.read = dummy_rd,
	.write = dummy_wr,
};
extern const struct nami_clk_ops cpp_clk_ops;
const struct nami_clk_ops cpp_clk_ops = {
	NAMI_OPS_INIT(NAMI_CLK_OPS_ABI_VERSION, struct nami_clk_ops),
	.name = "cpp-clk",
	.get = dummy_get,
	.enable = dummy_op2,
};
extern const struct nami_pd_ops cpp_pd_ops;
const struct nami_pd_ops cpp_pd_ops = {
	NAMI_OPS_INIT(NAMI_PD_OPS_ABI_VERSION, struct nami_pd_ops),
	.name = "cpp-pd",
	.get = dummy_get,
	.power_on = dummy_op2,
};
extern const struct nami_mbox_ops cpp_mbox_ops;
const struct nami_mbox_ops cpp_mbox_ops = {
	NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
	.name = "cpp-mbox",
	.open = dummy_mopen,
	.send = dummy_msend,
	.xfer = dummy_mxfer,
};
extern const struct nami_phy_ops cpp_phy_ops;
const struct nami_phy_ops cpp_phy_ops = {
	NAMI_OPS_INIT(NAMI_PHY_OPS_ABI_VERSION, struct nami_phy_ops),
	.name = "cpp-phy",
	.get = dummy_get,
	.power_on = dummy_op2,
};
"""


class TestSys70PlatformBrokers(unittest.TestCase):
    def _cc(self) -> str:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        self.assertIsNotNone(cc, "Need clang/cc/gcc on host")
        return cc  # type: ignore[return-value]

    def _cxx(self) -> str:
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "Need clang++/c++/g++ on host")
        return cxx  # type: ignore[return-value]

    def test_c11_brokers_execution(self):
        with tempfile.TemporaryDirectory(prefix="sys70_c11_") as td:
            harness = Path(td) / "harness.c"
            exe = Path(td) / "harness"
            harness.write_text(C_TEST_HARNESS, encoding="utf-8")
            cmd = [
                self._cc(),
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{CORE_DIR}",
                str(harness),
                *(str(s) for s in CORE_SOURCES),
                "-o",
                str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"Compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("PASSED", run.stdout)

    def test_cpp20_header_compatibility(self):
        with tempfile.TemporaryDirectory(prefix="sys70_cpp20_") as td:
            src = Path(td) / "check.cpp"
            obj = Path(td) / "check.o"
            src.write_text(CPP_COMPILE_CHECK, encoding="utf-8")
            cmd = [
                self._cxx(),
                "-std=gnu++20",
                "-Wall",
                "-Wextra",
                "-Wno-missing-field-initializers",
                "-Werror",
                "-c",
                f"-I{CORE_DIR}",
                str(src),
                "-o",
                str(obj),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")

    def test_kpi_v2_layer_boundary_and_hygiene(self):
        iommu_h = (CORE_DIR / "nami_iommu.h").read_text(encoding="utf-8")
        # Layer boundary explicitly documented
        self.assertIn("NamiSurface", iommu_h)
        self.assertIn("nami_kpi_dma_", iommu_h)
        self.assertIn("SYS-79", iommu_h)
        # No vendor-private or XNU-private header leakage
        for forbidden in ("nami_qcom_soc.h", "NamiSurface.h", "IOKit/", "sweet_vmmu", "sweet_mdpmmu"):
            self.assertNotIn(forbidden, iommu_h)

        # KPI ABI version remains strictly additive v2
        kpi_h = (CORE_DIR / "nami_kpi.h").read_text(encoding="utf-8")
        self.assertRegex(kpi_h, r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+2u\b")

    def test_migrated_kexts_zero_direct_smmu_uart_calls(self):
        """Phase 2 & 3 static check: migrated kexts use core/nami_iommu and core/nami_bus UART."""
        qcom_bsd = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
        qcom_iokit = REPO_ROOT / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami" / "qcom"

        def strip_comments(txt: str) -> str:
            txt = re.sub(r"/\*.*?\*/", " ", txt, flags=re.S)
            return re.sub(r"//[^\n]*", "", txt)

        iokit_nami = REPO_ROOT / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami"
        smmu_call_re = re.compile(r"\b(?:sweet_vmmu_k_[a-z0-9_]+|sweet_mdpmmu_[a-z0-9_]+)\s*\(")
        for p in (
            qcom_bsd / "nami_mdss_fb.c",
            iokit_nami / "NamiFramebuffer.cpp",
            qcom_bsd / "nami_mdss_m2scaler.c",
            iokit_nami / "NamiM2Scaler.cpp",
            qcom_bsd / "nami_fb_sysctl.c",
            qcom_bsd / "nami_venus.c",
            qcom_bsd / "nami_cam.c",
            qcom_bsd / "nami_icp.c",
            qcom_bsd / "nami_ife.c",
            iokit_nami / "NamiVenus.cpp",
        ):
            clean = strip_comments(p.read_text(encoding="utf-8"))
            hits = smmu_call_re.findall(clean)
            self.assertEqual(hits, [], f"{p.name} still makes direct QcomSoC SMMU calls: {hits}")

        uart_call_re = re.compile(r"\b(?:nami_geni_uart_get|sweet_btuart_[a-z0-9_]+)\s*\(")
        for p in (
            qcom_bsd / "nami_bt.c",
            qcom_bsd / "flame_sta.c",
            qcom_bsd / "flame_wlan.c",
            qcom_bsd / "nami_wlan.c",
        ):
            clean = strip_comments(p.read_text(encoding="utf-8"))
            hits = uart_call_re.findall(clean)
            self.assertEqual(hits, [], f"{p.name} still makes direct QcomSoC UART calls: {hits}")

        # QcomSMMU and QcomSoC kext.toml advertise the new core interfaces (SYS-72 split SMMU out of QcomSoC)
        qcom_smmu_toml = (REPO_ROOT / "kexts" / "soc" / "qcom" / "QcomSMMU" / "kext.toml").read_text(encoding="utf-8")
        qcom_soc_toml = (REPO_ROOT / "kexts" / "soc" / "qcom" / "QcomSoC" / "kext.toml").read_text(encoding="utf-8")
        self.assertIn('"nami_iommu_ops"', qcom_smmu_toml)
        self.assertIn('"nami_uart_ops"', qcom_soc_toml)

        # core/nami_iface.c tracks all 6 new core interfaces
        iface_c = (CORE_DIR / "nami_iface.c").read_text(encoding="utf-8")
        for iface in (
            "nami_iommu_ops",
            "nami_uart_ops",
            "nami_clk_ops",
            "nami_pd_ops",
            "nami_mbox_ops",
            "nami_phy_ops",
        ):
            self.assertIn(f'"{iface}"', iface_c)


if __name__ == "__main__":
    unittest.main()
