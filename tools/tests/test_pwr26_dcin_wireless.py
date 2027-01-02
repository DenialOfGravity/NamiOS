#!/usr/bin/env python3
"""PWR-26 Stage 1 host test: ASan/UBSan verification of read-only SMB5 DCIN
autonomous Qi wireless detection, USBIN precedence, power-path capability,
Apple IOPS wireless family classification, and Stage 1 read-only invariants."""

import os
import re
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CHARGER_C = REPO / "xnu/src/bsd/dev/nami/periph/nami_charger.c"
QG_C = REPO / "xnu/src/bsd/dev/nami/periph/nami_qcom_qg.c"
BATTERY_CPP = REPO / "xnu/src/iokit/Kernel/arm/nami/NamiBattery.cpp"
KEXT_TOML = REPO / "kexts/periph/pmic/NamiPMICQcom/kext.toml"

HARNESS_C = textwrap.dedent(r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bsd/dev/nami/core/nami_battery.h"
#include "bsd/dev/nami/periph/nami_charge_model.h"

static void
check_none(void)
{
	assert(nami_smb5_ext_source_from_sts(0x00u, 0x00u) == NAMI_SMB5_EXT_NONE);
	assert(nami_smb5_ext_source_from_sts(0xefu, 0xefu) == NAMI_SMB5_EXT_NONE);

	struct nami_smb5_adapter_info info;
	memset(&info, 0xaa, sizeof(info));
	int rc = nami_smb5_select_adapter(0x00u, 0x00u, 0x01u, 0x08u, 0x02u, 0x14u, &info);
	assert(rc == 0);
	assert(!info.present);
	assert(!info.is_wireless);
	assert(info.ma == 0u);
	assert(info.vbus_mv == 0u);
	assert(info.family == 0u);
	assert(!nami_adapter_family_is_wireless(info.family));

	struct nami_smb5_power_path pp = nami_smb5_eval_power_path(0x00u, 0x00u, 0x00u, 0x00u, 0x19u);
	assert(pp.source == NAMI_SMB5_EXT_NONE);
	assert(!pp.external);
	assert(!pp.suspended);
	assert(!pp.capable);
}

static void
check_usb_only(void)
{
	assert(nami_smb5_ext_source_from_sts(0x10u, 0x00u) == NAMI_SMB5_EXT_USB);

	struct nami_smb5_adapter_info info;
	/* Type-C Rp 3.0 A */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x01u, 0x08u, 0x02u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 3000u && info.vbus_mv == 5000u);
	assert(info.family == 0xe0004009u);
	assert(strcmp(info.desc, "usb type-c") == 0);
	assert(!nami_adapter_family_is_wireless(info.family));

	/* Type-C Rp 1.5 A */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x00u, 0x00u, 0x04u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 1500u && info.family == 0xe0004009u);

	/* DCP */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x01u, 0x08u, 0x00u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 1500u && info.family == 0xe0004004u);
	assert(strcmp(info.desc, "usb charger") == 0);

	/* CDP */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x01u, 0x04u, 0x00u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 1500u && info.family == 0xe0004005u);
	assert(strcmp(info.desc, "usb charging host") == 0);

	/* SDP */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x01u, 0x01u, 0x00u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 500u && info.family == 0xe0004000u);
	assert(strcmp(info.desc, "usb host") == 0);

	/* APSD pending */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, &info) == 1);
	assert(info.present && !info.is_wireless);
	assert(info.ma == 500u && info.family == 0xe0004007u);
	assert(strcmp(info.desc, "usb") == 0);

	/* Power path: USE_USBIN + VALID + !USBIN_SUSP */
	struct nami_smb5_power_path pp = nami_smb5_eval_power_path(
	    0x10u, 0x00u, 0x00u, 0x01u, SMB5_POWER_PATH_USE_USBIN | SMB5_POWER_PATH_VALID_BIT);
	assert(pp.source == NAMI_SMB5_EXT_USB);
	assert(pp.external && !pp.suspended && pp.capable);

	/* USB suspended via USBIN_CMD_IL bit 0 */
	pp = nami_smb5_eval_power_path(
	    0x10u, 0x00u, 0x01u, 0x00u, SMB5_POWER_PATH_USE_USBIN | SMB5_POWER_PATH_VALID_BIT);
	assert(pp.external && pp.suspended && !pp.capable);

	/* USB suspended via POWER_PATH_STATUS bit 6 */
	pp = nami_smb5_eval_power_path(
	    0x10u, 0x00u, 0x00u, 0x00u,
	    SMB5_POWER_PATH_USE_USBIN | SMB5_POWER_PATH_VALID_BIT | SMB5_POWER_PATH_USBIN_SUSP);
	assert(pp.external && !pp.suspended && !pp.capable);
}

