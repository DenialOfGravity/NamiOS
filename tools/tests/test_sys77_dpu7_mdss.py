#!/usr/bin/env python3
"""Host unit tests for SYS-77 Stage 2: DPU >= 7.0 INTF parameterization in QcomDisplayMDSS + QcomSM8350Profile.

Verifies (host-only):
  1. C11 + C++20 dual-compile tests of nami_mdss_profile.h helpers:
     - Exact Pixel 5 (SM7250 DPU 6.1) INTF, INTF tear IRQ, and DSC offsets
       before/after (zero byte shift: INTF1 MDSS+0x6b800, TEAR_INTR MDSS+0x6e800,
       DSC0 MDSS+0x81000, DSC1 MDSS+0x81400).
     - Legacy SM7150 (DPU 5.2) & SM8150 (DPU 5.0) unchanged offsets.
     - Pre-SYS-77 binary ABI v1 tail compatibility (shorter struct accepted by
       nami_mdss_profile_lookup and safely zero-padded by sweet_mdss_profile).
     - SM8350 DPU 7.0 (INTF_0=0x34000, INTF_1 DSI0=0x35000 / MDSS 0x36000,
       INTF_2 DSI1=0x36000, INTF_1 TEAR_INTR=0x35800 / MDSS 0x36800) and
       SM8450 DPU 8.1 offsets.
     - MDSS_HW_VERSION decoding (0x60010000 -> 6.1, 0x70000000 -> 7.0,
       0x80010000 -> 8.1, invalid 0 / 0xffffffff rejected).
     - QcomSM8350Profile runtime lookup across display.mdss ("qcom,sm8350",
       "qcom,lahaina", "sm8350"), gpu.a6xx ("0x06060001", "Adreno 660"), and
       pmic.qcom ("sm8350").
  2. Source audit: NamiFramebuffer.cpp uses parameterized helpers with zero raw
     hardcoded 0x6b800 / 0x6e800 / 0x81000 macro definitions and logs
     MDSS_HW_VERSION at probe time.
  3. Standalone QcomSM8350Profile.kext compilation & --strict prelink check
     against xnu-nodrivers, plus QcomDisplayMDSS.kext rebuild & --strict
     prelink check.
"""
from __future__ import annotations

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO / "tools"
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
QCOM = SRC / "bsd" / "dev" / "nami" / "qcom"
IOQCOM = SRC / "iokit" / "Kernel" / "arm" / "nami" / "qcom"

SM7250_SRC = QCOM / "nami_qcom_sm7250_profile.c"
SM7150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM7150Profile" / "src" / "nami_qcom_sm7150_profile.c"
SM8150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM8150Profile" / "src" / "nami_qcom_sm8150_profile.c"
SM8350_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM8350Profile" / "src" / "nami_qcom_sm8350_profile.c"
SM8350_TOML = REPO / "kexts" / "data" / "qcom" / "QcomSM8350Profile" / "kext.toml"
MDSS_TOML = REPO / "kexts" / "soc" / "qcom" / "QcomDisplayMDSS" / "kext.toml"
FB_CPP = QCOM / "nami_mdss_fb.c"

DEFAULT_NODRIVERS_KERNEL = (
    Path.home()
    / "redfin27-build"
    / "work"
    / "xnu-nodrivers"
    / "dst"
    / "System"
    / "Library"
    / "Kernels"
    / "kernel.development.nami"
)


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext_sys77", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys77", TOOLS_DIR / "nami-kext-link.py")


def _extract_function(path: Path, name: str) -> str:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head.replace('extern "C" ', "") + "\n" + m.group(0)


HARNESS_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_fdt.h"
#include <pexpert/arm64/nami_board.h>
#include "nami_mdss_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"

#ifdef __cplusplus
extern "C" {
#endif
void nami_qcom_sm7250_profile_init(void);
void nami_qcom_sm7150_profile_init(void);
void nami_qcom_sm8150_profile_init(void);
void nami_qcom_sm8350_profile_init(void);
#ifdef __cplusplus
}
#endif

static const char *g_board_codename = "";
static const char *g_board_soc = "";
extern "C" const char *nami_board_codename(void) { return g_board_codename; }
extern "C" const char *nami_board_soc(void) { return g_board_soc; }

static int g_logs = 0;
#define IOLog(...) (g_logs++)

static const struct nami_mdss_profile *sweet_mdss_prof = NULL;
static bool sweet_mdss_prof_probed = false;

