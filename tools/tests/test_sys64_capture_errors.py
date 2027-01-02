#!/usr/bin/env python3
"""SYS-64 host test: a failed trusted-app call during a fingerprint capture is an error, never a good image.

Compiles the real fpc_sensor_cmd() / fpc_hal_wait() / fpc_hal_cmd() / fpc_capture_hal() out of periph/nami_fpcd.c
against a fake trusted app that fails one chosen sensor command.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
FPCD = REPO_ROOT / "xnu/src/bsd/dev/nami/periph/nami_fpcd.c"

PRELUDE = r"""
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define bzero(p, n) memset((p), 0, (n))
#define FSAY(...) do { } while (0)
#define FPC_SENSOR_LEN 0x58
struct nami_ta_fs_cb;
static uint64_t clock_ms;
static uint64_t now_ms(void) { return ++clock_ms; }
static void sleep_ms(uint32_t ms) { clock_ms += ms; }
static uint32_t rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
enum {
	NAMI_BIO_IRQ_COUNT     = 1,
	NAMI_BIO_IRQ_LEVEL     = 2,
	NAMI_BIO_IRQ_WAIT      = 3,
	NAMI_BIO_IRQ_WAIT_EDGE = 4,
};
static uint32_t irqs;
static int64_t
nami_bio_irq_ctl(uint32_t op, int arg)
{
	(void)arg;
	switch (op) {
	case NAMI_BIO_IRQ_COUNT: return (int64_t)irqs;
	case NAMI_BIO_IRQ_LEVEL: return 0;
	case NAMI_BIO_IRQ_WAIT:
	case NAMI_BIO_IRQ_WAIT_EDGE:
		irqs++;
		return 1;
	default:
		return -1;
	}
}
static int fpc_irq_storm(void) { return 0; }
static uint32_t fail_cmd = 99, status_cmd = 99;
static int32_t status_val;
static int
fpc_ta_send_inplace(uint32_t id, uint8_t *d, size_t len, const char *tag, uint32_t fl,
    const struct nami_ta_fs_cb *fs, void *ctx)
{
	(void)id; (void)len; (void)tag; (void)fl; (void)fs; (void)ctx;
	uint32_t cmd = rd_u32(d + 4);
	if (cmd == fail_cmd) return EIO;
	put_u32(d + 8, cmd == status_cmd ? (uint32_t)status_val : 0u);
	return 0;
}
"""

MAIN = r"""
static int
run(uint32_t fail, uint32_t stc, int32_t stv)
{
	int32_t st4 = 0;
	int rounds = 0;
	fail_cmd = fail; status_cmd = stc; status_val = stv;
	return fpc_capture_hal(4, 100000, NULL, &st4, &rounds);
}
int
main(void)
{
	printf("ok=%d\n", run(99, 99, 0) == FPC_HAL_GOOD);
	for (uint32_t c = 1; c <= 4; c++) {
		printf("fail%u=%d\n", c, run(c, 99, 0) == FPC_HAL_ERR);
	}
	/* A nonzero answer to finger-up / finger-down commands is still not an error. */
	printf("answer1=%d\n", run(99, 1, 7) == FPC_HAL_GOOD);
	printf("answer3=%d\n", run(99, 3, 7) == FPC_HAL_GOOD);
	printf("answer4=%d\n", run(99, 4, -9) == FPC_HAL_FPCERR);
	return 0;
}
"""


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a)]


class TestCaptureErrors(unittest.TestCase):
    def test_failed_call_is_never_a_good_capture(self):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if cc is None:
            self.skipTest("no host C compiler")
        src = FPCD.read_text(encoding="utf-8")
        defines = "\n".join(re.findall(r"^#define FPC_(?:ERROR|TA|R_TA)\w*[ \t].*$", src, flags=re.M))
        code = "\n".join([
            PRELUDE, defines,
            _between(src, "enum {\n\tFPC_HAL_GOOD", "/* ---- FPCD protocol constants"),
            _between(src, "static int\nfpc_sensor_cmd(", "static int\nfpc_bio_cmd("),
            _between(src, "static int\nfpc_hal_wait(", "static int\nfile_exists("),
            MAIN,
        ])
        with tempfile.TemporaryDirectory() as td:
            c, exe = Path(td) / "t.c", Path(td) / "t"
            c.write_text(code, encoding="utf-8")
            r = subprocess.run([cc, "-std=gnu11", "-Wall", "-o", str(exe), str(c)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=20).stdout
        got = dict(line.split("=") for line in out.split())
        self.assertEqual(len(got), 8, out)
        self.assertEqual([k for k, v in got.items() if v != "1"], [], out)


if __name__ == "__main__":
    unittest.main()
