#!/usr/bin/env python3
"""Host regression tests for SYS-18 declarative iOS persona & ADT hardware overrides."""

from __future__ import annotations

import copy
import importlib.util
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"

sys.path.insert(0, str(TOOLS))
import adt  # noqa: E402
import mkadt  # noqa: E402

_SOC_ARGS_SPEC = importlib.util.spec_from_file_location("soc_args_mod", TOOLS / "soc-args.py")
soc_args = importlib.util.module_from_spec(_SOC_ARGS_SPEC)
assert _SOC_ARGS_SPEC.loader is not None
_SOC_ARGS_SPEC.loader.exec_module(soc_args)


def _make_d421ap_fixture(path: Path) -> Path:
    ph = iter(range(1, 50))
    nxt = lambda: ("AAPL,phandle", 0, struct.pack("<I", next(ph)))
    prod = adt.Node()
    prod.props = [
        ("name", 0, b"product\0"),
        nxt(),
        ("product-name", 0, b"iPhone 11 Pro\0"),
        ("artwork-display-gamut", 0, b"P3\0"),
        ("exclaves-enabled", 0, struct.pack("<I", 1)),
        ("baseband-chipset", 0, b"ice19\0"),
        ("side-button-location", 0, struct.pack("<6I", 64000, 138000, 30000, 12000, 1000, 1)),
        ("volume-up-button-location", 0, struct.pack("<6I", 64000, 138000, 28000, 10000, 1000, 3)),
        ("volume-down-button-location", 0, struct.pack("<6I", 64000, 138000, 40000, 10000, 1000, 3)),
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
        ("LminProduct", 0, struct.pack("<I", 2 << 16)),
    ]
    root = adt.Node()
    root.props = [("name", 0, b"device-tree\0"), nxt()]
    root.children = [prod, bl]
    path.write_bytes(adt.serialize(root))
    return path


def _node_by_path(root: adt.Node, path: str) -> adt.Node | None:
    parts = [p for p in path.split("/") if p]
    cur = root
    for p in parts:
        cur = next((c for c in cur.children if c.name == p), None)
        if cur is None:
            return None
    return cur


def _props_no_ph(n: adt.Node) -> list[tuple[str, bytes]]:
    return [(k, v) for k, _f, v in n.props if k != "AAPL,phandle"]