static void
check_dcin_qi_only(void)
{
	assert(SMB5_IOPS_FAMILY_QI_WIRELESS == NAMI_ADAPTER_FAMILY_QI_WIRELESS);
	assert(NAMI_ADAPTER_FAMILY_QI_WIRELESS == 0xe0024003u);
	assert(nami_smb5_ext_source_from_sts(0x00u, 0x10u) == NAMI_SMB5_EXT_DCIN);

	/* DCIN ICL cfg decoding: 0 -> default 1000 mA, low -> 500 mA, in-range exact, high -> 1000 mA */
	assert(nami_smb5_dcin_ma_from_cfg(0x00u) == 1000u);
	assert(nami_smb5_dcin_ma_from_cfg(0x04u) == 500u);
	assert(nami_smb5_dcin_ma_from_cfg(0x0au) == 500u);
	assert(nami_smb5_dcin_ma_from_cfg(0x0fu) == 750u);
	assert(nami_smb5_dcin_ma_from_cfg(0x14u) == 1000u);
	assert(nami_smb5_dcin_ma_from_cfg(0x1eu) == 1000u);
	assert(nami_smb5_dcin_ma_from_cfg(0xffu) == 1000u);

	struct nami_smb5_adapter_info info;
	/* Autonomous 5W Qi with 0x1470 = 0 (hardware default / unset) */
	assert(nami_smb5_select_adapter(0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, &info) == 1);
	assert(info.present && info.is_wireless);
	assert(info.vbus_mv == 5000u && info.ma == 1000u);
	assert(info.family == NAMI_ADAPTER_FAMILY_QI_WIRELESS);
	assert(strcmp(info.desc, "Qi Wireless") == 0);
	assert(nami_adapter_family_is_wireless(info.family));
	assert((info.vbus_mv * info.ma + 500000u) / 1000000u == 5u);

	/* Autonomous Qi with 0x1470 = 0x0a (500 mA) */
	assert(nami_smb5_select_adapter(0x00u, 0x10u, 0x01u, 0x08u, 0x02u, 0x0au, &info) == 1);
	assert(info.present && info.is_wireless);
	assert(info.vbus_mv == 5000u && info.ma == 500u);
	assert(info.family == NAMI_ADAPTER_FAMILY_QI_WIRELESS);

	/* Power path: USE_DCIN + VALID + !DCIN_SUSP (USBIN bits off) */
	struct nami_smb5_power_path pp = nami_smb5_eval_power_path(
	    0x00u, 0x10u, 0x01u, 0x00u, SMB5_POWER_PATH_USE_DCIN | SMB5_POWER_PATH_VALID_BIT);
	assert(pp.source == NAMI_SMB5_EXT_DCIN);
	assert(pp.external && !pp.suspended && pp.capable);

	/* DCIN suspended via DCIN_CMD_IL bit 0 */
	pp = nami_smb5_eval_power_path(
	    0x00u, 0x10u, 0x00u, 0x01u, SMB5_POWER_PATH_USE_DCIN | SMB5_POWER_PATH_VALID_BIT);
	assert(pp.external && pp.suspended && !pp.capable);

	/* DCIN suspended via POWER_PATH_STATUS bit 5 */
	pp = nami_smb5_eval_power_path(
	    0x00u, 0x10u, 0x00u, 0x00u,
	    SMB5_POWER_PATH_USE_DCIN | SMB5_POWER_PATH_VALID_BIT | SMB5_POWER_PATH_DCIN_SUSP);
	assert(pp.external && !pp.suspended && !pp.capable);

	/* DCIN present but DCDC path does not select USE_DCIN */
	pp = nami_smb5_eval_power_path(
	    0x00u, 0x10u, 0x00u, 0x00u, SMB5_POWER_PATH_USE_USBIN | SMB5_POWER_PATH_VALID_BIT);
	assert(pp.external && !pp.suspended && !pp.capable);
}

static void
check_both_usb_and_dcin(void)
{
	assert(nami_smb5_ext_source_from_sts(0x10u, 0x10u) == NAMI_SMB5_EXT_USB);

	struct nami_smb5_adapter_info info;
	assert(nami_smb5_select_adapter(0x10u, 0x10u, 0x01u, 0x01u, 0x00u, 0x14u, &info) == 1);
	assert(info.present);
	assert(!info.is_wireless);
	assert(info.vbus_mv == 5000u && info.ma == 500u);
	assert(info.family == 0xe0004000u);
	assert(strcmp(info.desc, "usb host") == 0);
	assert(!nami_adapter_family_is_wireless(info.family));

	/* USBIN takes precedence in power path too (DCIN suspend does not affect USBIN) */
	struct nami_smb5_power_path pp = nami_smb5_eval_power_path(
	    0x10u, 0x10u, 0x00u, 0x01u,
	    SMB5_POWER_PATH_USE_USBIN | SMB5_POWER_PATH_VALID_BIT | SMB5_POWER_PATH_DCIN_SUSP);
	assert(pp.source == NAMI_SMB5_EXT_USB);
	assert(pp.external && !pp.suspended && pp.capable);
}

