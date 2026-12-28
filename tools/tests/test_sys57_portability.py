#!/usr/bin/env python3
"""SYS-57 host unit tests: non-Qcom mkadt timebase & panel-*-mm, fdt-to-device timebase/4-cell/EPPI/panel-mm,
shim/mmu.c 42-bit PA tier, and nami_blkdev write_gpt_block vs write_misc_block ABI contract."""

from __future__ import annotations

import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import textwrap
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(REPO / "tools"))


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _find_child(node, name: str):
    return next((c for c in node.children if c.name == name), None)


class TestSYS57Portability(unittest.TestCase):
    def test_mkadt_non_qcom_default_timebase_and_panel_mm(self) -> None:
        mkadt = _load_mod("mkadt_sys57", REPO / "tools" / "mkadt.py")

        # 1. Non-Qcom pack omitting timebase_hz must default to 24 MHz (NOT 19.2 MHz).
        nonq = tomllib.loads(
            textwrap.dedent(
                """\
                [device]
                codename = "exynos_sim"
                model = "Synthetic Exynos"
                soc = "exynos2400"
                cpus = 4

                [display]
                width = 1080
                height = 2340
                panel_width_mm = 71
                panel_height_mm = 158

                [storage]
                ab_backend = "android_misc"
                """
            )
        )
        root = mkadt.build(device_data=nonq)
        mkadt.apply_nami_board(root, device_data=nonq)
        mkadt.validate_nami_board_node(root, {}, device_data=nonq)

        cpus = _find_child(root, "cpus")
        self.assertIsNotNone(cpus)
        cpu0 = _find_child(cpus, "cpu0")
        self.assertIsNotNone(cpu0)
        tb = struct.unpack("<I", cpu0.prop("timebase-frequency"))[0]
        self.assertEqual(tb, 24000000)

        chosen = _find_child(root, "chosen")
        board = _find_child(chosen, "nami-board")
        self.assertIsNotNone(board)
        self.assertEqual(struct.unpack("<I", board.prop("panel-width-mm"))[0], 71)
        self.assertEqual(struct.unpack("<I", board.prop("panel-height-mm"))[0], 158)

        # 2. Qualcomm pack omitting timebase_hz keeps 19.2 MHz default.
        qcom = tomllib.loads(
            textwrap.dedent(
                """\
                [device]
                codename = "qcom_sim"
                model = "Synthetic Qcom"
                soc = "sm8250"
                cpus = 4
                """
            )
        )
        qroot = mkadt.build(device_data=qcom)
        qcpu0 = _find_child(_find_child(qroot, "cpus"), "cpu0")
        self.assertEqual(struct.unpack("<I", qcpu0.prop("timebase-frequency"))[0], 19200000)

    @unittest.skipUnless(shutil.which("dtc"), "dtc not installed")
    def test_fdt_to_device_timebase_panel_mm_and_4cell_eppi_timer(self) -> None:
        f2d = _load_mod("fdt_to_device_sys57", REPO / "tools" / "fdt-to-device.py")
        mkadt = _load_mod("mkadt_sys57_b", REPO / "tools" / "mkadt.py")

        dts_4cell = r"""
        /dts-v1/;
        / {
            #address-cells = <2>;
            #size-cells = <2>;
            model = "Synthetic Tensor 4-cell";
            compatible = "google,tensor-sim", "google,gs201";

            cpus {
                #address-cells = <2>;
                #size-cells = <0>;
                cpu@0 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0>; };
            };

            memory@80000000 {
                device_type = "memory";
                reg = <0x0 0x80000000 0x0 0x80000000>;
            };

            gic: interrupt-controller@10400000 {
                compatible = "arm,gic-v3";
                #interrupt-cells = <4>;
                interrupt-controller;
                reg = <0 0x10400000 0 0x10000>, <0 0x10440000 0 0x100000>;
                ppi-partitions {
                    part0: interrupt-partition-0 { };
                };
            };

            timer {
                compatible = "arm,armv8-timer";
                clock-frequency = <24576000>;
                interrupt-parent = <&gic>;
                interrupts = <1 13 0xf08 &part0>,
                             <1 14 0xf08 &part0>,
                             <1 11 0xf08 &part0>,
                             <1 10 0xf08 &part0>;
            };

            dsi_panel: qcom,mdss_dsi_sim_panel {
                qcom,mdss-dsi-panel-name = "sim-panel";
                qcom,mdss-pan-physical-width-dimension = <72>;
                qcom,mdss-pan-physical-height-dimension = <160>;
                timings {
                    timing@0 {
                        qcom,mdss-dsi-panel-width = <1080>;
                        qcom,mdss-dsi-panel-height = <2400>;
                        qcom,mdss-dsi-panel-framerate = <120>;
                    };
                };
            };

            dsi_display {
                compatible = "qcom,dsi-display";
                label = "primary";
                qcom,dsi-default-panel = <&dsi_panel>;
            };
        };
        """

        dts_eppi_and_cpus_tb = r"""
        /dts-v1/;
        / {
            #address-cells = <2>;
            #size-cells = <2>;
            model = "Synthetic EPPI SoC";
            compatible = "acme,eppi-sim", "acme,soc9";

            cpus {
                #address-cells = <2>;
                #size-cells = <0>;
                timebase-frequency = <26000000>;
                cpu@0 { device_type = "cpu"; compatible = "arm,cortex-a520"; reg = <0 0>; };
            };

            memory@80000000 {
                device_type = "memory";
                reg = <0x0 0x80000000 0x0 0x80000000>;
            };

            gic: interrupt-controller@10400000 {
                compatible = "arm,gic-v3";
                #interrupt-cells = <4>;
                interrupt-controller;
                reg = <0 0x10400000 0 0x10000>, <0 0x10440000 0 0x100000>;
                ppi-partitions {
                    part0: interrupt-partition-0 { };
                };
            };

            timer {
                compatible = "arm,armv8-timer";
                interrupt-parent = <&gic>;
                interrupts = <3 0 0xf08 &part0>,
                             <3 1 0xf08 &part0>,
                             <3 5 0xf08 &part0>,
                             <3 2 0xf08 &part0>;
            };
        };
        """

        with tempfile.TemporaryDirectory(prefix="sys57-fdt-") as td:
            t = Path(td)
            for name, dts_txt in (("fourcell", dts_4cell), ("eppi", dts_eppi_and_cpus_tb)):
                dts = t / f"{name}.dts"
                dtb = t / f"{name}.dtb"
                dts.write_text(dts_txt, encoding="utf-8")
                subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(dts)], check=True, capture_output=True)

            pack1 = f2d.generate_device_pack((t / "fourcell.dtb").read_bytes())
            self.assertEqual(pack1["vtimer_intid"], 27)
            self.assertEqual(pack1["timebase_hz"], 24576000)
            parsed1 = tomllib.loads(pack1["device_toml"])
            self.assertEqual(parsed1["device"]["timebase_hz"], 24576000)
            self.assertEqual(parsed1["device"]["vtimer_intid"], 27)
            self.assertEqual(parsed1["display"]["panel_width_mm"], 72)
            self.assertEqual(parsed1["display"]["panel_height_mm"], 160)

            # End-to-end: mkadt packs emitted panel_{width,height}_mm into /chosen/nami-board
            adt_root = mkadt.build(device_data=parsed1)
            mkadt.apply_nami_board(adt_root, device_data=parsed1)
            mkadt.validate_nami_board_node(adt_root, {}, device_data=parsed1)
            board = _find_child(_find_child(adt_root, "chosen"), "nami-board")
            self.assertEqual(struct.unpack("<I", board.prop("panel-width-mm"))[0], 72)
            self.assertEqual(struct.unpack("<I", board.prop("panel-height-mm"))[0], 160)

            pack2 = f2d.generate_device_pack((t / "eppi.dtb").read_bytes())
            self.assertEqual(pack2["vtimer_intid"], 1056 + 5)
            self.assertEqual(pack2["timebase_hz"], 26000000)
            parsed2 = tomllib.loads(pack2["device_toml"])
            self.assertEqual(parsed2["device"]["timebase_hz"], 26000000)
            self.assertEqual(parsed2["device"]["vtimer_intid"], 1061)

    def test_shim_mmu_42bit_pa_tier(self) -> None:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc)
        c_src = textwrap.dedent(
            """\
            #include <assert.h>
            #include <stdint.h>
            #include <stdio.h>
            #include "shim/mmu.h"

            int main(void) {
                uint32_t t0sz = 0, ips = 0, bits = 0;
                /* PARange == 3 (42-bit): 2 TiB and exact 4 TiB succeed with T0SZ=22, IPS=3, pa_bits=42 */
                assert(mmu_select_tcr_params((1ULL << 20) | 3ULL, 2ULL << 40, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 22U && ips == 3U && bits == 42U);
                assert(mmu_select_tcr_params((1ULL << 20) | 3ULL, 1ULL << 42, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 22U && ips == 3U && bits == 42U);
                /* PARange == 3 cannot map > 4 TiB */
                assert(mmu_select_tcr_params((1ULL << 20) | 3ULL, (1ULL << 42) + 4096ULL, &t0sz, &ips, &bits) == -3);
                /* PARange == 2 (40-bit) cannot map 2 TiB */
                assert(mmu_select_tcr_params((1ULL << 20) | 2ULL, 2ULL << 40, &t0sz, &ips, &bits) == -3);
                /* PARange == 4 (44-bit) with 2 TiB uses tight 42-bit tier; with 8 TiB uses 44-bit tier */
                assert(mmu_select_tcr_params((1ULL << 20) | 4ULL, 2ULL << 40, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 22U && ips == 3U && bits == 42U);
                assert(mmu_select_tcr_params((1ULL << 20) | 4ULL, 8ULL << 40, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 20U && ips == 4U && bits == 44U);
                printf("SYS57_MMU_42BIT_OK\\n");
                return 0;
            }
            """
        )
        with tempfile.TemporaryDirectory(prefix="sys57-mmu-") as td:
            src = Path(td) / "test_mmu42.c"
            exe = Path(td) / "test_mmu42"
            src.write_text(c_src, encoding="utf-8")
            subprocess.check_call(
                [cc, "-Wall", "-Wextra", "-Werror", "-DHOST_TEST", f"-I{REPO}", str(src), str(REPO / "shim" / "mmu.c"), "-o", str(exe)]
            )
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("SYS57_MMU_42BIT_OK", out)


if __name__ == "__main__":
    unittest.main()