#define printf(...) (g_logs++)
@SWEET_MDSS_PROFILE@
#undef printf

/* Exact pre-SYS-77 56-byte struct nami_mdss_profile layout (no DPU >= 7.0 tail). */
struct old_nami_mdss_profile {
	const char *name;
	const char *soc;
	bool        silicon_verified;
	uint8_t     dpu_major;
	uint8_t     dpu_minor;
	uint8_t     scaler_kind;
	uint8_t     ubwc_dec_version;
	uint8_t     ubwc_enc_version;
	uint8_t     ubwc_hbb;
	uint8_t     ubwc_swizzle;
	uint8_t     ubwc_macrotile;
	bool        ubwc_has_ctrl2;
	bool        ubwc_static_force;
	uint8_t     reserved0;
	uint32_t    mdss_ubwc_static;
	uint32_t    ubwc_ctrl2;
	uint32_t    ubwc_pred_mode;
	uint32_t    mdp_smmu_sid;
	uint32_t    mdp_smmu_mask;
	uint16_t    max_scaler_linewidth;
	uint8_t     m2_preload_h;
	uint8_t     m2_preload_v;
	uint8_t     num_ctls;
	uint8_t     num_vigs;
	uint8_t     num_dmas;
	bool        has_dest_scaler;
};

static void test_dpu_version_decode(void) {
	uint8_t maj = 99u, min = 99u;

	assert(nami_mdss_detect_dpu_version(0x60010000u, &maj, &min));
	assert(maj == 6u && min == 1u);

	assert(nami_mdss_detect_dpu_version(0x70000000u, &maj, &min));
	assert(maj == 7u && min == 0u);

	assert(nami_mdss_detect_dpu_version(0x80010000u, &maj, &min));
	assert(maj == 8u && min == 1u);

	assert(nami_mdss_detect_dpu_version(0x50020001u, &maj, &min));
	assert(maj == 5u && min == 2u);

	assert(!nami_mdss_detect_dpu_version(0x00000000u, &maj, &min));
	assert(maj == 0u && min == 0u);

	assert(!nami_mdss_detect_dpu_version(0xffffffffu, &maj, &min));
	assert(maj == 0u && min == 0u);

	/* NULL outputs must not crash */
	assert(nami_mdss_detect_dpu_version(0x70000000u, NULL, NULL));
}

static void test_pixel5_and_legacy_zero_shift(void) {
	nami_profile_reset_for_test();
	nami_qcom_sm7250_profile_init();
	nami_qcom_sm7150_profile_init();
	nami_qcom_sm8150_profile_init();
	nami_qcom_sm8350_profile_init();

	/* Exact Pixel 5 (SM7250 DPU 6.1): zero byte shift from pre-SYS-77 constants */
	const char sm7250_compat[] = "google,redfin-sm7250\0qcom,sm7250";
	const struct nami_mdss_profile *p7250 = nami_mdss_profile_lookup(
	    "redfin", "sm7250", sm7250_compat, sizeof(sm7250_compat), NULL);
	assert(p7250 != NULL);
	assert(!nami_mdss_is_dpu7_plus(p7250));
	assert(nami_mdss_has_intf_tear(p7250));
	assert(nami_mdss_intf_off(p7250, 0u) == 0x6a000u);
	assert(nami_mdss_intf_off(p7250, 1u) == 0x6a800u);
	assert(nami_mdss_intf_off(p7250, 2u) == 0x6b000u);
	/* MDSS-relative (from 0x0ae00000): exact pre-SYS-77 SWEET_INTF1 = 0x6b800u */
	assert(nami_mdss_intf_mdss_off(p7250, 0u) == 0x6b000u);
	assert(nami_mdss_intf_mdss_off(p7250, 1u) == 0x6b800u);
	assert(nami_mdss_intf_mdss_off(p7250, 2u) == 0x6c000u);
	/* INTF1 tear-check IRQ: exact pre-SYS-77 MDP_INTF1_TEAR_INTR_EN = 0x6e800u */
	assert(nami_mdss_intf_tear_intr_off(p7250, 1u) == 0x6d800u);
	assert(nami_mdss_intf_tear_intr_mdss_off(p7250, 1u) == 0x6e800u);
	/* DSC0/DSC1: exact pre-SYS-77 MDP_DSC(0/1) = 0x81000u / 0x81400u */
	assert(nami_mdss_dsc_off(p7250, 0u) == 0x80000u);
	assert(nami_mdss_dsc_off(p7250, 1u) == 0x80400u);
	assert(nami_mdss_dsc_mdss_off(p7250, 0u) == 0x81000u);
	assert(nami_mdss_dsc_mdss_off(p7250, 1u) == 0x81400u);

	/* NULL fallback also stays on legacy Pixel 5 layout */
	assert(!nami_mdss_is_dpu7_plus(NULL));
	assert(nami_mdss_intf_off(NULL, 1u) == 0x6a800u);
	assert(nami_mdss_intf_mdss_off(NULL, 1u) == 0x6b800u);
	assert(nami_mdss_intf_tear_intr_mdss_off(NULL, 1u) == 0x6e800u);

	/* SM7150 (DPU 5.2) & SM8150 (DPU 5.0) keep legacy layout */
	const struct nami_mdss_profile *p7150 = nami_mdss_profile_lookup("sunfish", "sm7150", NULL, 0u, NULL);
	const struct nami_mdss_profile *p8150 = nami_mdss_profile_lookup("flame", "sm8150", NULL, 0u, NULL);
	assert(p7150 != NULL && !nami_mdss_is_dpu7_plus(p7150));
	assert(p8150 != NULL && !nami_mdss_is_dpu7_plus(p8150));
	assert(nami_mdss_intf_off(p7150, 1u) == 0x6a800u && nami_mdss_intf_mdss_off(p7150, 1u) == 0x6b800u);
	assert(nami_mdss_intf_off(p8150, 1u) == 0x6a800u && nami_mdss_intf_mdss_off(p8150, 1u) == 0x6b800u);
}

