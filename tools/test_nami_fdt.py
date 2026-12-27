#!/usr/bin/env python3
"""Host unit tests for core/nami_fdt.{c,h} and qcom/nami_qcom_fdt.c (SYS-13, SYS-19).

Compiles TWO native host binaries with -Wall -Wextra -Werror:
  1. Generic mode (`core/nami_fdt.c` only, no vendor resolvers linked):
     - Standard FDT traversal, ranges, GIC SPI/PPI, generic regulator bounds,
       generic ARM/DT board keys, and graceful no-crash behavior on Qualcomm DT nodes.
  2. Qualcomm mode (`core/nami_fdt.c` + `qcom/nami_qcom_fdt.c`):
     - PDC IRQ translation, downstream/upstream RPMh regulators, full SYS-11
       board-schema resolution on synthetic redfin DTB, and exact 122/135 parity
       on Pixel 5's real DTB (compiled from ~/redfin27-work/re/ife/{vboot_0,redfin}.dts
       when present, or passed explicitly via --dtb PATH).
"""
from __future__ import annotations

import argparse
import importlib.util
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
NAMI_FDT_C = REPO / "xnu/src/bsd/dev/nami/core/nami_fdt.c"
NAMI_QCOM_FDT_C = REPO / "xnu/src/bsd/dev/nami/qcom/nami_qcom_fdt.c"
TEST_C = REPO / "tools/test_nami_fdt.c"
CORE_INC = REPO / "xnu/src/bsd/dev/nami/core"
PEXPERT_INC = REPO / "xnu/src/pexpert/pexpert/arm64"
DEVICE_TOML = REPO / "devices/redfin/device.toml"
REDFIN_DTS_DIR = Path.home() / "redfin27-work/re/ife"

# Keys that are NamiOS memory-carveout / SoC-tile choices not present in Linux FDT.
NON_FDT_PA_KEYS = frozenset({
    "tlmm_south", "tlmm_west", "tlmm_east",
    "rpmh_dict",
    "klog_mirror", "rmtfs_mem",
    "mdss_carve", "dsi_pkt_mem",
    "venus_qblk", "venus_smmu_tbl", "venus_np_slot",
    "gpu_trail", "wlan_pool",
})

# Synthetic test_soc_args.redfin_like() omits 4 board nodes present on the real redfin FDT.
SYNTH_EXTRA_OMITTED_PA = frozenset({
    "lmh_silver", "lmh_gold", "mic_se", "imem_reason",
})

# Generic non-vendor board keys resolved by core/nami_fdt.c alone.
GENERIC_PA_KEYS = frozenset({"bc_timer_ctl", "splash_fb", "usb_dwc3"})
GENERIC_IRQ_KEYS = frozenset({"irq-bc_timer", "irq-usb_dwc3"})


def compile_host_binary(out_bin: Path, with_qcom: bool = True) -> None:
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        raise RuntimeError("no host C compiler (clang/gcc) found")
    # Provide a tiny wrapper header directory so #include "nami_board.h" finds
    # <pexpert/arm64/nami_board_gen.h> without needing full XNU headers.
    inc_shim = out_bin.parent / "inc"
    (inc_shim / "pexpert" / "arm64").mkdir(parents=True, exist_ok=True)
    for hdr in ("nami_board.h", "nami_board_gen.h"):
        shutil.copy2(PEXPERT_INC / hdr, inc_shim / "pexpert" / "arm64" / hdr)
    shutil.copy2(PEXPERT_INC / "nami_board.h", inc_shim / "nami_board.h")

    cmd = [
        cc, "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
        "-DNAMI_FDT_WITH_BOARD_SCHEMA=1",
        f"-I{CORE_INC}", f"-I{inc_shim}",
    ]
    if not with_qcom:
        cmd.append("-DNAMI_FDT_TEST_GENERIC=1")
    cmd.append(str(NAMI_FDT_C))
    if with_qcom:
        cmd.append(str(NAMI_QCOM_FDT_C))
    cmd.extend([str(TEST_C), "-o", str(out_bin)])

    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"compile failed (with_qcom={with_qcom}):\n{r.stdout}{r.stderr}")


