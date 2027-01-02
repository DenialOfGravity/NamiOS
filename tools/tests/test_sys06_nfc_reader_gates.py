#!/usr/bin/env python3
"""SYS-06 Phase 4 host tests: IODeviceTree stockholm node & NamiHIDTouch::copyEvent."""

from __future__ import annotations

import copy
import importlib.util
import os
import struct
import sys
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"

sys.path.insert(0, str(TOOLS))
import adt  # noqa: E402
import mkadt  # noqa: E402

_MKIMAGE_SPEC = importlib.util.spec_from_file_location("mkimage_mod", TOOLS / "agent" / "mkimage.py")
mkimage = importlib.util.module_from_spec(_MKIMAGE_SPEC)
assert _MKIMAGE_SPEC is not None and _MKIMAGE_SPEC.loader is not None
_MKIMAGE_SPEC.loader.exec_module(mkimage)


def _node_by_path(root: adt.Node, path: str) -> adt.Node | None:
    cur = root
    for part in [p for p in path.split("/") if p]:
        cur = next((c for c in cur.children if c.name == part), None)
        if cur is None:
            return None
    return cur


class TestSys06StockholmAdt(unittest.TestCase):
    def test_redfin_emits_minimal_stockholm_node(self) -> None:
        root = mkadt.build(seed=b"\x11" * 256, highmem=True, device="redfin", adt_path="/nonexistent")
        stockholm = _node_by_path(root, "/arm-io/stockholm")
        self.assertIsNotNone(stockholm, "redfin ADT must include /arm-io/stockholm")
        props = {k: v for k, _f, v in stockholm.props}
        self.assertEqual(props.get("supports-nfc-reader-mode"), b"")
        # Boot safety for nami.input.nfc_p1=0: nfcWithRadio stays runtime-only in NamiNFC.cpp
        self.assertNotIn("nfcWithRadio", props)
        self.assertNotIn("compatible", props)
        self.assertNotIn("device_type", props)
        self.assertNotIn("reg", props)
        self.assertNotIn("interrupts", props)
        self.assertEqual(len(props.get("AAPL,phandle", b"")), 4)

    def test_non_nfc_device_omits_stockholm_node(self) -> None:
        base = mkadt.load_device_toml(repo_dir=str(REPO), codename="redfin")
        no_nfc = copy.deepcopy(base)
        no_nfc["features"]["nfc"] = False
        root_false = mkadt.build(seed=b"\x22" * 256, highmem=True, device_data=no_nfc, adt_path="/nonexistent")
        self.assertIsNone(_node_by_path(root_false, "/arm-io/stockholm"))

        absent_nfc = copy.deepcopy(base)
        absent_nfc["features"].pop("nfc", None)
        root_absent = mkadt.build(seed=b"\x22" * 256, highmem=True, device_data=absent_nfc, adt_path="/nonexistent")
        self.assertIsNone(_node_by_path(root_absent, "/arm-io/stockholm"))

        for codename in ("cheetah", "flame", "sunfish"):
            root_other = mkadt.build(seed=b"\x33" * 256, highmem=True, device=codename, adt_path="/nonexistent")
            self.assertIsNone(
                _node_by_path(root_other, "/arm-io/stockholm"),
                f"{codename} without [features].nfc=true must not emit /arm-io/stockholm",
            )

    def test_qemu_omits_stockholm_node(self) -> None:
        root = mkadt.build(seed=b"\x44" * 256, qemu=True)
        self.assertIsNone(_node_by_path(root, "/arm-io/stockholm"))
        root_forced = mkadt.build(seed=b"\x44" * 256, qemu=True, nfc=True)
        self.assertIsNone(_node_by_path(root_forced, "/arm-io/stockholm"))

    def test_apply_stockholm_idempotent_and_removable(self) -> None:
        root = mkadt.build(seed=b"\x55" * 256, highmem=True, nfc=False, adt_path="/nonexistent")
        self.assertIsNone(_node_by_path(root, "/arm-io/stockholm"))

        note1 = mkadt.apply_stockholm(root, enable=True)
        self.assertIsNotNone(note1)
        self.assertIn("added /arm-io/stockholm", note1)
        stockholm = _node_by_path(root, "/arm-io/stockholm")
        self.assertIsNotNone(stockholm)
        self.assertEqual(stockholm.prop("supports-nfc-reader-mode"), b"")
        self.assertIsNone(stockholm.prop("nfcWithRadio"))

        # Second call is a no-op
        self.assertIsNone(mkadt.apply_stockholm(root, enable=True))

        # Round-trip serialize/parse preserves empty 0-byte property
        parsed, _ = adt.parse(adt.serialize(root))
        p_stockholm = _node_by_path(parsed, "/arm-io/stockholm")
        self.assertIsNotNone(p_stockholm)
        self.assertEqual(p_stockholm.prop("supports-nfc-reader-mode"), b"")
        self.assertIsNone(p_stockholm.prop("nfcWithRadio"))

        # Disable removes cleanly
        note2 = mkadt.apply_stockholm(root, enable=False)
        self.assertEqual(note2, "removed /arm-io/stockholm")
        self.assertIsNone(_node_by_path(root, "/arm-io/stockholm"))
        self.assertIsNone(mkadt.apply_stockholm(root, enable=False))

    def test_mkimage_apply_adt_edits_injects_stockholm_and_mg_epoch(self) -> None:
        base_root = mkadt.build(seed=b"\x66" * 256, highmem=True, nfc=False, adt_path="/nonexistent")
        self.assertIsNone(_node_by_path(base_root, "/arm-io/stockholm"))
        base_bytes = adt.serialize(base_root)

        env = {
            "MKIMAGE_ADT_NO_MANIFEST": "1",
            "MKIMAGE_MG_EPOCH": "1798850000",
            "NAMI_DEVICE": "redfin",
        }
        with mock.patch.dict(os.environ, env, clear=False):
            out_bytes, note = mkimage.apply_adt_edits(base_bytes, str(TOOLS), str(REPO), kernel_sha=None)
        self.assertIn("/arm-io/stockholm", note)
        self.assertIn("/chosen/sweet-mg-epoch=1798850000", note)
        out_root, _ = adt.parse(out_bytes)
        stockholm = _node_by_path(out_root, "/arm-io/stockholm")
        self.assertIsNotNone(stockholm)
        self.assertEqual(stockholm.prop("supports-nfc-reader-mode"), b"")
        self.assertIsNone(stockholm.prop("nfcWithRadio"))
        chosen = _node_by_path(out_root, "/chosen")
        self.assertIsNotNone(chosen)
        self.assertEqual(chosen.prop("sweet-mg-epoch"), struct.pack("<I", 1798850000))

        # Explicit MKIMAGE_ADT_NFC=0 removes stockholm cleanly
        env_off = {
            "MKIMAGE_ADT_NO_MANIFEST": "1",
            "MKIMAGE_ADT_NFC": "0",
            "NAMI_DEVICE": "redfin",
        }
        with mock.patch.dict(os.environ, env_off, clear=False):
            out2_bytes, note2 = mkimage.apply_adt_edits(out_bytes, str(TOOLS), str(REPO), kernel_sha=None)
        self.assertIn("removed /arm-io/stockholm", note2)
        out2_root, _ = adt.parse(out2_bytes)
        self.assertIsNone(_node_by_path(out2_root, "/arm-io/stockholm"))


