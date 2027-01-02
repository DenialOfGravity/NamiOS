#!/usr/bin/env python3
"""AGT-17: xnu.sh defaults XNU_PRIVATE_OVERLAY to empty (explicit opt-in only)."""
from __future__ import annotations

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
XNU_SH = HERE / 'localbuild' / 'xnu.sh'


def _git(repo: Path, *args: str) -> str:
    r = subprocess.run(
        ['git', '-C', str(repo), '-c', 'user.name=test', '-c', 'user.email=test@local',
         '-c', 'core.hooksPath=/dev/null', *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return r.stdout.strip()


def _make_exec(path: Path, body: str = '#!/bin/sh\nexit 0\n') -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


class TestXnuPrivateOverlayDefault(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='agt17-xnu-ovl-'))
        self.pf = self.tmp / 'pf'
        self.br = self.tmp / 'br'
        self.tc = self.tmp / 'tc'
        self.repo = self.tmp / 'repo'
        self.out = self.tmp / 'out'
        self.slot = self.tmp / 'slot'
        self.sdk = self.tmp / 'sdk'
        self.mac_sdk = self.tmp / 'mac-sdk'
        for d in (self.pf, self.br, self.tc / 'xnu-bin', self.out, self.slot, self.sdk,
                  self.mac_sdk / 'usr' / 'include'):
            d.mkdir(parents=True, exist_ok=True)
        (self.mac_sdk / 'usr' / 'include' / 'TargetConditionals.h').write_text('/* stub */\n')

        # Toolchain stubs so xnu.sh passes prerequisite checks and halts immediately at section 2 (flock).
        _make_exec(self.tc / 'llvm' / 'bin' / 'clang')
        _make_exec(self.tc / 'CommandLineTools' / 'usr' / 'bin' / 'clang')
        _make_exec(self.tc / 'CommandLineTools' / 'usr' / 'bin' / 'ld')
        _make_exec(self.tc / 'CommandLineTools' / 'usr' / 'libexec' / 'migcom')
        _make_exec(self.tc / 'XcodeDefault.xctoolchain' / 'usr' / 'bin' / 'iig')
        _make_exec(self.tc / 'xnu-bin' / 'flock', '#!/bin/sh\necho "STOP_AT_SDK_LOCK"\nexit 42\n')

        # Minimal git repo with driverless xnu/src (no legacy in-tree camera driver source).
        self.repo.mkdir()
        _git(self.repo, 'init', '-q', '-b', 'main')
        (self.repo / 'xnu' / 'src').mkdir(parents=True)
        (self.repo / 'xnu' / 'src' / 'Makefile').write_text('all:\n\t@true\n')
        (self.repo / 'xnu' / 'src' / 'hello.txt').write_text('base\n')
        _git(self.repo, 'add', '-A')
        _git(self.repo, 'commit', '-q', '-m', 'init base xnu tree')

        # Populate legacy $P/private/camera git repo with a broken legacy patch targeting a removed in-tree driver path.
        self.cam_repo = self.pf / 'private' / 'camera'
        self.cam_series = self.cam_repo / 'kernel' / 'series'
        self.cam_series.mkdir(parents=True)
        _git(self.cam_repo, 'init', '-q', '-b', 'main')
        (self.cam_series / '1257-redfin-ife-pixel-path.patch').write_text(
            'diff --git a/bsd/dev/removed_legacy_cam.c b/bsd/dev/removed_legacy_cam.c\n'
            '--- a/bsd/dev/removed_legacy_cam.c\n'
            '+++ b/bsd/dev/removed_legacy_cam.c\n'
            '@@ -1 +1 @@\n'
            '-old\n'
            '+new\n'
        )
        _git(self.cam_repo, 'add', '-A')
        _git(self.cam_repo, 'commit', '-q', '-m', 'legacy camera patch')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run_xnu_prep(self, extra_env: dict[str, str] | None = None, unset_keys: tuple[str, ...] = ()):
        env = {
            **os.environ,
            'HOME': str(self.tmp),
            'PF27': str(self.pf),
            'IOS27_PF': str(self.pf),
            'PF': str(self.pf),
            'P': str(self.pf),
            'BR': str(self.br),
            'TC': str(self.tc),
            'MAC_SDK': str(self.mac_sdk),
            'XNU_TREE': str(self.repo),
            'XNU_TREE_PATH': 'xnu/src',
            'XNU_SLOT_DIR': str(self.slot),
            'XNU_SDK_DIR': str(self.sdk),
        }
        for k in ('XNU_PRIVATE_OVERLAY', 'XNU_CAMERA_REF', 'XNU_SLOTS', *unset_keys):
            env.pop(k, None)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            ['bash', str(XNU_SH), str(self.repo), str(self.out)],
            env=env,
            capture_output=True,
            text=True,
            timeout=20,
        )

    def test_unset_overlay_defaults_to_empty_and_ignores_legacy_private_camera(self):
        r = self._run_xnu_prep()
        out = r.stdout + r.stderr
        self.assertIn('STOP_AT_SDK_LOCK', out, f'xnu.sh failed before SDK lock (overlay applied?):\n{out}')
        self.assertIn('private overlay: none', out)
        self.assertEqual((self.out / 'PRIVATE-OVERLAY.txt').read_text().strip(), 'none')
        self.assertEqual((self.slot / 'xnu' / 'hello.txt').read_text(), 'base\n')

    def test_explicit_empty_overlay_stays_none(self):
        r = self._run_xnu_prep(extra_env={'XNU_PRIVATE_OVERLAY': ''})
        out = r.stdout + r.stderr
        self.assertIn('STOP_AT_SDK_LOCK', out, out)
        self.assertEqual((self.out / 'PRIVATE-OVERLAY.txt').read_text().strip(), 'none')

    def test_explicit_opt_in_overlay_applies_patch(self):
        ovl_dir = self.tmp / 'custom-ovl'
        ovl_dir.mkdir()
        (ovl_dir / '0001-hello.patch').write_text(
            'diff --git a/hello.txt b/hello.txt\n'
            '--- a/hello.txt\n'
            '+++ b/hello.txt\n'
            '@@ -1 +1 @@\n'
            '-base\n'
            '+patched\n'
        )
        r = self._run_xnu_prep(extra_env={'XNU_PRIVATE_OVERLAY': str(ovl_dir)})
        out = r.stdout + r.stderr
        self.assertIn('STOP_AT_SDK_LOCK', out, out)
        ovl_txt = (self.out / 'PRIVATE-OVERLAY.txt').read_text().strip()
        self.assertIn('0001-hello.patch (sha256 ', ovl_txt)
        self.assertEqual((self.slot / 'xnu' / 'hello.txt').read_text(), 'patched\n')

    def test_explicit_opt_in_camera_series_snapshots_clean_git_state(self):
        # Replace legacy patch with an applicable committed patch, then dirty the working tree.
        (self.cam_series / '1257-redfin-ife-pixel-path.patch').unlink()
        (self.cam_series / '0001-cam.patch').write_text(
            'diff --git a/hello.txt b/hello.txt\n'
            '--- a/hello.txt\n'
            '+++ b/hello.txt\n'
            '@@ -1 +1 @@\n'
            '-base\n'
            '+from-cam-git\n'
        )
        _git(self.cam_repo, 'add', '-A')
        _git(self.cam_repo, 'commit', '-q', '-m', 'applicable cam patch')
        # Uncommitted WIP patch in working tree must be ignored by clean git archive snapshot.
        (self.cam_series / '9999-wip-broken.patch').write_text(
            'diff --git a/nonexistent.c b/nonexistent.c\n--- a/nonexistent.c\n+++ b/nonexistent.c\n@@ -1 +1 @@\n-a\n+b\n'
        )

        r = self._run_xnu_prep(extra_env={'XNU_PRIVATE_OVERLAY': str(self.cam_series)})
        out = r.stdout + r.stderr
        self.assertIn('STOP_AT_SDK_LOCK', out, out)
        ovl_txt = (self.out / 'PRIVATE-OVERLAY.txt').read_text().strip()
        self.assertIn('cam-git:HEAD@', ovl_txt)
        self.assertIn('0001-cam.patch', ovl_txt)
        self.assertNotIn('9999-wip-broken.patch', ovl_txt)
        self.assertEqual((self.slot / 'xnu' / 'hello.txt').read_text(), 'from-cam-git\n')


if __name__ == '__main__':
    unittest.main(verbosity=2)
