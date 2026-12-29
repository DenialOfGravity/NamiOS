#!/usr/bin/env python3
"""Host unit tests for SYS-60 step 5: shim/sde.c DPU 5.x/6.x gate and INTF scan cap.

Compiles shim/sde.c directly on the host with `-O2 -Wall -Wextra -Werror` and verifies:
  1. sde_hw_supported(hw) accepts DPU 5.x (SM8150 0x50000000, SM7150 0x50020000) and
     6.x (SM7250 0x60010000), and rejects DPU 4.x (0x40000000), DPU 7.x+ (0x70000000,
     0x80000000), 0x00000000, and 0xffffffff.
  2. For every unsupported hw value, sde_probe() declines with a single log line and
     performs zero CTL/SSPP/LM/PP/DSC/INTF reads or writes (enforced with PROT_NONE
     guard pages past +0x1000 and PROT_READ on page 0), leaving sde zeroed so
     sde_autorefresh(1) and sde_kick() are clean no-ops.
  3. For supported DPU 5.x/6.x versions, sde_probe() recovers source-split framebuffer
     geometry, caps CTL_INTF_ACTIVE scanning at k < 4 (ignoring bits >= 4), and
     sde_autorefresh(1) writes only INTF_TEAR_AUTOREFRESH (+0x2b4).
  4. No other non-SHIM_DISPTEST source in shim/ writes display registers.
"""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SHIM_DIR = REPO / "shim"

