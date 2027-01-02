#!/usr/bin/env python3
"""TEL-09 Part A host unit tests (ASan+UBSan C11 + portable kext metadata):
  - Cellular IPv4/IPv6 TX packet classification (nami_ipa_tx_classify)
  - Cellular IPv4/IPv6 RX packet validation (nami_ipa_rx_valid)
  - QMAP v5 TX header encoding for IPv4 & IPv6 (nami_ipa_qmap5_encode_hdr)
  - IPv4 keep-alive state preservation during IPv6 TX (nami_ipa_keepalive_on_tx)
  - Dual-stack QMI WDS IP-family tracking (WDS 0x004d TLV 0x01, WDS 0x0020 TLV 0x19)
  - Dual-stack QMI WDS GetRuntimeSettings (0x002d) IPv4/IPv6/dual-stack TLV parsing
  - Dual-stack IPv4 gateway timer suppression on IPv6 clients & mux teardown actions
  - Portable KPI ABI v2 metadata check for QcomModemIPA@2.0.5
"""
from __future__ import annotations

import importlib.util
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
QCOM = REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
CORE = REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
CC = shutil.which("clang") or shutil.which("gcc")


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


bdk = _load("build_device_kexts", TOOLS / "build-device-kexts.py")


C_TEST_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_ipa_ipv6.h"

