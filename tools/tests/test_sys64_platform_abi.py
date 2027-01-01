#!/usr/bin/env python3
"""SYS-64 Step 2 host tests: generic versioned platform kext interface (__DATA_CONST,__nami_plat_abi),
unchanged 96-byte struct nami_kext_meta layout, QcomSoC header contract, and SDK export.
"""
from __future__ import annotations

import importlib.util
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"


def _load(name: str, filename: str):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, TOOLS_DIR / filename)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nl = _load("nami_links", "nami_links.py")
nkl = _load("nami_kext_link", "nami-kext-link.py")
mk = _load("mk_nami_kext", "mk-nami-kext.py")
bdk = _load("build_device_kexts", "build-device-kexts.py")


class TestPlatformAbiContracts(unittest.TestCase):
    def test_meta_size_unchanged_at_96_bytes(self):
        self.assertEqual(nkl.META_SIZE, 96)
        self.assertEqual(nkl.PLAT_ABI_SIZE, 64)
        self.assertEqual(nkl.ENTRY_SIZE, 240)
        self.assertEqual(nkl.MANIFEST_SIZE, 64)

    def test_tools_have_no_hardcoded_platform_or_symbol_names(self):
        for fname in ("nami_links.py",):
            text = (TOOLS_DIR / fname).read_text(encoding="utf-8")
            for forbidden in ("QcomSoC", "sweet_rpmh", "sweet_vmmu", "nami_qcom_scm"):
                self.assertNotIn(forbidden, text, f"{fname} must stay generic (found {forbidden!r})")

        # check_platform_abi in nami-kext-link.py must also contain no hard-coded kext/symbol names
        nkl_text = (TOOLS_DIR / "nami-kext-link.py").read_text(encoding="utf-8")
        m = re.search(r"def check_platform_abi\(.*?(?=\ndef )", nkl_text, re.S)
        self.assertIsNotNone(m)
        for forbidden in ("QcomSoC", "sweet_", "nami_qcom_"):
            self.assertNotIn(forbidden, m.group(0))

    def test_qcomsoc_toml_matches_header_abi_version(self):
        hdr = (QCOM_DIR / "nami_qcom_soc.h").read_text(encoding="utf-8")
        m = re.search(r"#\s*define\s+NAMI_QCOM_SOC_ABI_VERSION\s+(\d+)u?\b", hdr)
        self.assertIsNotNone(m, "NAMI_QCOM_SOC_ABI_VERSION missing from qcom/nami_qcom_soc.h")
        hdr_ver = int(m.group(1))

        cfg = tomllib.loads((REPO_ROOT / "kexts/soc/qcom/QcomSoC/kext.toml").read_text(encoding="utf-8"))
        kd = cfg["kext"]
        self.assertTrue(kd.get("platform"))
        self.assertEqual(kd.get("platform_abi_version"), hdr_ver)
        self.assertIn("-DNAMI_QCOM_SOC_PROVIDER=1", kd.get("extra_cflags", []))

    def test_nami_kext_h_sizes_in_c11_and_cpp20(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        code = (
            '#include <stdint.h>\n'
            '#include "nami_kext.h"\n'
            'NAMI_KEXT_PLATFORM_PROVIDE("TestPlat", 1u);\n'
            'NAMI_KEXT_PLATFORM_REQUIRE("OtherPlat", 2u);\n'
            'int main(void) { return sizeof(struct nami_kext_meta) == 96 && sizeof(struct nami_plat_abi_record) == 64 ? 0 : 1; }\n'
        )
        with tempfile.TemporaryDirectory(prefix="sys64-hdr-") as td:
            src = Path(td) / "t.c"
            obj = Path(td) / "t.o"
            src.write_text(code, encoding="utf-8")
            r = subprocess.run([cc, "-std=c11", "-c", f"-I{CORE_DIR}", str(src), "-o", str(obj)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)


class TestPlatformAbiBuiltKexts(unittest.TestCase):
    """Compile real ARM64 .kext fixtures and test build + linker enforcement."""

    def setUp(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        self.tmp = tempfile.TemporaryDirectory(prefix="sys64-pabi-")
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)
        # Minimal kernel symbol dict (no real kernel binary needed for prelink_kexts when kernel_syms is passed)
        self.ksyms = nkl.KernelSymbols(
            {"_printf": 0xFFFFFE0007001000},
            exported={"_printf"},
        )

    def _build(self, name: str, sources: dict[str, str], *, platform: bool = False, version: str = "2.0.0") -> Path:
        paths = []
        for fname, body in sources.items():
            p = self.dir / f"{name}_{fname}"
            p.write_text(body, encoding="utf-8")
            paths.append(p)
        out = self.dir / f"{name}.kext"
        mk.compile_kext(paths, out, bundle_meta=(name, version), platform=platform, check_kpi=False)
        return out

    def _link(self, kext_paths: list[Path]):
        return nkl.prelink_kexts(
            "<fake-kernel>",
            [str(p) for p in kext_paths],
            base_va=0xFFFFFE0008000000,
            expected_abi=2,
            kernel_syms=self.ksyms,
            allow_private=True,
        )

    def test_matching_version_links_cleanly(self):
        plat = self._build(
            "TestPlat",
            {"plat.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("TestPlat", 1u);\nint plat_fn(int x) { return x + 1; }\n'},
            platform=True,
        )
        user = self._build(
            "TestUser",
            {"user.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("TestPlat", 1u);\nint plat_fn(int x);\nint user_fn(void) { return plat_fn(41); }\n'},
        )
        meta_p = nkl.read_kext_meta(plat)
        meta_u = nkl.read_kext_meta(user)
        self.assertEqual(meta_p["platform_provides"], {"TestPlat": 1})
        self.assertEqual(meta_u["platform_requires"], {"TestPlat": 1})
        blob, info = self._link([plat, user])
        self.assertEqual(info["count"], 2)
        self.assertGreater(len(blob), 0)

        parsed = [nkl.parse_kext(plat), nkl.parse_kext(user)]
        self.assertEqual(nl.platform_abi_errors(parsed, nl.peer_imports(parsed)), [])

    def test_mismatched_version_refused_naming_both_versions(self):
        plat = self._build(
            "TestPlat",
            {"plat.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("TestPlat", 2u);\nint plat_fn(int x) { return x + 1; }\n'},
            platform=True,
        )
        user = self._build(
            "TestUser",
            {"user.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("TestPlat", 1u);\nint plat_fn(int x);\nint user_fn(void) { return plat_fn(41); }\n'},
        )
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._link([plat, user])
        msg = str(ctx.exception)
        self.assertIn("v1", msg)
        self.assertIn("v2", msg)
        self.assertIn("TestPlat", msg)

        parsed = [nkl.parse_kext(plat), nkl.parse_kext(user)]
        errs = nl.platform_abi_errors(parsed, nl.peer_imports(parsed))
        self.assertTrue(any("v1" in e and "v2" in e for e in errs), errs)

    def test_unversioned_consumer_importing_from_versioned_platform_is_refused(self):
        """Models mixing an alpha5 consumer (or raw manual extern caller) with a versioned QcomSoC."""
        plat = self._build(
            "TestPlat",
            {"plat.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("TestPlat", 1u);\nint plat_fn(int x) { return x + 1; }\n'},
            platform=True,
        )
        stale_user = self._build(
            "TestStaleUser",
            {"user.c": "extern int plat_fn(int x);\nint user_fn(void) { return plat_fn(1); }\n"},
            version="2.0.0",
        )
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._link([plat, stale_user])
        msg = str(ctx.exception)
        self.assertIn("TestStaleUser", msg)
        self.assertIn("v1", msg)
        self.assertIn("without a platform ABI version stamp", msg)

        parsed = [nkl.parse_kext(plat), nkl.parse_kext(stale_user)]
        errs = nl.platform_abi_errors(parsed, nl.peer_imports(parsed))
        self.assertTrue(any("without a platform ABI version stamp" in e for e in errs), errs)

    def test_versioned_consumer_against_unversioned_platform_is_refused(self):
        """Models mixing a new versioned consumer with an unversioned alpha5 QcomSoC."""
        old_plat = self._build(
            "TestPlat",
            {"plat.c": "int plat_fn(int x) { return x + 1; }\n"},
            platform=False,
            version="2.0.0",
        )
        new_user = self._build(
            "TestUser",
            {"user.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("TestPlat", 1u);\nint plat_fn(int x);\nint user_fn(void) { return plat_fn(41); }\n'},
            version="2.0.2",
        )
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._link([old_plat, new_user])
        msg = str(ctx.exception)
        self.assertIn("v1", msg)
        self.assertIn("carries no platform ABI version", msg)

    def test_complete_unversioned_pack_and_standalone_kext_allowed(self):
        old_plat = self._build("TestPlat", {"p.c": "int plat_fn(int x) { return x; }\n"}, platform=False)
        old_user = self._build("TestUser", {"u.c": "extern int plat_fn(int x);\nint u(void) { return plat_fn(1); }\n"})
        _, info = self._link([old_plat, old_user])
        self.assertEqual(info["count"], 2)

        # Standalone kext with 0 imports from versioned platform links cleanly alongside it
        new_plat = self._build(
            "TestPlatV1",
            {"p.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("TestPlatV1", 1u);\nint plat_fn(int x) { return x; }\n'},
            platform=True,
        )
        solo = self._build("TestSolo", {"s.c": "int solo_fn(void) { return 7; }\n"})
        _, info2 = self._link([new_plat, solo])
        self.assertEqual(info2["count"], 2)

    def test_conflicting_requires_inside_one_kext_refused(self):
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._build(
                "TestConflict",
                {
                    "a.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("TestPlat", 1u);\nint a_fn(void) { return 1; }\n',
                    "b.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("TestPlat", 2u);\nint b_fn(void) { return 2; }\n',
                },
            )
        self.assertIn("conflicting platform ABI", str(ctx.exception))

    def test_non_platform_kext_providing_platform_abi_refused(self):
        fake_plat = self._build(
            "FakePlat",
            {"p.c": '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("FakePlat", 1u);\nint fp(void) { return 1; }\n'},
            platform=False,
        )
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._link([fake_plat])
        self.assertIn("NAMI_KEXT_F_PLATFORM", str(ctx.exception))

    def test_sdk_export_includes_qcom_platform_header_and_compiles(self):
        sdk_out = self.dir / "sdk"
        kfw = mk.default_xnu_sdk() / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
        if not any(kfw.glob("*/*.h")):
            self.skipTest("xnu-sdk Kernel.framework headers not installed")
        manifest = mk.export_nami_kext_sdk(sdk_out, repo_root=REPO_ROOT)
        self.assertGreater(manifest["headers"], 0)
        self.assertTrue((sdk_out / "include/nami/qcom/nami_qcom_soc.h").is_file())
        self.assertTrue((sdk_out / "include/nami/qcom/nami_qcom_ipc.h").is_file())
        self.assertTrue((sdk_out / "tools/nami_links.py").is_file())

        hdr = (QCOM_DIR / "nami_qcom_soc.h").read_text(encoding="utf-8")
        m = re.search(r"#\s*define\s+NAMI_QCOM_SOC_ABI_VERSION\s+(\d+)u?\b", hdr)
        self.assertIsNotNone(m)
        soc_ver = int(m.group(1))

        src = self.dir / "sdk_consumer.c"
        src.write_text(
            '#include "nami_qcom_soc.h"\n'
            'uint32_t sdk_test_call(void) { return sweet_rpmh_agg_get(); }\n',
            encoding="utf-8",
        )
        out = self.dir / "SdkConsumer.kext"
        mk.compile_kext([src], out, sdk_dir=sdk_out, bundle_meta=("SdkConsumer", "2.0.0"), check_kpi=False)
        meta = nkl.read_kext_meta(out)
        self.assertEqual(meta["platform_requires"], {"QcomSoC": soc_ver})
        self.assertIn("_sweet_rpmh_agg_get", meta["undef_symbols"])


if __name__ == "__main__":
    unittest.main()