class TestSys06KernelContracts(unittest.TestCase):
    def test_platform_expert_excludes_stockholm_from_ioservice_nubs(self) -> None:
        src = (
            REPO / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami" / "NamiPlatformExpert.cpp"
        ).read_text(encoding="utf-8")
        self.assertIn("('gic', 'stockholm')", src)

    def test_sweet_hid_touch_copy_event_and_ready_push_contract(self) -> None:
        hid_src = (
            REPO / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "hid" / "SweetHID.cpp"
        ).read_text(encoding="utf-8")
        self.assertIn("NamiHIDTouch::copyEvent(", hid_src)
        self.assertIn("kIOHIDEventTypeVendorDefined", hid_src)
        self.assertIn("kIOHIDEventFieldVendorDefinedUsagePage", hid_src)
        self.assertIn("kIOHIDEventFieldVendorDefinedUsage", hid_src)
        self.assertIn("kHIDPage_AppleVendorMultitouch", hid_src)
        self.assertIn("IOHIDEvent::vendorDefinedEvent(", hid_src)
        self.assertIn("sweet_display_off", hid_src)
        self.assertIn("NamiHIDTouch::notifyReady(", hid_src)
        self.assertIn("sweet_hid_touch_set_ready(bool ready)", hid_src)

        disp_hdr = (
            REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_display.h"
        ).read_text(encoding="utf-8")
        self.assertIn("void     sweet_hid_touch_set_ready(bool ready);", disp_hdr)

        fb_src = (
            REPO / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami" / "NamiFramebuffer.cpp"
        ).read_text(encoding="utf-8")
        self.assertGreaterEqual(
            fb_src.count("sweet_hid_touch_set_ready("),
            3,
            "NamiFramebuffer.cpp must notify NamiHIDTouch on all display power transitions",
        )


if __name__ == "__main__":
    unittest.main()