static void
test_tx_classify(void)
{
	uint8_t v4[64];
	uint8_t v6[64];
	uint8_t bad_ver[64];
	memset(v4, 0, sizeof(v4));
	memset(v6, 0, sizeof(v6));
	memset(bad_ver, 0, sizeof(bad_ver));
	v4[0] = 0x45;
	v6[0] = 0x60;

	/* Valid IPv4 boundaries */
	assert(nami_ipa_tx_classify(v4, 20, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V4);
	assert(nami_ipa_tx_classify(v4, 64, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V4);
	assert(nami_ipa_tx_classify(v4, NAMI_IPA_TX_MAX_PAYLOAD, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V4);

	/* Truncated / oversized / NULL IPv4 */
	assert(nami_ipa_tx_classify(NULL, 64, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);
	assert(nami_ipa_tx_classify(v4, 0, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);
	assert(nami_ipa_tx_classify(v4, 19, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);
	assert(nami_ipa_tx_classify(v4, NAMI_IPA_TX_MAX_PAYLOAD + 1, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);

	/* Valid IPv6 boundaries */
	assert(nami_ipa_tx_classify(v6, 40, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V6);
	assert(nami_ipa_tx_classify(v6, 1280, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V6);
	assert(nami_ipa_tx_classify(v6, NAMI_IPA_TX_MAX_PAYLOAD, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_OK_V6);

	/* Truncated / oversized IPv6 -> DROP_SIZE (not DROP_AF) */
	assert(nami_ipa_tx_classify(v6, 20, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);
	assert(nami_ipa_tx_classify(v6, 39, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);
	assert(nami_ipa_tx_classify(v6, NAMI_IPA_TX_MAX_PAYLOAD + 1, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_SIZE);

	/* Unknown IP versions -> DROP_AF */
	const uint8_t bad_versions[] = { 0x00, 0x30, 0x50, 0x70, 0xf0 };
	for (size_t i = 0; i < sizeof(bad_versions); i++) {
		bad_ver[0] = bad_versions[i];
		assert(nami_ipa_tx_classify(bad_ver, 64, NAMI_IPA_TX_MAX_PAYLOAD) == NAMI_IPA_TX_DROP_AF);
	}
	printf("tx_classify=ok\n");
}

static void
test_rx_valid(void)
{
	uint8_t v4[20] = { 0x45 };
	uint8_t v6[40] = { 0x60 };
	uint8_t bad[40] = { 0x50 };
	uint8_t ver = 0;

	assert(nami_ipa_rx_valid(v4, 20, &ver) && ver == 4);
	assert(!nami_ipa_rx_valid(v4, 19, &ver));
	assert(nami_ipa_rx_valid(v6, 40, &ver) && ver == 6);
	assert(!nami_ipa_rx_valid(v6, 39, &ver));
	assert(!nami_ipa_rx_valid(bad, 40, &ver));
	assert(!nami_ipa_rx_valid(NULL, 40, &ver));
	assert(!nami_ipa_rx_valid(v4, 0, &ver));
	printf("rx_valid=ok\n");
}

static void
test_qmap5_encode(void)
{
	uint8_t hdr[NAMI_IPA_QMAP5_TOTAL_HDR_LEN];

	/* IPv4 packet on mux 1, length 60 */
	nami_ipa_qmap5_encode_hdr(hdr, 1, 60);
	assert(hdr[0] == 0x40);
	assert(hdr[1] == 1);
	assert(hdr[2] == 0x00 && hdr[3] == 60);
	assert(hdr[4] == 0x04);
	assert(hdr[5] == 0 && hdr[6] == 0 && hdr[7] == 0);

	/* IPv6 packet on mux 9, length 1280 (0x0500) */
	nami_ipa_qmap5_encode_hdr(hdr, 9, 1280);
	assert(hdr[0] == 0x40);
	assert(hdr[1] == 9);
	assert(hdr[2] == 0x05 && hdr[3] == 0x00);
	assert(hdr[4] == 0x04);
	assert(hdr[5] == 0 && hdr[6] == 0 && hdr[7] == 0);
	printf("qmap5_encode=ok\n");
}

static void
test_keepalive_preservation(void)
{
	uint32_t keep_ip = 0, keep_mux = 0;
	uint64_t last_ul_ms = 0;
	volatile bool keep_slept = true;

	/* IPv6-only TX first: keep_ip/keep_mux stay 0, uplink activity still tracked */
	uint8_t v6[40];
	memset(v6, 0, sizeof(v6));
	v6[0] = 0x60;
	v6[12] = 0xde; v6[13] = 0xad; v6[14] = 0xbe; v6[15] = 0xef;
	nami_ipa_keepalive_on_tx(&keep_ip, &keep_mux, &last_ul_ms, &keep_slept,
	    NAMI_IPA_TX_OK_V6, v6, 2, 500);
	assert(keep_ip == 0);
	assert(keep_mux == 0);
	assert(last_ul_ms == 500);
	assert(keep_slept == false);

	/* IPv4 TX captures keep_ip (10.123.45.67) and keep_mux (1) */
	uint8_t v4[20];
	memset(v4, 0, sizeof(v4));
	v4[0] = 0x45;
	v4[12] = 10; v4[13] = 123; v4[14] = 45; v4[15] = 67;
	keep_slept = true;
	nami_ipa_keepalive_on_tx(&keep_ip, &keep_mux, &last_ul_ms, &keep_slept,
	    NAMI_IPA_TX_OK_V4, v4, 1, 1000);
	uint8_t expected_ip[4] = { 10, 123, 45, 67 };
	assert(memcmp(&keep_ip, expected_ip, 4) == 0);
	assert(keep_mux == 1);
	assert(last_ul_ms == 1000);
	assert(keep_slept == false);

	/* Subsequent IPv6 TX on another mux MUST NOT corrupt keep_ip or keep_mux */
	keep_slept = true;
	nami_ipa_keepalive_on_tx(&keep_ip, &keep_mux, &last_ul_ms, &keep_slept,
	    NAMI_IPA_TX_OK_V6, v6, 5, 2500);
	assert(memcmp(&keep_ip, expected_ip, 4) == 0);
	assert(keep_mux == 1);
	assert(last_ul_ms == 2500);
	assert(keep_slept == false);
	printf("keepalive=ok\n");
}

static void
test_wds_ip_family_and_runtime(void)
{
	/* WDS 0x004d TLV 0x01 = 4 (IPv4) / 6 (IPv6) / invalid */
	const uint8_t fam4[] = { 0x01, 0x01, 0x00, 0x04 };
	const uint8_t fam6[] = { 0x01, 0x01, 0x00, 0x06 };
	const uint8_t fam_bad[] = { 0x01, 0x01, 0x00, 0x08 };
	const uint8_t fam_trunc[] = { 0x01, 0x05, 0x00, 0x06 }; /* length exceeds buffer */
	assert(nami_wds_parse_ip_family_tlv(fam4, sizeof(fam4), NAMI_WDS_TLV_SET_IP_FAM) == NAMI_WDS_IP_V4);
	assert(nami_wds_parse_ip_family_tlv(fam6, sizeof(fam6), NAMI_WDS_TLV_SET_IP_FAM) == NAMI_WDS_IP_V6);
	assert(nami_wds_parse_ip_family_tlv(fam_bad, sizeof(fam_bad), NAMI_WDS_TLV_SET_IP_FAM) == NAMI_WDS_IP_UNKNOWN);
	assert(nami_wds_parse_ip_family_tlv(fam_trunc, sizeof(fam_trunc), NAMI_WDS_TLV_SET_IP_FAM) == NAMI_WDS_IP_UNKNOWN);

	/* WDS 0x0020 TLV 0x19 = 6 after another TLV */
	const uint8_t start_v6[] = {
		0x31, 0x01, 0x00, 0x01,         /* profile index */
		0x19, 0x01, 0x00, 0x06,         /* IPFamilyPreference = IPv6 */
	};
	assert(nami_wds_parse_ip_family_tlv(start_v6, sizeof(start_v6), NAMI_WDS_TLV_START_IP_FAM) == NAMI_WDS_IP_V6);

	/* WDS 0x002d IPv4-only response: TLV 0x20 = 10.20.30.1 in LE (0x0a141e01 -> bytes 01 1e 14 0a) */
	const uint8_t rt_v4[] = {
		0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x20, 0x04, 0x00, 0x01, 0x1e, 0x14, 0x0a,
	};
	struct nami_wds_runtime_info ri;
	nami_wds_parse_runtime_settings(rt_v4, sizeof(rt_v4), &ri);
	uint8_t exp_gw[4] = { 10, 20, 30, 1 };
	assert(ri.has_v4_gw && memcmp(&ri.v4_gw_be, exp_gw, 4) == 0);
	assert(!ri.has_v6_addr && !ri.has_v6_gw);

	/* WDS 0x002d IPv6-only response: TLV 0x25 (17 B, /64) + TLV 0x26 (17 B, /64) */
	uint8_t rt_v6[7 + 20 + 20];
	memset(rt_v6, 0, sizeof(rt_v6));
	rt_v6[0] = 0x02; rt_v6[1] = 4; rt_v6[2] = 0;
	rt_v6[7] = 0x25; rt_v6[8] = 17; rt_v6[9] = 0;
	rt_v6[10] = 0x20; rt_v6[11] = 0x01; rt_v6[10 + 16] = 64;
	rt_v6[27] = 0x26; rt_v6[28] = 17; rt_v6[29] = 0;
	rt_v6[30] = 0xfe; rt_v6[31] = 0x80; rt_v6[30 + 16] = 128;
	nami_wds_parse_runtime_settings(rt_v6, sizeof(rt_v6), &ri);
	assert(!ri.has_v4_gw);
	assert(ri.has_v6_addr && ri.v6_prefix_len == 64);
	assert(ri.has_v6_gw && ri.v6_gw_prefix_len == 128);

	/* Truncated TLV 0x25 (16 B < 17 B) must not validate as IPv6 addr */
	uint8_t rt_v6_short[19];
	memset(rt_v6_short, 0, sizeof(rt_v6_short));
	rt_v6_short[0] = 0x25; rt_v6_short[1] = 16; rt_v6_short[2] = 0;
	nami_wds_parse_runtime_settings(rt_v6_short, sizeof(rt_v6_short), &ri);
	assert(!ri.has_v4_gw && !ri.has_v6_addr && !ri.has_v6_gw);

	/* Dual-stack WDS 0x002d response carrying BOTH IPv4 gw (0x20) and IPv6 addr (0x25) */
	uint8_t rt_dual[7 + 20];
	memset(rt_dual, 0, sizeof(rt_dual));
	rt_dual[0] = 0x20; rt_dual[1] = 4; rt_dual[2] = 0;
	rt_dual[3] = 0x01; rt_dual[4] = 0x1e; rt_dual[5] = 0x14; rt_dual[6] = 0x0a;
	rt_dual[7] = 0x25; rt_dual[8] = 17; rt_dual[9] = 0;
	rt_dual[10] = 0x20; rt_dual[11] = 0x01; rt_dual[10 + 16] = 64;
	nami_wds_parse_runtime_settings(rt_dual, sizeof(rt_dual), &ri);
	assert(ri.has_v4_gw && memcmp(&ri.v4_gw_be, exp_gw, 4) == 0);
	assert(ri.has_v6_addr && ri.v6_prefix_len == 64);
	assert(!ri.has_v6_gw);
	printf("wds_runtime=ok\n");
}

static void
test_dual_stack_lifecycle(void)
{
	/* IPv6 WDS clients never arm the 2 s IPv4 gateway wait timer */
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V6, 0, 0));
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V6, 1, 0));
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V6, 3, 0));
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V6, 3, 0x011e140au));

	/* IPv4 and unknown-family clients arm when gw_state != 3 or mux_v4_gw == 0 */
	assert(nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V4, 0, 0));
	assert(nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V4, 3, 0));
	assert(nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V4, 1, 0x011e140au));
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_V4, 3, 0x011e140au));
	assert(nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_UNKNOWN, 0, 0));
	assert(!nami_wds_should_arm_v4_gw_wait(NAMI_WDS_IP_UNKNOWN, 3, 0x011e140au));

	/* Dual-stack mux teardown actions */
	assert(nami_wds_mux_teardown_action(2, 1, 0x011e140au) == NAMI_WDS_MUX_KEEP_ALL);
	assert(nami_wds_mux_teardown_action(1, 1, 0x011e140au) == NAMI_WDS_MUX_KEEP_ALL);
	/* IPv4 drops while IPv6 stays up -> keep pdp_ip up, clear stale IPv4 gw */
	assert(nami_wds_mux_teardown_action(1, 0, 0x011e140au) == NAMI_WDS_MUX_CLEAR_V4_GW);
	/* Already cleared IPv4 gw while IPv6 still live -> keep link up */
	assert(nami_wds_mux_teardown_action(1, 0, 0u) == NAMI_WDS_MUX_KEEP_ALL);
	/* Final handle gone -> link down */
	assert(nami_wds_mux_teardown_action(0, 0, 0u) == NAMI_WDS_MUX_LINK_DOWN);
	assert(nami_wds_mux_teardown_action(0, 0, 0x011e140au) == NAMI_WDS_MUX_LINK_DOWN);
	printf("dual_stack_lifecycle=ok\n");
}