def parse_dump(output: str):
    meta, pas, irqs, streams = {}, {}, {}, {}
    miss_pa, miss_irq, miss_stream = [], [], []
    for line in output.splitlines():
        if line.startswith("META "):
            k, _, v = line[5:].partition("=")
            meta[k] = v
        elif line.startswith("PA "):
            k, _, v = line[3:].partition("=")
            pas[k] = int(v, 0)
        elif line.startswith("PA_MISS "):
            miss_pa.append(line[8:].strip())
        elif line.startswith("IRQ "):
            k, _, v = line[4:].partition("=")
            irqs[k] = int(v, 0)
        elif line.startswith("IRQ_MISS "):
            miss_irq.append(line[9:].strip())
        elif line.startswith("STREAM "):
            k, _, v = line[7:].partition("=")
            s, m = v.split("/")
            streams[k] = (int(s, 0), int(m, 0))
        elif line.startswith("STREAM_MISS "):
            miss_stream.append(line[12:].strip())
    return meta, pas, irqs, streams, miss_pa, miss_irq, miss_stream


def load_redfin_toml():
    with DEVICE_TOML.open("rb") as f:
        return tomllib.load(f)


def build_real_redfin_dtb(tmpdir: Path) -> Path | None:
    """Compile merged Pixel 5 DTB from local vendor_boot + redfin dtbo DTS if available."""
    base_dts = REDFIN_DTS_DIR / "vboot_0.dts"
    ovl_dts = REDFIN_DTS_DIR / "redfin.dts"
    dtc = shutil.which("dtc")
    fdtoverlay = shutil.which("fdtoverlay")
    if not (dtc and fdtoverlay and base_dts.is_file() and ovl_dts.is_file()):
        return None
    base_dtb = tmpdir / "vboot_0.dtb"
    ovl_dtb = tmpdir / "redfin_ovl.dtb"
    merged_dtb = tmpdir / "redfin_merged.dtb"
    subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-@", "-o", str(base_dtb), str(base_dts)], check=True)
    subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-o", str(ovl_dtb), str(ovl_dts)], check=True)
    subprocess.run([fdtoverlay, "-i", str(base_dtb), "-o", str(merged_dtb), str(ovl_dtb)], check=True)
    return merged_dtb


