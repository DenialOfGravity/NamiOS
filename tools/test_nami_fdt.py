#!/usr/bin/env python3
"""Host unit tests for xnu/src/bsd/dev/nami/core/nami_fdt.{c,h} (SYS-13).

Compiles nami_fdt.c + test_nami_fdt.c natively with -Wall -Wextra -Werror (and ASan/UBSan
when available), runs:
  1. C parser/primitive/malformed-input unit tests (--self-test)
  2. Full SYS-11 board-schema resolution against test_soc_args.redfin_like() synthetic DTB
  3. Optional full cross-check against a real dumped Pixel 5 DTB (--dtb PATH) comparing
     every resolved [soc.addrs], [soc.irqs], and [soc.streams] entry against
     devices/redfin/device.toml.
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
NAMI_FDT_C = REPO / "xnu/src/bsd/dev/nami/core/nami_fdt.c"
TEST_C = REPO / "tools/test_nami_fdt.c"
CORE_INC = REPO / "xnu/src/bsd/dev/nami/core"
PEXPERT_INC = REPO / "xnu/src/pexpert/pexpert/arm64"
DEVICE_TOML = REPO / "devices/redfin/device.toml"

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


def compile_host_binary(out_bin: Path) -> None:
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
        str(NAMI_FDT_C), str(TEST_C),
        "-o", str(out_bin),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"compile failed:\n{r.stdout}{r.stderr}")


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


class TestNamiFdt(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory
    _bin: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="test_nami_fdt_")
        cls._bin = Path(cls._tmpdir.name) / "test_nami_fdt"
        compile_host_binary(cls._bin)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def test_c_primitives_and_malformed(self) -> None:
        r = subprocess.run([str(self._bin), "--self-test"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("self-test: ok", r.stdout)

    def test_synthetic_redfin_dtb(self) -> None:
        spec = importlib.util.spec_from_file_location("test_soc_args", REPO / "tools/test_soc_args.py")
        tsa = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(tsa)

        dtb_path = Path(self._tmpdir.name) / "redfin_like.dtb"
        dtb_path.write_bytes(tsa.redfin_like())

        r = subprocess.run([str(self._bin), "--dump", str(dtb_path)], capture_output=True, text=True)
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


def check_real_dtb(dtb_path: Path) -> int:
    with tempfile.TemporaryDirectory(prefix="test_nami_fdt_real_") as td:
        bin_path = Path(td) / "test_nami_fdt"
        compile_host_binary(bin_path)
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
