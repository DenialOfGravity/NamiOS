#!/usr/bin/env python3
"""KRN-20 host unit tests: RELEASE / DEVELOPMENT XNU_KERNEL_CONFIG support across build, kext, agent, and installer tooling."""
from __future__ import annotations

import gzip
import importlib.util
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools" / "agent"))

from installer import oss_pack, release_builds, releases  # noqa: E402


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _make_macho_uuid(uid_bytes: bytes) -> bytes:
    assert len(uid_bytes) == 16
    hdr = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 1, 24, 0, 0)
    cmd = struct.pack("<II", 0x1B, 24) + uid_bytes
    return hdr + cmd + b"\x00" * 64


class TestKrn20ReleaseConfig(unittest.TestCase):
    def setUp(self):
        self.mk = _load("mk_nami_kext_krn20", ROOT / "tools" / "mk-nami-kext.py")
        self.bdk = _load("build_device_kexts_krn20", ROOT / "tools" / "build-device-kexts.py")
        self.state = _load("state_krn20", ROOT / "tools" / "agent" / "state.py")
        self.kc = _load("kext_cycle_krn20", ROOT / "tools" / "agent" / "kext_cycle.py")

    def test_detect_kernel_config_from_path_env_and_slot(self):
        with tempfile.TemporaryDirectory(prefix="krn20-cfg-") as td:
            slot = Path(td)
            kdir = slot / "dst" / "System" / "Library" / "Kernels"
            kdir.mkdir(parents=True)
            krel = kdir / "kernel.release.nami"
            kdev = kdir / "kernel.development.nami"
            krel.write_bytes(b"rel")
            kdev.write_bytes(b"dev")
            os.utime(kdev, (1000, 1000))
            os.utime(krel, (2000, 2000))

            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("XNU_KERNEL_CONFIG", None)
                os.environ.pop("KERNEL_CONFIG", None)
                self.assertEqual(self.mk.detect_kernel_config(kernel_path=krel, xnu_build_dir=slot), "RELEASE")
                self.assertEqual(self.mk.detect_kernel_config(kernel_path=kdev, xnu_build_dir=slot), "DEVELOPMENT")
                self.assertEqual(self.mk.find_slot_kernel(slot), krel)
                self.assertEqual(self.bdk.find_nodrivers_kernel(slot), krel)

            with mock.patch.dict(os.environ, {"XNU_KERNEL_CONFIG": "DEVELOPMENT"}, clear=False):
                self.assertEqual(self.mk.find_slot_kernel(slot), kdev)
                self.assertEqual(self.bdk.find_nodrivers_kernel(slot), kdev)
                self.assertEqual(self.mk.detect_kernel_config(xnu_build_dir=slot), "DEVELOPMENT")
                # Explicit kernel_path wins over env
                self.assertEqual(self.mk.detect_kernel_config(kernel_path=krel, xnu_build_dir=slot), "RELEASE")

    def test_state_and_kext_cycle_read_release_kernel(self):
        uid = bytes.fromhex("11223344556677889900aabbccddeeff")
        expected = "11223344-5566-7788-9900-AABBCCDDEEFF"
        with tempfile.TemporaryDirectory(prefix="krn20-uuid-") as td:
            d = Path(td)
            with gzip.open(d / "kernel.release.nami.gz", "wb") as gz:
                gz.write(_make_macho_uuid(uid))
            self.assertEqual(self.state.kernel_uuid(str(d)), expected)
            out = self.kc.find_kernel_in_dir(str(d))
            self.assertIsNotNone(out)
            self.assertEqual(Path(out).name, "kernel.release.nami")
            self.assertTrue(Path(out).is_file())

    def test_installer_releases_accepts_release_and_development_assets(self):
        base_rel = {
            "tag_name": "v27.3-alpha7",
            "html_url": "https://github.com/DenialOfGravity/NamiOS/releases/tag/v27.3-alpha7",
            "published_at": "2027-01-01T12:00:00Z",
            "prerelease": True,
            "draft": False,
            "manifest": {"kpi_abi_version": 2, "git_sha": "deadbeef", "device": "redfin", "kexts": []},
            "assets": [
                {"name": "namios-oss-v27.3-alpha7.tar.gz", "browser_download_url": "https://github.com/a", "size": 10},
                {"name": "namios-kexts-redfin-v27.3-alpha7.tar.gz", "browser_download_url": "https://github.com/b", "size": 10},
                {"name": "kernel.release.nami.gz", "browser_download_url": "https://github.com/krel", "size": 20},
            ],
        }
        picked = releases.pick_release([base_rel], "redfin")
        self.assertIsNotNone(picked)
        self.assertEqual(picked["files"]["kernel"]["name"], "kernel.release.nami.gz")

        dev_rel = dict(base_rel)
        dev_rel["assets"] = [
            *base_rel["assets"][:2],
            {"name": "kernel.development.nami.gz", "browser_download_url": "https://github.com/kdev", "size": 20},
        ]
        picked_dev = releases.pick_release([dev_rel], "redfin")
        self.assertIsNotNone(picked_dev)
        self.assertEqual(picked_dev["files"]["kernel"]["name"], "kernel.development.nami.gz")

    def test_release_builds_stages_release_kernel(self):
        with tempfile.TemporaryDirectory(prefix="krn20-rb-") as td:
            root = Path(td)
            repo, pf, work = root / "repo", root / "pf", root / "work"
            for rel in ("xnu/src/a.c", "shim/a.c", "metal/a.cpp", "phone/a.c"):
                p = repo / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("1", encoding="utf-8")
            env = {**os.environ, "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null"}
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True, env=env)
            subprocess.run(["git", "-C", str(repo), "add", "-A"], check=True, env=env)
            subprocess.run(
                ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@e", "commit", "-qm", "init"],
                check=True,
                env=env,
            )
            sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True, env=env).strip()

            def _mk_build(target: str, fname: str):
                d = pf / "builds" / target / sha[:10]
                p = d / fname
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(gzip.compress(sha.encode()) if fname.endswith(".gz") else sha.encode())
                (d / "BUILD.txt").write_text(f"source {sha}\nresult ok\n", encoding="utf-8")
                if target == "ios27-userland":
                    aud = d / "System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver/RedwoodAudio"
                    aud.parent.mkdir(parents=True, exist_ok=True)
                    aud.write_bytes(b"a")

            _mk_build("xnu", "kernel.release.nami.gz")
            _mk_build("shim", "shim-Image.lz4")
            _mk_build("metal-mesa", "bench/NamiMetal.bundle/NamiMetal")
            _mk_build("ios27-userland", "var/local/bin/namictl")

            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("XNU_KERNEL_CONFIG", None)
                os.environ.pop("KERNEL_CONFIG", None)
                _, raw = release_builds.stage_current_builds(repo, pf, work, log=lambda _: None)
            self.assertEqual(raw.name, "kernel.release.nami")
            self.assertEqual(raw.read_bytes(), sha.encode())
            self.assertEqual(oss_pack.KERNEL_FILENAMES[0], "kernel.release.nami")


if __name__ == "__main__":
    unittest.main()
