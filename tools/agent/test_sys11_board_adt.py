#!/usr/bin/env python3
"""Host tests for SYS-11 /chosen/nami-board ADT emission in mkimage.py and installer/builder.py."""

from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
AGENT = TOOLS / "agent"

sys.path.insert(0, str(REPO))
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(AGENT))

import adt  # noqa: E402
import mkadt  # noqa: E402
import mkimage  # noqa: E402
from installer.builder import build_boot_image  # noqa: E402
from installer.catalog import ACTIVE_DEVICE, GPU_BOOT_FW_FILES, build_cmdline  # noqa: E402


def _make_minimal_d421ap_adt(path: Path) -> Path:
    ph = iter(range(1, 50))
    nxt = lambda: ("AAPL,phandle", 0, struct.pack("<I", next(ph)))
    prod = adt.Node()
    prod.props = [
        ("name", 0, b"product\0"),
        nxt(),
        ("product-name", 0, b"iPhone 11 Pro\0"),
        ("exclaves-enabled", 0, struct.pack("<I", 1)),
        ("baseband-chipset", 0, b"ice19\0"),
    ]
    haptics = adt.Node()
    haptics.props = [("name", 0, b"haptics\0"), nxt(), ("actuator-type", 0, b"closed-loop\0")]
    prod.children.append(haptics)
    bl = adt.Node()
    bl.props = [
        ("name", 0, b"backlight\0"),
        nxt(),
        ("max-nit-value", 0, struct.pack("<I", 800)),
        ("aab-constraint-lmax", 0, struct.pack("<I", 800)),
        ("LmaxProduct", 0, struct.pack("<I", 800 << 16)),
    ]
    root = adt.Node()
    root.props = [("name", 0, b"device-tree\0"), nxt()]
    root.children = [prod, bl]
    path.write_bytes(adt.serialize(root))
    return path


def _make_minimal_macho_kernel(path: Path) -> Path:
    # Matches installer/tests/test_installer.py synthetic Mach-O kernel for mkpayload.py
    seg_va = 0xFFFFFFF007004000
    seg_size = 0x4000
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT\x00" + b"\x00" * 9,
        seg_va,
        seg_size,
        0,
        seg_size,
        5,
        5,
        0,
        0,
    )
    thread_cmd = struct.pack("<IIII", 0x5, 16 + 272, 6, 68) + b"\x00" * (32 * 8) + struct.pack("<Q", seg_va + 0x100) + b"\x00" * 8
    ncmds = 2
    sizeofcmds = len(seg_cmd) + len(thread_cmd)
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, ncmds, sizeofcmds, 0, 0)
    buf = bytearray(seg_size)
    buf[0 : len(hdr)] = hdr
    buf[len(hdr) : len(hdr) + len(seg_cmd)] = seg_cmd
    buf[len(hdr) + len(seg_cmd) : len(hdr) + sizeofcmds] = thread_cmd
    path.write_bytes(bytes(buf))
    return path


def _find_nami_board(adt_bytes: bytes) -> adt.Node | None:
    root, _ = adt.parse(adt_bytes)
    chosen = next((c for c in root.children if c.name == "chosen"), None)
    if chosen is None:
        return None
    return next((c for c in chosen.children if c.name == "nami-board"), None)


def _board_prop_map(node: adt.Node) -> dict[str, bytes]:
    return {k: v for k, _f, v in node.props if k not in ("name", "AAPL,phandle")}