static void test_sm8350_and_sm8450_dpu7_plus(void) {
	nami_profile_reset_for_test();
	nami_qcom_sm8350_profile_init();

	/* 1. display.mdss lookup via qcom,sm8350, qcom,lahaina, and board_soc "sm8350" */
	const char sm8350_compat[] = "qcom,sm8350-mtp\0qcom,sm8350";
	const char lahaina_compat[] = "qcom,lahaina";
	struct nami_profile_info info;
	memset(&info, 0, sizeof(info));

	const struct nami_mdss_profile *p8350 = nami_mdss_profile_lookup(
	    "lahaina", "sm8350", sm8350_compat, sizeof(sm8350_compat), &info);
	assert(p8350 != NULL);
	assert(strcmp(p8350->soc, "sm8350") == 0);
	assert(strcmp(info.owner, "QcomSM8350Profile") == 0);
	assert(p8350->silicon_verified == false);
	assert(p8350->dpu_major == 7u && p8350->dpu_minor == 0u);
	assert(p8350->ubwc_dec_version == 4u && p8350->ubwc_enc_version == 4u);
	assert(p8350->ubwc_hbb == 16u && p8350->ubwc_macrotile == 1u);
	assert(p8350->mdss_ubwc_static == 0x103eu && p8350->ubwc_ctrl2 == 2u && p8350->ubwc_pred_mode == 1u);
	assert(p8350->mdp_smmu_sid == 0x820u && p8350->mdp_smmu_mask == 0x402u);
	assert(p8350->intf_base_off == 0x34000u && p8350->intf_stride == 0x1000u);
	assert(p8350->intf_tear_in_intf == true);

	assert(nami_mdss_profile_lookup("", "", lahaina_compat, sizeof(lahaina_compat), NULL) == p8350);
	assert(nami_mdss_profile_lookup("lahaina", "sm8350", NULL, 0u, NULL) == p8350);

	/* DPU 7.0 INTF, TEAR_INTR, and DSC offsets */
	assert(nami_mdss_is_dpu7_plus(p8350));
	assert(nami_mdss_has_intf_tear(p8350));
	assert(nami_mdss_intf_off(p8350, 0u) == 0x34000u);
	assert(nami_mdss_intf_off(p8350, 1u) == 0x35000u); /* DSI0 */
	assert(nami_mdss_intf_off(p8350, 2u) == 0x36000u); /* DSI1 */
	assert(nami_mdss_intf_mdss_off(p8350, 0u) == 0x35000u);
	assert(nami_mdss_intf_mdss_off(p8350, 1u) == 0x36000u);
	assert(nami_mdss_intf_mdss_off(p8350, 2u) == 0x37000u);
	assert(nami_mdss_intf_tear_intr_off(p8350, 1u) == 0x35800u);
	assert(nami_mdss_intf_tear_intr_mdss_off(p8350, 1u) == 0x36800u);
	assert(nami_mdss_dsc_off(p8350, 0u) == 0x80000u);
	assert(nami_mdss_dsc_off(p8350, 1u) == 0x81000u);
	assert(nami_mdss_dsc_mdss_off(p8350, 0u) == 0x81000u);
	assert(nami_mdss_dsc_mdss_off(p8350, 1u) == 0x82000u);

	/* 2. SM8450 DPU 8.1 synthetic profile (verifying zero-tail defaults for DPU >= 7.0) */
	struct nami_mdss_profile p8450;
	memset(&p8450, 0, sizeof(p8450));
	p8450.name = "SM8450 DPU 8.1";
	p8450.soc = "sm8450";
	p8450.dpu_major = 8u;
	p8450.dpu_minor = 1u;
	assert(nami_mdss_is_dpu7_plus(&p8450));
	assert(nami_mdss_has_intf_tear(&p8450));
	assert(nami_mdss_intf_off(&p8450, 0u) == 0x34000u);
	assert(nami_mdss_intf_off(&p8450, 1u) == 0x35000u);
	assert(nami_mdss_intf_off(&p8450, 2u) == 0x36000u);
	assert(nami_mdss_intf_mdss_off(&p8450, 1u) == 0x36000u);
	assert(nami_mdss_intf_tear_intr_off(&p8450, 1u) == 0x35800u);
	assert(nami_mdss_intf_tear_intr_mdss_off(&p8450, 1u) == 0x36800u);
	assert(nami_mdss_dsc_off(&p8450, 1u) == 0x81000u);

	/* 3. gpu.a6xx Adreno 660 lookup */
	struct nami_profile_info ginfo;
	memset(&ginfo, 0, sizeof(ginfo));
	const struct nami_a6xx_profile *a660 = (const struct nami_a6xx_profile *)nami_profile_find_ex(
	    NAMI_A6XX_PROFILE_DOMAIN, "0x06060001",
	    NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile), &ginfo);
	assert(a660 != NULL);
	assert(strcmp(a660->name, "Adreno 660") == 0);
	assert(strcmp(ginfo.owner, "QcomSM8350Profile") == 0);
	assert(a660->silicon_verified == false);
	assert(a660->gmu_vma_a650 == true);
	assert(a660->gmem_size == 0x180000u); /* 1.5 MiB per upstream Linux a6xx_catalog.c */
	assert(a660->highest_bank_bit == 16u);
	assert(a660->macrotile_mode == 1u);
	assert(a660->ubwc_version == 4u);
	assert(strcmp(a660->sqe_fw, "a660_sqe.fw") == 0);
	assert(strcmp(a660->gmu_fw, "a660_gmu.bin") == 0);
	assert(a660->hwcg_count == 49u && a660->protect_count == 41u && a660->protect_slots == 48u);
	assert(nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "Adreno 660",
	    NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)) == a660);

	/* 4. pmic.qcom SM8350 lookup */
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *pm = nami_qcom_pmic_profile_lookup("lahaina", "sm8350", &pinfo);
	assert(pm != NULL);
	assert(strcmp(pinfo.owner, "QcomSM8350Profile") == 0);
	assert(pm->silicon_verified == false);
	assert(pm->pon_sid == 0u && pm->pon_base == 0x1300u);
	assert(pm->rtc_sid == 0u && pm->rtc_rw_base == 0x6100u && pm->rtc_alarm_base == 0x6200u);
	assert(pm->flash_sid == 2u && pm->flash_base == 0xee00u);
	assert(pm->charger_sid == 3u && pm->temp_alarm_sid == 1u && pm->temp_alarm_base == 0x0a00u);
}

