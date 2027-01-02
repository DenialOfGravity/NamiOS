#!/usr/bin/env python3
"""USR-17 host tests: /chosen/syscfg-v2-data and CLPC_M_BB backboardd promotion."""

import pathlib
import struct
import sys
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))

import mkadt  # noqa: E402


class TestUsr17SyscfgV2(unittest.TestCase):
    def test_mkadt_emits_valid_empty_syscfg_v2_data(self):
        dev = mkadt.load_device_toml(repo_dir=str(REPO), codename="redfin")
        root = mkadt.build(seed=b"\x42" * 32, device_data=dev)
        chosen = next((c for c in root.children if c.name == "chosen"), None)
        self.assertIsNotNone(chosen, "ADT must have /chosen")
        props = {p[0]: p[2] for p in chosen.props}
        self.assertIn("syscfg-v2-data", props)
        blob = props["syscfg-v2-data"]
        self.assertEqual(len(blob), 0x18)
        magic, size, max_size, version, reserved, count = struct.unpack("<6I", blob)
        self.assertEqual(magic, 0x53436667)
        self.assertEqual(size, 0x18)
        self.assertEqual(max_size, 0x18)
        self.assertEqual(version, 0x00020000)
        self.assertEqual(reserved, 0)
        self.assertEqual(count, 0)

    def test_platform_expert_fallback_syscfg_v2_data(self):
        src = (
            REPO / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami" / "NamiPlatformExpert.cpp"
        ).read_text()
        self.assertIn('chosen->getProperty("syscfg-v2-data") == NULL', src)
        self.assertIn("0x53436667u", src)
        self.assertIn('chosen->setProperty("syscfg-v2-data", d)', src)

    def test_clpc_m_bb_backboardd_promotion(self):
        clpc = (REPO / "xnu" / "src" / "osfmk" / "platform" / "nami" / "nami_clpc.c").read_text()
        ui = (REPO / "xnu" / "src" / "osfmk" / "platform" / "nami" / "nami_ui_sched.c").read_text()
        self.assertIn("CLPC_M_BB", clpc)
        self.assertIn("CLPC_M_FG_MASK", clpc)
        self.assertIn("sweet_clpc_task_fg(task, task->active, 2)", ui)


if __name__ == "__main__":
    unittest.main()