HARNESS_C = r"""
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "log.h"
#include "sde.h"
#include "util.h"

#define MMIO_SIZE 0x90000UL

static char cap_log[65536];
static size_t cap_len;

static void reset_log(void)
{
	cap_len = 0;
	cap_log[0] = '\0';
}

static int count_log_lines(void)
{
	int lines = 0;
	for (size_t i = 0; i < cap_len; i++) {
		if (cap_log[i] == '\n')
			lines++;
	}
	return lines;
}

void log_printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (cap_len < sizeof(cap_log) - 1) {
		int n = vsnprintf(cap_log + cap_len, sizeof(cap_log) - cap_len, fmt, ap);
		if (n > 0) {
			size_t avail = sizeof(cap_log) - 1 - cap_len;
			cap_len += (size_t)n < avail ? (size_t)n : avail;
		}
	}
	va_end(ap);
}

void vzero(void *p, unsigned long n)
{
	memset(p, 0, n);
}

void delay_ms(unsigned ms)
{
	(void)ms;
}

static void fail(const char *msg)
{
	fprintf(stderr, "FAIL: %s\n", msg);
	exit(1);
}

static void test_hw_table(void)
{
	const struct {
		uint32_t hw;
		int expect;
		const char *name;
	} cases[] = {
		{ 0x50000000U, 1, "SM8150 DPU 5.0" },
		{ 0x50020000U, 1, "SM7150 DPU 5.2" },
		{ 0x5fffffffU, 1, "DPU 5.x max" },
		{ 0x60000000U, 1, "DPU 6.0" },
		{ 0x60010000U, 1, "SM7250 DPU 6.1" },
		{ 0x6fffffffU, 1, "DPU 6.x max" },
		{ 0x00000000U, 0, "zero" },
		{ 0x10000000U, 0, "DPU 1.x" },
		{ 0x40000000U, 0, "SDM845 DPU 4.0" },
		{ 0x40010000U, 0, "DPU 4.1" },
		{ 0x4fffffffU, 0, "DPU 4.x max" },
		{ 0x70000000U, 0, "SM8350 DPU 7.0" },
		{ 0x80000000U, 0, "DPU 8.0" },
		{ 0xf0000000U, 0, "DPU 15.x" },
		{ 0xffffffffU, 0, "all-ones" },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int got = sde_hw_supported(cases[i].hw);
		if (got != cases[i].expect) {
			fprintf(stderr, "FAIL: sde_hw_supported(0x%08x [%s]) = %d, expected %d\n",
				cases[i].hw, cases[i].name, got, cases[i].expect);
			exit(1);
		}
	}
}

/*
 * Map 0x90000 bytes with page 0 read-only (holding MDSS_HW_VERSION) and pages
 * +0x1000..+0x90000 PROT_NONE. Any CTL/SSPP/LM/PP/DSC/INTF access or any write
 * immediately triggers SIGSEGV.
 */
static void test_unsupported_guarded(uint32_t hw)
{
	uint8_t *base = mmap(NULL, MMIO_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED)
		fail("mmap failed");
	if (mprotect(base, 0x1000, PROT_READ | PROT_WRITE) != 0)
		fail("mprotect RW failed");
	*(volatile uint32_t *)base = hw;
	if (mprotect(base, 0x1000, PROT_READ) != 0)
		fail("mprotect RO failed");

	reset_log();
	int rc = sde_probe((uintptr_t)base);
	if (rc != -1)
		fail("unsupported hw must return -1");
	if (sde.mdp_base != 0 || sde.ctl != 0 || sde.pipe != 0 || sde.intf != 0 ||
	    sde.tear_en != 0 || sde.fb_pa != 0)
		fail("unsupported hw must leave sde state zeroed");
	if (count_log_lines() != 1) {
		fprintf(stderr, "FAIL: hw 0x%08x logged %d lines (want 1): %s\n",
			hw, count_log_lines(), cap_log);
		exit(1);
	}
	if (!strstr(cap_log, "unsupported hw")) {
		fprintf(stderr, "FAIL: hw 0x%08x unexpected log: %s\n", hw, cap_log);
		exit(1);
	}

	/* Follow-up calls must be clean no-ops (never touch guarded MMIO). */
	sde_autorefresh(1);
	sde_kick();
	sde_sample("noop", 2, 0);
	if (count_log_lines() != 1)
		fail("follow-up calls after declined sde_probe must not log");

	munmap(base, MMIO_SIZE);
}

static void test_absent_mdp(void)
{
	reset_log();
	int rc = sde_probe(0);
	if (rc != -1)
		fail("sde_probe(0) must return -1");
	if (count_log_lines() != 1 || !strstr(cap_log, "absent in FDT"))
		fail("sde_probe(0) log mismatch");
	sde_autorefresh(1);
	sde_kick();
}

static void setup_pixel5_pipes(uint8_t *base)
{
	/* VIG0 (+0x5000) and VIG1 (+0x7000): 540x2340 source-split -> 1080x2340 */
	uint32_t *vig0 = (uint32_t *)(base + 0x5000UL);
	uint32_t *vig1 = (uint32_t *)(base + 0x7000UL);
	vig0[0x00 / 4] = (2340U << 16) | 540U;
	vig0[0x04 / 4] = 0;
	vig0[0x14 / 4] = 0xa0000000U;
	vig0[0x24 / 4] = 4320U;

	vig1[0x00 / 4] = (2340U << 16) | 540U;
	vig1[0x04 / 4] = 0;
	vig1[0x14 / 4] = 0xa0000000U + 540U * 4U;
	vig1[0x24 / 4] = 4320U;
}

static void test_supported_probe(uint32_t hw)
{
	uint8_t *base = calloc(1, MMIO_SIZE);
	if (!base)
		fail("calloc failed");

	*(uint32_t *)(base + 0x000UL) = hw;
	/* CTL0 (+0x2000): INTF1 active */
	*(uint32_t *)(base + 0x2000UL + 0x0f4UL) = (1U << 1);
	/* INTF1 (+0x6b800): tear_en = 1 */
	*(uint32_t *)(base + 0x6b800UL + 0x284UL) = 1U;
	setup_pixel5_pipes(base);

	reset_log();
	int rc = sde_probe((uintptr_t)base);
	if (rc != 0)
		fail("supported hw probe failed");
	if (sde.mdp_base != (uintptr_t)base)
		fail("mdp_base mismatch");
	if (sde.intf_index != 1 || sde.intf != (uintptr_t)(base + 0x6b800UL))
		fail("intf1 discovery mismatch");
	if (sde.tear_en != 1U)
		fail("tear_en mismatch");
	if (sde.fb_pa != 0xa0000000UL || sde.fb_w != 1080U || sde.fb_h != 2340U ||
	    sde.fb_stride != 4320U)
		fail("source-split framebuffer geometry mismatch");

	sde_autorefresh(1);
	uint32_t ar = *(uint32_t *)(base + 0x6b800UL + 0x2b4UL);
	if (ar != ((1U << 31) | 1U))
		fail("sde_autorefresh(1) did not write INTF1_TEAR_AUTOREFRESH");

	free(base);
}

static void test_intf_cap_k4(void)
{
	/* Case A: CTL0 has only bits 4 and 5 set -> must NOT latch CTL0 or INTF4/5. */
	uint8_t *base = calloc(1, MMIO_SIZE);
	if (!base)
		fail("calloc failed");
	*(uint32_t *)(base + 0x000UL) = 0x60010000U;
	*(uint32_t *)(base + 0x2000UL + 0x0f4UL) = (1U << 4) | (1U << 5);
	/* Pretend memory at INTF4 (+0x6d000) / INTF5 (+0x6d800) had non-zero tear_en */
	*(uint32_t *)(base + 0x6d000UL + 0x284UL) = 1U;
	*(uint32_t *)(base + 0x6d800UL + 0x284UL) = 1U;
	setup_pixel5_pipes(base);

	reset_log();
	int rc = sde_probe((uintptr_t)base);
	if (rc != 0)
		fail("probe with active pipe should still return 0");
	if (sde.ctl != 0 || sde.intf_index != -1 || sde.intf != 0)
		fail("CTL_INTF_ACTIVE bits >= 4 must not select CTL or INTF");
	sde_autorefresh(1);
	if (*(uint32_t *)(base + 0x6d000UL + 0x2b4UL) != 0 ||
	    *(uint32_t *)(base + 0x6d800UL + 0x2b4UL) != 0)
		fail("sde_autorefresh wrote past INTF3");

	/* Case B: CTL0 has bit 4 only, CTL1 has bit 1 -> must pick CTL1 + INTF1. */
	*(uint32_t *)(base + 0x2200UL + 0x0f4UL) = (1U << 1);
	*(uint32_t *)(base + 0x6b800UL + 0x284UL) = 1U;
	rc = sde_probe((uintptr_t)base);
	if (rc != 0 || sde.ctl != (uintptr_t)(base + 0x2200UL) || sde.intf_index != 1)
		fail("CTL1 INTF1 not selected when CTL0 only has out-of-range bits");

	/* Case C: CTL0 has bit 3 (INTF3, max valid k=3) -> must pick CTL0 + INTF3. */
	*(uint32_t *)(base + 0x2000UL + 0x0f4UL) = (1U << 3);
	*(uint32_t *)(base + 0x6c800UL + 0x284UL) = 1U;
	rc = sde_probe((uintptr_t)base);
	if (rc != 0 || sde.ctl != (uintptr_t)(base + 0x2000UL) ||
	    sde.intf_index != 3 || sde.intf != (uintptr_t)(base + 0x6c800UL))
		fail("INTF3 (k=3) not selected");

	free(base);
}

int main(void)
{
	test_hw_table();
	test_absent_mdp();

	const uint32_t bad[] = {
		0x00000000U,
		0x40000000U,
		0x70000000U,
		0x80000000U,
		0xffffffffU,
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		test_unsupported_guarded(bad[i]);

	const uint32_t good[] = {
		0x50000000U,
		0x50020000U,
		0x60010000U,
	};
	for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
		test_supported_probe(good[i]);

	test_intf_cap_k4();
	printf("ALL_SDE_TESTS_PASSED\n");
	return 0;
}
"""


@unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
class TestShimSdeGate(unittest.TestCase):
    def test_sde_c_compiled_host_suite(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        with tempfile.TemporaryDirectory() as tmp:
            harness = Path(tmp) / "test_sde.c"
            exe = Path(tmp) / "test_sde"
            harness.write_text(HARNESS_C)
            r = subprocess.run(
                [
                    cc,
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{SHIM_DIR}",
                    str(harness),
                    str(SHIM_DIR / "sde.c"),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(
                run.returncode,
                0,
                f"host test failed (rc={run.returncode}):\nstdout={run.stdout}\nstderr={run.stderr}",
            )
            self.assertIn("ALL_SDE_TESTS_PASSED", run.stdout)

    def test_no_other_normal_boot_display_writes_in_shim(self) -> None:
        """Verify only sde.c (and SHIM_DISPTEST-guarded disptest.c) writes display registers."""
        for path in sorted(SHIM_DIR.glob("*.c")):
            if path.name in ("sde.c", "disptest.c"):
                continue
            text = path.read_text()
            self.assertNotIn("sde_kick(", text, f"{path.name} calls sde_kick() outside disptest")
            # No direct wr32 to sde.* or mdp_base in any other shim file
            for lineno, line in enumerate(text.splitlines(), 1):
                if "wr32(" in line:
                    self.assertNotIn(
                        "sde.",
                        line,
                        f"{path.name}:{lineno} writes sde register directly",
                    )
                    self.assertNotIn(
                        "mdp_base",
                        line,
                        f"{path.name}:{lineno} writes mdp_base directly",
                    )


if __name__ == "__main__":
    unittest.main()