int
main(void)
{
	test_tx_classify();
	test_rx_valid();
	test_qmap5_encode();
	test_keepalive_preservation();
	test_wds_ip_family_and_runtime();
	test_dual_stack_lifecycle();
	return 0;
}
"""


class TestTel09CellularIPv6(unittest.TestCase):
    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_ipv6_tx_qmap5_and_dual_stack_wds_asan_ubsan(self):
        with tempfile.TemporaryDirectory(prefix="tel09-ipv6-") as td:
            cpath = Path(td) / "test_tel09.c"
            exe = Path(td) / "test_tel09"
            cpath.write_text(C_TEST_SRC, encoding="utf-8")
            cmd = [
                CC,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                f"-I{QCOM}",
                str(cpath),
                "-o",
                str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                self.fail(f"C11 ASan+UBSan compile failed:\n{res.stdout}\n{res.stderr}")
            out = subprocess.run(
                [str(exe)], check=True, capture_output=True, text=True, timeout=30
            ).stdout.splitlines()

        for expected in (
            "tx_classify=ok",
            "rx_valid=ok",
            "qmap5_encode=ok",
            "keepalive=ok",
            "wds_runtime=ok",
            "dual_stack_lifecycle=ok",
        ):
            self.assertIn(expected, out)

    def test_qcom_modem_ipa_portable_wiring_and_version(self):
        reg = bdk.load_kext_registry(REPO)
        kd = reg["QcomModemIPA"]
        self.assertEqual(kd["class"], "portable")
        self.assertEqual(kd["kpi_abi_version"], 2)
        self.assertEqual(kd["version"], "2.0.5")
        self.assertEqual(kd["depends"], ["QcomIPC"])

        ipa_c = (QCOM / "nami_ipa.c").read_text(encoding="utf-8")
        qmux_c = (QCOM / "nami_qmux.c").read_text(encoding="utf-8")
        pdp_c = (CORE / "nami_pdp.c").read_text(encoding="utf-8")

        self.assertIn('#include "nami_ipa_ipv6.h"', ipa_c)
        self.assertIn("nami_ipa_tx_classify(", ipa_c)
        self.assertIn("nami_ipa_qmap5_encode_hdr(", ipa_c)
        self.assertIn("nami_ipa_keepalive_on_tx(", ipa_c)
        self.assertIn("sweet_ipa_clear_gw(", ipa_c)

        self.assertIn('#include "nami_ipa_ipv6.h"', qmux_c)
        self.assertIn("nami_wds_parse_ip_family_tlv(", qmux_c)
        self.assertIn("nami_wds_parse_runtime_settings(", qmux_c)
        self.assertIn("nami_wds_should_arm_v4_gw_wait(", qmux_c)
        self.assertIn("nami_wds_mux_teardown_action(", qmux_c)

        # Core pdp_ip0 already plumbs PF_INET6 without requiring core edits.
        self.assertIn("PF_INET6", pdp_c)


if __name__ == "__main__":
    unittest.main()
