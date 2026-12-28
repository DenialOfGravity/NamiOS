#!/usr/bin/env python3
"""SYS-63: the RT5514 driver takes the chip's I2C node, never its SPI node (the function is taken from the driver)."""
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_periph_fdt import CORE_INC, NAMI_FDT_C, build_dtb, cstr, u32s  # noqa: E402

DRIVER = Path(CORE_INC).parent / "periph" / "nami_rt5514.c"
MAIN = r"""
#include <stdio.h>
#include <stdlib.h>
#include "nami_fdt.h"
%s
int main(int argc, char **argv)
{
	static uint64_t blob[8192];
	FILE *f = fopen(argv[argc - 1], "rb");
	size_t n = f ? fread(blob, 1, sizeof(blob), f) : 0;
	uint64_t pa = 0; uint8_t addr = 0;
	if (n == 0 || !nami_fdt_init_blob(blob, n)) { return 2; }
	if (rt_fdt_find_i2c(&pa, &addr) == NAMI_FDT_NODE_INVALID) { puts("none"); return 0; }
	printf("%%#llx %%#x\n", (unsigned long long)pa, addr);
	return 0;
}
"""


def bus(kind: str, pa: int, reg: int, status: str = "ok", max_freq: bool = True) -> dict:
    chip = {"compatible": cstr("realtek,rt5514"), "reg": u32s(reg)}
    if kind == "spi" and max_freq:
        chip["spi-max-frequency"] = u32s(10000000)
    return {f"{kind}@{pa:x}": {
        "props": {"compatible": cstr(f"qcom,{kind}-geni"), "reg": u32s(pa, 0x4000), "status": cstr(status),
                  "#address-cells": u32s(1), "#size-cells": u32s(0)},
        "children": {f"rt5514@{reg:x}": {"props": chip}}}}


SPI, I2C = bus("spi", 0x890000, 0), bus("i2c", 0x984000, 0x57)


class TestRt5514Bus(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="sys63_")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = Path(cls._tmp.name)
        fn = re.search(r"^static nami_fdt_node_t\nrt_fdt_find_i2c\(.*?^}\n", DRIVER.read_text(), re.S | re.M)
        (d / "t.c").write_text(MAIN % fn.group(0))
        cc = shutil.which("clang") or shutil.which("gcc")
        subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{CORE_INC}", str(NAMI_FDT_C), str(d / "t.c"),
                        "-o", str(d / "t")], check=True)
        cls.dir = d

    def find(self, *buses: dict) -> str:
        soc = {"props": {"#address-cells": u32s(1), "#size-cells": u32s(1), "ranges": b""},
               "children": {k: v for b in buses for k, v in b.items()}}
        (self.dir / "t.dtb").write_bytes(build_dtb(
            {"props": {"#address-cells": u32s(2), "#size-cells": u32s(2)}, "children": {"soc": soc}}))
        return subprocess.run([str(self.dir / "t"), str(self.dir / "t.dtb")], check=True, capture_output=True,
                              text=True).stdout.strip()

    def test_both_nodes_in_either_order(self) -> None:
        self.assertEqual(self.find(SPI, I2C), "0x984000 0x57")
        self.assertEqual(self.find(I2C, SPI), "0x984000 0x57")

    def test_spi_only_leaves_the_board_data(self) -> None:
        self.assertEqual(self.find(SPI), "none")
        self.assertEqual(self.find(bus("spi", 0x890000, 1)), "none")
        self.assertEqual(self.find(bus("spi", 0x890000, 0, max_freq=False)), "none")

    def test_disabled_i2c_bus_is_not_used(self) -> None:
        self.assertEqual(self.find(SPI, bus("i2c", 0x984000, 0x57, status="disabled")), "none")


if __name__ == "__main__":
    unittest.main()
