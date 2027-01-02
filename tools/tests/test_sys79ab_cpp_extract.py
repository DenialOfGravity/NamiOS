#!/usr/bin/env python3
"""SYS-79a + SYS-79b host unit & integration tests.

Verifies:
  1. Across all 31 registry kexts (`kexts/**/kext.toml`), **0 `.cpp` files**
     remain (`NamiAMFI`, `QcomCameraVenus`, and `QcomDisplayMDSS` are 100% pure
     C, and built `.kext` Mach-Os confirm `mod_init == 0` across all kexts when
     present).
  2. `_nami_kpi_thread_bind` is in `[deprecated]` (not active) in
     `tools/nami-core.exports`, zero in-tree kext sources call
     `nami_kpi_thread_bind(` or `cpu_to_processor(`, and zero built kexts
     import `_nami_kpi_thread_bind`.
  3. `core/nami_m2scaler.{h,c}` and `core/nami_amfi.{h,c}` compile cleanly
     in both C11 and C++20, handle absent providers cleanly, and adopt
     shorter ABI structs cleanly via `NAMI_ABI_ADOPT`.
  4. All four extracted base-kernel C++ shells (`NamiVenus.cpp`,
     `NamiM2Scaler.cpp`, `NamiAMFI.cpp`, `NamiEntitlements.cpp`) live in
     `xnu/src/iokit/Kernel/arm/nami/`, are listed in `iokit/conf/files.arm64`,
     have zero direct `qcom/` includes or calls, and do not rely on the
     retired built-in `__nami_iokit_pub` loop.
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


nkl = _load("nami_kext_link_sys79ab", TOOLS_DIR / "nami-kext-link.py")
bdk = _load("build_device_kexts_sys79ab", TOOLS_DIR / "build-device-kexts.py")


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
        if p.is_dir() and (p / "QcomVenus.kext").is_file() and (p / "QcomCamera.kext").is_file() and (p / "NamiAMFI.kext").is_file():
            return p
    return None


class TestSys79abCppExtract(unittest.TestCase):
    def test_only_namiframebuffer_cpp_remains_in_all_31_kexts(self):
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
            f"All 48 registry kexts must be 100% pure C (0 .cpp files); got {cpp_by_kext}",
        )
        self.assertNotIn("QcomVenus", cpp_by_kext)
        self.assertNotIn("QcomCamera", cpp_by_kext)
        self.assertNotIn("NamiAMFI", cpp_by_kext)
        self.assertNotIn("QcomDisplayMDSS", cpp_by_kext)

        # Verify bumped versions and pure-C source lists
        amfi_toml = tomllib.loads((REPO_ROOT / "kexts/base/NamiAMFI/kext.toml").read_text(encoding="utf-8"))
        self.assertEqual(amfi_toml["kext"]["version"], "2.0.2")
        self.assertEqual(amfi_toml["kext"]["class"], "build-bound")
        self.assertEqual(amfi_toml["kext"]["sources"], ["xnu/src/bsd/kern/nami_amfi.c"])

        venus_toml = tomllib.loads(
            (REPO_ROOT / "kexts/soc/qcom/QcomVenus/kext.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(venus_toml["kext"]["version"], "2.0.1")
        self.assertTrue(all(s.endswith(".c") for s in venus_toml["kext"]["sources"]))

        cam_toml = tomllib.loads(
            (REPO_ROOT / "kexts/soc/qcom/QcomCamera/kext.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(cam_toml["kext"]["version"], "2.0.1")
        self.assertTrue(all(s.endswith(".c") for s in cam_toml["kext"]["sources"]))

        mdss_toml = tomllib.loads(
            (REPO_ROOT / "kexts/soc/qcom/QcomDisplayMDSS/kext.toml").read_text(encoding="utf-8")
        )
        self.assertGreaterEqual(
            tuple(int(x) for x in mdss_toml["kext"]["version"].split(".")),
            (2, 0, 7),
        )
        self.assertTrue(all(s.endswith(".c") for s in mdss_toml["kext"]["sources"]))
        self.assertIn("xnu/src/bsd/dev/nami/qcom/nami_mdss_fb.c", mdss_toml["kext"]["sources"])
        self.assertIn("xnu/src/bsd/dev/nami/qcom/nami_mdss_m2scaler.c", mdss_toml["kext"]["sources"])
        self.assertIn("nami_fb_hw_ops", mdss_toml["kext"]["provides"])
        self.assertIn("nami_m2scaler_ops", mdss_toml["kext"]["provides"])

    def test_thread_bind_soft_deprecated_and_zero_in_tree_callers(self):
        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        self.assertNotIn("_nami_kpi_thread_bind", active)
        self.assertIn("_nami_kpi_thread_bind", deprecated)
        self.assertIn("_nami_kpi_thread_bind_cpu", active)

        # KPI ABI remains v2
        kpi_h = (CORE_DIR / "nami_kpi.h").read_text(encoding="utf-8")
        self.assertRegex(kpi_h, r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+2u\b")

        # Zero in-tree kext sources call nami_kpi_thread_bind( or cpu_to_processor(
        registry = bdk.load_kext_registry(repo_root=REPO_ROOT)
        for name, kd in sorted(registry.items()):
            for rel in kd["_repo_rel_sources"]:
                txt = _strip_comments((REPO_ROOT / rel).read_text(encoding="utf-8"))
                self.assertNotRegex(
                    txt,
                    r"\bnami_kpi_thread_bind\s*\(",
                    f"{name} ({rel}) still calls deprecated nami_kpi_thread_bind()",
                )
                self.assertNotRegex(
                    txt,
                    r"\bcpu_to_processor\s*\(",
                    f"{name} ({rel}) still calls private cpu_to_processor()",
                )

    def test_base_kernel_cpp_shells_chip_neutral_and_wired(self):
        files_arm64 = (REPO_ROOT / "xnu/src/iokit/conf/files.arm64").read_text(encoding="utf-8")
        shells = (
            "NamiVenus.cpp",
            "NamiM2Scaler.cpp",
            "NamiFramebuffer.cpp",
            "NamiAMFI.cpp",
            "NamiEntitlements.cpp",
        )
        forbidden_patterns = (
            r"nami_qcom_chip",
            r"nami_mdss_profile",
            r"nami_qcom_soc",
            r"\bsweet_mdp_(?:rd|wr)\s*\(",
            r"NAMI_IOKIT_PUBLISH_ENTRY",
            r"qcom/",
        )
        for fname in shells:
            p = IOKIT_NAMI_DIR / fname
            self.assertTrue(p.is_file(), f"missing extracted base shell {p}")
            self.assertIn(f"iokit/Kernel/arm/nami/{fname}", files_arm64)
            txt = _strip_comments(p.read_text(encoding="utf-8"))
            for pat in forbidden_patterns:
                self.assertNotRegex(
                    txt,
                    pat,
                    f"base shell {fname} matched forbidden pattern {pat!r}",
                )

        # Ensure old qcom/ copies are gone
        self.assertFalse((IOKIT_NAMI_DIR / "qcom" / "NamiVenus.cpp").exists())
        self.assertFalse((IOKIT_NAMI_DIR / "qcom" / "NamiM2Scaler.cpp").exists())
        self.assertFalse((IOKIT_NAMI_DIR / "qcom" / "NamiNv12Turn.h").exists())
        self.assertTrue((IOKIT_NAMI_DIR / "NamiNv12Turn.h").is_file())
        self.assertTrue((CORE_DIR / "nami_venus_abi.h").is_file())
        self.assertFalse((REPO_ROOT / "xnu/src/bsd/dev/nami/qcom/nami_venus_abi.h").exists())

        # NamiAMFI.cpp must gate probe() on nami_amfi_is_active()
        amfi_cpp = _strip_comments((IOKIT_NAMI_DIR / "NamiAMFI.cpp").read_text(encoding="utf-8"))
        self.assertIn("nami_amfi_is_active()", amfi_cpp)

    @unittest.skipUnless(
        (shutil.which("clang") or shutil.which("cc")) and (shutil.which("clang++") or shutil.which("c++")),
        "host C11 + C++20 compilers required",
    )
    def test_m2scaler_and_amfi_core_headers_c11_and_cpp20_and_abi_adopt(self):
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
#include "nami_m2scaler.h"
#include "nami_amfi.h"

static int g_m2_blits = 0;
static int g_amfi_inits = 0;
static int g_amfi_tc_calls = 0;

static int test_m2_caps(void *ctx, struct nami_m2scaler_caps *out) {
	int *tag = (int *)ctx;
	assert(*tag == 42);
	out->min_src_w = 16;
	out->max_src_w = 4096;
	return 0;
}

static int test_m2_blit(void *ctx, const struct nami_m2scaler_blit_req *req,
    struct nami_m2scaler_result *res) {
	int *tag = (int *)ctx;
	assert(*tag == 42);
	assert(req->dst_w == 320);
	g_m2_blits++;
	if (res) {
		res->stripes = 2;
		res->fallback_reason = NAMI_M2_FB_NONE;
	}
	return 0;
}

static uint32_t test_m2_faults(void *ctx) {
	int *tag = (int *)ctx;
	assert(*tag == 42);
	return 7u;
}

static void test_amfi_init(void *ctx) {
	int *tag = (int *)ctx;
	assert(*tag == 99);
	g_amfi_inits++;
}

static int test_amfi_tc(void *ctx, const void *cdhash, size_t len) {
	int *tag = (int *)ctx;
	assert(*tag == 99);
	assert(cdhash != NULL && len == 20u);
	g_amfi_tc_calls++;
	return EPERM;
}

static int g_legacy_inits = 0;
static void test_legacy_init(void) { g_legacy_inits++; }

int main(void) {
	/* --- 1. core/nami_m2scaler: absent provider degrades cleanly --- */
	assert(!nami_m2scaler_is_registered());
	assert(strcmp(nami_m2scaler_driver_name(), "none") == 0);
	struct nami_m2scaler_caps caps;
	assert(nami_m2scaler_query_caps(&caps) == ENODEV);
	struct nami_m2scaler_blit_req req;
	struct nami_m2scaler_result res;
	memset(&req, 0, sizeof(req));
	req.dst_w = 320;
	assert(nami_m2scaler_blit(&req, &res) == ENODEV);
	assert(nami_m2scaler_get_faults() == 0u);

	/* Bad ABI version / oversized struct rejected */
	struct nami_m2scaler_ops bad = {
		.abi_version = NAMI_M2SCALER_OPS_ABI_VERSION + 1u,
		.struct_size = (uint32_t)sizeof(struct nami_m2scaler_ops),
		.name = "bad",
		.query_caps = test_m2_caps,
		.blit = test_m2_blit,
	};
	assert(nami_m2scaler_register_ops(&bad, NULL) == EINVAL);
	bad.abi_version = NAMI_M2SCALER_OPS_ABI_VERSION;
	bad.struct_size = (uint32_t)sizeof(struct nami_m2scaler_ops) + 8u;
	assert(nami_m2scaler_register_ops(&bad, NULL) == EINVAL);

	/* Shorter ABI struct (omitting trailing optional get_faults) adopted cleanly */
	int tag = 42;
	struct nami_m2scaler_ops short_m2 = {
		.abi_version = NAMI_M2SCALER_OPS_ABI_VERSION,
		.struct_size = (uint32_t)offsetof(struct nami_m2scaler_ops, get_faults),
		.name = "short-m2",
		.query_caps = test_m2_caps,
		.blit = test_m2_blit,
		.get_faults = test_m2_faults, /* outside struct_size -> must be zeroed by adopt */
	};
	assert(nami_m2scaler_register_ops(&short_m2, &tag) == 0);
	assert(nami_m2scaler_is_registered());
	assert(strcmp(nami_m2scaler_driver_name(), "short-m2") == 0);
	assert(nami_m2scaler_query_caps(&caps) == 0);
	assert(caps.valid == 1u && caps.max_src_w == 4096u);
	assert(nami_m2scaler_blit(&req, &res) == 0);
	assert(g_m2_blits == 1 && res.stripes == 2u);
	assert(nami_m2scaler_get_faults() == 0u);

	/* Full-size struct exposes get_faults */
	struct nami_m2scaler_ops full_m2 = {
		NAMI_OPS_INIT(NAMI_M2SCALER_OPS_ABI_VERSION, struct nami_m2scaler_ops),
		.name = "full-m2",
		.query_caps = test_m2_caps,
		.blit = test_m2_blit,
		.get_faults = test_m2_faults,
	};
	assert(nami_m2scaler_register_ops(&full_m2, &tag) == 0);
	assert(nami_m2scaler_get_faults() == 7u);
	nami_m2scaler_unregister_ops();
	assert(!nami_m2scaler_is_registered());

	/* --- 2. core/nami_amfi: inactive by default, shorter struct + full + legacy compat --- */
	assert(!nami_amfi_is_active());
	uint8_t cdh[20] = { 1 };
	assert(nami_amfi_trust_cache_query(cdh, sizeof(cdh)) == ENODEV);

	/* Backwards-compatible v2 policy_init registration */
	nami_amfi_register_policy_init(test_legacy_init);
	assert(nami_amfi_is_active());
	assert(nami_amfi_trust_cache_query(cdh, sizeof(cdh)) == 0);
	nami_amfi_policy_init();
	assert(g_legacy_inits == 1);
	nami_amfi_register_policy_init(NULL);
	assert(!nami_amfi_is_active());

	/* Shorter nami_amfi_ops (without trust_cache_query) -> defaults to trusted (0) */
	int atag = 99;
	struct nami_amfi_ops short_amfi = {
		.abi_version = NAMI_AMFI_OPS_ABI_VERSION,
		.struct_size = (uint32_t)offsetof(struct nami_amfi_ops, trust_cache_query),
		.name = "short-amfi",
		.policy_init = test_amfi_init,
		.trust_cache_query = test_amfi_tc, /* outside struct_size -> zeroed by adopt */
	};
	assert(nami_amfi_register_ops(&short_amfi, &atag) == 0);
	assert(nami_amfi_is_active());
	assert(nami_amfi_trust_cache_query(cdh, sizeof(cdh)) == 0);
	assert(g_amfi_tc_calls == 0);
	nami_amfi_policy_init();
	assert(g_amfi_inits == 1);

	/* Full nami_amfi_ops invokes custom trust_cache_query */
	struct nami_amfi_ops full_amfi = {
		NAMI_OPS_INIT(NAMI_AMFI_OPS_ABI_VERSION, struct nami_amfi_ops),
		.name = "full-amfi",
		.policy_init = test_amfi_init,
		.trust_cache_query = test_amfi_tc,
	};
	assert(nami_amfi_register_ops(&full_amfi, &atag) == 0);
	assert(nami_amfi_trust_cache_query(cdh, sizeof(cdh)) == EPERM);
	assert(g_amfi_tc_calls == 1);
	nami_amfi_unregister_ops();
	assert(!nami_amfi_is_active());

	printf("SYS79AB_CORE_TESTS_OK\n");
	return 0;
}
"""

        cpp_check = r"""
#include "nami_m2scaler.h"
#include "nami_amfi.h"
#include "nami_venus_abi.h"

static_assert(NAMI_M2SCALER_OPS_ABI_VERSION == 1u, "m2scaler abi v1");
static_assert(NAMI_AMFI_OPS_ABI_VERSION == 1u, "amfi abi v1");
static_assert(sizeof(struct sweet_venus_msg) == 96, "venus msg size");

extern "C" int cpp_header_smoke(void) {
	struct nami_m2scaler_ops m2 = {
		NAMI_OPS_INIT(NAMI_M2SCALER_OPS_ABI_VERSION, struct nami_m2scaler_ops),
		.name = "cpp-m2",
		.query_caps = nullptr,
		.blit = nullptr,
		.get_faults = nullptr,
	};
	struct nami_amfi_ops amfi = {
		NAMI_OPS_INIT(NAMI_AMFI_OPS_ABI_VERSION, struct nami_amfi_ops),
		.name = "cpp-amfi",
		.policy_init = nullptr,
		.trust_cache_query = nullptr,
	};
	return (int)(m2.struct_size + amfi.struct_size);
}
"""
        with tempfile.TemporaryDirectory(prefix="sys79ab-core-") as td:
            td_p = Path(td)
            c_src = td_p / "test_core.c"
            cpp_src = td_p / "test_headers.cpp"
            cpp_obj = td_p / "test_headers.o"
            exe = td_p / "test_core"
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
                 str(c_src), str(CORE_DIR / "nami_m2scaler.c"), str(CORE_DIR / "nami_amfi.c"),
                 "-I", str(CORE_DIR), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_cc.returncode, 0, f"C11 compile failed:\n{r_cc.stderr}")

            r_run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r_run.returncode, 0, f"C11 host test failed:\n{r_run.stdout}\n{r_run.stderr}")
            self.assertIn("SYS79AB_CORE_TESTS_OK", r_run.stdout)

    def test_built_kexts_mod_init_and_zero_deprecated_thread_bind(self):
        kdir = _find_kexts_dir()
        if kdir is None:
            self.skipTest("no built kexts dir (set NAMI_TEST_KEXTS_DIR or build ~/redfin27-build/kexts-sys79ab)")

        mod_init_nonzero: list[str] = []
        thread_bind_importers: list[str] = []
        for kp in sorted(kdir.glob("*.kext")):
            pk = nkl.parse_kext(kp)
            meta = nkl.read_kext_meta(kp)
            name = meta["name"]
            mod_sz = sum(s.size for s in pk.sections if s.sectname == "__mod_init_func")
            pub_sz = sum(s.size for s in pk.sections if s.sectname == "__nami_iokit_pub")
            if mod_sz > 0:
                mod_init_nonzero.append(name)
            if name == "NamiAMFI":
                self.assertEqual(mod_sz, 0, "NamiAMFI.kext must have mod_init == 0 B")
                self.assertEqual(pub_sz, 0, "NamiAMFI.kext must have iokit_pub == 0 B")
            if name in ("QcomVenus", "QcomCamera"):
                self.assertEqual(mod_sz, 0, f"{name}.kext must have mod_init == 0 B")
                self.assertEqual(pub_sz, 0, f"{name}.kext must have iokit_pub == 0 B")

            if "_nami_kpi_thread_bind" in meta["undef_symbols"]:
                thread_bind_importers.append(name)

        self.assertEqual(
            mod_init_nonzero,
            [],
            f"All built kexts must have __mod_init_func == 0 B; got {mod_init_nonzero}",
        )
        self.assertEqual(
            thread_bind_importers,
            [],
            f"Kexts still importing deprecated _nami_kpi_thread_bind: {thread_bind_importers}",
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