static void test_pre_sys77_shorter_struct_abi_compat(void) {
	assert(sizeof(struct old_nami_mdss_profile) == NAMI_MDSS_PROFILE_V1_MIN_SIZE);
	assert(sizeof(struct nami_mdss_profile) > NAMI_MDSS_PROFILE_V1_MIN_SIZE);

	nami_profile_reset_for_test();
	nami_fdt_reset();

	/* Simulate a pre-SYS-77 binary kext registering the old 56-byte struct */
	static struct old_nami_mdss_profile old_sm8250;
	memset(&old_sm8250, 0, sizeof(old_sm8250));
	old_sm8250.name = "SM8250 DPU 6.0 (old binary)";
	old_sm8250.soc = "sm8250";
	old_sm8250.dpu_major = 6u;
	old_sm8250.dpu_minor = 0u;
	old_sm8250.ubwc_dec_version = 4u;
	old_sm8250.ubwc_enc_version = 4u;
	old_sm8250.ubwc_hbb = 16u;
	old_sm8250.has_dest_scaler = true;

	static const struct nami_profile_desc old_desc = {
		NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
		.domain           = NAMI_MDSS_PROFILE_DOMAIN,
		.key              = "sm8250",
		.owner            = "OldBinarySM8250Kext",
		.priority         = NAMI_PROFILE_PRIO_SOC,
		.flags            = NAMI_PROFILE_FLAG_NONE,
		.data_abi_version = NAMI_MDSS_PROFILE_ABI_VERSION,
		.reserved         = 0u,
		.data             = &old_sm8250,
		.data_size        = sizeof(old_sm8250),
	};
	assert(nami_profile_register(&old_desc) == 0);

	g_board_codename = "kona";
	g_board_soc = "sm8250";
	sweet_mdss_prof = NULL;
	sweet_mdss_prof_probed = false;

	const struct nami_mdss_profile *adopted = sweet_mdss_profile();
	assert(adopted != NULL);
	assert(strcmp(adopted->soc, "sm8250") == 0);
	assert(adopted->dpu_major == 6u && adopted->dpu_minor == 0u);
	assert(adopted->intf_base_off == 0u && adopted->intf_stride == 0u);
	assert(adopted->dsc_base_off == 0u && adopted->dsc_stride == 0u);
	assert(adopted->intf_tear_in_intf == false);
	assert(!nami_mdss_is_dpu7_plus(adopted));
	assert(nami_mdss_intf_off(adopted, 1u) == 0x6a800u);
	assert(nami_mdss_intf_mdss_off(adopted, 1u) == 0x6b800u);
	assert(nami_mdss_intf_tear_intr_mdss_off(adopted, 1u) == 0x6e800u);
}