static void
check_wireless_family_classifier(void)
{
	assert(!nami_adapter_family_is_wireless(0u));
	for (uint32_t i = 0; i <= 10u; i++) {
		assert(!nami_adapter_family_is_wireless(0xe0004000u + i));
	}
	assert(!nami_adapter_family_is_wireless(0xe0024000u)); /* AC */
	assert(!nami_adapter_family_is_wireless(0xe0024001u)); /* External */
	assert(!nami_adapter_family_is_wireless(0xe0024002u)); /* External2 */
	assert(nami_adapter_family_is_wireless(0xe0024003u));  /* External3: Qi inductive */
	assert(!nami_adapter_family_is_wireless(0xe0024004u));
	assert(!nami_adapter_family_is_wireless(0xe0024005u));
	assert(nami_adapter_family_is_wireless(0xe0024006u));  /* External6: internal wireless */
	assert(nami_adapter_family_is_wireless(0xe0024007u));  /* External7: wireless accessory */
	assert(nami_adapter_family_is_wireless(0xe0024008u));  /* External8: internal wireless 2 */
	assert(!nami_adapter_family_is_wireless(0xe0024009u));

	/* Null out parameter rejected safely */
	assert(nami_smb5_select_adapter(0x10u, 0x00u, 0x01u, 0x08u, 0x02u, 0x14u, NULL) == -1);
}

int
main(void)
{
	check_none();
	check_usb_only();
	check_dcin_qi_only();
	check_both_usb_and_dcin();
	check_wireless_family_classifier();
	printf("pwr26_dcin_wireless: all checks ok\n");
	return 0;
}
""")


class TestPwr26DcinWireless(unittest.TestCase):
    def test_host_asan_ubsan_c_and_cpp(self):
        """Compile and run the pure helpers under ASan+UBSan in both C11 and C++17."""
        with tempfile.TemporaryDirectory(prefix="nami_pwr26_test_") as td:
            c_src = os.path.join(td, "test_dcin.c")
            cpp_src = os.path.join(td, "test_dcin.cpp")
            c_exe = os.path.join(td, "test_dcin_c")
            cpp_exe = os.path.join(td, "test_dcin_cpp")
            Path(c_src).write_text(HARNESS_C, encoding="utf-8")
            Path(cpp_src).write_text(HARNESS_C, encoding="utf-8")

            inc = str(REPO / "xnu/src")
            for compiler, std_flag, src, exe in [
                ("cc", "-std=c11", c_src, c_exe),
                ("c++", "-std=c++17", cpp_src, cpp_exe),
            ]:
                cmd = [
                    compiler, std_flag, "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", inc,
                    src, "-o", exe,
                ]
                comp = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(comp.returncode, 0, f"{compiler} compile failed:\n{comp.stderr}")
                run = subprocess.run([exe], capture_output=True, text=True)
                self.assertEqual(run.returncode, 0, f"{compiler} run failed:\n{run.stdout}\n{run.stderr}")
                self.assertIn("pwr26_dcin_wireless: all checks ok", run.stdout)

    def test_stage1_read_only_invariants(self):
        """Verify Stage 1 never allows or issues writes to DCIN (0x14xx) registers."""
        chg_text = CHARGER_C.read_text(encoding="utf-8")
        qg_text = QG_C.read_text(encoding="utf-8")
        batt_text = BATTERY_CPP.read_text(encoding="utf-8")
        toml_text = KEXT_TOML.read_text(encoding="utf-8")

        # No write allowlist or write call targeting dc_base / 0x14xx in nami_charger.c
        self.assertNotRegex(
            chg_text,
            r"nami_regmap_allow_range\([^;]*\bdc_base\b[^;]*PERM_WRITE",
            "Stage 1 must not allow writes to dc_base",
        )
        self.assertNotRegex(
            chg_text,
            r"\bchg_(?:set|masked|wr_raw)\s*\(\s*0x14[0-9a-fA-F]{2}",
            "Stage 1 must not write any 0x14xx DCIN register",
        )
        # nami_qcom_qg.c allows dc_base strictly read-only
        self.assertRegex(
            qg_text,
            r"nami_regmap_allow_range\(\s*qg_hw\.chg_rm\s*,\s*qg_hw\.dc_base\s*,\s*qg_hw\.dc_base\s*\|\s*0xffu\s*,\s*NAMI_REGMAP_PERM_READ\s*\)",
        )
        self.assertNotRegex(
            qg_text,
            r"nami_regmap_allow_range\([^;]*\bdc_base\b[^;]*PERM_WRITE",
        )
        # NamiBattery.cpp drives AdapterDetails.IsWireless from nami_adapter_family_is_wireless()
        self.assertIn("nami_adapter_family_is_wireless(family)", batt_text)
        self.assertNotIn('ad->setObject("IsWireless", kOSBooleanFalse);', batt_text)
        # NamiPMICQcom stays portable at bumped version 2.0.5
        self.assertIn('class = "portable"', toml_text)
        self.assertIn('version = "2.0.5"', toml_text)


if __name__ == "__main__":
    unittest.main()
