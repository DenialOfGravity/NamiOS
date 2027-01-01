#!/usr/bin/env python3
"""Host unit tests for SYS-66:
  1. Multi-controller GPIO phandle routing with overlapping pin numbers
     (compiled against core/nami_fdt.c + core/nami_bus.c) plus ctrl_phandle == 0
     fallback and single-controller Pixel 5 TLMM fallback.
  2. Fuel-gauge learned capacity sanity bound (nami_fg_learned_cap_valid in
     periph/nami_charge_model.h) for redfin (4000 mAh), barbet (4680 mAh),
     cheetah (5000 mAh), small/large cells, and missing-profile fallback.
  3. Cluster-count-agnostic BCL CPU frequency cap policy (nami_bcl_cap_khz_for_dom
     and nami_bcl_format_caps_mhz in periph/nami_charge_model.h) for 0..6 domains.
  4. Regression guard verifying all 6 GPIO periph/ drivers use nami_gpio_ctrl_*
     + nami_gpio_find_by_phandle and zero hardcoded 4500u / bcl_cap_khz[3][3] remain.
"""
from __future__ import annotations

import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
XNU_SRC = REPO / "xnu" / "src"
CORE_DIR = XNU_SRC / "bsd" / "dev" / "nami" / "core"
PERIPH_DIR = XNU_SRC / "bsd" / "dev" / "nami" / "periph"
NAMI_FDT_C = CORE_DIR / "nami_fdt.c"
NAMI_BUS_C = CORE_DIR / "nami_bus.c"

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def _align4(b: bytearray) -> None:
    while len(b) & 3:
        b.append(0)


def u32s(*vals: int) -> bytes:
    return b"".join(struct.pack(">I", v & 0xFFFFFFFF) for v in vals)


def cstr(*vals: str) -> bytes:
    return b"".join(s.encode("utf-8") + b"\x00" for s in vals)


def build_dtb(tree: dict) -> bytes:
    struct_buf = bytearray()
    strings_buf = bytearray()
    str_offs: dict[str, int] = {}

    def str_off(name: str) -> int:
        if name not in str_offs:
            str_offs[name] = len(strings_buf)
            strings_buf.extend(name.encode("utf-8") + b"\x00")
        return str_offs[name]

    def emit_node(name: str, node: dict) -> None:
        struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
        struct_buf.extend(name.encode("utf-8") + b"\x00")
        _align4(struct_buf)
        for k, v in node.get("props", {}).items():
            struct_buf.extend(struct.pack(">III", FDT_PROP, len(v), str_off(k)))
            struct_buf.extend(v)
            _align4(struct_buf)
        for cname, cnode in node.get("children", {}).items():
            emit_node(cname, cnode)
        struct_buf.extend(struct.pack(">I", FDT_END_NODE))

    emit_node("", tree)
    struct_buf.extend(struct.pack(">I", FDT_END))

    hdr_size = 40
    mem_rsv_size = 16
    off_struct = hdr_size + mem_rsv_size
    off_strings = off_struct + len(struct_buf)
    total_size = off_strings + len(strings_buf)
    hdr = struct.pack(
        ">IIIIIIIIII",
        FDT_MAGIC, total_size, off_struct, off_strings, hdr_size,
        17, 16, 0, len(strings_buf), len(struct_buf),
    )
    return hdr + (b"\x00" * mem_rsv_size) + bytes(struct_buf) + bytes(strings_buf)


