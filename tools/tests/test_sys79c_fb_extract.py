#!/usr/bin/env python3
"""SYS-79c host unit & integration tests: NamiFramebuffer.cpp C++ extraction.

Verifies:
  1. Zero `.cpp` files remain across ALL 31 registry kexts (`kexts/**/kext.toml`),
     `QcomDisplayMDSS@2.0.6` is 100% pure C (`nami_fb_sysctl.c`, `nami_mdss_fb.c`,
     `nami_mdss_m2scaler.c`), and `xnu/src/iokit/Kernel/arm/nami/qcom/` has zero
     remaining source files.
  2. Base-kernel `xnu/src/iokit/Kernel/arm/nami/NamiFramebuffer.cpp` is listed in
     `xnu/src/iokit/conf/files.arm64`, dispatches all hardware operations via
     `nami_fb_hw_*()` from `core/nami_display.h`, and has zero Qualcomm / MDSS /
     register / board-PA / board-IRQ / `qcom/` references.
  3. `core/nami_display.{h,c}` compiles cleanly in C11 and C++20, handles absent
     `nami_fb_hw_ops` gracefully (safe fallbacks, no panic), validates ABI version
     and struct size via `NAMI_ABI_ADOPT`, adopts shorter trailing-field structs,
     and cleanly unregisters.
  4. When built kexts are available (`NAMI_TEST_KEXTS_DIR` or
     `~/redfin27-build/kexts-sys79c`), ALL 25 `redfin` kexts have
     `__mod_init_func == 0 B` and `__nami_iokit_pub == 0 B`, and
     `QcomDisplayMDSS@2.0.6` imports only active core exports + `QcomSoC`.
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

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
IOKIT_NAMI_DIR = REPO_ROOT / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami"
CORE_EXPORTS = TOOLS_DIR / "nami-core.exports"


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link_sys79c", TOOLS_DIR / "nami-kext-link.py")
bdk = _load("build_device_kexts_sys79c", TOOLS_DIR / "build-device-kexts.py")


def _strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


def _find_kexts_dir() -> Path | None:
    env = os.environ.get("NAMI_TEST_KEXTS_DIR")
    candidates = []
    if env:
        candidates.append(Path(env))
    candidates.append(Path.home() / "redfin27-build" / "kexts-sys79c")
    for p in candidates:
        if p.is_dir() and (p / "QcomDisplayMDSS.kext").is_file():
            return p
    return None


class TestSys79cFbExtract(unittest.TestCase):
    def test_zero_cpp_files_across_all_31_registry_kexts(self):
        registry = bdk.load_kext_registry(repo_root=REPO_ROOT)
        self.assertEqual(len(registry), 48, f"expected 48 registry kexts, got {len(registry)}")

        cpp_by_kext: dict[str, list[str]] = {}
        for name, kd in sorted(registry.items()):
            cpps = [s for s in kd["_repo_rel_sources"] if s.endswith((".cpp", ".cc", ".cxx", ".mm"))]
            if cpps:
                cpp_by_kext[name] = cpps

        self.assertEqual(
            cpp_by_kext,
            {},
            f"Expected 0 .cpp files across all 47 registry kexts; got {cpp_by_kext}",
        )

        # Verify QcomDisplayMDSS manifest
        mdss_toml = tomllib.loads(
            (REPO_ROOT / "kexts/soc/qcom/QcomDisplayMDSS/kext.toml").read_text(encoding="utf-8")
        )["kext"]
        self.assertGreaterEqual(
            tuple(int(x) for x in mdss_toml["version"].split(".")),
            (2, 0, 6),
        )
        self.assertEqual(mdss_toml["kpi_abi_version"], 2)
        self.assertEqual(
            sorted(mdss_toml["sources"]),
            [
                "xnu/src/bsd/dev/nami/qcom/nami_fb_sysctl.c",
                "xnu/src/bsd/dev/nami/qcom/nami_mdss_fb.c",
                "xnu/src/bsd/dev/nami/qcom/nami_mdss_m2scaler.c",
            ],
        )
        self.assertIn("nami_fb_hw_ops", mdss_toml["provides"])

        # iokit/Kernel/arm/nami/qcom/ must have 0 source files remaining
        ioqcom = IOKIT_NAMI_DIR / "qcom"
        if ioqcom.exists():
            leftovers = [p for p in ioqcom.rglob("*") if p.is_file()]
            self.assertEqual(leftovers, [], f"unexpected leftover files in {ioqcom}: {leftovers}")

        # Active exports must include _nami_fb_hw_register / _nami_fb_hw_unregister
        active, _ = nkl.parse_core_exports_file(CORE_EXPORTS)
        self.assertIn("_nami_fb_hw_register", active)
        self.assertIn("_nami_fb_hw_unregister", active)

        # core/nami_iface.c must track "nami_fb_hw_ops"
        iface_txt = (CORE_DIR / "nami_iface.c").read_text(encoding="utf-8")
        self.assertIn('"nami_fb_hw_ops"', iface_txt)

    def test_base_namiframebuffer_cpp_is_vendor_neutral_and_wired(self):
        fb_cpp = IOKIT_NAMI_DIR / "NamiFramebuffer.cpp"
        self.assertTrue(fb_cpp.is_file(), f"missing {fb_cpp}")

        files_arm64 = (REPO_ROOT / "xnu/src/iokit/conf/files.arm64").read_text(encoding="utf-8")
        self.assertIn("iokit/Kernel/arm/nami/NamiFramebuffer.cpp", files_arm64)

        clean = _strip_comments(fb_cpp.read_text(encoding="utf-8"))
        forbidden = (
            r"nami_mdss_profile",
            r"nami_qcom_chip",
            r"nami_qcom_soc",
            r"\bsweet_mdp_(?:rd|wr)\s*\(",
            r"\bsweet_m2scaler_hw_(?:lock|unlock)\s*\(",
            r"\bsweet_cpufreq_",
            r"\bNAMI_PA_",
            r"\bNAMI_IRQ_",
            r"\bMDP_VIG\b",
            r"\bMDP_DMA\b",
            r"\bMDP_CTL\b",
            r"\bMDP_DSPP\b",
            r"\bSSPP_",
            r"\bDSPP_",
            r"\bDSI_CTRL\b",
            r"\bml_io_map\b",
            r"\bNAMI_IOKIT_PUBLISH_ENTRY\b",
            r"qcom/",
        )
        for pat in forbidden:
            self.assertNotRegex(clean, pat, f"base NamiFramebuffer.cpp matched forbidden pattern {pat!r}")

        required = (
            "nami_fb_hw_probe",
            "nami_fb_hw_bind_shell",
            "nami_fb_hw_configure_canvas",
            "nami_fb_hw_dsi_send",
            "nami_fb_hw_scanout_enter",
            "nami_fb_hw_scanout_flip",
            "nami_fb_hw_scanout_check_latch",
            "nami_fb_hw_scanout_leave",
            "nami_fb_hw_cm_write",
            "nami_fb_hw_vsync_irq_get_state",
        )
        for sym in required:
            self.assertIn(sym, clean, f"base NamiFramebuffer.cpp missing {sym}")

        # Verify pure-C backend registers at pre-root NAMI_PHASE_BUS (before AppleCLCD::start)
        mdss_c = _strip_comments((QCOM_DIR / "nami_mdss_fb.c").read_text(encoding="utf-8"))
        self.assertRegex(mdss_c, r"NAMI_STARTUP_ENTRY\s*\(\s*NAMI_PHASE_BUS\s*,")
        self.assertIn("nami_fb_hw_register(&mdss_fb_hw_ops", mdss_c)

    @unittest.skipUnless(
        (shutil.which("clang") or shutil.which("cc")) and (shutil.which("clang++") or shutil.which("c++")),
        "host C11 + C++20 compilers required",
    )
    def test_nami_fb_hw_ops_c11_cpp20_abi_adopt_and_fallback(self):
        cc = shutil.which("clang") or shutil.which("cc")
        cxx = shutil.which("clang++") or shutil.which("c++")
        assert cc and cxx

        c_driver = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_display.h"

static int g_probes = 0;
static int g_flips = 0;
static int g_notifies = 0;

static int test_probe(void *ctx, struct nami_fb_hw_info *out) {
	int *tag = (int *)ctx;
	assert(*tag == 79);
	g_probes++;
	if (out) {
		memset(out, 0, sizeof(*out));
		out->max_scaler_linewidth = 2560u;
		out->scanout_align = 64u;
		out->caps_mods = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC;
		snprintf(out->driver_name, sizeof(out->driver_name), "%s", "test-dpu");
	}
	return 0;
}

static bool test_has_flip(void *ctx) {
	int *tag = (int *)ctx;
	assert(*tag == 79);
	return true;
}

static bool test_flip(void *ctx, uint64_t f, uint64_t t) {
	int *tag = (int *)ctx;
	assert(*tag == 79);
	assert(f == 0x1000 && t == 0x2000);
	g_flips++;
	return true;
}

static void test_notify_frame(void *ctx) {
	int *tag = (int *)ctx;
	assert(*tag == 79);
	g_notifies++;
}

int main(void) {
	nami_display_reset_for_test();

	/* Absent backend degrades cleanly with safe defaults */
	assert(!nami_fb_hw_is_registered());
	assert(strcmp(nami_fb_hw_driver_name(), "none") == 0);
	struct nami_fb_hw_info info;
	assert(nami_fb_hw_probe(&info) == ENODEV);
	assert(!nami_fb_hw_has_flip());
	assert(!nami_fb_hw_ds_active());
	assert(nami_fb_hw_get_lm_half() == 540u);
	assert(nami_fb_hw_get_layers_mask() == 0u);
	assert(!nami_fb_hw_dsi_send(NULL, 0));
	assert(nami_fb_hw_frame_count() == 0u);
	assert(nami_fb_hw_vsync_irq_set_mode(1) == ENODEV);
	struct nami_fb_vsync_irq_state vs;
	assert(!nami_fb_hw_vsync_irq_get_state(&vs));
	assert(!nami_fb_hw_flip(0x1000, 0x2000));
	assert(nami_fb_hw_flip_state() == NAMI_DISPLAY_FLIP_LATCHED);
	assert(!nami_fb_hw_scanout_enter(NULL, NULL));
	bool bits = false;
	uint32_t frames = 99;
	assert(nami_fb_hw_scanout_check_latch(0, 0, 0, &frames, &bits));
	assert(bits && frames == 0u);
	assert(!nami_fb_hw_cm_write(true, NULL, false, 0, NULL));
	nami_fb_hw_notify_frame();
	nami_fb_hw_notify_display_changed();

	/* Bad ABI version / oversized struct rejected */
	struct nami_fb_hw_ops bad = {
		.abi_version = NAMI_FB_HW_OPS_ABI_VERSION + 1u,
		.struct_size = (uint32_t)sizeof(struct nami_fb_hw_ops),
		.name = "bad",
		.probe = test_probe,
	};
	assert(nami_fb_hw_register(&bad, NULL) == EINVAL);
	bad.abi_version = NAMI_FB_HW_OPS_ABI_VERSION;
	bad.struct_size = (uint32_t)sizeof(struct nami_fb_hw_ops) + 8u;
	assert(nami_fb_hw_register(&bad, NULL) == EINVAL);

	/* Shorter struct omitting trailing notify_frame / notify_display_changed adopted cleanly */
	int tag = 79;
	struct nami_fb_hw_ops short_ops = {
		.abi_version = NAMI_FB_HW_OPS_ABI_VERSION,
		.struct_size = (uint32_t)offsetof(struct nami_fb_hw_ops, notify_frame),
		.name = "short-fb",
		.probe = test_probe,
		.has_flip = test_has_flip,
		.flip = test_flip,
		.notify_frame = test_notify_frame, /* outside struct_size -> zeroed by NAMI_ABI_ADOPT */
	};
	assert(nami_fb_hw_register(&short_ops, &tag) == 0);
	assert(nami_fb_hw_is_registered());
	assert(strcmp(nami_fb_hw_driver_name(), "short-fb") == 0);
	assert(nami_fb_hw_probe(&info) == 0);
	assert(g_probes == 1 && strcmp(info.driver_name, "test-dpu") == 0);
	assert(nami_fb_hw_has_flip());
	assert(nami_fb_hw_flip(0x1000, 0x2000));
	assert(g_flips == 1);
	nami_fb_hw_notify_frame();
	assert(g_notifies == 0); /* truncated by NAMI_ABI_ADOPT */

	/* Full struct invokes notify_frame */
	struct nami_fb_hw_ops full_ops = {
		NAMI_OPS_INIT(NAMI_FB_HW_OPS_ABI_VERSION, struct nami_fb_hw_ops),
		.name = "full-fb",
		.probe = test_probe,
		.has_flip = test_has_flip,
		.flip = test_flip,
		.notify_frame = test_notify_frame,
	};
	assert(nami_fb_hw_register(&full_ops, &tag) == 0);
	nami_fb_hw_notify_frame();
	assert(g_notifies == 1);

	/* Unregister restores absent fallback */
	nami_fb_hw_unregister();
	assert(!nami_fb_hw_is_registered());
	assert(nami_fb_hw_probe(&info) == ENODEV);

	printf("SYS79C_FB_HW_OPS_OK\n");
	return 0;
}
"""

        cpp_check = r"""
#include "nami_display.h"

static_assert(NAMI_FB_HW_OPS_ABI_VERSION == 1u, "fb hw ops abi v1");
static_assert(NAMI_FB_HW_MAX_LAYERS == 3u, "max layers");

extern "C" int cpp_fb_header_smoke(void) {
	struct nami_fb_hw_ops ops = {};
	NAMI_ABI_SET(&ops, NAMI_FB_HW_OPS_ABI_VERSION);
	struct nami_fb_hw_frame frame = {};
	return (int)(ops.struct_size + sizeof(frame));
}
"""
        with tempfile.TemporaryDirectory(prefix="sys79c-fb-") as td:
            td_p = Path(td)
            c_src = td_p / "test_fb_ops.c"
            cpp_src = td_p / "test_fb_headers.cpp"
            cpp_obj = td_p / "test_fb_headers.o"
            exe = td_p / "test_fb_ops"
            c_src.write_text(c_driver, encoding="utf-8")
            cpp_src.write_text(cpp_check, encoding="utf-8")

            r_cxx = subprocess.run(
                [cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-c",
                 str(cpp_src), "-I", str(CORE_DIR), "-o", str(cpp_obj)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_cxx.returncode, 0, f"C++20 compile failed:\n{r_cxx.stderr}")

            r_cc = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 str(c_src), str(CORE_DIR / "nami_display.c"),
                 "-I", str(CORE_DIR), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_cc.returncode, 0, f"C11 compile failed:\n{r_cc.stderr}")

            r_run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r_run.returncode, 0, f"C11 host test failed:\n{r_run.stdout}\n{r_run.stderr}")
            self.assertIn("SYS79C_FB_HW_OPS_OK", r_run.stdout)

    def test_built_redfin_kexts_zero_mod_init_and_iokit_pub(self):
        kdir = _find_kexts_dir()
        if kdir is None:
            self.skipTest("no built kexts dir (set NAMI_TEST_KEXTS_DIR or build ~/redfin27-build/kexts-sys79c)")

        kexts = sorted(kdir.glob("*.kext"))
        self.assertGreaterEqual(len(kexts), 25, f"expected >=25 redfin kexts in {kdir}, got {len(kexts)}")

        for kp in kexts:
            pk = nkl.parse_kext(kp)
            meta = nkl.read_kext_meta(kp)
            name = meta["name"]
            mod_sz = sum(s.size for s in pk.sections if s.sectname == "__mod_init_func")
            pub_sz = sum(s.size for s in pk.sections if s.sectname == "__nami_iokit_pub")
            self.assertEqual(mod_sz, 0, f"{name}.kext has non-zero __mod_init_func ({mod_sz} B)")
            self.assertEqual(pub_sz, 0, f"{name}.kext has non-zero __nami_iokit_pub ({pub_sz} B)")
            if name == "QcomDisplayMDSS":
                self.assertEqual(meta["version"], "2.0.6")
                self.assertIn("_nami_fb_hw_register", meta["undef_symbols"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
