#!/usr/bin/env python3
"""SYS-58: the charger's power-supply table is registered before the cable poll can send its first notification."""
import re
import unittest
from pathlib import Path

CHARGER = Path(__file__).resolve().parents[2] / "xnu/src/bsd/dev/nami/periph/nami_charger.c"


class TestPowerSupplyOrder(unittest.TestCase):
    def test_ops_registered_before_the_poll_thread_starts(self):
        body = re.search(r"^sweet_power_external_start\(void\)\n\{(.*?)^\}", CHARGER.read_text(), re.M | re.S)
        self.assertIsNotNone(body)
        text = re.sub(r"/\*.*?\*/", "", body.group(1), flags=re.S)
        register = text.find("nami_power_supply_register(")
        thread = text.find("kernel_thread_start(ext_thread")
        self.assertNotEqual(register, -1)
        self.assertNotEqual(thread, -1)
        self.assertLess(register, thread)


if __name__ == "__main__":
    unittest.main()