def multi_ctrl_dtb() -> bytes:
    """Two pinctrl banks with overlapping pin numbers used across peripherals."""
    PH_BANK0 = 0x101
    PH_BANK1 = 0x202
    tree = {
        "props": {
            "model": cstr("Synthetic Multi-Bank GPIO Phone"),
            "compatible": cstr("google,tensor-test", "google,gs201"),
            "#address-cells": u32s(2),
            "#size-cells": u32s(2),
        },
        "children": {
            "soc": {
                "props": {
                    "#address-cells": u32s(1),
                    "#size-cells": u32s(1),
                    "ranges": b"",
                },
                "children": {
                    "pinctrl@11850000": {
                        "props": {
                            "compatible": cstr("samsung,gs201-pinctrl"),
                            "reg": u32s(0x11850000, 0x1000),
                            "gpio-controller": b"",
                            "#gpio-cells": u32s(2),
                            "phandle": u32s(PH_BANK0),
                        },
                    },
                    "pinctrl@14050000": {
                        "props": {
                            "compatible": cstr("samsung,gs201-pinctrl"),
                            "reg": u32s(0x14050000, 0x1000),
                            "gpio-controller": b"",
                            "#gpio-cells": u32s(2),
                            "phandle": u32s(PH_BANK1),
                        },
                    },
                    "spi@10800000": {
                        "props": {
                            "reg": u32s(0x10800000, 0x1000),
                            "#address-cells": u32s(1),
                            "#size-cells": u32s(0),
                            "status": cstr("okay"),
                        },
                        "children": {
                            "touchscreen@0": {
                                "props": {
                                    "compatible": cstr("sec,sec_ts"),
                                    "reg": u32s(0),
                                    "sec,irq_gpio": u32s(PH_BANK0, 5, 0),
                                    "sec,reset_gpio": u32s(PH_BANK1, 5, 0),
                                    "sec,switch_gpio": u32s(PH_BANK1, 7, 0),
                                    "status": cstr("okay"),
                                },
                            },
                        },
                    },
                    "fp_fpc1020": {
                        "props": {
                            "compatible": cstr("fpc,fpc1020"),
                            "fpc,gpio_rst": u32s(PH_BANK0, 9, 0),
                            "fpc,gpio_irq": u32s(PH_BANK1, 9, 0),
                            "status": cstr("okay"),
                        },
                    },
                    "i2c@10900000": {
                        "props": {
                            "reg": u32s(0x10900000, 0x1000),
                            "#address-cells": u32s(1),
                            "#size-cells": u32s(0),
                            "status": cstr("okay"),
                        },
                        "children": {
                            "st21nfc@08": {
                                "props": {
                                    "compatible": cstr("st,st21nfc"),
                                    "reg": u32s(0x08),
                                    "reset-gpios": u32s(PH_BANK0, 12, 0),
                                    "irq-gpios": u32s(PH_BANK1, 12, 0),
                                    "pidle-gpios": u32s(PH_BANK0, 14, 0),
                                    "clkreq-gpios": u32s(PH_BANK1, 14, 0),
                                    "status": cstr("okay"),
                                },
                            },
                            "cs35l41@40": {
                                "props": {
                                    "compatible": cstr("cirrus,cs35l41"),
                                    "reg": u32s(0x40),
                                    "reset-gpios": u32s(PH_BANK1, 3, 0),
                                    "status": cstr("okay"),
                                },
                            },
                            "rt5514@57": {
                                "props": {
                                    "compatible": cstr("realtek,rt5514"),
                                    "reg": u32s(0x57),
                                    "reset-gpios": u32s(PH_BANK1, 4, 0),
                                    "status": cstr("okay"),
                                },
                            },
                            "drv2624@5a": {
                                "props": {
                                    "compatible": cstr("ti,drv2624"),
                                    "reg": u32s(0x5A),
                                    "ti,reset-gpio": u32s(PH_BANK0, 6, 0),
                                    "status": cstr("okay"),
                                },
                            },
                        },
                    },
                },
            },
        },
    }
    return build_dtb(tree)


GPIO_HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_bus.h"
#include "nami_fdt.h"

struct mock_bank {
    const char        *name;
    uint32_t           pin_val[32];
    uint32_t           pin_dir[32];
    uint32_t           cfg_cnt[32];
    uint32_t           wr_cnt[32];
    uint32_t           rd_cnt[32];
    nami_gpio_irq_fn_t irq_fn[32];
    void              *irq_arg[32];
    bool               irq_masked[32];
    uint32_t           irq_attach_cnt[32];
    uint32_t           irq_detach_cnt[32];
};

static struct mock_bank g_bank0;
static struct mock_bank g_bank1;
static struct mock_bank g_tlmm;

static bool mb_ready(void *ctx) { return ctx != NULL; }
static bool mb_pin_ready(void *ctx, uint32_t pin) { return ctx != NULL && pin < 32u; }

static int
mb_config(void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull, uint32_t drive_ma, uint32_t func)
{
    (void)pull; (void)drive_ma; (void)func;
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    b->pin_dir[pin] = dir_flags;
    b->cfg_cnt[pin]++;
    if (dir_flags & NAMI_GPIO_DIR_OUT) {
        b->pin_val[pin] = (dir_flags & NAMI_GPIO_OUT_HIGH) ? 1u : 0u;
    }
    return 0;
}

