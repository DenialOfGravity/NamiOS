#!/usr/bin/env python3
"""SYS-75 host unit tests: verify monolithic XNU dual-build retirement and single-source-of-truth kext.toml.

Runs 100% on host with no phone interaction.
"""
from __future__ import annotations

import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


class Sys75NoMonolithicTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bdk = _load("build_device_kexts_sys75", TOOLS_DIR / "build-device-kexts.py")
        cls.la = _load("layer_audit_sys75", TOOLS_DIR / "layer-audit.py")

    def test_zero_driver_entries_in_xnu_conf_files(self):
        self.assertEqual(self.bdk.list_forbidden_xnu_driver_entries(REPO_ROOT), set())
        self.assertEqual(self.bdk.list_xnu_config_nami_drivers(REPO_ROOT), set())

    def test_five_reverted_stock_apple_files_match_base_tag(self):
        reverted = (
            "xnu/src/libkern/conf/files",
            "xnu/src/SETUP/config/doconf",
            "xnu/src/bsd/conf/Makefile",
            "xnu/src/iokit/conf/Makefile",
            "xnu/src/libkern/conf/Makefile",
        )
        r = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "diff", "--name-only", "xnu-12377.121.6-base", "--", *reverted],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertEqual(r.stdout.strip(), "", f"expected 0 diff vs base for reverted files, got: {r.stdout}")

    def test_zero_monolithic_build_flags_in_xnu_config(self):
        checks = {
            "xnu/src/makedefs/MakeInc.def": ("NAMI_NO_DRIVERS", "DOCONF_NAMI_DRIVERS"),
            "xnu/src/config/MASTER": ("CONFIG_NAMI_DRIVERS", "CONFIG_NAMI_CORECRYPTO", "CONFIG_NAMI_AMFI"),
            "xnu/src/config/MASTER.arm64.nami.MacOSX": (
                "MASTER_CONFIG_NAMI_NO_DRIVERS",
                "NAMI_DRIVERS",
                "config_nami_drivers",
                "config_nami_corecrypto",
                "config_nami_amfi",
            ),
            "xnu/src/libkern/conf/Makefile.template": ("NAMI_BEARSSL_ROOT", "NAMI_CRYPTO_OBJS"),
            "xnu/src/bsd/conf/Makefile.template": ("bsd/dev/nami/qcom", "bsd/dev/nami/periph", "iokit/Kernel/arm/nami/qcom"),
            "xnu/src/iokit/conf/Makefile.template": ("bsd/dev/nami/qcom", "bsd/dev/nami/periph", "iokit/Kernel/arm/nami/qcom"),
        }
        for rel, forbidden in checks.items():
            txt = (REPO_ROOT / rel).read_text(encoding="utf-8")
            for tok in forbidden:
                self.assertNotIn(tok, txt, f"{rel} still contains retired monolithic token {tok!r}")

    def test_core_runtime_linker_set_simplification(self):
        startup_c = (REPO_ROOT / "xnu/src/bsd/dev/nami/core/nami_startup.c").read_text(encoding="utf-8")
        fdt_c = (REPO_ROOT / "xnu/src/bsd/dev/nami/core/nami_fdt.c").read_text(encoding="utf-8")

        # Kept for 14 base-kernel core/ + NamiMesa files
        self.assertIn("nami_startup_start", startup_c)
        self.assertIn("nami_rootdev_start", startup_c)
        # Removed driver-only built-in loops
        self.assertNotIn("nami_iokit_pub_start", startup_c)
        self.assertNotIn("nami_iokit_pub_end", startup_c)
        self.assertIn("nami_kext_run_iokit_publish()", startup_c)

        self.assertNotIn("nami_fdt_early_start", fdt_c)
        self.assertNotIn("nami_fdt_early_end", fdt_c)
        self.assertIn("nami_kext_run_fdt_resolvers()", fdt_c)

    def test_single_source_of_truth_registry_covers_all_on_disk_drivers(self):
        res = self.bdk.check_all_devices_kexts_sync(repo_root=REPO_ROOT)
        self.assertGreaterEqual(res["registry_count"], 25)
        self.assertGreaterEqual(res["device_count"], 6)
        on_disk = self.bdk.list_on_disk_driver_sources(REPO_ROOT)
        self.assertGreater(len(on_disk), 50)
        ext = self.la.external_kext_sources(REPO_ROOT)
        self.assertEqual(on_disk - ext, set())

    def test_sync_check_rejects_leftover_files_entry_and_unclaimed_driver(self):
        with tempfile.TemporaryDirectory(prefix="sys75-sync-") as td:
            root = Path(td)
            (root / "xnu/src/bsd/conf").mkdir(parents=True)
            (root / "xnu/src/bsd/dev/nami/core").mkdir(parents=True)
            (root / "xnu/src/bsd/dev/nami/periph").mkdir(parents=True)
            (root / "kexts/periph/demo/NamiDemo").mkdir(parents=True)
            (root / "devices/redfin").mkdir(parents=True)
            (root / "tools").mkdir(parents=True)

            (root / "xnu/src/bsd/dev/nami/core/nami_kpi.h").write_text(
                "#define NAMI_KPI_ABI_VERSION 2U\n", encoding="utf-8"
            )
            (root / "xnu/src/bsd/dev/nami/periph/nami_demo.c").write_text("int x;\n", encoding="utf-8")
            (root / "kexts/periph/demo/NamiDemo/kext.toml").write_text(
                '[kext]\nname = "NamiDemo"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
                'sources = ["xnu/src/bsd/dev/nami/periph/nami_demo.c"]\n',
                encoding="utf-8",
            )
            (root / "devices/redfin/kexts.toml").write_text(
                '[pack]\ndevice = "redfin"\nkpi_abi_version = 2\nkexts = ["NamiDemo"]\n',
                encoding="utf-8",
            )
            (root / "tools/layer-audit.allow").write_text("", encoding="utf-8")

            # Clean synthetic repo passes
            self.bdk.check_all_devices_kexts_sync(repo_root=root)

            # 1) Unclaimed driver file on disk must fail
            orphan = root / "xnu/src/bsd/dev/nami/periph/nami_orphan.c"
            orphan.write_text("int orphan;\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "unclaimed driver source"):
                self.bdk.check_all_devices_kexts_sync(repo_root=root)
            orphan.unlink()

            # 2) Leftover config_nami_drivers entry in bsd/conf/files must fail
            files_conf = root / "xnu/src/bsd/conf/files"
            files_conf.write_text(
                "bsd/dev/nami/periph/nami_demo.c optional config_nami_drivers\n", encoding="utf-8"
            )
            with self.assertRaisesRegex(RuntimeError, "forbidden monolithic driver entries"):
                self.bdk.check_all_devices_kexts_sync(repo_root=root)

    def test_bsd_conf_files_under_advisory_budget_and_diff_audit_passes(self):
        r = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "diff", "--numstat", "xnu-12377.121.6-base", "--", "xnu/src/bsd/conf/files"],
            capture_output=True,
            text=True,
            check=True,
        )
        ins, dels, _ = r.stdout.strip().split("\t")
        total = int(ins) + int(dels)
        self.assertLess(total, 100, f"bsd/conf/files changed lines {total} should be < 100")

        ra = subprocess.run(
            [sys.executable, str(TOOLS_DIR / "xnu-diff-audit.py"), "--check"],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
        )
        self.assertEqual(ra.returncode, 0, ra.stdout + ra.stderr)
        self.assertNotIn("bsd/conf/files has", ra.stdout)

    def test_layer_audit_has_no_monolithic_build_class(self):
        self.assertFalse(hasattr(self.la, "Build"))
        self.assertFalse(hasattr(self.la, "pick_slot"))

    def test_pa_cycle_is_retired_and_points_to_kext_cycle(self):
        pa = TOOLS_DIR / "agent" / "pa"
        with tempfile.TemporaryDirectory(prefix="sys75-pa-") as td:
            env = {**os.environ, "PF27": td, "PF": td, "P": td, "PA_ACTOR": "SYS-75/test", "PA_CAP_SKIP": "1"}
            r = subprocess.run(["bash", str(pa), "cycle", "r27-x", "main"], capture_output=True, text=True, env=env)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("retired", r.stderr.lower())
            self.assertIn("kext-cycle", r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