class TestSys11BoardAdt(unittest.TestCase):
    def test_mkimage_and_installer_emit_identical_nami_board(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sys11-adt-") as td:
            t = Path(td)
            d421 = _make_minimal_d421ap_adt(t / "d421ap.adt")

            # 1. Base ADT built without /chosen/nami-board and with legacy cluster-type=0,
            #    then edited by mkimage.apply_adt_edits
            base_root = mkadt.build(seed=b"\x11" * 256, highmem=True, flash=True, adt_path=str(d421))
            cpus_node = next(c for c in base_root.children if c.name == "cpus")
            for cpu in cpus_node.children:
                mkadt._set_prop(cpu, "cluster-type", struct.pack("<I", 0))
            base_bytes = adt.serialize(base_root)
            self.assertIsNone(_find_nami_board(base_bytes))

            old_env = {k: os.environ.pop(k) for k in list(os.environ) if k.startswith("MKIMAGE_ADT_")}
            try:
                edited_bytes, note = mkimage.apply_adt_edits(base_bytes, str(TOOLS), str(REPO))
                self.assertIn("/chosen/nami-board=redfin", note)
                nb_mkimage = _find_nami_board(edited_bytes)
                self.assertIsNotNone(nb_mkimage)

                # Idempotent second pass
                edited2_bytes, note2 = mkimage.apply_adt_edits(edited_bytes, str(TOOLS), str(REPO))
                self.assertEqual(edited2_bytes, edited_bytes)
                self.assertIn("ADT ok", note2)

                # MKIMAGE_ADT_BOARD=0 strips /chosen/nami-board
                os.environ["MKIMAGE_ADT_BOARD"] = "0"
                stripped_bytes, note3 = mkimage.apply_adt_edits(edited_bytes, str(TOOLS), str(REPO))
                self.assertIsNone(_find_nami_board(stripped_bytes))
                self.assertIn("removed", note3)
            finally:
                os.environ.pop("MKIMAGE_ADT_BOARD", None)
                os.environ.update(old_env)

            # 2. Installer build_boot_image path
            kern = _make_minimal_macho_kernel(t / "kernel.development.nami")
            shim = t / "shim-Image.lz4"
            shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
            gpufw = t / "gpufw"
            gpufw.mkdir()
            for fn in GPU_BOOT_FW_FILES:
                (gpufw / fn).write_bytes(b"FW" + fn.encode() + b"\x00" * 64)
            boot_out = t / "boot.img"
            build_boot_image(
                kernel_path=kern,
                shim_lz4_path=shim,
                d421ap_adt_path=d421,
                gpufw_dir=gpufw,
                output_boot_img=boot_out,
                cmdline=build_cmdline("userdata", enable_touchid=True),
                enable_touchid=True,
                repo_root=REPO,
                log=lambda _: None,
            )

            # Extract embedded ADT from the installer boot.img
            unpack_dir = t / "unpack"
            unpack_py = REPO / "tools" / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"
            subprocess.run(
                [sys.executable, str(unpack_py), "--boot_img", str(boot_out), "--out", str(unpack_dir)],
                check=True,
                capture_output=True,
            )
            pay = (unpack_dir / "ramdisk").read_bytes()
            self.assertEqual(pay[:8], b"SWEETXNU")
            adt_off, adt_size = struct.unpack_from("<2Q", pay, 0x20)
            inst_adt = pay[adt_off : adt_off + adt_size]
            nb_inst = _find_nami_board(inst_adt)
            self.assertIsNotNone(nb_inst)

            # Both paths must produce the exact same /chosen/nami-board properties
            mk_props = _board_prop_map(nb_mkimage)
            in_props = _board_prop_map(nb_inst)
            self.assertEqual(mk_props, in_props)

            # Verify /cpus/cpu* cluster-type ('E' for 0..5, 'P' for 6..7) in both ADTs
            for label, blob in (("mkimage", edited_bytes), ("installer", inst_adt)):
                r_parsed, _ = adt.parse(blob)
                cpus = next(c for c in r_parsed.children if c.name == "cpus")
                ctypes = {}
                for cpu in cpus.children:
                    reg = struct.unpack("<I", cpu.prop("reg")[:4])[0] >> 8
                    ct = struct.unpack("<I", cpu.prop("cluster-type")[:4])[0]
                    ctypes[reg] = ct
                for core in range(6):
                    self.assertEqual(ctypes[core], ord("E"), f"{label}: cpu{core} expected 'E'")
                for core in (6, 7):
                    self.assertEqual(ctypes[core], ord("P"), f"{label}: cpu{core} expected 'P'")

            # Verify contents against devices/redfin/device.toml
            self.assertEqual(mk_props["codename"], ACTIVE_DEVICE.codename.encode() + b"\0")
            self.assertEqual(mk_props["model"], ACTIVE_DEVICE.model.encode() + b"\0")
            self.assertEqual(mk_props["soc"], ACTIVE_DEVICE.soc.encode() + b"\0")
            self.assertEqual(mk_props["gpu-model"], ACTIVE_DEVICE.gpu.encode() + b"\0")
            want_defaults = " ".join(f"{k}={v}" for k, v in ACTIVE_DEVICE.boot_defaults.items()).encode() + b"\0"
            self.assertEqual(mk_props["default-boot-args"], want_defaults)
            for k, v in ACTIVE_DEVICE.soc_addrs.items():
                self.assertIn(k, mk_props, f"missing [soc.addrs] key {k}")
                self.assertEqual(struct.unpack("<Q", mk_props[k])[0], v, f"mismatch for {k}")

            raw_toml = mkadt.load_device_toml(repo_dir=REPO)
            soc = raw_toml.get("soc") or {}
            irqs = soc.get("irqs") or {}
            streams = soc.get("streams") or {}
            self.assertGreaterEqual(len(irqs), 24)
            self.assertGreaterEqual(len(streams), 26)
            for k, v in irqs.items():
                prop = f"irq-{k}"
                self.assertIn(prop, mk_props, f"missing [soc.irqs] key {prop}")
                self.assertEqual(struct.unpack("<I", mk_props[prop])[0], int(v), f"mismatch for {prop}")
            for k, pair in streams.items():
                prop = f"stream-{k}"
                self.assertIn(prop, mk_props, f"missing [soc.streams] key {prop}")
                self.assertEqual(struct.unpack("<II", mk_props[prop]), (int(pair[0]), int(pair[1])), f"mismatch for {prop}")
            # 0 is a valid stream ID (GPU gfx3d_user)
            self.assertEqual(struct.unpack("<II", mk_props["stream-gpu_user"]), (0, 0x401))

    def test_missing_keys_refused_in_mkimage_and_installer(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sys11-missing-") as td:
            t = Path(td)
            d421 = _make_minimal_d421ap_adt(t / "d421ap.adt")
            base_root = mkadt.build(seed=b"\x22" * 256, highmem=True, flash=True, adt_path=str(d421))
            base_bytes = adt.serialize(base_root)

            # Build a fake repo tree whose device.toml omits one address, one IRQ, and one stream ID
            fake_repo = t / "repo"
            (fake_repo / "devices" / "redfin").mkdir(parents=True)
            (fake_repo / "xnu" / "src" / "pexpert" / "pexpert" / "arm64").mkdir(parents=True)
            (fake_repo / "tools" / "agent").mkdir(parents=True)
            for fn in ("adt.py", "mkadt.py", "mkpayload.py", "adt-mesa.py"):
                src = TOOLS / fn
                if src.is_file():
                    (fake_repo / "tools" / fn).write_bytes(src.read_bytes())
            os.symlink(TOOLS / "agent" / "vendor", fake_repo / "tools" / "agent" / "vendor")
            # Copy the kernel's nami_board_gen.h schema
            gen_h = REPO / "xnu" / "src" / "pexpert" / "pexpert" / "arm64" / "nami_board_gen.h"
            (fake_repo / "xnu" / "src" / "pexpert" / "pexpert" / "arm64" / "nami_board_gen.h").write_bytes(
                gen_h.read_bytes()
            )
            # Strip smem, irq ufs, and stream gpu_user from device.toml
            raw_toml = (REPO / "devices" / "redfin" / "device.toml").read_text(encoding="utf-8")
            bad_lines = []
            for line in raw_toml.splitlines():
                s = line.strip()
                if s.startswith("smem = ") or s.startswith("ufs = ") or s.startswith("gpu_user = "):
                    continue
                bad_lines.append(line)
            (fake_repo / "devices" / "redfin" / "device.toml").write_text("\n".join(bad_lines) + "\n", encoding="utf-8")

            # 1. Direct validator check
            parsed_root, _ = adt.parse(base_bytes)
            mkadt.apply_nami_board(parsed_root, repo_dir=fake_repo, codename="redfin")
            req = mkadt.load_required_board_keys(repo_dir=fake_repo)
            with self.assertRaises(ValueError) as cm:
                mkadt.validate_nami_board_node(parsed_root, req)
            msg = str(cm.exception)
            self.assertIn("smem", msg)
            self.assertIn("irq-ufs", msg)
            self.assertIn("stream-gpu_user", msg)

            # 2. mkimage.apply_adt_edits must refuse via SystemExit naming the missing keys
            old_env = {k: os.environ.pop(k) for k in list(os.environ) if k.startswith("MKIMAGE_ADT_")}
            try:
                with self.assertRaises(SystemExit) as syscm:
                    mkimage.apply_adt_edits(base_bytes, str(TOOLS), str(fake_repo))
                self.assertEqual(syscm.exception.code, 1)
            finally:
                os.environ.update(old_env)

            # 3. installer.builder.build_boot_image must refuse with InstallerError naming the missing keys
            kern = _make_minimal_macho_kernel(t / "kernel.development.nami")
            shim = t / "shim-Image.lz4"
            shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
            gpufw = t / "gpufw"
            gpufw.mkdir()
            for fn in GPU_BOOT_FW_FILES:
                (gpufw / fn).write_bytes(b"FW" + fn.encode() + b"\x00" * 64)
            from installer.builder import InstallerError
            with self.assertRaises(InstallerError) as icm:
                build_boot_image(
                    kernel_path=kern,
                    shim_lz4_path=shim,
                    d421ap_adt_path=d421,
                    gpufw_dir=gpufw,
                    output_boot_img=t / "bad-boot.img",
                    cmdline=build_cmdline("userdata", enable_touchid=True),
                    enable_touchid=True,
                    repo_root=fake_repo,
                    log=lambda _: None,
                )
            imsg = str(icm.exception)
            self.assertIn("smem", imsg)
            self.assertIn("irq-ufs", imsg)
            self.assertIn("stream-gpu_user", imsg)

    def test_fdt_only_mode_omits_fdt_discoverable_keys(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sys13-fdt-only-") as td:
            t = Path(td)
            d421 = _make_minimal_d421ap_adt(t / "d421ap.adt")
            base_root = mkadt.build(seed=b"\x33" * 256, highmem=True, flash=True, adt_path=str(d421))
            base_bytes = adt.serialize(base_root)

            old_env = {k: os.environ.pop(k) for k in list(os.environ) if k.startswith("MKIMAGE_ADT_")}
            try:
                os.environ["MKIMAGE_ADT_FDT_ONLY"] = "1"
                edited_bytes, note = mkimage.apply_adt_edits(base_bytes, str(TOOLS), str(REPO))
                self.assertIn("fdt-only:", note)
                nb = _find_nami_board(edited_bytes)
                self.assertIsNotNone(nb)
                props = _board_prop_map(nb)

                # Metadata and board-only carve-outs remain
                for meta in ("codename", "model", "soc", "default-boot-args"):
                    self.assertIn(meta, props)
                dev_data = mkadt.load_device_toml(repo_dir=REPO, codename="redfin")
                board_only = set(dev_data["soc"]["board_only_addrs"])
                for k in board_only:
                    self.assertIn(k, props, f"board-only addr {k} must stay in ADT")

                # Every FDT-discoverable addr, IRQ, and stream must be omitted from ADT
                for k in dev_data["soc"]["addrs"]:
                    if k not in board_only:
                        self.assertNotIn(k, props, f"FDT-discoverable addr {k} should be omitted in fdt-only mode")
                for k in dev_data["soc"]["irqs"]:
                    self.assertNotIn(f"irq-{k}", props)
                for k in dev_data["soc"]["streams"]:
                    self.assertNotIn(f"stream-{k}", props)
            finally:
                os.environ.pop("MKIMAGE_ADT_FDT_ONLY", None)
                os.environ.update(old_env)


if __name__ == "__main__":
    unittest.main()