int main(void) {
	test_dpu_version_decode();
	test_pixel5_and_legacy_zero_shift();
	test_sm8350_and_sm8450_dpu7_plus();
	test_pre_sys77_shorter_struct_abi_compat();
	printf("SYS77_DPU7_MDSS_OK\n");
	return 0;
}
"""


class TestSys77Dpu7Mdss(unittest.TestCase):
    def _run_harness(self, compiler: str, std_flag: str, ext: str) -> None:
        with tempfile.TemporaryDirectory(prefix=f"nami-sys77-{ext}-") as td:
            d = Path(td)
            fn = _extract_function(FB_CPP, "sweet_mdss_profile")
            src = HARNESS_SRC.replace("@SWEET_MDSS_PROFILE@", fn)
            if ext == "c":
                src = src.replace('extern "C" ', "")
            harness = d / f"test_sys77.{ext}"
            harness.write_text(src, encoding="utf-8")

            c_compiler = shutil.which("clang") or shutil.which("cc")
            assert c_compiler is not None
            objs = []
            for c_file in (
                CORE / "nami_profile.c",
                CORE / "nami_fdt.c",
                SM7250_SRC,
                SM7150_SRC,
                SM8150_SRC,
                SM8350_SRC,
            ):
                obj = d / f"{c_file.stem}.o"
                rc = subprocess.run(
                    [
                        c_compiler,
                        "-std=gnu11",
                        "-O2",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        f"-I{CORE}",
                        f"-I{QCOM}",
                        f"-I{SRC / 'pexpert'}",
                        "-c",
                        str(c_file),
                        "-o",
                        str(obj),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(rc.returncode, 0, f"{c_file.name}:\n{rc.stderr}")
                objs.append(str(obj))

            exe = d / f"test_sys77_{ext}"
            rc = subprocess.run(
                [
                    compiler,
                    std_flag,
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-unused-function",
                    f"-I{CORE}",
                    f"-I{QCOM}",
                    f"-I{SRC / 'pexpert'}",
                    str(harness),
                    *objs,
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(rc.returncode, 0, f"{compiler} {std_flag}:\n{rc.stderr}")

            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("SYS77_DPU7_MDSS_OK", run.stdout)

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
    def test_c11_dpu7_mdss_and_sm8350_profile(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        assert cc is not None
        self._run_harness(cc, "-std=gnu11", "c")

    @unittest.skipUnless(shutil.which("clang++") or shutil.which("c++"), "no host C++ compiler")
    def test_cpp20_dpu7_mdss_and_sm8350_profile(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("c++")
        assert cxx is not None
        self._run_harness(cxx, "-std=gnu++20", "cpp")

    def test_source_and_manifest_audit(self) -> None:
        fb_txt = FB_CPP.read_text(encoding="utf-8")
        self.assertNotIn("#define SWEET_INTF1             0x6b800u", fb_txt)
        self.assertNotIn("#define MDP_INTF1_TEAR_INTR_EN          0x6e800u", fb_txt)
        self.assertNotIn("#define MDP_DSC(n)              (0x81000u", fb_txt)
        self.assertIn("nami_mdss_intf_mdss_off(", fb_txt)
        self.assertIn("nami_mdss_intf_tear_intr_mdss_off(", fb_txt)
        self.assertIn("nami_mdss_detect_dpu_version(", fb_txt)

        mdss_meta = tomllib.loads(MDSS_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertGreaterEqual(
            tuple(int(x) for x in mdss_meta["version"].split(".")),
            (2, 0, 6),
        )
        self.assertEqual(mdss_meta["kpi_abi_version"], 2)

        sm8350_meta = tomllib.loads(SM8350_TOML.read_text(encoding="utf-8"))["kext"]
        self.assertEqual(sm8350_meta["name"], "QcomSM8350Profile")
        self.assertEqual(sm8350_meta["version"], "2.0.0")
        self.assertEqual(sm8350_meta["kpi_abi_version"], 2)
        self.assertEqual(sm8350_meta["class"], "portable")
        self.assertEqual(sm8350_meta["category"], "data/qcom")
        self.assertEqual(sm8350_meta["status"], "experimental")
        self.assertFalse(sm8350_meta["in_tree"])
        self.assertEqual(sm8350_meta["depends"], [])

    def test_sm8350_profile_and_mdss_standalone_build_and_strict_prelink(self) -> None:
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-sys77-kexts-") as td:
            d = Path(td)
            sm8350_out = d / "QcomSM8350Profile.kext"
            info = mk_kext.compile_kext(
                [SM8350_SRC],
                sm8350_out,
                bundle_meta=("QcomSM8350Profile", "2.0.0"),
                in_tree=False,
                kext_class="portable",
                check_meta=True,
                check_kpi=True,
            )
            meta = info["meta"]
            self.assertEqual(meta["name"], "QcomSM8350Profile")
            self.assertEqual(meta["version"], "2.0.0")
            self.assertEqual(meta["kpi_abi_version"], 2)
            self.assertEqual(set(meta["undef_symbols"]), {"_nami_profile_register"})

            if DEFAULT_NODRIVERS_KERNEL.is_file():
                r = subprocess.run(
                    [
                        sys.executable,
                        str(TOOLS_DIR / "nami-kext-link.py"),
                        "check",
                        "--strict",
                        "--kernel",
                        str(DEFAULT_NODRIVERS_KERNEL),
                        str(sm8350_out),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r.returncode, 0, f"SM8350 strict prelink failed:\n{r.stderr}\n{r.stdout}")

                # Also verify QcomDisplayMDSS rebuild + strict prelink (with its platform dep QcomSoC)
                mdss_dir = d / "redfin-mdss"
                b = subprocess.run(
                    [
                        sys.executable,
                        str(TOOLS_DIR / "build-device-kexts.py"),
                        "--device",
                        "redfin",
                        "--only",
                        "QcomSoC",
                        "--only",
                        "QcomDisplayMDSS",
                        "--out",
                        str(mdss_dir),
                        "--kernel",
                        str(DEFAULT_NODRIVERS_KERNEL),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(b.returncode, 0, f"QcomDisplayMDSS build failed:\n{b.stderr}\n{b.stdout}")
                soc_kext = mdss_dir / "QcomSoC.kext"
                mdss_kext = mdss_dir / "QcomDisplayMDSS.kext"
                self.assertTrue(soc_kext.is_file() and mdss_kext.is_file())
                mdss_m = nkl.read_kext_meta(mdss_kext)
                self.assertEqual(mdss_m["version"], "2.0.6")
                r2 = subprocess.run(
                    [
                        sys.executable,
                        str(TOOLS_DIR / "nami-kext-link.py"),
                        "check",
                        "--strict",
                        "--kernel",
                        str(DEFAULT_NODRIVERS_KERNEL),
                        str(soc_kext),
                        str(mdss_kext),
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r2.returncode, 0, f"QcomDisplayMDSS strict prelink failed:\n{r2.stderr}\n{r2.stdout}")


if __name__ == "__main__":
    unittest.main()