class TestSys18PersonaAdt(unittest.TestCase):
    def test_redfin_declarative_matches_legacy_byte_for_byte(self) -> None:
        seed = b"\x5a" * 256
        with tempfile.TemporaryDirectory(prefix="sys18-parity-") as td:
            d421 = _make_d421ap_fixture(Path(td) / "d421ap.adt")
            adt_candidates = [str(d421)]
            real_d421 = Path(mkadt.D421AP_ADT)
            if real_d421.is_file():
                adt_candidates.append(str(real_d421))

            for adt_path in adt_candidates:
                legacy = mkadt.build(
                    seed=seed,
                    highmem=True,
                    camera=True,
                    flash=True,
                    backlight=True,
                    gamut=False,
                    mesa=True,
                    nfc=True,
                    pixel5_buttons=True,
                    adt_path=adt_path,
                )
                decl = mkadt.build(
                    seed=seed,
                    highmem=True,
                    device="redfin",
                    adt_path=adt_path,
                )
                self.assertEqual(
                    adt.serialize(decl),
                    adt.serialize(legacy),
                    f"Full serialized ADT must match byte-for-byte for {adt_path}",
                )
                for path in ("/", "/product", "/product/haptics", "/product/camera",
                             "/buttons", "/backlight", "/arm-io/mesa", "/arm-io/isp", "/arm-io/stockholm"):
                    ln = _node_by_path(legacy, path)
                    dn = _node_by_path(decl, path)
                    self.assertIsNotNone(ln, f"missing legacy node {path}")
                    self.assertIsNotNone(dn, f"missing declarative node {path}")
                    self.assertEqual(_props_no_ph(dn), _props_no_ph(ln), f"mismatch at {path}")

    def test_synthetic_non_pixel5_device_config(self) -> None:
        seed = b"\x33" * 256
        base = mkadt.load_device_toml(repo_dir=REPO, codename="redfin")
        synth = copy.deepcopy(base)
        synth["device"]["codename"] = "synth60"
        synth["device"]["model"] = "Synthetic 60Hz Phone"
        synth["device"]["cpus"] = 4
        synth["device"]["amp"] = False
        synth["display"]["width"] = 1080
        synth["display"]["height"] = 2280
        synth["display"]["stride"] = 4320
        synth["display"]["refresh_hz"] = 60
        synth["display"]["max_nits"] = 400
        synth["display"]["gamut"] = "sRGB"
        synth["buttons"] = {
            "home_button_type": 2,
            "opposed_power_vol": True,
            "display_width_um": 65000,
            "display_height_um": 140000,
            "scale": 1000,
            "power": [32000, 12000, 1],    # right edge
            "volup": [30000, 10000, 3],    # left edge (opposed)
            "voldown": [42000, 10000, 3],  # left edge (opposed)
        }
        synth["features"] = {
            "camera_rear": True,
            "camera_front": False,
            "flash": False,
            "haptics": False,
            "touchid": False,
            "backlight_node": True,
        }

        with tempfile.TemporaryDirectory(prefix="sys18-synth-") as td:
            d421 = _make_d421ap_fixture(Path(td) / "d421ap.adt")
            root = mkadt.build(seed=seed, highmem=True, device_data=synth, adt_path=str(d421))

            # /buttons: opposed=1, home-button-type=2
            btns = _node_by_path(root, "/buttons")
            self.assertEqual(struct.unpack("<I", btns.prop("opposed-power-vol-buttons"))[0], 1)
            self.assertEqual(struct.unpack("<I", btns.prop("home-button-type"))[0], 2)

            # /product: sRGB gamut, opposed button edges, no haptics child, camera child without flash
            prod = _node_by_path(root, "/product")
            self.assertEqual(prod.prop("artwork-display-gamut"), b"sRGB\0")
            self.assertEqual(struct.unpack("<6I", prod.prop("side-button-location")),
                             (65000, 140000, 32000, 12000, 1000, 1))
            self.assertEqual(struct.unpack("<6I", prod.prop("volume-up-button-location")),
                             (65000, 140000, 30000, 10000, 1000, 3))
            self.assertIsNone(_node_by_path(root, "/product/haptics"))
            cam = _node_by_path(root, "/product/camera")
            self.assertIsNotNone(cam)
            self.assertIsNone(cam.prop("flash"))

            # /backlight: 400 nits
            bl = _node_by_path(root, "/backlight")
            self.assertIsNotNone(bl)
            self.assertEqual(struct.unpack("<I", bl.prop("max-nit-value"))[0], 400)
            self.assertEqual(struct.unpack("<I", bl.prop("aab-constraint-lmax"))[0], 400)
            self.assertEqual(struct.unpack("<I", bl.prop("LmaxProduct"))[0], 400 << 16)

            # /arm-io/mesa absent (touchid=false); /arm-io/isp has rear only (front=false)
            self.assertIsNone(_node_by_path(root, "/arm-io/mesa"))
            isp = _node_by_path(root, "/arm-io/isp")
            self.assertIsNotNone(isp)
            self.assertIsNotNone(isp.prop("camera-rear"))
            self.assertIsNone(isp.prop("camera-front"))

            # /nami-fbcon reflects synthetic dimensions
            fbcon = _node_by_path(root, "/nami-fbcon")
            self.assertEqual(struct.unpack("<I", fbcon.prop("height"))[0], 2280)

    def test_curated_ios_profile_validator(self) -> None:
        p = mkadt.resolve_ios_persona({"ios": {"profile": "d421ap", "product_main": "iPhone12,3"}})
        self.assertEqual(p["compat_class"], "D421AP")
        self.assertEqual(p["board_id"], 0x06)

        p2 = mkadt.resolve_ios_persona({"ios": {"profile": "d49ap", "product_main": "iPhone14,6"}})
        self.assertEqual(p2["compat_class"], "D49AP")
        self.assertEqual(p2["home_button_type"], 1)

        with self.assertRaises(ValueError):
            mkadt.resolve_ios_persona({"ios": {"profile": "d84ap"}})
        with self.assertRaises(ValueError):
            mkadt.resolve_ios_persona({"ios": {"profile": "d421ap", "product_main": "iPhone16,2"}})
        with self.assertRaises(ValueError):
            mkadt.resolve_ios_persona({"ios": {"profile": "d421ap", "device_class_touchid": "d99ap"}})

    def test_soc_args_recommend_device_hints(self) -> None:
        # Build synthetic Linux FDT Node tree mirroring Pixel 5 (with FPC, flash, DRV2624, 90Hz OLED)
        root = soc_args.Node("/", None)
        fp = soc_args.Node("fp_fpc1020", root)
        fp.props["compatible"] = b"fpc,fpc1020\0"
        fl = soc_args.Node("qcom,camera-flash@d300", root)
        fl.props["compatible"] = b"qcom,qpnp-flash-led-v2\0"
        hap = soc_args.Node("drv2624@5a", root)
        hap.props["compatible"] = b"ti,drv2624\0"
        c0 = soc_args.Node("cam_sensor0", root)
        c0.props["compatible"] = b"qcom,cam-sensor\0"
        c1 = soc_args.Node("cam_sensor1", root)
        c1.props["compatible"] = b"qcom,cam-sensor\0"
        panel = soc_args.Node("qcom,mdss_dsi_s6e3hc2_dsc_1080p_cmd", root)
        panel.props["phandle"] = struct.pack(">I", 0x82)
        panel.props["qcom,mdss-dsi-panel-name"] = b"s6e3hc2 amoled 5.96 cmd\0"
        panel.props["qcom,mdss-dsi-panel-physical-type"] = b"oled\0"
        panel.props["qcom,mdss-pan-physical-width-dimension"] = struct.pack(">I", 63)
        panel.props["qcom,mdss-pan-physical-height-dimension"] = struct.pack(">I", 137)
        t0 = soc_args.Node("timing@0", panel)
        t0.props["qcom,mdss-dsi-panel-width"] = struct.pack(">I", 1080)
        t0.props["qcom,mdss-dsi-panel-height"] = struct.pack(">I", 2340)
        t0.props["qcom,mdss-dsi-panel-framerate"] = struct.pack(">I", 60)
        t1 = soc_args.Node("timing@1", panel)
        t1.props["qcom,mdss-dsi-panel-width"] = struct.pack(">I", 1080)
        t1.props["qcom,mdss-dsi-panel-height"] = struct.pack(">I", 2340)
        t1.props["qcom,mdss-dsi-panel-framerate"] = struct.pack(">I", 90)
        panel.children = [t0, t1]
        disp = soc_args.Node("qcom,dsi-display-primary", root)
        disp.props["compatible"] = b"qcom,dsi-display\0"
        disp.props["label"] = b"primary\0"
        disp.props["qcom,dsi-default-panel"] = struct.pack(">I", 0x82)
        root.children = [fp, fl, hap, c0, c1, panel, disp]

        hints = soc_args.recommend_device_hints(root)
        self.assertEqual(hints["ios"]["profile"], "d421ap")
        self.assertEqual(hints["ios"]["product_touchid"], "iPhone14,6")
        self.assertTrue(hints["features"]["touchid"])
        self.assertTrue(hints["features"]["flash"])
        self.assertTrue(hints["features"]["haptics"])
        self.assertTrue(hints["features"]["camera_rear"])
        self.assertTrue(hints["features"]["camera_front"])
        self.assertTrue(hints["features"]["backlight_node"])
        self.assertEqual(hints["display"]["panel"], "s6e3hc2")
        self.assertEqual(hints["display"]["width"], 1080)
        self.assertEqual(hints["display"]["height"], 2340)
        self.assertEqual(hints["display"]["refresh_hz"], 90)
        self.assertEqual(hints["display"]["gamut"], "P3")

        # Without Touch ID / flash / haptics (and disabled FPC) -> no touchid profile, sRGB LCD
        fp.props["status"] = b"disabled\0"
        fl.props["status"] = b"disabled\0"
        hap.props["status"] = b"disabled\0"
        panel.props["qcom,mdss-dsi-panel-physical-type"] = b"lcd\0"
        hints2 = soc_args.recommend_device_hints(root)
        self.assertFalse(hints2["features"]["touchid"])
        self.assertFalse(hints2["features"]["flash"])
        self.assertFalse(hints2["features"]["haptics"])
        self.assertNotIn("product_touchid", hints2["ios"])
        self.assertEqual(hints2["display"]["gamut"], "sRGB")


if __name__ == "__main__":
    unittest.main()
