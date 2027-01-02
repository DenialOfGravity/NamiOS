#!/usr/bin/env python3
"""Host unit tests for SYS-39 kext-aware merge_check, verified_images, and mkimage manifest verification.

Runs 100% on host in temporary git repos / PF sandboxes; never touches real $PF or the phone.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class MkimageKextManifestTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mkimage = _load("mkimage_sys39_test", HERE / "mkimage.py")

    def _make_kext_dir(self, root: Path, *, dirty: bool = False, git_sha: str | None = None):
        kdir = root / "kexts_out"
        kdir.mkdir(parents=True, exist_ok=True)
        sha_commit = git_sha or ("a" * 40)
        k1 = kdir / "QcomSoC.kext"
        k2 = kdir / "NamiPanelS6E3HC2.kext"
        k1.write_bytes(b"fake-qcom-soc-kext-v1")
        k2.write_bytes(b"fake-panel-kext-v1")
        manifest = {
            "schema_version": 2,
            "device": "redfin",
            "git_sha": sha_commit,
            "dirty": dirty,
            "kexts": [str(k1), str(k2)],
            "kext_entries": [
                {
                    "name": "QcomSoC",
                    "filename": "QcomSoC.kext",
                    "sha256": _sha256_bytes(k1.read_bytes()),
                    "git_sha": sha_commit,
                    "dirty": False,
                    "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                },
                {
                    "name": "NamiPanelS6E3HC2",
                    "filename": "NamiPanelS6E3HC2.kext",
                    "sha256": _sha256_bytes(k2.read_bytes()),
                    "git_sha": sha_commit,
                    "dirty": dirty,
                    "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                },
            ],
        }
        (kdir / "kexts-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        return kdir, k1, k2

    def test_collect_and_verify_clean_dir_and_readme_note(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mki-") as td:
            kdir, _, _ = self._make_kext_dir(Path(td), dirty=False, git_sha="1234567890" * 4)
            args, manifest, note = self.mkimage.collect_and_verify_kexts(str(kdir), image_name="r27-test1")
            self.assertEqual(args, ["--kext-dir", str(kdir)])
            self.assertEqual(manifest["image"], "r27-test1")
            self.assertEqual(manifest["device"], "redfin")
            self.assertEqual(manifest["kext_count"], 2)
            self.assertFalse(manifest["dirty"])
            self.assertEqual(manifest["git_shas"], ["1234567890" * 4])
            self.assertIn("2 kexts (clean, git 1234567890; KEXTS-MANIFEST.json)", note)

    def test_rejects_tampered_kext_sha256(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mki-tamper-") as td:
            kdir, _, k2 = self._make_kext_dir(Path(td))
            k2.write_bytes(b"tampered-panel-bytes")
            with self.assertRaises(ValueError) as cm:
                self.mkimage.collect_and_verify_kexts(str(kdir), image_name="r27-bad")
            self.assertIn("sha256", str(cm.exception))
            self.assertIn("NamiPanelS6E3HC2.kext", str(cm.exception))

    def test_rejects_unlisted_kext_when_manifest_present(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mki-unlisted-") as td:
            kdir, _, _ = self._make_kext_dir(Path(td))
            (kdir / "Rogue.kext").write_bytes(b"rogue-kext")
            with self.assertRaises(ValueError) as cm:
                self.mkimage.collect_and_verify_kexts(str(kdir), image_name="r27-rogue")
            self.assertIn("not listed", str(cm.exception))
            self.assertIn("Rogue.kext", str(cm.exception))

    def test_dirty_kext_is_recorded_and_flagged_in_readme(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mki-dirty-") as td:
            kdir, _, _ = self._make_kext_dir(Path(td), dirty=True)
            _, manifest, note = self.mkimage.collect_and_verify_kexts(str(kdir), image_name="r27-dirty")
            self.assertTrue(manifest["dirty"])
            self.assertIn("DIRTY: NamiPanelS6E3HC2", note)

    def test_dir_without_manifest_marks_entries_dirty_and_untrusted(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mki-noman-") as td:
            kdir = Path(td) / "adhoc"
            kdir.mkdir()
            (kdir / "Demo.kext").write_bytes(b"adhoc-kext")
            _, manifest, note = self.mkimage.collect_and_verify_kexts(str(kdir), image_name="r27-adhoc")
            self.assertTrue(manifest["dirty"])
            self.assertEqual(manifest["kexts"][0]["git_sha"], None)
            self.assertTrue(manifest["kexts"][0]["dirty"])
            self.assertIn("DIRTY: Demo", note)


class TrackKextMergeCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.track = _load("track_sys39_test", HERE / "track.py")

    def _git(self, repo: Path, *args: str) -> str:
        r = subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, check=True)
        return r.stdout.strip()

    def _init_repo(self, root: Path) -> tuple[Path, Path, str]:
        repo = root / "repo"
        pf = root / "pf"
        (pf / "logs").mkdir(parents=True)
        repo.mkdir(parents=True)
        self._git(repo, "init", "-b", "main")
        self._git(repo, "config", "user.email", "test@namios.local")
        self._git(repo, "config", "user.name", "Nami Test")

        (repo / "kexts/periph/panel/NamiPanelS6E3HC2").mkdir(parents=True)
        (repo / "kexts/soc/qcom/QcomSoC").mkdir(parents=True)
        (repo / "xnu/src/bsd/dev/nami/core").mkdir(parents=True)
        (repo / "xnu/src/bsd/dev/nami/periph").mkdir(parents=True)
        (repo / "xnu/src/bsd/dev/nami/qcom").mkdir(parents=True)

        (repo / "kexts/periph/panel/NamiPanelS6E3HC2/kext.toml").write_text(
            '[kext]\nname = "NamiPanelS6E3HC2"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
            'sources = ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"]\n',
            encoding="utf-8",
        )
        (repo / "kexts/soc/qcom/QcomSoC/kext.toml").write_text(
            '[kext]\nname = "QcomSoC"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
            'sources = ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"]\n',
            encoding="utf-8",
        )
        (repo / "xnu/src/bsd/dev/nami/core/nami_kpi.c").write_text("int kpi_v = 1;\n", encoding="utf-8")
        (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 1;\n", encoding="utf-8")
        (repo / "xnu/src/bsd/dev/nami/qcom/nami_geni.c").write_text("int geni_v = 1;\n", encoding="utf-8")
        self._git(repo, "add", ".")
        self._git(repo, "commit", "-m", "initial base")
        base_sha = self._git(repo, "rev-parse", "HEAD")
        return repo, pf, base_sha

    def _record_verified_image(
        self,
        pf: Path,
        img_name: str,
        base_sha: str,
        ts: str,
        kexts_manifest: dict | None = None,
    ):
        idir = pf / img_name
        idir.mkdir(parents=True, exist_ok=True)
        (idir / "README.txt").write_text(
            f"redfin-{img_name}.img\nbuild          source {base_sha}\n",
            encoding="utf-8",
        )
        if kexts_manifest is not None:
            (idir / "KEXTS-MANIFEST.json").write_text(
                json.dumps(kexts_manifest, indent=2) + "\n",
                encoding="utf-8",
            )
        jpath = pf / "logs" / "journal.jsonl"
        rec = {"ts": ts, "action": "boot-seen", "detail": f"{img_name} verified uuid=1234"}
        with jpath.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(rec) + "\n")

    def _run_merge_check(self, repo: Path, pf: Path, tid: str, ref: str):
        old_repo, old_pf = self.track.REPO, self.track.PF
        self.track.REPO = str(repo)
        self.track.PF = str(pf)
        try:
            return self.track.merge_check(tid, ref)
        finally:
            self.track.REPO = old_repo
            self.track.PF = old_pf

    def test_monolithic_boot_pass_and_stale_refuse(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mono-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-01")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-01: panel tweak")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # Older monolithic boot (base_sha) must be refused
            self._record_verified_image(pf, "r27-old", base_sha, "2026-12-27T10:00:00")
            ok, msg = self._run_merge_check(repo, pf, "TST-01", c1)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)

            # Monolithic boot built from c1 must pass
            self._record_verified_image(pf, "r27-mono", c1, "2026-12-27T10:05:00")
            ok, msg = self._run_merge_check(repo, pf, "TST-01", c1)
            self.assertTrue(ok, msg)
            self.assertIn("r27-mono", msg)

            # Further commit after monolithic boot must be refused
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 3;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-01: unbooted follow-up")
            c2 = self._git(repo, "rev-parse", "HEAD")
            ok, msg = self._run_merge_check(repo, pf, "TST-01", c2)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)

    def test_kext_only_change_on_older_nodrivers_base_passes(self):
        with tempfile.TemporaryDirectory(prefix="sys39-kext-pass-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-02")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-02: update panel driver")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # Image booted older base_sha kernel + clean NamiPanelS6E3HC2.kext from c1
            km = {
                "schema_version": 1,
                "image": "r27-kext1",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "NamiPanelS6E3HC2",
                        "filename": "NamiPanelS6E3HC2.kext",
                        "sha256": "a" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                    },
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "b" * 64,
                        "git_sha": base_sha,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-kext1", base_sha, "2026-12-27T11:00:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-02", c1)
            self.assertTrue(ok, msg)
            self.assertIn("r27-kext1", msg)
            self.assertIn(f"NamiPanelS6E3HC2@{c1[:8]}", msg)
            self.assertIn("1 kext file", msg)

    def test_kext_only_change_with_dirty_true_refused(self):
        with tempfile.TemporaryDirectory(prefix="sys39-kext-dirty-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-03")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-03: panel change")
            c1 = self._git(repo, "rev-parse", "HEAD")

            km = {
                "schema_version": 1,
                "image": "r27-dirty1",
                "dirty": True,
                "kexts": [
                    {
                        "name": "NamiPanelS6E3HC2",
                        "filename": "NamiPanelS6E3HC2.kext",
                        "sha256": "a" * 64,
                        "git_sha": c1,
                        "dirty": True,
                        "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                    }
                ],
            }
            self._record_verified_image(pf, "r27-dirty1", base_sha, "2026-12-27T11:05:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-03", c1)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)
            self.assertIn("dirty", msg.lower())

            # Even if the NAMI_NO_DRIVERS=1 base kernel happened to be from c1, a dirty kext must STILL be refused
            self._record_verified_image(pf, "r27-dirty2", c1, "2026-12-27T11:06:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-03", c1)
            self.assertFalse(ok)
            self.assertIn("dirty", msg.lower())

    def test_kext_only_change_with_commit_after_boot_refused(self):
        with tempfile.TemporaryDirectory(prefix="sys39-kext-stale-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-04")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-04: panel v2")
            c1 = self._git(repo, "rev-parse", "HEAD")

            km = {
                "schema_version": 1,
                "image": "r27-kext-c1",
                "dirty": False,
                "kexts": [
                    {
                        "name": "NamiPanelS6E3HC2",
                        "filename": "NamiPanelS6E3HC2.kext",
                        "sha256": "a" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                    }
                ],
            }
            self._record_verified_image(pf, "r27-kext-c1", base_sha, "2026-12-27T11:10:00", kexts_manifest=km)

            # Follow-up commit after boot
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 3;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-04: panel v3 unbooted")
            c2 = self._git(repo, "rev-parse", "HEAD")

            ok, msg = self._run_merge_check(repo, pf, "TST-04", c2)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)
            self.assertIn("nami_panel_s6e3hc2.c", msg)

    def test_mixed_base_and_kext_change_refuses_old_base_kernel(self):
        with tempfile.TemporaryDirectory(prefix="sys39-mixed-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-05")
            (repo / "xnu/src/bsd/dev/nami/core/nami_kpi.c").write_text("int kpi_v = 2;\n", encoding="utf-8")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-05: core KPI + panel update")
            c1 = self._git(repo, "rev-parse", "HEAD")

            km = {
                "schema_version": 1,
                "image": "r27-mixed-oldbase",
                "dirty": False,
                "kexts": [
                    {
                        "name": "NamiPanelS6E3HC2",
                        "filename": "NamiPanelS6E3HC2.kext",
                        "sha256": "a" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                    }
                ],
            }
            # Only the kext was rebuilt; base kernel is still older base_sha -> MUST BE REFUSED
            self._record_verified_image(pf, "r27-mixed-oldbase", base_sha, "2026-12-27T11:20:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-05", c1)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)
            self.assertIn("base-kernel file(s) differ", msg)
            self.assertIn("nami_kpi.c", msg)

            # Once base kernel is also rebuilt at c1 and booted with clean kext at c1 -> PASSES
            self._record_verified_image(pf, "r27-mixed-ok", c1, "2026-12-27T11:25:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-05", c1)
            self.assertTrue(ok, msg)
            self.assertIn("r27-mixed-ok", msg)
            self.assertIn("1 base, 1 kext files", msg)

    def test_unbundled_kext_source_on_kext_image_is_refused(self):
        with tempfile.TemporaryDirectory(prefix="sys39-unbundled-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-06")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text("int panel_v = 2;\n", encoding="utf-8")
            self._git(repo, "commit", "-am", "TST-06: panel update")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # Image booted a NAMI_NO_DRIVERS=1 kernel at c1 with ONLY QcomSoC.kext (panel kext omitted!)
            km = {
                "schema_version": 1,
                "image": "r27-subset",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "b" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    }
                ],
            }
            self._record_verified_image(pf, "r27-subset", c1, "2026-12-27T11:30:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-06", c1)
            self.assertFalse(ok)
            self.assertIn("not bundled", msg)

    def _add_modem_ipa_kext(self, repo: Path) -> None:
        (repo / "kexts/soc/qcom/QcomModemIPA").mkdir(parents=True, exist_ok=True)
        (repo / "kexts/soc/qcom/QcomModemIPA/kext.toml").write_text(
            '[kext]\nname = "QcomModemIPA"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
            'sources = ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"]\n',
            encoding="utf-8",
        )
        (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.h").write_text(
            "#pragma once\nint ipa_init(void);\n",
            encoding="utf-8",
        )
        (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.c").write_text(
            '#include "nami_ipa.h"\nint ipa_init(void) { return 1; }\n',
            encoding="utf-8",
        )

    def test_kext_only_pr_editing_and_adding_private_qcom_headers_passes(self):
        with tempfile.TemporaryDirectory(prefix="agt20-ipa-hdr-") as td:
            repo, pf, _ = self._init_repo(Path(td))
            self._add_modem_ipa_kext(repo)
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "add QcomModemIPA baseline")
            base_sha = self._git(repo, "rev-parse", "HEAD")

            self._git(repo, "checkout", "-b", "task/TEL-09")
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa_ipv6.h").write_text(
                "#pragma once\nstatic inline int ipa_ipv6_ok(void) { return 1; }\n",
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.h").write_text(
                '#pragma once\n#include "nami_ipa_ipv6.h"\nint ipa_init(void);\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.c").write_text(
                '#include "nami_ipa.h"\n#include "nami_ipa_ipv6.h"\nint ipa_init(void) { return ipa_ipv6_ok(); }\n',
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "TEL-09: add nami_ipa_ipv6.h and update nami_ipa.{c,h}")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # Stale QcomModemIPA at base_sha must still be refused
            km_stale = {
                "schema_version": 1,
                "image": "r27-tel09-stale",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "c" * 64,
                        "git_sha": base_sha,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-tel09-stale", base_sha, "2027-01-02T01:00:00", kexts_manifest=km_stale)
            ok, msg = self._run_merge_check(repo, pf, "TEL-09", c1)
            self.assertFalse(ok)
            self.assertIn("REFUSED", msg)
            self.assertIn("QcomModemIPA", msg)

            # Older base kernel + cleanly rebuilt QcomModemIPA@c1 must PASS with zero false base-kernel files
            km_ok = {
                "schema_version": 1,
                "image": "r27-tel09-ok",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "d" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-tel09-ok", base_sha, "2027-01-02T01:05:00", kexts_manifest=km_ok)
            ok, msg = self._run_merge_check(repo, pf, "TEL-09", c1)
            self.assertTrue(ok, msg)
            self.assertIn("r27-tel09-ok", msg)
            self.assertIn(f"QcomModemIPA@{c1[:8]}", msg)
            self.assertIn("3 kext files", msg)

    def test_transitive_kext_header_and_periph_header_pass(self):
        with tempfile.TemporaryDirectory(prefix="agt20-trans-hdr-") as td:
            repo, pf, _ = self._init_repo(Path(td))
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_detail.h").write_text(
                "#pragma once\n#define PANEL_REV 1\n",
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.h").write_text(
                '#pragma once\n#include "nami_panel_detail.h"\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c").write_text(
                '#include "nami_panel_s6e3hc2.h"\nint panel_v = PANEL_REV;\n',
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "add transitive panel headers")
            base_sha = self._git(repo, "rev-parse", "HEAD")

            self._git(repo, "checkout", "-b", "task/TST-07")
            (repo / "xnu/src/bsd/dev/nami/periph/nami_panel_detail.h").write_text(
                "#pragma once\n#define PANEL_REV 2\n",
                encoding="utf-8",
            )
            self._git(repo, "commit", "-am", "TST-07: bump transitive panel header")
            c1 = self._git(repo, "rev-parse", "HEAD")

            km = {
                "schema_version": 1,
                "image": "r27-panel-hdr",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "NamiPanelS6E3HC2",
                        "filename": "NamiPanelS6E3HC2.kext",
                        "sha256": "a" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-panel-hdr", base_sha, "2027-01-02T01:10:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-07", c1)
            self.assertTrue(ok, msg)
            self.assertIn(f"NamiPanelS6E3HC2@{c1[:8]}", msg)
            self.assertIn("1 kext file", msg)

    def test_core_header_and_base_included_qcom_header_remain_base_kernel(self):
        with tempfile.TemporaryDirectory(prefix="agt20-base-hdr-") as td:
            repo, pf, _ = self._init_repo(Path(td))
            self._add_modem_ipa_kext(repo)
            (repo / "xnu/src/bsd/dev/nami/core/nami_kpi.h").write_text(
                "#pragma once\n#define KPI_VER 2\n",
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_leaked_leaf.h").write_text(
                "#pragma once\n#define LEAK_V 1\n",
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_leaked_mid.h").write_text(
                '#pragma once\n#include "nami_leaked_leaf.h"\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/core/nami_kpi.c").write_text(
                '#include "nami_kpi.h"\n#include "../qcom/nami_leaked_mid.h"\nint kpi_v = KPI_VER + LEAK_V;\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.c").write_text(
                '#include "nami_ipa.h"\n#include "nami_leaked_leaf.h"\nint ipa_init(void) { return LEAK_V; }\n',
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "wire core header and base-included qcom header")
            base_sha = self._git(repo, "rev-parse", "HEAD")

            # Case A: editing core/nami_kpi.h MUST remain a base-kernel file
            self._git(repo, "checkout", "-b", "task/TST-08")
            (repo / "xnu/src/bsd/dev/nami/core/nami_kpi.h").write_text(
                "#pragma once\n#define KPI_VER 3\n",
                encoding="utf-8",
            )
            self._git(repo, "commit", "-am", "TST-08: edit core header")
            c_core = self._git(repo, "rev-parse", "HEAD")

            km_core = {
                "schema_version": 1,
                "image": "r27-core-oldbase",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "e" * 64,
                        "git_sha": c_core,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-core-oldbase", base_sha, "2027-01-02T01:15:00", kexts_manifest=km_core)
            ok, msg = self._run_merge_check(repo, pf, "TST-08", c_core)
            self.assertFalse(ok)
            self.assertIn("base-kernel file(s) differ", msg)
            self.assertIn("nami_kpi.h", msg)

            # Case B: editing qcom/nami_leaked_leaf.h (transitively included by core/nami_kpi.c)
            # MUST remain a base-kernel file even though QcomModemIPA also includes it and was rebuilt!
            self._git(repo, "checkout", "-b", "task/TST-09", base_sha)
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_leaked_leaf.h").write_text(
                "#pragma once\n#define LEAK_V 2\n",
                encoding="utf-8",
            )
            self._git(repo, "commit", "-am", "TST-09: edit qcom header transitively included by core")
            c_leak = self._git(repo, "rev-parse", "HEAD")

            km_leak = {
                "schema_version": 1,
                "image": "r27-leak-oldbase",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "f" * 64,
                        "git_sha": c_leak,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-leak-oldbase", base_sha, "2027-01-02T01:20:00", kexts_manifest=km_leak)
            ok, msg = self._run_merge_check(repo, pf, "TST-09", c_leak)
            self.assertFalse(ok)
            self.assertIn("base-kernel file(s) differ", msg)
            self.assertIn("nami_leaked_leaf.h", msg)

            # Rebuilding the base kernel at c_leak allows it to pass
            self._record_verified_image(pf, "r27-leak-newbase", c_leak, "2027-01-02T01:25:00", kexts_manifest=km_leak)
            ok, msg = self._run_merge_check(repo, pf, "TST-09", c_leak)
            self.assertTrue(ok, msg)

    def test_header_included_by_two_kexts_maps_to_both(self):
        with tempfile.TemporaryDirectory(prefix="agt20-two-kexts-") as td:
            repo, pf, _ = self._init_repo(Path(td))
            self._add_modem_ipa_kext(repo)
            # QcomSoC (nami_geni.c) ALSO includes nami_ipa.h -> shared by QcomModemIPA + QcomSoC
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_geni.c").write_text(
                '#include "nami_ipa.h"\nint geni_v = 1;\n',
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "share nami_ipa.h between QcomModemIPA and QcomSoC")
            base_sha = self._git(repo, "rev-parse", "HEAD")

            self._git(repo, "checkout", "-b", "task/TST-10")
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_ipa.h").write_text(
                "#pragma once\nint ipa_init(void);\nint ipa_v2(void);\n",
                encoding="utf-8",
            )
            self._git(repo, "commit", "-am", "TST-10: update shared qcom header")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # Only QcomModemIPA rebuilt; QcomSoC is still at base_sha -> MUST BE REFUSED
            km_one_stale = {
                "schema_version": 1,
                "image": "r27-two-one-stale",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "1" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "2" * 64,
                        "git_sha": base_sha,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-two-one-stale", base_sha, "2027-01-02T01:30:00", kexts_manifest=km_one_stale)
            ok, msg = self._run_merge_check(repo, pf, "TST-10", c1)
            self.assertFalse(ok)
            self.assertIn("QcomSoC", msg)
            self.assertIn("nami_ipa.h", msg)

            # Only QcomModemIPA bundled (QcomSoC omitted) -> MUST BE REFUSED as unbundled
            km_one_missing = {
                "schema_version": 1,
                "image": "r27-two-one-missing",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "1" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-two-one-missing", base_sha, "2027-01-02T01:32:00", kexts_manifest=km_one_missing)
            ok, msg = self._run_merge_check(repo, pf, "TST-10", c1)
            self.assertFalse(ok)
            self.assertIn("not bundled", msg)
            self.assertIn("QcomSoC", msg)

            # Both QcomModemIPA and QcomSoC rebuilt cleanly at c1 -> PASSES and maps to BOTH kexts
            km_both_ok = {
                "schema_version": 1,
                "image": "r27-two-ok",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomModemIPA",
                        "filename": "QcomModemIPA.kext",
                        "sha256": "1" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_ipa.c"],
                    },
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "2" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-two-ok", base_sha, "2027-01-02T01:35:00", kexts_manifest=km_both_ok)
            ok, msg = self._run_merge_check(repo, pf, "TST-10", c1)
            self.assertTrue(ok, msg)
            self.assertIn(f"QcomModemIPA@{c1[:8]}", msg)
            self.assertIn(f"QcomSoC@{c1[:8]}", msg)
            self.assertIn("1 kext file", msg)

    def test_device_pack_filters_other_soc_profile_includers(self):
        with tempfile.TemporaryDirectory(prefix="agt20-dev-pack-") as td:
            repo, pf, _ = self._init_repo(Path(td))
            (repo / "kexts/data/qcom/QcomSM8150Profile").mkdir(parents=True)
            (repo / "kexts/data/qcom/QcomSM8150Profile/kext.toml").write_text(
                '[kext]\nname = "QcomSM8150Profile"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
                'sources = ["xnu/src/bsd/dev/nami/qcom/nami_sm8150_profile.c"]\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_shared_profile.h").write_text(
                "#pragma once\n#define PROF_V 1\n",
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_geni.c").write_text(
                '#include "nami_shared_profile.h"\nint geni_v = PROF_V;\n',
                encoding="utf-8",
            )
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_sm8150_profile.c").write_text(
                '#include "nami_shared_profile.h"\nint sm8150_v = PROF_V;\n',
                encoding="utf-8",
            )
            (repo / "devices/redfin").mkdir(parents=True)
            (repo / "devices/redfin/kexts.toml").write_text(
                '[pack]\ndevice = "redfin"\nkexts = ["QcomSoC", "NamiPanelS6E3HC2"]\n',
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "add device pack and shared profile header")
            base_sha = self._git(repo, "rev-parse", "HEAD")

            self._git(repo, "checkout", "-b", "task/TST-11")
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_shared_profile.h").write_text(
                "#pragma once\n#define PROF_V 2\n",
                encoding="utf-8",
            )
            self._git(repo, "commit", "-am", "TST-11: bump shared profile header")
            c1 = self._git(repo, "rev-parse", "HEAD")

            # redfin bundles QcomSoC (not QcomSM8150Profile); rebuilding QcomSoC@c1 must pass
            km = {
                "schema_version": 1,
                "image": "r27-redfin-prof",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "3" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-redfin-prof", base_sha, "2027-01-02T01:40:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-11", c1)
            self.assertTrue(ok, msg)
            self.assertIn(f"QcomSoC@{c1[:8]}", msg)

    def test_unreferenced_qcom_header_stays_conservative_base_file(self):
        with tempfile.TemporaryDirectory(prefix="agt20-orphan-hdr-") as td:
            repo, pf, base_sha = self._init_repo(Path(td))
            self._git(repo, "checkout", "-b", "task/TST-12")
            (repo / "xnu/src/bsd/dev/nami/qcom/nami_orphan.h").write_text(
                "#pragma once\n#define ORPHAN 1\n",
                encoding="utf-8",
            )
            self._git(repo, "add", ".")
            self._git(repo, "commit", "-m", "TST-12: add unreferenced qcom header")
            c1 = self._git(repo, "rev-parse", "HEAD")

            km = {
                "schema_version": 1,
                "image": "r27-orphan-oldbase",
                "device": "redfin",
                "dirty": False,
                "kexts": [
                    {
                        "name": "QcomSoC",
                        "filename": "QcomSoC.kext",
                        "sha256": "4" * 64,
                        "git_sha": c1,
                        "dirty": False,
                        "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                    },
                ],
            }
            self._record_verified_image(pf, "r27-orphan-oldbase", base_sha, "2027-01-02T01:45:00", kexts_manifest=km)
            ok, msg = self._run_merge_check(repo, pf, "TST-12", c1)
            self.assertFalse(ok)
            self.assertIn("base-kernel file(s) differ", msg)
            self.assertIn("nami_orphan.h", msg)


if __name__ == "__main__":
    unittest.main(verbosity=2)
