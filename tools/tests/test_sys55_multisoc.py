#!/usr/bin/env python3
"""SYS-55 host unit tests: generic tb24, android_misc BCB, surface-modifier callback, and non-Qcom mkadt."""

from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def parse_adt(blob: bytes) -> dict:
    """Minimal Apple Device Tree parser matching tools/mkadt.py binary format."""
    pos = 0

    def read_node() -> dict:
        nonlocal pos
        nprops, nchildren = struct.unpack_from("<II", blob, pos)
        pos += 8
        props: dict[str, bytes] = {}
        for _ in range(nprops):
            raw_name = blob[pos : pos + 32]
            name = raw_name.split(b"\x00", 1)[0].decode("ascii")
            size = struct.unpack_from("<I", blob, pos + 32)[0]
            pos += 36
            val = blob[pos : pos + size]
            pos += (size + 3) & ~3
            props[name] = val
        children = [read_node() for _ in range(nchildren)]
        return {"props": props, "children": children}

    return read_node()


def find_child(node: dict, name: str) -> dict | None:
    target = name.encode("ascii") + b"\x00"
    for ch in node["children"]:
        if ch["props"].get("name") == target:
            return ch
    return None


class TestSYS55MultiSoC(unittest.TestCase):
    def _cc(self) -> str:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "C compiler required for SYS-55 host unit tests")
        return cc  # type: ignore[return-value]

    def test_tb24_generic_scaling(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory(prefix="sys55-tb24-") as td:
            exe = os.path.join(td, "test_nami_tb24")
            cmd = [
                cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(REPO_ROOT / "xnu" / "src" / "osfmk" / "platform" / "nami"),
                str(REPO_ROOT / "tools" / "tests" / "test_nami_tb24.c"),
                str(REPO_ROOT / "xnu" / "src" / "osfmk" / "platform" / "nami" / "nami_tb24.c"),
                "-o", exe,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            r2 = subprocess.run([exe], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"test failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("ALL nami_tb24 HOST UNIT TESTS PASSED", r2.stdout)

    def test_blkdev_and_android_misc_bcb(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory(prefix="sys55-blkdev-") as td:
            exe = os.path.join(td, "test_nami_blkdev")
            cmd = [
                cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"),
                str(REPO_ROOT / "tools" / "test_nami_blkdev.c"),
                str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_blkdev.c"),
                "-o", exe,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            r2 = subprocess.run([exe], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"test failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("SYS-55 android_misc AOSP BCB", r2.stdout)
            self.assertIn("ALL nami_blkdev HOST UNIT TESTS PASSED", r2.stdout)

    def test_display_surface_mod_callback(self) -> None:
        cc = self._cc()
        harness = textwrap.dedent(
            """\
            #include <assert.h>
            #include <errno.h>
            #include <stdio.h>
            #include <string.h>
            #include "nami_display.h"

            static int fake_afbc_layout(void *ctx, uint32_t w, uint32_t h,
                uint32_t fmt, uint64_t max_bytes, struct nami_display_mod_layout *out) {
                (void)ctx;
                if (fmt != 0x42475241u) return ENOTSUP;
                uint32_t mp = ((w + 15u) / 16u) * 16u;
                uint32_t msz = (mp * ((h + 15u) / 16u) + 4095u) & ~4095u;
                uint32_t dp = (w * 4u + 63u) & ~63u;
                uint64_t tot = (uint64_t)msz + (uint64_t)dp * ((h + 15u) & ~15u);
                if (max_bytes != 0 && tot > max_bytes) return EOVERFLOW;
                out->modifier = NAMI_DISP_MOD_ARM_AFBC;
                out->version = 12u;
                out->meta_offset = 0u;
                out->meta_pitch = mp;
                out->meta_size = msz;
                out->data_offset = msz;
                out->data_pitch = dp;
                out->vendor_param = 16u;
                out->total_size = tot;
                return 0;
            }

            int main(void) {
                nami_display_reset_for_test();
                struct nami_display_mod_layout ml;
                /* 1. No callback registered -> ENOTSUP (linear fallback). */
                assert(!nami_display_has_mod_ops());
                assert(nami_display_compute_mod_layout(1080, 2340, 0x42475241u, 0xc00000u, &ml) == ENOTSUP);

                /* 2. Bad ABI version rejected. */
                struct nami_surface_mod_ops bad_ops = {
                    .abi_version = 99u,
                    .struct_size = sizeof(struct nami_surface_mod_ops),
                    .name = "bad",
                    .modifier = NAMI_DISP_MOD_ARM_AFBC,
                    .compute_layout = fake_afbc_layout,
                };
                assert(nami_surface_mod_register(&bad_ops, NULL) == EINVAL);

                /* 3. Valid AFBC callback + caps registration. */
                struct nami_surface_mod_ops afbc_ops = {
                    NAMI_OPS_INIT(NAMI_SURFACE_MOD_OPS_ABI_VERSION, struct nami_surface_mod_ops),
                    .name = "mali-afbc",
                    .modifier = NAMI_DISP_MOD_ARM_AFBC,
                    .compute_layout = fake_afbc_layout,
                };
                assert(nami_surface_mod_register(&afbc_ops, NULL) == 0);
                assert(nami_display_has_mod_ops());
                assert(nami_display_mod_ops_modifier() == NAMI_DISP_MOD_ARM_AFBC);

                /* Disabled modifier -> ENOTSUP. */
                assert(nami_display_compute_mod_layout(1080, 2340, 0x42475241u, 0xc00000u, &ml) == ENOTSUP);

                struct nami_display_caps caps = {
                    NAMI_OPS_INIT(NAMI_DISPLAY_CAPS_ABI_VERSION, struct nami_display_caps),
                    .valid = 1,
                    .driver_name = "mali-dpu",
                    .panel_width = 1080,
                    .panel_height = 2400,
                    .logical_width = 1080,
                    .logical_height = 2400,
                    .max_refresh_hz = 120,
                    .supported_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC,
                    .enabled_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_ARM_AFBC,
                };
                assert(nami_display_caps_register(&caps) == 0);
                assert(nami_display_compute_mod_layout(1080, 2400, 0x42475241u, 0x1000000u, &ml) == 0);
                assert(ml.modifier == NAMI_DISP_MOD_ARM_AFBC);
                assert(ml.version == 12u && ml.vendor_param == 16u);
                assert(ml.data_offset == ml.meta_size && ml.total_size > ml.meta_size);

                /* Overflow check. */
                assert(nami_display_compute_mod_layout(1080, 2400, 0x42475241u, 4096u, &ml) == EOVERFLOW);
                /* Disabling modifier returns to ENOTSUP. */
                assert(nami_display_mod_set(NAMI_DISP_MOD_ARM_AFBC, false) == 0);
                assert(nami_display_compute_mod_layout(1080, 2400, 0x42475241u, 0x1000000u, &ml) == ENOTSUP);
                printf("ALL nami_display_mod HOST UNIT TESTS PASSED.\\n");
                return 0;
            }
            """
        )
        with tempfile.TemporaryDirectory(prefix="sys55-dispmod-") as td:
            src = os.path.join(td, "test_dispmod.c")
            exe = os.path.join(td, "test_dispmod")
            Path(src).write_text(harness, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"),
                src,
                str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_display.c"),
                "-o", exe,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            r2 = subprocess.run([exe], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"test failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("ALL nami_display_mod HOST UNIT TESTS PASSED", r2.stdout)

    def test_mkadt_non_qcom_and_qemu_defaults(self) -> None:
        import importlib.util
        import tomllib
        spec = importlib.util.spec_from_file_location("mkadt_sys55", REPO_ROOT / "tools" / "mkadt.py")
        assert spec and spec.loader
        mkadt = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mkadt)

        # 1. QEMU ADT: no qcom,kryo470, no flame,wcn3990, no Pixel 5 clock frequencies.
        qroot = parse_adt(mkadt.adt.serialize(mkadt.build(qemu=True)))
        qcpus = find_child(qroot, "cpus")
        self.assertIsNotNone(qcpus)
        qcpu0 = find_child(qcpus, "cpu0")  # type: ignore[arg-type]
        self.assertIsNotNone(qcpu0)
        self.assertEqual(qcpu0["props"]["compatible"], b"arm,armv8\x00ARM,v8\x00")  # type: ignore[index]
        self.assertEqual(struct.unpack("<I", qcpu0["props"]["clock-frequency"])[0], 2000000000)  # type: ignore[index]
        qarm = find_child(qroot, "arm-io")
        self.assertIsNotNone(qarm)
        qwlan = find_child(qarm, "wlan")  # type: ignore[arg-type]
        self.assertIsNotNone(qwlan)
        self.assertEqual(qwlan["props"]["compatible"], b"nami,wlan\x00")  # type: ignore[index]

        # 2. Declarative non-Qcom device pack (Tensor-like, 24.576 MHz, android_misc).
        dev_data = tomllib.loads(
            textwrap.dedent(
                """\
                [device]
                codename = "oriole-test"
                model = "Test Tensor Phone"
                soc = "gs101"
                soc_vendor = "google"
                cpus = 8
                timebase_hz = 24576000
                gic_version = 3
                gicd_pa = 0x10400000
                gicr_pa = 0x10460000

                [storage]
                ab_backend = "android_misc"

                [display]
                width = 1080
                height = 2400
                """
            )
        )
        nroot_node = mkadt.build(device_data=dev_data)
        mkadt.apply_nami_board(nroot_node, device_data=dev_data)
        nroot = parse_adt(mkadt.adt.serialize(nroot_node))
        ncpus = find_child(nroot, "cpus")
        self.assertIsNotNone(ncpus)
        for idx in range(8):
            c = find_child(ncpus, f"cpu{idx}")  # type: ignore[arg-type]
            self.assertIsNotNone(c)
            self.assertEqual(c["props"]["compatible"], b"arm,armv8\x00ARM,v8\x00")  # type: ignore[index]
            self.assertEqual(struct.unpack("<I", c["props"]["clock-frequency"])[0], 2000000000)  # type: ignore[index]
            self.assertEqual(struct.unpack("<I", c["props"]["timebase-frequency"])[0], 24576000)  # type: ignore[index]
        nchosen = find_child(nroot, "chosen")
        self.assertIsNotNone(nchosen)
        nboard = find_child(nchosen, "nami-board")  # type: ignore[arg-type]
        self.assertIsNotNone(nboard)
        self.assertEqual(nboard["props"]["ab-backend"], b"android_misc\x00")  # type: ignore[index]
        narm = find_child(nroot, "arm-io")
        nwlan = find_child(narm, "wlan")  # type: ignore[arg-type]
        self.assertEqual(nwlan["props"]["compatible"], b"nami,wlan\x00")  # type: ignore[index]

        # 3. Redfin ADT stays preserved (qcom,kryo470, SM7250 clocks, flame,wcn3990, qcom_gpt).
        rroot_node = mkadt.build(device="redfin")
        mkadt.apply_nami_board(rroot_node, codename="redfin")
        rroot = parse_adt(mkadt.adt.serialize(rroot_node))
        rcpus = find_child(rroot, "cpus")
        rcpu0 = find_child(rcpus, "cpu0")  # type: ignore[arg-type]
        rcpu7 = find_child(rcpus, "cpu7")  # type: ignore[arg-type]
        self.assertIn(b"qcom,kryo470\x00", rcpu0["props"]["compatible"])  # type: ignore[index]
        self.assertEqual(struct.unpack("<I", rcpu0["props"]["clock-frequency"])[0], 1804800000)  # type: ignore[index]
        self.assertEqual(struct.unpack("<I", rcpu7["props"]["clock-frequency"])[0], 2400000000)  # type: ignore[index]
        rarm = find_child(rroot, "arm-io")
        rwlan = find_child(rarm, "wlan")  # type: ignore[arg-type]
        self.assertEqual(rwlan["props"]["compatible"], b"flame,wcn3990\x00")  # type: ignore[index]
        rchosen = find_child(rroot, "chosen")
        rboard = find_child(rchosen, "nami-board")  # type: ignore[arg-type]
        self.assertEqual(rboard["props"]["ab-backend"], b"qcom_gpt\x00")  # type: ignore[index]

    def test_shim_loader_dtb_reloc_and_dram_validation(self) -> None:
        cc = self._cc()
        harness = textwrap.dedent(
            """\
            #include <assert.h>
            #include <stdio.h>
            #include "loader_plan.h"

            int main(void) {
                struct fdt_mem_region mem[2] = {
                    { 0x80000000ULL, 0x80000000ULL },
                    { 0x100000000ULL, 0x100000000ULL },
                };
                assert(loader_validate_phys_in_dram(0x100000000ULL, 0x40000000ULL, mem, 2) == 1);
                assert(loader_validate_phys_in_dram(0x80000000ULL, 0x40000000ULL, mem, 2) == 1);
                assert(loader_validate_phys_in_dram(0x40000000ULL, 0x20000000ULL, mem, 2) == 0);
                assert(loader_validate_phys_in_dram(0x40000000ULL, 0x20000000ULL, NULL, 0) == 1);

                /* No overlap -> rc=0 */
                uint64_t reloc = 0;
                assert(loader_plan_dtb_reloc(0x88000000ULL, 0x40000u,
                    0x100000000ULL, 0x80000000ULL, 0x103000000ULL,
                    0x90000000ULL, 0x94000000ULL, &reloc) == 0);

                /* DTB placed inside [phys_base, kernel_end) -> relocated safely above dest_top */
                reloc = 0;
                assert(loader_plan_dtb_reloc(0x100100000ULL, 0x40000u,
                    0x100000000ULL, 0x80000000ULL, 0x103000000ULL,
                    0x90000000ULL, 0x94000000ULL, &reloc) == 1);
                assert((reloc & 0x3fffULL) == 0);
                assert(reloc >= 0x103000000ULL);
                assert(reloc + 0x40000ULL <= 0x180000000ULL);
                assert(!loader_ranges_overlap(reloc, reloc + 0x40000ULL, 0x100100000ULL, 0x100140000ULL));

                /* No space left -> fails closed (-1) */
                assert(loader_plan_dtb_reloc(0x100100000ULL, 0x40000u,
                    0x100000000ULL, 0x3010000ULL, 0x103000000ULL,
                    0x90000000ULL, 0x94000000ULL, &reloc) == -1);
                printf("ALL shim loader_plan HOST UNIT TESTS PASSED.\\n");
                return 0;
            }
            """
        )
        with tempfile.TemporaryDirectory(prefix="sys55-loader-") as td:
            src = os.path.join(td, "test_loader_plan.c")
            exe = os.path.join(td, "test_loader_plan")
            Path(src).write_text(harness, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(REPO_ROOT / "shim"),
                src, "-o", exe,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            r2 = subprocess.run([exe], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"test failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("ALL shim loader_plan HOST UNIT TESTS PASSED", r2.stdout)

    def test_fdt_gicv31_espi_eppi_and_4cell(self) -> None:
        cc = self._cc()
        harness = textwrap.dedent(
            """\
            #include <assert.h>
            #include <stdint.h>
            #include <stdio.h>
            #include <string.h>
            #include "nami_fdt.h"

            /* Minimal FDT builder for GICv3.1 ESPI/EPPI/4-cell IRQ decoding tests. */
            static uint8_t fdt_buf[4096];
            static size_t s_off, str_off;

            static void put_be32(uint8_t *p, uint32_t v) {
                p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
                p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
            }
            static void emit_u32(uint32_t v) { put_be32(fdt_buf + s_off, v); s_off += 4; }
            static uint32_t add_str(const char *s) {
                uint32_t off = (uint32_t)str_off;
                size_t n = strlen(s) + 1;
                memcpy(fdt_buf + 2048 + str_off, s, n);
                str_off += n;
                return off;
            }
            static void begin_node(const char *name) {
                emit_u32(1);
                size_t n = strlen(name) + 1;
                memcpy(fdt_buf + s_off, name, n);
                s_off = (s_off + n + 3) & ~3u;
            }
            static void end_node(void) { emit_u32(2); }
            static void prop_u32s(const char *name, const uint32_t *vals, size_t cnt) {
                uint32_t noff = add_str(name);
                emit_u32(3);
                emit_u32((uint32_t)(cnt * 4));
                emit_u32(noff);
                for (size_t i = 0; i < cnt; i++) emit_u32(vals[i]);
            }

            int main(void) {
                memset(fdt_buf, 0, sizeof(fdt_buf));
                s_off = 64;
                str_off = 0;

                begin_node("");
                uint32_t ac = 2, sc = 2;
                prop_u32s("#address-cells", &ac, 1);
                prop_u32s("#size-cells", &sc, 1);

                /* GICv3.1 interrupt-controller with #interrupt-cells = 4 */
                begin_node("intc@10000000");
                uint32_t ph = 1, ic4 = 4;
                prop_u32s("phandle", &ph, 1);
                prop_u32s("#interrupt-cells", &ic4, 1);
                prop_u32s("interrupt-controller", NULL, 0);
                end_node();

                /* Device with SPI, PPI, GIC_ESPI (type=2), GIC_EPPI (type=3) in 4-cell format */
                begin_node("dev@20000000");
                prop_u32s("interrupt-parent", &ph, 1);
                uint32_t irqs[] = {
                    0, 10, 4, 0,   /* SPI 10 -> 42 */
                    1, 11, 4, 0,   /* PPI 11 -> 27 */
                    2, 5,  4, 0,   /* ESPI 5 -> 4101 */
                    3, 7,  4, 0,   /* EPPI 7 -> 1063 */
                };
                prop_u32s("interrupts", irqs, 16);
                end_node();

                end_node();
                emit_u32(9); /* FDT_END */

                uint32_t struct_sz = (uint32_t)(s_off - 64);
                uint32_t total_sz = (uint32_t)(2048 + str_off);
                put_be32(fdt_buf + 0, 0xd00dfeedU);
                put_be32(fdt_buf + 4, total_sz);
                put_be32(fdt_buf + 8, 64);
                put_be32(fdt_buf + 12, 2048);
                put_be32(fdt_buf + 16, 40);
                put_be32(fdt_buf + 20, 17);
                put_be32(fdt_buf + 24, 16);
                put_be32(fdt_buf + 28, 0);
                put_be32(fdt_buf + 32, (uint32_t)str_off);
                put_be32(fdt_buf + 36, struct_sz);

                assert(nami_fdt_init_blob(fdt_buf, total_sz));
                nami_fdt_node_t dev = nami_fdt_find_path("/dev@20000000");
                assert(dev != NAMI_FDT_NODE_INVALID);
                uint32_t id = 0;
                assert(nami_fdt_get_irq(dev, 0, &id) && id == 42U);
                assert(nami_fdt_get_irq(dev, 1, &id) && id == 27U);
                assert(nami_fdt_get_irq(dev, 2, &id) && id == 4101U);
                assert(nami_fdt_get_irq(dev, 3, &id) && id == 1063U);
                assert(!nami_fdt_get_irq(dev, 4, &id));
                printf("ALL nami_fdt GICv3.1 ESPI/EPPI/4-cell HOST UNIT TESTS PASSED.\\n");
                return 0;
            }
            """
        )
        with tempfile.TemporaryDirectory(prefix="sys55-fdt-") as td:
            src = os.path.join(td, "test_fdt_irq.c")
            exe = os.path.join(td, "test_fdt_irq")
            Path(src).write_text(harness, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"),
                src,
                str(REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_fdt.c"),
                "-o", exe,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            r2 = subprocess.run([exe], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"test failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("ALL nami_fdt GICv3.1 ESPI/EPPI/4-cell HOST UNIT TESTS PASSED", r2.stdout)

    def test_fdt_to_device_non_qcom_conditionals(self) -> None:
        import importlib.util
        spec = importlib.util.spec_from_file_location("fdt_to_device_sys55", REPO_ROOT / "tools" / "fdt-to-device.py")
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        # Build a minimal non-Qcom (Tensor/Exynos-style, <4 GiB DRAM, no timer node) DTB
        with tempfile.TemporaryDirectory(prefix="sys55-f2d-") as td:
            dts = Path(td) / "nonq.dts"
            dtb = Path(td) / "nonq.dtb"
            dts.write_text(
                textwrap.dedent(
                    """\
                    /dts-v1/;
                    / {
                        model = "Test Exynos Phone";
                        compatible = "samsung,exynos2200", "arm,v8";
                        #address-cells = <2>;
                        #size-cells = <2>;
                        memory@80000000 {
                            device_type = "memory";
                            reg = <0x0 0x80000000 0x0 0x60000000>;
                        };
                        cpus {
                            #address-cells = <1>;
                            #size-cells = <0>;
                            cpu@0 { device_type = "cpu"; reg = <0x0>; };
                            cpu@1 { device_type = "cpu"; reg = <0x1>; };
                        };
                    };
                    """
                ),
                encoding="utf-8",
            )
            r = subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(dts)], capture_output=True, text=True)
            if r.returncode != 0:
                self.skipTest(f"dtc unavailable: {r.stderr}")
            pack = mod.generate_device_pack(dtb.read_bytes(), codename="exytest")
            self.assertNotIn("QcomSoC", pack["kexts"])
            self.assertIn("NamiCoreCrypto", pack["kexts"])
            self.assertIn("NamiAMFI", pack["kexts"])
            toml_text = pack["device_toml"]
            self.assertIn("vtimer_intid = 27", toml_text)
            self.assertIn('"rd=namiroot0"', toml_text)
            self.assertNotIn("rd=ufsroot0", toml_text)
            self.assertNotIn("sweetusb", toml_text)
            self.assertNotIn("sweetufs", toml_text)
            self.assertNotIn("ufsrw", toml_text)
            self.assertNotIn("high_phys_base", toml_text)
            self.assertIn('wlan_board_data = ""', toml_text)

    def test_ml_get_cpu_number_preserves_aff2(self) -> None:
        src = (REPO_ROOT / "xnu" / "src" / "osfmk" / "arm64" / "machine_routines.c").read_text(encoding="utf-8")
        idx = src.find("ml_get_cpu_number(uint32_t phys_id)")
        self.assertGreater(idx, 0)
        body = src[idx : idx + 600]
        self.assertIn("MPIDR_AFF2_MASK", body)
        self.assertIn("MPIDR_AFF1_MASK", body)
        self.assertIn("MPIDR_AFF0_MASK", body)

    def test_sdk_exports_iokit_headers_clean(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sys55-sdk-") as td:
            stub_sdk = Path(td) / "xnu-sdk"
            out_sdk = Path(td) / "out-sdk"
            kfw = stub_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A"
            for sub in ("Headers", "PrivateHeaders"):
                (kfw / sub / "sys").mkdir(parents=True)
                (kfw / sub / "sys" / "stub.h").write_text("#pragma once\n", encoding="utf-8")
            env = {**os.environ, "XNU_SDK_DIR": str(stub_sdk)}
            r = subprocess.run(
                [sys.executable, str(REPO_ROOT / "tools" / "mk-nami-kext.py"), "--export-sdk", str(out_sdk)],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(r.returncode, 0, f"export-sdk failed:\n{r.stdout}\n{r.stderr}")
            iokit_dir = out_sdk / "include" / "nami" / "iokit"
            for hdr in ("NamiSurface.h", "NamiTrace.h", "SweetMotion.h"):
                p = iokit_dir / hdr
                self.assertTrue(p.is_file(), f"missing exported SDK header {p}")
                self.assertGreater(p.stat().st_size, 0)


if __name__ == "__main__":
    unittest.main()