static int
mb_read(void *ctx, uint32_t pin)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return -EINVAL;
    b->rd_cnt[pin]++;
    return (int)b->pin_val[pin];
}

static int
mb_write(void *ctx, uint32_t pin, int val)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    b->wr_cnt[pin]++;
    b->pin_val[pin] = val ? 1u : 0u;
    return 0;
}

static int
mb_irq_attach(void *ctx, uint32_t pin, uint32_t trig, nami_gpio_irq_fn_t fn, void *arg)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    b->irq_fn[pin] = fn;
    b->irq_arg[pin] = arg;
    b->irq_masked[pin] = (trig & NAMI_GPIO_IRQ_START_MASKED) != 0;
    b->irq_attach_cnt[pin]++;
    return 0;
}

static int
mb_irq_detach(void *ctx, uint32_t pin)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    b->irq_fn[pin] = NULL;
    b->irq_masked[pin] = true;
    b->irq_detach_cnt[pin]++;
    return 0;
}

static int
mb_irq_set_mask(void *ctx, uint32_t pin, bool masked)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    b->irq_masked[pin] = masked;
    return 0;
}

static int
mb_get_info(void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
    struct mock_bank *b = (struct mock_bank *)ctx;
    if (pin >= 32u) return EINVAL;
    out->in_val = (uint8_t)b->pin_val[pin];
    out->out_val = (uint8_t)b->pin_val[pin];
    out->is_output = (b->pin_dir[pin] & NAMI_GPIO_DIR_OUT) ? 1u : 0u;
    out->irq_enabled = (b->irq_fn[pin] != NULL && !b->irq_masked[pin]) ? 1u : 0u;
    return 0;
}

static const struct nami_gpio_ops g_mock_ops = {
    NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
    .name         = "mock-pinctrl",
    .ready        = mb_ready,
    .pin_ready    = mb_pin_ready,
    .config       = mb_config,
    .read         = mb_read,
    .write        = mb_write,
    .irq_attach   = mb_irq_attach,
    .irq_detach   = mb_irq_detach,
    .irq_set_mask = mb_irq_set_mask,
    .get_info     = mb_get_info,
};

/* Mirrors the exact periph/ helper pattern wired in SYS-66. */
static void
periph_fdt_gpio_ctrl_meta(nami_fdt_node_t ctrl, uint32_t *out_phandle, uint64_t *out_pa)
{
    uint32_t ph = 0;
    uint64_t pa = 0;
    if (ctrl != NAMI_FDT_NODE_INVALID) {
        if (!nami_fdt_get_u32(ctrl, "phandle", &ph)) {
            (void)nami_fdt_get_u32(ctrl, "linux,phandle", &ph);
        }
        (void)nami_fdt_get_reg(ctrl, 0, &pa, NULL);
    }
    if (out_phandle != NULL) *out_phandle = ph;
    if (out_pa != NULL) *out_pa = pa;
}

static nami_gpio_ctrl_t *
periph_resolve_gpio_ctrl(uint32_t phandle, uint64_t ctrl_pa)
{
    nami_gpio_ctrl_t *ctrl = NULL;
    if (phandle != 0) {
        ctrl = nami_gpio_find_by_phandle(phandle);
    }
    if (ctrl == NULL && ctrl_pa != 0) {
        ctrl = nami_gpio_find_by_pa(ctrl_pa);
    }
    if (ctrl == NULL) {
        ctrl = nami_gpio_default();
    }
    return ctrl;
}

static unsigned g_irq_hits;
static void dummy_isr(void *arg) { g_irq_hits += *(unsigned *)arg; }

