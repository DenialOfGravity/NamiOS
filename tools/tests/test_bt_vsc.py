#!/usr/bin/env python3
"""SYS-07 host test: the made-up Broadcom command replies of nami_bt.c (qcom/nami_bt_vsc.h) are well-formed and never
shorter than what bluetoothd's parsers read, so they cannot make it abort (bcm_vsc.c, "NumReadBytesAvail >= N")."""

import os
import subprocess
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
QCOM = os.path.join(REPO, "xnu", "src", "bsd", "dev", "nami", "qcom")

PROG = r"""
#include <stdio.h>
#include <stdlib.h>
#include "nami_bt_vsc.h"
int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) {
		uint8_t e[NAMI_BT_VSC_EVT_MAX];
		memset(e, 0xa5, sizeof(e));
		unsigned n = nami_bt_vsc_success(e, (uint16_t)strtoul(argv[i], NULL, 16), 3, 0x16);
		for (unsigned k = 0; k < n; k++) printf("%02x", e[k]);
		printf(" %d\n", n == sizeof(e) || e[n] == 0xa5);
	}
	return 0;
}
"""

# opcode: the most bytes after the status that bluetoothd's parser can read (iOS 27.3, MobileBluetooth-2702.6)
NEEDS = {0xFDF0: 197, 0xFE10: 16, 0xFE3B: 212, 0xFE5A: 170, 0xFE5D: 12, 0xFE61: 20}


class TestBtVsc(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        src, cls.exe = os.path.join(cls.dir.name, "t.c"), os.path.join(cls.dir.name, "t")
        with open(src, "w") as f:
            f.write(PROG)
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-I", QCOM, src, "-o", cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def reply(self, op):
        out = subprocess.run([self.exe, "%x" % op], check=True, capture_output=True, text=True).stdout.split()
        self.assertEqual(out[1], "1", "wrote past the length it returned")
        return bytes.fromhex(out[0])

    def test_event_is_well_formed(self):
        for op in [0xFC01, 0xFE47, *NEEDS]:
            e = self.reply(op)
            self.assertEqual(e[:2], b"\x04\x0e", hex(op))
            self.assertEqual(e[2], len(e) - 3, hex(op))
            self.assertEqual(e[3:7], bytes([3, op & 0xFF, op >> 8, 0]), hex(op))
            self.assertEqual(e[7], 0x16, hex(op))
            self.assertEqual(set(e[8:]), {0}, hex(op))

    def test_long_enough_for_bluetoothd(self):
        for op, need in NEEDS.items():
            self.assertGreaterEqual(len(self.reply(op)) - 7, need, hex(op))

    def test_other_commands_keep_the_short_reply(self):
        self.assertEqual(len(self.reply(0xFC01)), 16)


if __name__ == "__main__":
    unittest.main()
