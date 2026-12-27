#!/usr/bin/env python3
"""Host unit tests for SYS-17 peripheral FDT bindings (positive + negative missing/disabled).

Builds flattened DTBs matching Pixel 5's downstream bindings (plus mono-amp, TLMM
volume-up, and disabled/empty negative DTBs), compiles a small C harness directly
against xnu/src/bsd/dev/nami/core/nami_fdt.c, and verifies every SYS-17 peripheral
binding resolves the exact Pixel 5 buses, GPIOs, SPMI SIDs/bases, and ADC channels
while cleanly declining absent or status="disabled" nodes.
"""
from __future__ import annotations

import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
NAMI_FDT_C = REPO / "xnu/src/bsd/dev/nami/core/nami_fdt.c"
CORE_INC = REPO / "xnu/src/bsd/dev/nami/core"

# Minimal FDT builder (devicetree-spec v0.4)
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


def redfin_periph_tree(
    disable: set[str] | None = None,
    mono_amp: bool = False,
    tlmm_volup: bool = False,
) -> dict:
    dis = disable or set()

    def st(key: str) -> bytes:
        return cstr("disabled") if key in dis else cstr("ok")

    PH_TLMM = 0x10
    PH_PDC = 0x20
    PH_PM7250B_GPIO = 0x5C
    PH_PM8150L_GPIO = 0x5D
    PH_VADC2 = 0x05
    PH_RST_TOP = 0x79
    PH_RST_BOT = 0x7B
    PH_L17 = 0x31A

    cs_children = {
        "drv2624@5a": {
            "props": {
                "compatible": cstr("ti,drv2624"),
                "reg": u32s(0x5A),
                "ti,reset-gpio": u32s(PH_PM7250B_GPIO, 1, 0),
                "ti,rated-voltage": u32s(0x6D),
                "ti,odclamp-voltage": u32s(0xA1),
                "ti,lra-frequency": u32s(0xAC),
                "ti,ol-lra-frequency": u32s(0x9B),
                "status": st("drv2624"),
            },
        },
        "cs35l41@40": {
            "props": {
                "compatible": cstr("cirrus,cs35l41"),
                "reg": u32s(0x40),
                "reset-gpios": u32s(PH_PM8150L_GPIO, 11, 0),
                "pinctrl-0": u32s(PH_RST_TOP),
                "cirrus,left-channel-amp": b"",
                "cirrus,boost-peak-milliamp": u32s(3700),
                "cirrus,boost-ind-nanohenry": u32s(1000),
                "cirrus,boost-cap-microfarad": u32s(15),
                "status": st("cs35l41"),
            },
        },
    }
    if not mono_amp:
        cs_children["cs35l41@41"] = {
            "props": {
                "compatible": cstr("cirrus,cs35l41"),
                "reg": u32s(0x41),
                "reset-gpios": u32s(PH_PM8150L_GPIO, 10, 0),  # stale DT entry overridden by pinctrl-0
                "pinctrl-0": u32s(PH_RST_BOT),
                "cirrus,right-channel-amp": b"",
                "cirrus,tuning-has-prefix": b"",
                "sound-name-prefix": cstr("R"),
                "status": st("cs35l41"),
            },
        }

    volup_gpio = u32s(PH_TLMM, 85, 0) if tlmm_volup else u32s(PH_PM8150L_GPIO, 5, 1)

    return {
        "props": {
            "model": cstr("Google Pixel 5 (test)"),
            "compatible": cstr("google,redfin-sm7250", "qcom,sm7250"),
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
                    "pinctrl@f000000": {
                        "props": {
                            "compatible": cstr("qcom,lito-pinctrl"),
                            "reg": u32s(0x0F000000, 0x1000000),
                            "gpio-controller": b"",
                            "#gpio-cells": u32s(2),
                            "phandle": u32s(PH_TLMM),
                        },
                    },
                    "pdc@b220000": {
                        "props": {
                            "compatible": cstr("qcom,lito-pdc"),
                            "reg": u32s(0x0B220000, 0x30000),
                            "interrupt-controller": b"",
                            "#interrupt-cells": u32s(2),
                            "qcom,pdc-ranges": u32s(0, 480, 16),
                            "phandle": u32s(PH_PDC),
                        },
                    },
                    "rsc@18200000": {
                        "props": {},
                        "children": {
                            "rpmh-regulator-ldoa17": {
                                "props": {
                                    "compatible": cstr("qcom,rpmh-vrm-regulator"),
                                    "qcom,resource-name": cstr("ldoa17"),
                                },
                                "children": {
                                    "regulator-pm8150-l17": {
                                        "props": {
                                            "regulator-min-microvolt": u32s(3304000),
                                            "regulator-max-microvolt": u32s(3304000),
                                            "phandle": u32s(PH_L17),
                                        },
                                    },
                                },
                            },
                        },
                    },
                    "spi@880000": {
                        "props": {
                            "compatible": cstr("qcom,geni-spi"),
                            "reg": u32s(0x00880000, 0x4000),
                            "#address-cells": u32s(1),
                            "#size-cells": u32s(0),
                            "status": st("se0"),
                        },
                        "children": {
                            "touchscreen@0": {
                                "props": {
                                    "compatible": cstr("sec,sec_ts"),
                                    "reg": u32s(0),
                                    "spi-cpol": b"",
                                    "spi-cpha": b"",
                                    "sec,irq_gpio": u32s(PH_TLMM, 9, 0),
                                    "sec,reset_gpio": u32s(PH_TLMM, 8, 0),
                                    "sec,switch_gpio": u32s(PH_TLMM, 35, 0),
                                    "sec,max_coords": u32s(1080, 2340),
                                    "avdd-supply": u32s(PH_L17),
                                    "status": st("sec_ts"),
                                },
                            },
                        },
                    },
                    "i2c@984000": {
                        "props": {
                            "compatible": cstr("qcom,geni-i2c"),
                            "reg": u32s(0x00984000, 0x4000),
                            "#address-cells": u32s(1),
                            "#size-cells": u32s(0),
                            "status": st("se7"),
                        },
                        "children": {
                            "st21nfc@08": {
                                "props": {
                                    "compatible": cstr("st,st21nfc"),
                                    "reg": u32s(0x08),
                                    "reset-gpios": u32s(PH_TLMM, 12, 0),
                                    "irq-gpios": u32s(PH_TLMM, 34, 0),
                                    "pidle-gpios": u32s(PH_TLMM, 69, 0),
                                    "clkreq-gpios": u32s(PH_TLMM, 58, 0),
                                    "status": st("st21nfc"),
                                },
                            },
                        },
                    },
                    "i2c@98c000": {
                        "props": {
                            "compatible": cstr("qcom,geni-i2c"),
                            "reg": u32s(0x0098C000, 0x4000),
                            "qcom,clk-freq-out": u32s(400000),
                            "#address-cells": u32s(1),
                            "#size-cells": u32s(0),
                            "status": st("se9"),
                        },
                        "children": cs_children,
                    },
                    "fp_fpc1020": {
                        "props": {
                            "compatible": cstr("fpc,fpc1020"),
                            "fpc,gpio_rst": u32s(PH_TLMM, 16, 0),
                            "fpc,gpio_irq": u32s(PH_TLMM, 112, 0),
                            "status": st("fpc"),
                        },
                    },
                    "gpio_keys": {
                        "props": {
                            "compatible": cstr("gpio-keys"),
                            "status": st("gpio_keys"),
                        },
                        "children": {
                            "vol_up": {
                                "props": {
                                    "label": cstr("volume_up"),
                                    "gpios": volup_gpio,
                                    "linux,code": u32s(0x73),
                                },
                            },
                        },
                    },
                    "qcom,spmi@c440000": {
                        "props": {
                            "compatible": cstr("qcom,spmi-pmic-arb"),
                            "reg": u32s(0xC440000, 0x1100),
                            "qcom,ee": u32s(0),
                            "interrupts-extended": u32s(PH_PDC, 1, 4),
                            "#address-cells": u32s(2),
                            "#size-cells": u32s(0),
                        },
                        "children": {
                            "qcom,pm8150@0": {
                                "props": {
                                    "compatible": cstr("qcom,spmi-pmic"),
                                    "reg": u32s(0, 0),
                                    "#address-cells": u32s(2),
                                    "#size-cells": u32s(0),
                                },
                                "children": {
                                    "qcom,power-on@800": {
                                        "props": {
                                            "compatible": cstr("qcom,qpnp-power-on"),
                                            "reg": u32s(0x800, 0x100),
                                            "status": st("pon"),
                                        },
                                        "children": {
                                            "qcom,pon_1": {"props": {"qcom,pon-type": u32s(0), "linux,code": u32s(0x74)}},
                                            "qcom,pon_2": {"props": {"qcom,pon-type": u32s(1), "linux,code": u32s(0x72)}},
                                        },
                                    },
                                    "qcom,pm8150_rtc": {
                                        "props": {
                                            "compatible": cstr("qcom,pm8941-rtc"),
                                            "interrupts": u32s(0, 0x61, 1, 0),
                                        },
                                    },
                                    "qcom,temp-alarm@2400": {
                                        "props": {"compatible": cstr("qcom,spmi-temp-alarm"), "reg": u32s(0x2400, 0x100)},
                                    },
                                },
                            },
                            "qcom,pm7250b@2": {
                                "props": {
                                    "compatible": cstr("qcom,spmi-pmic"),
                                    "reg": u32s(2, 0),
                                    "#address-cells": u32s(2),
                                    "#size-cells": u32s(0),
                                },
                                "children": {
                                    "pinctrl@c000": {
                                        "props": {
                                            "compatible": cstr("qcom,spmi-gpio"),
                                            "reg": u32s(0xC000, 0xC00),
                                            "gpio-controller": b"",
                                            "#gpio-cells": u32s(2),
                                            "phandle": u32s(PH_PM7250B_GPIO),
                                        },
                                        "children": {
                                            "audio_ldo1": {
                                                "props": {"pins": cstr("gpio6"), "power-source": u32s(1)},
                                            },
                                            "reset_pin_bottom_default": {
                                                "props": {"pins": cstr("gpio11"), "output-high": b"", "phandle": u32s(PH_RST_BOT)},
                                            },
                                        },
                                    },
                                    "qcom,qpnp-smb5": {
                                        "props": {
                                            "compatible": cstr("qcom,qpnp-smb5"),
                                            "#address-cells": u32s(1),
                                            "#size-cells": u32s(1),
                                            "status": st("smb5"),
                                        },
                                        "children": {
                                            "qcom,chgr@1000": {"props": {"reg": u32s(0x1000, 0x100)}},
                                            "qcom,dcdc@1100": {"props": {"reg": u32s(0x1100, 0x100)}},
                                            "qcom,batif@1200": {"props": {"reg": u32s(0x1200, 0x100)}},
                                            "qcom,usb@1300": {"props": {"reg": u32s(0x1300, 0x100)}},
                                            "qcom,dc@1400": {"props": {"reg": u32s(0x1400, 0x100)}},
                                            "qcom,typec@1500": {"props": {"reg": u32s(0x1500, 0x100)}},
                                            "qcom,misc@1600": {"props": {"reg": u32s(0x1600, 0x100)}},
                                        },
                                    },
                                    "qcom,usb-pdphy@1700": {
                                        "props": {"compatible": cstr("qcom,qpnp-pdphy"), "reg": u32s(0x1700, 0x100)},
                                    },
                                    "bcl@1d00": {
                                        "props": {"compatible": cstr("qcom,bcl-v5"), "reg": u32s(0x1D00, 0x100)},
                                    },
                                    "vadc@3100": {
                                        "props": {
                                            "compatible": cstr("qcom,spmi-adc5"),
                                            "reg": u32s(0x3100, 0x100),
                                            "phandle": u32s(PH_VADC2),
                                        },
                                        "children": {
                                            "vbat_sns@84": {"props": {"reg": u32s(0x84), "label": cstr("vbat_sns")}},
                                            "usb_in_v_div_16@8": {"props": {"reg": u32s(0x08), "label": cstr("usb_in_v_div_16")}},
                                        },
                                    },
                                    "qpnp,qg": {
                                        "props": {
                                            "compatible": cstr("qcom,qpnp-qg"),
                                            "io-channels": u32s(PH_VADC2, 0x4A, PH_VADC2, 0x4B),
                                            "io-channel-names": cstr("batt-therm", "batt-id"),
                                            "status": st("qg"),
                                        },
                                        "children": {
                                            "qcom,qgauge@4800": {"props": {"reg": u32s(0x4800, 0x100), "status": cstr("okay")}},
                                            "qcom,qg-sdam@b100": {"props": {"reg": u32s(0xB100, 0x100), "status": cstr("okay")}},
                                        },
                                    },
                                },
                            },
                            "qcom,pm8150l@4": {
                                "props": {
                                    "compatible": cstr("qcom,spmi-pmic"),
                                    "reg": u32s(4, 0),
                                    "#address-cells": u32s(2),
                                    "#size-cells": u32s(0),
                                },
                                "children": {
                                    "qcom,temp-alarm@2400": {
                                        "props": {"compatible": cstr("qcom,spmi-temp-alarm"), "reg": u32s(0x2400, 0x100)},
                                    },
                                    "pinctrl@c000": {
                                        "props": {
                                            "compatible": cstr("qcom,spmi-gpio"),
                                            "reg": u32s(0xC000, 0xC00),
                                            "gpio-controller": b"",
                                            "#gpio-cells": u32s(2),
                                            "phandle": u32s(PH_PM8150L_GPIO),
                                        },
                                        "children": {
                                            "reset_pin_top_default": {
                                                "props": {"pins": cstr("gpio11"), "power-source": u32s(1), "phandle": u32s(PH_RST_TOP)},
                                            },
                                        },
                                    },
                                },
                            },
                            "qcom,pm8150l@5": {
                                "props": {
                                    "compatible": cstr("qcom,spmi-pmic"),
                                    "reg": u32s(5, 0),
                                    "#address-cells": u32s(2),
                                    "#size-cells": u32s(0),
                                },
                                "children": {
                                    "qcom,leds@d300": {
                                        "props": {
                                            "compatible": cstr("qcom,qpnp-flash-led-v2"),
                                            "reg": u32s(0xD300, 0x100),
                                            "status": st("torch"),
                                        },
                                        "children": {
                                            "qcom,torch_0": {"props": {"label": cstr("torch"), "qcom,id": u32s(0)}},
                                            "qcom,torch_1": {"props": {"label": cstr("torch"), "qcom,id": u32s(1)}},
                                            "qcom,torch_2": {"props": {"label": cstr("torch"), "qcom,id": u32s(2), "status": cstr("disabled")}},
                                        },
                                    },
                                },
                            },
                        },
                    },
                },
            },
        },
    }


HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nami_fdt.h"

static bool fdt_pmic_sid(nami_fdt_node_t n, unsigned *out_sid) {
    for (nami_fdt_node_t cur = nami_fdt_parent(n); cur >= 0; cur = nami_fdt_parent(cur)) {
        if (nami_fdt_node_is_compatible(cur, "qcom,spmi-pmic")) {
            uint32_t sid = 0;
            if (nami_fdt_get_u32_index(cur, "reg", 0, &sid) && sid <= 15u) {
                *out_sid = sid;
                return true;
            }
        }
    }
    return false;
}

static bool parse_gpio_name(const char *s, unsigned *out) {
    if (!s || strncmp(s, "gpio", 4) != 0) return false;
    unsigned v = 0;
    for (const char *p = s + 4; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (unsigned)(*p - '0');
    }
    if (v == 0) return false;
    *out = v;
    return true;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) return 2;
    fclose(f);

    if (!nami_fdt_init_blob(buf, (size_t)sz)) {
        fprintf(stderr, "nami_fdt_init_blob failed\n");
        return 1;
    }

    /* 1. FPC */
    nami_fdt_node_t fpc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "fpc,fpc1020");
    if (fpc >= 0) {
        uint32_t rst = 0, irq = 0;
        if (nami_fdt_get_gpio(fpc, "fpc,gpio_rst", 0, NULL, &rst, NULL) &&
            nami_fdt_get_gpio(fpc, "fpc,gpio_irq", 0, NULL, &irq, NULL))
            printf("FPC ok rst=%u irq=%u\n", rst, irq);
    } else {
        printf("FPC absent\n");
    }

    /* 2. DRV2624 */
    nami_fdt_node_t hap = NAMI_FDT_NODE_INVALID, hpar = NAMI_FDT_NODE_INVALID;
    while ((hap = nami_fdt_next_node(hap, NULL)) >= 0) {
        if (!nami_fdt_node_enabled(hap) || !nami_fdt_node_is_compatible(hap, "ti,drv2624")) continue;
        hpar = nami_fdt_parent(hap);
        if (hpar >= 0 && nami_fdt_node_enabled(hpar)) break;
    }
    if (hap >= 0) {
        uint64_t se = 0; uint32_t addr = 0, pin = 0, base = 0, rated = 0;
        unsigned sid = 0; nami_fdt_node_t ctrl = NAMI_FDT_NODE_INVALID;
        nami_fdt_get_reg(hpar, 0, &se, NULL);
        nami_fdt_get_u32_index(hap, "reg", 0, &addr);
        nami_fdt_get_gpio(hap, "ti,reset-gpio", 0, &ctrl, &pin, NULL);
        fdt_pmic_sid(ctrl, &sid);
        nami_fdt_get_u32_index(ctrl, "reg", 0, &base);
        nami_fdt_get_u32(hap, "ti,rated-voltage", &rated);
        printf("HAP ok se=0x%llx addr=0x%x rst=%u:0x%x rated=%u\n",
               (unsigned long long)se, addr, sid, base + (pin - 1u) * 0x100u, rated);
    } else {
        printf("HAP absent\n");
    }

    /* 3. SEC_TS */
    nami_fdt_node_t ts = NAMI_FDT_NODE_INVALID, tpar = NAMI_FDT_NODE_INVALID;
    while ((ts = nami_fdt_next_node(ts, NULL)) >= 0) {
        if (!nami_fdt_node_enabled(ts) || !nami_fdt_node_is_compatible(ts, "sec,sec_ts")) continue;
        tpar = nami_fdt_parent(ts);
        if (tpar >= 0 && nami_fdt_node_enabled(tpar)) break;
    }
    if (ts >= 0) {
        uint64_t se = 0; uint32_t cs = 0, irq = 0, rst = 0, sw = 0, w = 0, h = 0, ph = 0, uv = 0;
        nami_fdt_get_reg(tpar, 0, &se, NULL);
        nami_fdt_get_u32_index(ts, "reg", 0, &cs);
        nami_fdt_get_gpio(ts, "sec,irq_gpio", 0, NULL, &irq, NULL);
        nami_fdt_get_gpio(ts, "sec,reset_gpio", 0, NULL, &rst, NULL);
        nami_fdt_get_gpio(ts, "sec,switch_gpio", 0, NULL, &sw, NULL);
        nami_fdt_get_u32_index(ts, "sec,max_coords", 0, &w);
        nami_fdt_get_u32_index(ts, "sec,max_coords", 1, &h);
        const char *rname = "none";
        if (nami_fdt_get_u32(ts, "avdd-supply", &ph)) {
            nami_fdt_node_t rn = nami_fdt_find_phandle(ph);
            nami_fdt_node_t rp = nami_fdt_parent(rn);
            rname = nami_fdt_get_string(rp, "qcom,resource-name");
            nami_fdt_get_u32(rn, "regulator-max-microvolt", &uv);
        }
        printf("TS ok se=0x%llx cs=%u irq=%u rst=%u sw=%u coords=%ux%u avdd=%s:%u\n",
               (unsigned long long)se, cs, irq, rst, sw, w, h, rname, uv / 1000u);
    } else {
        printf("TS absent\n");
    }

    /* 4. CS35L41 */
    nami_fdt_node_t cs = NAMI_FDT_NODE_INVALID;
    int ncs = 0;
    while ((cs = nami_fdt_next_node(cs, NULL)) >= 0) {
        if (!nami_fdt_node_enabled(cs) || !nami_fdt_node_is_compatible(cs, "cirrus,cs35l41")) continue;
        nami_fdt_node_t p = nami_fdt_parent(cs);
        if (p < 0 || !nami_fdt_node_enabled(p)) continue;
        uint64_t se = 0; uint32_t addr = 0, ph = 0, cbase = 0;
        unsigned sid = 0, pin = 0;
        nami_fdt_get_reg(p, 0, &se, NULL);
        nami_fdt_get_u32_index(cs, "reg", 0, &addr);
        nami_fdt_get_u32_index(cs, "pinctrl-0", 0, &ph);
        nami_fdt_node_t pn = nami_fdt_find_phandle(ph);
        nami_fdt_node_t ctrl = nami_fdt_parent(pn);
        parse_gpio_name(nami_fdt_get_string(pn, "pins"), &pin);
        fdt_pmic_sid(ctrl, &sid);
        nami_fdt_get_u32_index(ctrl, "reg", 0, &cbase);
        uint32_t vin = 99;
        bool has_vin = nami_fdt_get_u32(pn, "power-source", &vin);
        const char *pfx = nami_fdt_get_string(cs, "sound-name-prefix");
        printf("CS%d ok se=0x%llx addr=0x%x rst=%u:0x%x vin=%d pfx=%s\n",
               ncs, (unsigned long long)se, addr, sid, cbase + (pin - 1u) * 0x100u,
               has_vin ? (int)vin : -1, pfx ? pfx : "");
        ncs++;
    }
    if (ncs == 0) printf("CS absent\n");

    /* 5. ST21NFC */
    nami_fdt_node_t nfc = NAMI_FDT_NODE_INVALID, npar = NAMI_FDT_NODE_INVALID;
    while ((nfc = nami_fdt_next_node(nfc, NULL)) >= 0) {
        if (!nami_fdt_node_enabled(nfc) || !nami_fdt_node_is_compatible(nfc, "st,st21nfc")) continue;
        npar = nami_fdt_parent(nfc);
        if (npar >= 0 && nami_fdt_node_enabled(npar)) break;
    }
    if (nfc >= 0) {
        uint64_t se = 0; uint32_t addr = 0, ven = 0, irq = 0, pidle = 0, clkreq = 0;
        nami_fdt_get_reg(npar, 0, &se, NULL);
        nami_fdt_get_u32_index(nfc, "reg", 0, &addr);
        nami_fdt_get_gpio(nfc, "reset-gpios", 0, NULL, &ven, NULL);
        nami_fdt_get_gpio(nfc, "irq-gpios", 0, NULL, &irq, NULL);
        nami_fdt_get_gpio(nfc, "pidle-gpios", 0, NULL, &pidle, NULL);
        nami_fdt_get_gpio(nfc, "clkreq-gpios", 0, NULL, &clkreq, NULL);
        printf("NFC ok se=0x%llx addr=0x%x ven=%u irq=%u pidle=%u clkreq=%u\n",
               (unsigned long long)se, addr, ven, irq, pidle, clkreq);
    } else {
        printf("NFC absent\n");
    }

    /* 6. TORCH */
    nami_fdt_node_t fl = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-flash-led-v2");
    if (fl >= 0) {
        unsigned sid = 0, asid = 0; uint32_t base = 0, abase = 0; uint8_t mask = 0;
        fdt_pmic_sid(fl, &sid);
        nami_fdt_get_u32_index(fl, "reg", 0, &base);
        for (nami_fdt_node_t ch = nami_fdt_first_child(fl); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
            if (!nami_fdt_node_enabled(ch)) continue;
            const char *lbl = nami_fdt_get_string(ch, "label");
            uint32_t id = 0;
            if (lbl && strcmp(lbl, "torch") == 0 && nami_fdt_get_u32(ch, "qcom,id", &id))
                mask |= (uint8_t)(1u << id);
        }
        nami_fdt_node_t an = NAMI_FDT_NODE_INVALID;
        while ((an = nami_fdt_next_node(an, NULL)) >= 0) {
            if (!nami_fdt_node_enabled(an) || !nami_fdt_node_is_compatible(an, "qcom,spmi-temp-alarm")) continue;
            unsigned s = 0; uint32_t b = 0;
            if (fdt_pmic_sid(an, &s) && nami_fdt_get_u32_index(an, "reg", 0, &b) && s == (sid & ~1u)) {
                asid = s; abase = b; break;
            }
        }
        printf("TORCH ok fl=%u:0x%x mask=0x%x alarm=%u:0x%x\n", sid, base, mask, asid, abase);
    } else {
        printf("TORCH absent\n");
    }

    /* 7. KEYS */
    nami_fdt_node_t pon = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-power-on");
    nami_fdt_node_t gk = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "gpio-keys");
    if (pon >= 0 || gk >= 0) {
        unsigned psid = 0, vsid = 0; uint32_t pbase = 0, vpin = 0, vflags = 0, vbase = 0;
        bool is_tlmm = false;
        if (pon >= 0) { fdt_pmic_sid(pon, &psid); nami_fdt_get_u32_index(pon, "reg", 0, &pbase); }
        if (gk >= 0) {
            nami_fdt_node_t ch = nami_fdt_first_child(gk);
            nami_fdt_node_t ctrl = NAMI_FDT_NODE_INVALID;
            nami_fdt_get_gpio(ch, "gpios", 0, &ctrl, &vpin, &vflags);
            if (nami_fdt_node_is_compatible(ctrl, "qcom,spmi-gpio")) {
                fdt_pmic_sid(ctrl, &vsid);
                nami_fdt_get_u32_index(ctrl, "reg", 0, &vbase);
                vbase += (vpin - 1u) * 0x100u;
            } else {
                is_tlmm = true;
            }
        }
        if (is_tlmm)
            printf("KEYS ok pon=%u:0x%x volup=tlmm:%u:%u\n", psid, pbase, vpin, vflags & 1u);
        else
            printf("KEYS ok pon=%u:0x%x volup=spmi:%u:0x%x:%u\n", psid, pbase, vsid, vbase, vflags & 1u);
    } else {
        printf("KEYS absent\n");
    }

    /* 8. SMB5 + BCL + QG + ADC5 */
    nami_fdt_node_t smb = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-smb5");
    nami_fdt_node_t qg = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-qg");
    if (smb >= 0 && qg >= 0) {
        unsigned ssid = 0, qsid = 0, asid = 0;
        uint32_t chgr = 0, usb = 0, qbase = 0, sdam = 0, aph = 0, tch = 0, abase = 0;
        fdt_pmic_sid(smb, &ssid);
        for (nami_fdt_node_t ch = nami_fdt_first_child(smb); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
            if (nami_fdt_node_name_has_prefix(ch, "qcom,chgr@")) nami_fdt_get_u32_index(ch, "reg", 0, &chgr);
            if (nami_fdt_node_name_has_prefix(ch, "qcom,usb@")) nami_fdt_get_u32_index(ch, "reg", 0, &usb);
        }
        fdt_pmic_sid(qg, &qsid);
        for (nami_fdt_node_t ch = nami_fdt_first_child(qg); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
            if (nami_fdt_node_name_has_prefix(ch, "qcom,qgauge@")) nami_fdt_get_u32_index(ch, "reg", 0, &qbase);
            if (nami_fdt_node_name_has_prefix(ch, "qcom,qg-sdam@")) nami_fdt_get_u32_index(ch, "reg", 0, &sdam);
        }
        int ti = nami_fdt_stringlist_index(qg, "io-channel-names", "batt-therm");
        nami_fdt_get_u32_index(qg, "io-channels", (uint32_t)ti * 2u, &aph);
        nami_fdt_get_u32_index(qg, "io-channels", (uint32_t)ti * 2u + 1u, &tch);
        nami_fdt_node_t an = nami_fdt_find_phandle(aph);
        fdt_pmic_sid(an, &asid);
        nami_fdt_get_u32_index(an, "reg", 0, &abase);
        printf("PWR ok smb=%u:0x%x/0x%x qg=%u:0x%x sdam=0x%x adc=%u:0x%x:0x%x\n",
               ssid, chgr, usb, qsid, qbase, sdam, asid, abase, tch);
    } else {
        printf("PWR absent\n");
    }

    free(buf);
    return 0;
}
"""


class TestPeriphFdt(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="sys17_fdt_")
        cls._dir = Path(cls._tmp.name)
        src = cls._dir / "harness.c"
        src.write_text(HARNESS_C)
        cls._bin = cls._dir / "harness"
        cc = shutil.which("clang") or shutil.which("gcc")
        r = subprocess.run(
            [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{CORE_INC}",
             str(NAMI_FDT_C), str(src), "-o", str(cls._bin)],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            raise RuntimeError(f"harness build failed:\n{r.stdout}{r.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_dtb(self, tree: dict) -> list[str]:
        p = self._dir / "test.dtb"
        p.write_bytes(build_dtb(tree))
        r = subprocess.run([str(self._bin), str(p)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip().splitlines()

    def test_redfin_all_positive(self) -> None:
        lines = self.run_dtb(redfin_periph_tree())
        self.assertIn("FPC ok rst=16 irq=112", lines)
        self.assertIn("HAP ok se=0x98c000 addr=0x5a rst=2:0xc000 rated=109", lines)
        self.assertIn("TS ok se=0x880000 cs=0 irq=9 rst=8 sw=35 coords=1080x2340 avdd=ldoa17:3304", lines)
        self.assertIn("CS0 ok se=0x98c000 addr=0x40 rst=4:0xca00 vin=1 pfx=", lines)
        self.assertIn("CS1 ok se=0x98c000 addr=0x41 rst=2:0xca00 vin=-1 pfx=R", lines)
        self.assertIn("NFC ok se=0x984000 addr=0x8 ven=12 irq=34 pidle=69 clkreq=58", lines)
        self.assertIn("TORCH ok fl=5:0xd300 mask=0x3 alarm=4:0x2400", lines)
        self.assertIn("KEYS ok pon=0:0x800 volup=spmi:4:0xc400:1", lines)
        self.assertIn("PWR ok smb=2:0x1000/0x1300 qg=2:0x4800 sdam=0xb100 adc=2:0x3100:0x4a", lines)

    def test_mono_amp_and_tlmm_volup(self) -> None:
        lines = self.run_dtb(redfin_periph_tree(mono_amp=True, tlmm_volup=True))
        self.assertIn("CS0 ok se=0x98c000 addr=0x40 rst=4:0xca00 vin=1 pfx=", lines)
        self.assertFalse(any(l.startswith("CS1 ") for l in lines))
        self.assertIn("KEYS ok pon=0:0x800 volup=tlmm:85:0", lines)

    def test_all_disabled_negative(self) -> None:
        lines = self.run_dtb(redfin_periph_tree(disable={
            "fpc", "drv2624", "sec_ts", "cs35l41", "st21nfc", "torch", "pon", "gpio_keys", "smb5", "qg",
        }))
        for tag in ("FPC", "HAP", "TS", "CS", "NFC", "TORCH", "KEYS", "PWR"):
            self.assertIn(f"{tag} absent", lines)

    def test_disabled_parent_bus_negative(self) -> None:
        lines = self.run_dtb(redfin_periph_tree(disable={"se0", "se7", "se9"}))
        self.assertIn("HAP absent", lines)
        self.assertIn("TS absent", lines)
        self.assertIn("CS absent", lines)
        self.assertIn("NFC absent", lines)


if __name__ == "__main__":
    unittest.main()