class TestNamiFdt(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory
    _bin_generic: Path
    _bin_qcom: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="test_nami_fdt_")
        cls._bin_generic = Path(cls._tmpdir.name) / "test_nami_fdt_generic"
        cls._bin_qcom = Path(cls._tmpdir.name) / "test_nami_fdt_qcom"
        compile_host_binary(cls._bin_generic, with_qcom=False)
        compile_host_binary(cls._bin_qcom, with_qcom=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _make_synthetic_dtb(self) -> Path:
        spec = importlib.util.spec_from_file_location("test_soc_args", REPO / "tools/test_soc_args.py")
        tsa = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tsa)
        dtb_path = Path(self._tmpdir.name) / "redfin_like.dtb"
        dtb_path.write_bytes(tsa.redfin_like())
        return dtb_path

    def test_c_primitives_generic_mode(self) -> None:
        r = subprocess.run([str(self._bin_generic), "--self-test"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("self-test (generic): ok", r.stdout)

    def test_c_primitives_qcom_mode(self) -> None:
        r = subprocess.run([str(self._bin_qcom), "--self-test"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("self-test (qcom): ok", r.stdout)

    def test_generic_mode_on_synthetic_redfin_dtb(self) -> None:
        dtb_path = self._make_synthetic_dtb()
        r = subprocess.run([str(self._bin_generic), "--dump", str(dtb_path)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        meta, pas, irqs, streams, _, _, _ = parse_dump(r.stdout)

        self.assertEqual(meta["model"], "test redfin")
        self.assertEqual(meta["compatible"], "google,redfin-sm7250")
        # Generic mode resolves only standard ARM/DT nodes (zero Qualcomm keys, zero streams)
        self.assertTrue(set(pas).issubset(GENERIC_PA_KEYS), f"unexpected generic PAs: {sorted(pas)}")
        self.assertTrue(set(irqs).issubset(GENERIC_IRQ_KEYS), f"unexpected generic IRQs: {sorted(irqs)}")
        self.assertEqual(streams, {})
        # Standard ARM timer + snps,dwc3 still resolve cleanly in generic mode
        toml = load_redfin_toml()["soc"]
        self.assertEqual(pas.get("bc_timer_ctl"), toml["addrs"]["bc_timer_ctl"])
        self.assertEqual(pas.get("usb_dwc3"), toml["addrs"]["usb_dwc3"])
        self.assertEqual(irqs.get("irq-bc_timer"), toml["irqs"]["bc_timer"])
        self.assertEqual(irqs.get("irq-usb_dwc3"), toml["irqs"]["usb_dwc3"])

    def test_qcom_mode_on_synthetic_redfin_dtb(self) -> None:
        dtb_path = self._make_synthetic_dtb()
        r = subprocess.run([str(self._bin_qcom), "--dump", str(dtb_path)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        meta, pas, irqs, streams, miss_pa, miss_irq, miss_stream = parse_dump(r.stdout)

        self.assertEqual(meta["model"], "test redfin")
        self.assertEqual(meta["compatible"], "google,redfin-sm7250")

        toml = load_redfin_toml()
        soc = toml["soc"]

        # Every FDT-present PA must match device.toml
        for k, want in soc["addrs"].items():
            if k in NON_FDT_PA_KEYS or k in SYNTH_EXTRA_OMITTED_PA:
                continue
            self.assertIn(k, pas, f"synthetic DTB missed PA {k}")
            self.assertEqual(pas[k], want, f"PA {k}: fdt={pas[k]:#x} != toml={want:#x}")

        # Every IRQ must match device.toml
        self.assertEqual(miss_irq, [])
        for k, want in soc["irqs"].items():
            prop = f"irq-{k}"
            self.assertIn(prop, irqs, f"synthetic DTB missed IRQ {k}")
            self.assertEqual(irqs[prop], want, f"IRQ {k}: fdt={irqs[prop]} != toml={want}")

        # Every stream must match device.toml
        self.assertEqual(miss_stream, [])
        for k, want in soc["streams"].items():
            prop = f"stream-{k}"
            self.assertIn(prop, streams, f"synthetic DTB missed stream {k}")
            self.assertEqual(streams[prop], tuple(want), f"stream {k}: fdt={streams[prop]} != toml={tuple(want)}")

    def test_real_pixel5_dtb_parity_both_modes(self) -> None:
        merged_dtb = build_real_redfin_dtb(Path(self._tmpdir.name))
        if merged_dtb is None:
            self.skipTest("Pixel 5 DTS sources or dtc/fdtoverlay not present on host")

        # 1. Generic mode must not crash and must resolve only standard non-Qualcomm keys
        rg = subprocess.run([str(self._bin_generic), "--dump", str(merged_dtb)], capture_output=True, text=True)
        self.assertEqual(rg.returncode, 0, rg.stdout + rg.stderr)
        _, gpas, girqs, gstreams, _, _, _ = parse_dump(rg.stdout)
        self.assertTrue(set(gpas).issubset(GENERIC_PA_KEYS), f"unexpected generic PAs: {sorted(gpas)}")
        self.assertTrue(set(girqs).issubset(GENERIC_IRQ_KEYS), f"unexpected generic IRQs: {sorted(girqs)}")
        self.assertEqual(gstreams, {})

        # 2. Qualcomm mode must hit exact 122/135 parity (72 PAs, 24 IRQs, 26 streams, 0 diffs)
        rq = subprocess.run([str(self._bin_qcom), "--dump", str(merged_dtb)], capture_output=True, text=True)
        self.assertEqual(rq.returncode, 0, rq.stdout + rq.stderr)
        _, pas, irqs, streams, _, miss_irq, miss_stream = parse_dump(rq.stdout)

        soc = load_redfin_toml()["soc"]
        self.assertEqual(len(pas), 72, f"expected 72 PAs, got {len(pas)}")
        self.assertEqual(len(irqs), 24, f"expected 24 IRQs, got {len(irqs)}")
        self.assertEqual(len(streams), 26, f"expected 26 streams, got {len(streams)}")
        self.assertEqual(len(pas) + len(irqs) + len(streams), 122)
        self.assertEqual(miss_irq, [])
        self.assertEqual(miss_stream, [])

        for k, want in soc["addrs"].items():
            if k in NON_FDT_PA_KEYS:
                continue
            self.assertEqual(pas.get(k), want, f"PA {k}: fdt={pas.get(k)} != toml={want:#x}")
        for k, want in soc["irqs"].items():
            self.assertEqual(irqs.get(f"irq-{k}"), want, f"IRQ {k}: fdt={irqs.get(f'irq-{k}')} != toml={want}")
        for k, want in soc["streams"].items():
            self.assertEqual(streams.get(f"stream-{k}"), tuple(want), f"STREAM {k}")


def check_real_dtb(dtb_path: Path) -> int:
    with tempfile.TemporaryDirectory(prefix="test_nami_fdt_real_") as td:
        bin_path = Path(td) / "test_nami_fdt_qcom"
        compile_host_binary(bin_path, with_qcom=True)
        r = subprocess.run([str(bin_path), "--dump", str(dtb_path)], capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr, file=sys.stderr)
            return r.returncode
    meta, pas, irqs, streams, miss_pa, miss_irq, miss_stream = parse_dump(r.stdout)
    toml = load_redfin_toml()["soc"]

    print(f"Real DTB: {dtb_path} (size={meta.get('size')}, model={meta.get('model')!r}, compat={meta.get('compatible')!r})")
    diffs = []
    unexpected_miss = []

    for k, want in toml["addrs"].items():
        if k in pas:
            if pas[k] != want:
                diffs.append(f"PA {k}: fdt={pas[k]:#x} vs device.toml={want:#x}")
        elif k not in NON_FDT_PA_KEYS:
            unexpected_miss.append(f"PA {k}")

    for k, want in toml["irqs"].items():
        prop = f"irq-{k}"
        if prop in irqs:
            if irqs[prop] != want:
                diffs.append(f"IRQ {k}: fdt={irqs[prop]} vs device.toml={want}")
        else:
            unexpected_miss.append(f"IRQ {k}")

    for k, want in toml["streams"].items():
        prop = f"stream-{k}"
        if prop in streams:
            if streams[prop] != tuple(want):
                diffs.append(f"STREAM {k}: fdt=({streams[prop][0]:#x},{streams[prop][1]:#x}) vs device.toml=({want[0]:#x},{want[1]:#x})")
        else:
            unexpected_miss.append(f"STREAM {k}")

    print(f"  Resolved: {len(pas)}/{len(toml['addrs'])} PAs ({len(NON_FDT_PA_KEYS)} board-only), "
          f"{len(irqs)}/{len(toml['irqs'])} IRQs, {len(streams)}/{len(toml['streams'])} streams")
    if unexpected_miss:
        print("  UNEXPECTED MISSING:")
        for m in unexpected_miss:
            print(f"    - {m}")
    if diffs:
        print("  DIFFS (device.toml vs real FDT):")
        for d in diffs:
            print(f"    - {d}")
    return 1 if unexpected_miss else 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--dtb", type=Path, help="Cross-check against a real Pixel 5 DTB file")
    args, rest = ap.parse_known_args()
    if args.dtb:
        sys.exit(check_real_dtb(args.dtb))
    sys.exit(unittest.main(argv=[sys.argv[0]] + rest).result.wasSuccessful() == False)
