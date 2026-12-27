#!/usr/bin/env python3
"""SYS-17 host test: verify devices/redfin/device.toml [battery] packing,
ADT /chosen/nami-board/battery-profile emission, exact arithmetic parity with
battery_model_test.cpp, and safe conservative fallback on missing [battery]."""

import copy
import os
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(REPO, "tools"))
import mkadt  # noqa: E402


class TestBatteryProfile(unittest.TestCase):
    def test_pack_redfin_and_adt_node(self):
        cfg = mkadt.load_device_toml(REPO, "redfin")
        self.assertIn("battery", cfg)
        blob = mkadt.pack_battery_profile(cfg["battery"])
        self.assertEqual(len(blob), 1624)
        self.assertEqual(struct.unpack("<I", blob[:4])[0], 0x4E425031)

        # ADT node includes battery-profile with exact packed bytes
        node = mkadt.build_nami_board_node(cfg, 1)
        props = {p[0]: p[2] for p in node.props}
        self.assertIn("battery-profile", props)
        self.assertEqual(props["battery-profile"], blob)

        # Missing [battery] omits battery-profile cleanly (fallback path)
        cfg_no_batt = copy.deepcopy(cfg)
        del cfg_no_batt["battery"]
        node_no_batt = mkadt.build_nami_board_node(cfg_no_batt, 1)
        self.assertNotIn("battery-profile", {p[0]: p[1] for p in node_no_batt.props})

    def test_battery_model_parity_and_conservative_fallback(self):
        cfg = mkadt.load_device_toml(REPO, "redfin")
        blob = mkadt.pack_battery_profile(cfg["battery"])

        with tempfile.TemporaryDirectory(prefix="nami_batt_test_") as td:
            bin_path = os.path.join(td, "redfin_batt.bin")
            exe_path = os.path.join(td, "battery_model_test")
            with open(bin_path, "wb") as f:
                f.write(blob)

            src = os.path.join(REPO, "tools", "tests", "battery_model_test.cpp")
            cmd = [
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined",
                "-I", os.path.join(REPO, "xnu", "src"),
                src, "-o", exe_path,
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")

            # 1) Full Pixel 5 profile + conservative fallback
            run = subprocess.run([exe_path, bin_path], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"test failed:\n{run.stdout}\n{run.stderr}")
            out = run.stdout
            # Byte-exact parity against pre-SYS-17 hardcoded Pixel 5 baseline outputs
            self.assertIn("charge at 25 C: ends at step 5, 101.7 %, full 1", out)
            self.assertIn("charge at 47 C: ends at step 1, 89.0 %, full 0", out)
            self.assertIn("recorded use: ends at 74.2 % (settled voltage 73.1)", out)
            self.assertIn("recorded load: ends at 64.4 %", out)
            self.assertIn("conservative fallback: cap=3000mAh fcc=500mA fv=4200mV ok", out)
            self.assertTrue(out.strip().endswith("ok"))

            # 2) Standalone conservative-only invocation (no profile arg)
            run2 = subprocess.run([exe_path], capture_output=True, text=True)
            self.assertEqual(run2.returncode, 0, f"conservative run failed:\n{run2.stdout}\n{run2.stderr}")
            self.assertIn("conservative fallback: cap=3000mAh fcc=500mA fv=4200mV ok", run2.stdout)


if __name__ == "__main__":
    unittest.main()