int
main(int argc, char **argv)
{
    if (argc != 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *buf = malloc((size_t)sz);
    assert(buf != NULL && fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    assert(nami_fdt_init_blob(buf, (size_t)sz));

    /* Case 1: Absent controllers fail closed without crashing */
    nami_bus_reset_for_test();
    assert(periph_resolve_gpio_ctrl(0x101u, 0x11850000ULL) == NULL);
    assert(!nami_gpio_ctrl_pin_ready(NULL, 5u));
    assert(nami_gpio_ctrl_config(NULL, 5u, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 2u, 0u) == ENODEV);
    assert(nami_gpio_ctrl_read(NULL, 5u) == -ENODEV);

    /* Case 2: Two controllers with overlapping pin numbers routed by FDT ctrl_phandle */
    memset(&g_bank0, 0, sizeof(g_bank0));
    memset(&g_bank1, 0, sizeof(g_bank1));
    g_bank0.name = "bank0";
    g_bank1.name = "bank1";
    assert(nami_gpio_register_controller(&g_mock_ops, &g_bank0, 0x11850000ULL, 0x101u) == 0);
    assert(nami_gpio_register_controller(&g_mock_ops, &g_bank1, 0x14050000ULL, 0x202u) == 0);

    /* 2a. sec_ts: irq = bank0:pin5, reset = bank1:pin5 (overlapping pin 5!) */
    nami_fdt_node_t ts = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "sec,sec_ts");
    assert(ts >= 0);
    nami_fdt_node_t irq_n = NAMI_FDT_NODE_INVALID, rst_n = NAMI_FDT_NODE_INVALID;
    uint32_t irq_pin = 0, rst_pin = 0, irq_ph = 0, rst_ph = 0;
    uint64_t irq_pa = 0, rst_pa = 0;
    assert(nami_fdt_get_gpio(ts, "sec,irq_gpio", 0, &irq_n, &irq_pin, NULL));
    assert(nami_fdt_get_gpio(ts, "sec,reset_gpio", 0, &rst_n, &rst_pin, NULL));
    assert(irq_pin == 5u && rst_pin == 5u);
    periph_fdt_gpio_ctrl_meta(irq_n, &irq_ph, &irq_pa);
    periph_fdt_gpio_ctrl_meta(rst_n, &rst_ph, &rst_pa);
    assert(irq_ph == 0x101u && rst_ph == 0x202u);

    nami_gpio_ctrl_t *ts_irq_c = periph_resolve_gpio_ctrl(irq_ph, irq_pa);
    nami_gpio_ctrl_t *ts_rst_c = periph_resolve_gpio_ctrl(rst_ph, rst_pa);
    assert(ts_irq_c != NULL && ts_rst_c != NULL && ts_irq_c != ts_rst_c);

    assert(nami_gpio_ctrl_config(ts_rst_c, rst_pin, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH,
        NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(nami_gpio_ctrl_config(ts_irq_c, irq_pin, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(g_bank1.pin_val[5] == 1u && g_bank1.cfg_cnt[5] == 1u);
    assert(g_bank0.pin_val[5] == 0u && g_bank0.cfg_cnt[5] == 1u);
    assert(nami_gpio_ctrl_read(ts_rst_c, 5u) == 1);
    assert(nami_gpio_ctrl_read(ts_irq_c, 5u) == 0);

    unsigned weight = 7u;
    assert(nami_gpio_ctrl_irq_attach(ts_irq_c, irq_pin,
        NAMI_GPIO_IRQ_LEVEL_LOW | NAMI_GPIO_IRQ_START_MASKED, dummy_isr, &weight) == 0);
    assert(g_bank0.irq_attach_cnt[5] == 1u && g_bank1.irq_attach_cnt[5] == 0u);
    assert(g_bank0.irq_masked[5] == true);
    assert(nami_gpio_ctrl_irq_set_mask(ts_irq_c, irq_pin, false) == 0);
    assert(g_bank0.irq_masked[5] == false);
    g_bank0.irq_fn[5](g_bank0.irq_arg[5]);
    assert(g_irq_hits == 7u);
    assert(nami_gpio_ctrl_irq_detach(ts_irq_c, irq_pin) == 0);
    assert(g_bank0.irq_detach_cnt[5] == 1u && g_bank1.irq_detach_cnt[5] == 0u);

    /* 2b. fpc1020: rst = bank0:pin9, irq = bank1:pin9 (overlapping pin 9!) */
    nami_fdt_node_t fpc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "fpc,fpc1020");
    assert(fpc >= 0);
    nami_fdt_node_t frst_n = NAMI_FDT_NODE_INVALID, firq_n = NAMI_FDT_NODE_INVALID;
    uint32_t frst_pin = 0, firq_pin = 0, frst_ph = 0, firq_ph = 0;
    uint64_t frst_pa = 0, firq_pa = 0;
    assert(nami_fdt_get_gpio(fpc, "fpc,gpio_rst", 0, &frst_n, &frst_pin, NULL));
    assert(nami_fdt_get_gpio(fpc, "fpc,gpio_irq", 0, &firq_n, &firq_pin, NULL));
    assert(frst_pin == 9u && firq_pin == 9u);
    periph_fdt_gpio_ctrl_meta(frst_n, &frst_ph, &frst_pa);
    periph_fdt_gpio_ctrl_meta(firq_n, &firq_ph, &firq_pa);
    nami_gpio_ctrl_t *fpc_rst_c = periph_resolve_gpio_ctrl(frst_ph, frst_pa);
    nami_gpio_ctrl_t *fpc_irq_c = periph_resolve_gpio_ctrl(firq_ph, firq_pa);
    assert(fpc_rst_c != fpc_irq_c);
    assert(nami_gpio_ctrl_write(fpc_rst_c, frst_pin, 1) == 0);
    assert(g_bank0.pin_val[9] == 1u && g_bank1.pin_val[9] == 0u);
    assert(nami_gpio_ctrl_irq_attach(fpc_irq_c, firq_pin, NAMI_GPIO_IRQ_EDGE_RISING, dummy_isr, &weight) == 0);
    assert(g_bank1.irq_attach_cnt[9] == 1u && g_bank0.irq_attach_cnt[9] == 0u);

    /* 2c. st21nfc: ven = bank0:pin12, irq = bank1:pin12 (overlapping pin 12!) */
    nami_fdt_node_t nfc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "st,st21nfc");
    assert(nfc >= 0);
    nami_fdt_node_t nven_n = NAMI_FDT_NODE_INVALID, nirq_n = NAMI_FDT_NODE_INVALID;
    uint32_t nven_pin = 0, nirq_pin = 0, nven_ph = 0, nirq_ph = 0;
    uint64_t nven_pa = 0, nirq_pa = 0;
    assert(nami_fdt_get_gpio(nfc, "reset-gpios", 0, &nven_n, &nven_pin, NULL));
    assert(nami_fdt_get_gpio(nfc, "irq-gpios", 0, &nirq_n, &nirq_pin, NULL));
    assert(nven_pin == 12u && nirq_pin == 12u);
    periph_fdt_gpio_ctrl_meta(nven_n, &nven_ph, &nven_pa);
    periph_fdt_gpio_ctrl_meta(nirq_n, &nirq_ph, &nirq_pa);
    nami_gpio_ctrl_t *nfc_ven_c = periph_resolve_gpio_ctrl(nven_ph, nven_pa);
    nami_gpio_ctrl_t *nfc_irq_c = periph_resolve_gpio_ctrl(nirq_ph, nirq_pa);
    assert(nfc_ven_c != nfc_irq_c);
    g_bank1.pin_val[12] = 1u;
    assert(nami_gpio_ctrl_config(nfc_ven_c, nven_pin, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_LOW,
        NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(g_bank0.pin_val[12] == 0u && nami_gpio_ctrl_read(nfc_irq_c, nirq_pin) == 1);

    /* 2d. cs35l41 (bank1:3), rt5514 (bank1:4), drv2624 (bank0:6) */
    nami_fdt_node_t cs = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "cirrus,cs35l41");
    nami_fdt_node_t rt = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "realtek,rt5514");
    nami_fdt_node_t hp = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "ti,drv2624");
    assert(cs >= 0 && rt >= 0 && hp >= 0);
    nami_fdt_node_t cn = NAMI_FDT_NODE_INVALID, rn = NAMI_FDT_NODE_INVALID, hn = NAMI_FDT_NODE_INVALID;
    uint32_t cpin = 0, rpin = 0, hpin = 0, cph = 0, rph = 0, hph = 0;
    uint64_t cpa = 0, rpa = 0, hpa = 0;
    assert(nami_fdt_get_gpio(cs, "reset-gpios", 0, &cn, &cpin, NULL));
    assert(nami_fdt_get_gpio(rt, "reset-gpios", 0, &rn, &rpin, NULL));
    assert(nami_fdt_get_gpio(hp, "ti,reset-gpio", 0, &hn, &hpin, NULL));
    periph_fdt_gpio_ctrl_meta(cn, &cph, &cpa);
    periph_fdt_gpio_ctrl_meta(rn, &rph, &rpa);
    periph_fdt_gpio_ctrl_meta(hn, &hph, &hpa);
    assert(nami_gpio_ctrl_config(periph_resolve_gpio_ctrl(cph, cpa), cpin,
        NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(nami_gpio_ctrl_config(periph_resolve_gpio_ctrl(rph, rpa), rpin,
        NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(nami_gpio_ctrl_config(periph_resolve_gpio_ctrl(hph, hpa), hpin,
        NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_NONE, 2u, 0u) == 0);
    assert(g_bank1.pin_val[3] == 1u && g_bank0.pin_val[3] == 0u);
    assert(g_bank1.pin_val[4] == 1u && g_bank0.pin_val[4] == 0u);
    assert(g_bank0.pin_val[6] == 1u && g_bank1.pin_val[6] == 0u);

    /* Case 3: ctrl_phandle == 0 fallback routes cleanly to nami_gpio_default() (bank0) */
    nami_gpio_ctrl_t *def_c = periph_resolve_gpio_ctrl(0u, 0ULL);
    assert(def_c == nami_gpio_default());
    assert(nami_gpio_ctrl_write(def_c, 2u, 1) == 0);
    assert(g_bank0.pin_val[2] == 1u && g_bank1.pin_val[2] == 0u);

    /* Case 4: Single-controller Pixel 5 TLMM fallback (registered via nami_gpio_register with phandle=0) */
    nami_bus_reset_for_test();
    memset(&g_tlmm, 0, sizeof(g_tlmm));
    g_tlmm.name = "qcom-tlmm";
    assert(nami_gpio_register_controller(&g_mock_ops, &g_tlmm, 0ULL, 0u) == 0);
    nami_gpio_ctrl_t *tlmm_c = periph_resolve_gpio_ctrl(0x10u, 0x0f000000ULL);
    assert(tlmm_c != NULL && tlmm_c == nami_gpio_default());
    assert(nami_gpio_ctrl_write(tlmm_c, 16u, 1) == 0);
    assert(g_tlmm.pin_val[16] == 1u);

    free(buf);
    printf("SYS66_GPIO_PHANDLE_OK\n");
    return 0;
}
"""

POWER_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bsd/dev/nami/periph/nami_charge_model.h"

int
main(void)
{
    /* 1. Fuel-gauge learned capacity sanity bounds */
    /* Pixel 5 redfin: 4000 mAh -> [2000, 5000] */
    assert(!nami_fg_learned_cap_valid(0u, 4000u));
    assert(!nami_fg_learned_cap_valid(1999u, 4000u));
    assert(nami_fg_learned_cap_valid(2000u, 4000u));
    assert(nami_fg_learned_cap_valid(4000u, 4000u));
    assert(nami_fg_learned_cap_valid(4080u, 4000u));
    assert(nami_fg_learned_cap_valid(5000u, 4000u));
    assert(!nami_fg_learned_cap_valid(5001u, 4000u));
    assert(!nami_fg_learned_cap_valid(0xffffu, 4000u));

    /* Pixel 5a barbet: 4680 mAh -> [2340, 5850] (previously rejected by <= 4500u!) */
    assert(!nami_fg_learned_cap_valid(2339u, 4680u));
    assert(nami_fg_learned_cap_valid(2340u, 4680u));
    assert(nami_fg_learned_cap_valid(4680u, 4680u));
    assert(nami_fg_learned_cap_valid(5850u, 4680u));
    assert(!nami_fg_learned_cap_valid(5851u, 4680u));

    /* Pixel 7 Pro cheetah: 5000 mAh -> [2500, 6250] */
    assert(!nami_fg_learned_cap_valid(2499u, 5000u));
    assert(nami_fg_learned_cap_valid(2500u, 5000u));
    assert(nami_fg_learned_cap_valid(5000u, 5000u));
    assert(nami_fg_learned_cap_valid(6250u, 5000u));
    assert(!nami_fg_learned_cap_valid(6251u, 5000u));

    /* Small cell (800 mAh -> [400, 1000]) and large tablet cell (18000 mAh -> [9000, 20000]) */
    assert(!nami_fg_learned_cap_valid(399u, 800u));
    assert(nami_fg_learned_cap_valid(400u, 800u));
    assert(nami_fg_learned_cap_valid(1000u, 800u));
    assert(!nami_fg_learned_cap_valid(1001u, 800u));
    assert(!nami_fg_learned_cap_valid(8999u, 18000u));
    assert(nami_fg_learned_cap_valid(9000u, 18000u));
    assert(nami_fg_learned_cap_valid(20000u, 18000u));
    assert(!nami_fg_learned_cap_valid(20001u, 18000u));

    /* Missing board profile (design_mah == 0): fallback [500, 15000] */
    assert(!nami_fg_learned_cap_valid(0u, 0u));
    assert(!nami_fg_learned_cap_valid(499u, 0u));
    assert(nami_fg_learned_cap_valid(500u, 0u));
    assert(nami_fg_learned_cap_valid(4680u, 0u));
    assert(nami_fg_learned_cap_valid(5000u, 0u));
    assert(nami_fg_learned_cap_valid(15000u, 0u));
    assert(!nami_fg_learned_cap_valid(15001u, 0u));
    assert(!nami_fg_learned_cap_valid(0xffffu, 0u));

    /* 2. Cluster-count-agnostic BCL frequency cap table */
    char buf[64];

    /* 0 domains (cpufreq absent) */
    assert(nami_bcl_cap_khz_for_dom(1, 0u, 0u) == 0u);
    nami_bcl_format_caps_mhz(1, 0u, buf, sizeof(buf));
    assert(strcmp(buf, "none") == 0);

    /* 1 cluster (homogeneous) */
    assert(nami_bcl_cap_khz_for_dom(0, 0u, 1u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(1, 0u, 1u) == 1800000u);
    assert(nami_bcl_cap_khz_for_dom(2, 0u, 1u) == 1200000u);
    assert(nami_bcl_cap_khz_for_dom(2, 1u, 1u) == 0u);
    nami_bcl_format_caps_mhz(1, 1u, buf, sizeof(buf));
    assert(strcmp(buf, "1800") == 0);
    nami_bcl_format_caps_mhz(2, 1u, buf, sizeof(buf));
    assert(strcmp(buf, "1200") == 0);

    /* 2 clusters (big.LITTLE) */
    assert(nami_bcl_cap_khz_for_dom(1, 0u, 2u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(1, 1u, 2u) == 1800000u);
    assert(nami_bcl_cap_khz_for_dom(2, 0u, 2u) == 1500000u);
    assert(nami_bcl_cap_khz_for_dom(2, 1u, 2u) == 1200000u);
    nami_bcl_format_caps_mhz(2, 2u, buf, sizeof(buf));
    assert(strcmp(buf, "1500/1200") == 0);

    /* 3 clusters (Pixel 5 exact parity) */
    assert(nami_bcl_cap_khz_for_dom(0, 0u, 3u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(0, 1u, 3u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(0, 2u, 3u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(1, 0u, 3u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(1, 1u, 3u) == 1800000u);
    assert(nami_bcl_cap_khz_for_dom(1, 2u, 3u) == 1800000u);
    assert(nami_bcl_cap_khz_for_dom(2, 0u, 3u) == 1500000u);
    assert(nami_bcl_cap_khz_for_dom(2, 1u, 3u) == 1200000u);
    assert(nami_bcl_cap_khz_for_dom(2, 2u, 3u) == 1200000u);
    nami_bcl_format_caps_mhz(0, 3u, buf, sizeof(buf));
    assert(strcmp(buf, "0/0/0") == 0);
    nami_bcl_format_caps_mhz(1, 3u, buf, sizeof(buf));
    assert(strcmp(buf, "0/1800/1800") == 0);
    nami_bcl_format_caps_mhz(2, 3u, buf, sizeof(buf));
    assert(strcmp(buf, "1500/1200/1200") == 0);

    /* 4 clusters (quad-domain SoC) */
    assert(nami_bcl_cap_khz_for_dom(1, 0u, 4u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(1, 3u, 4u) == 1800000u);
    assert(nami_bcl_cap_khz_for_dom(2, 0u, 4u) == 1500000u);
    assert(nami_bcl_cap_khz_for_dom(2, 3u, 4u) == 1200000u);
    nami_bcl_format_caps_mhz(2, 4u, buf, sizeof(buf));
    assert(strcmp(buf, "1500/1200/1200/1200") == 0);

    /* Clamping & bounds safety */
    assert(nami_bcl_cap_khz_for_dom(-1, 1u, 3u) == 0u);
    assert(nami_bcl_cap_khz_for_dom(99, 1u, 3u) == 1200000u);
    assert(nami_bcl_cap_khz_for_dom(2, 5u, 4u) == 0u);
    char tiny[6];
    nami_bcl_format_caps_mhz(2, 4u, tiny, sizeof(tiny));
    assert(tiny[5] == '\0' && strncmp(tiny, "1500/", 5) == 0);

    printf("SYS66_POWER_MODEL_OK\n");
    return 0;
}
"""


class TestSys66GpioAndPower(unittest.TestCase):
    def test_multi_controller_gpio_phandle_routing(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys66-gpio-") as td:
            t = Path(td)
            dtb = t / "multi.dtb"
            src = t / "gpio_test.c"
            exe = t / "gpio_test"
            dtb.write_bytes(multi_ctrl_dtb())
            src.write_text(GPIO_HARNESS_C, encoding="utf-8")
            res = subprocess.run(
                [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{CORE_DIR}", str(NAMI_FDT_C), str(NAMI_BUS_C), str(src), "-o", str(exe)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe), str(dtb)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS66_GPIO_PHANDLE_OK", run.stdout)

    def test_qg_capacity_and_bcl_clusters_c11_and_cpp20(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys66-pwr-") as td:
            t = Path(td)
            src_c = t / "power_test.c"
            exe_c = t / "power_test_c"
            src_c.write_text(POWER_HARNESS_C, encoding="utf-8")
            res = subprocess.run(
                [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{XNU_SRC}", str(src_c), "-o", str(exe_c)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, f"C11 compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe_c)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"C11 run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS66_POWER_MODEL_OK", run.stdout)

            if cxx:
                src_cpp = t / "power_test.cpp"
                exe_cpp = t / "power_test_cpp"
                src_cpp.write_text(POWER_HARNESS_C, encoding="utf-8")
                res2 = subprocess.run(
                    [cxx, "-std=gnu++20", "-O2", "-Wall", "-Wextra", "-Werror",
                     f"-I{XNU_SRC}", str(src_cpp), "-o", str(exe_cpp)],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(res2.returncode, 0, f"C++20 compile failed:\n{res2.stderr}")
                run2 = subprocess.run([str(exe_cpp)], capture_output=True, text=True, check=False)
                self.assertEqual(run2.returncode, 0, f"C++20 run failed:\n{run2.stdout}\n{run2.stderr}")
                self.assertIn("SYS66_POWER_MODEL_OK", run2.stdout)

    def test_periph_drivers_use_ctrl_gpio_and_generalized_limits(self) -> None:
        single_ctrl_re = re.compile(
            r"\bnami_gpio_(?:ready|pin_ready|config|read|write|irq_attach|irq_detach|irq_set_mask|get_info)\s*\("
        )
        for fname in (
            "nami_sects.c",
            "nami_fpc.c",
            "nami_periph_nfc.c",
            "nami_cs35l41.c",
            "nami_rt5514.c",
            "nami_periph_haptic.c",
        ):
            text = (PERIPH_DIR / fname).read_text(encoding="utf-8")
            self.assertIsNone(
                single_ctrl_re.search(text),
                f"{fname}: still calls single-controller nami_gpio_*()",
            )
            self.assertIn("nami_gpio_find_by_phandle", text, f"{fname}: missing nami_gpio_find_by_phandle")
            self.assertIn("nami_gpio_ctrl_", text, f"{fname}: missing nami_gpio_ctrl_* calls")

        qg_text = (PERIPH_DIR / "nami_qcom_qg.c").read_text(encoding="utf-8")
        self.assertNotIn("<= 4500u", qg_text, "nami_qcom_qg.c still hardcodes 4500 mAh ceiling")
        self.assertIn("nami_fg_learned_cap_valid", qg_text)

        chg_text = (PERIPH_DIR / "nami_charger.c").read_text(encoding="utf-8")
        self.assertNotIn("bcl_cap_khz[3][3]", chg_text, "nami_charger.c still hardcodes bcl_cap_khz[3][3]")
        self.assertIn("nami_cpufreq_ndom()", chg_text)
        self.assertIn("nami_bcl_cap_khz_for_dom", chg_text)


if __name__ == "__main__":
    unittest.main()
