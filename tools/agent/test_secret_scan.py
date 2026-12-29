#!/usr/bin/env python3
"""AGT-11: unit tests for tools/agent/secret-scan.py (staged index blobs, >2 MB files, binaries, Apple artifacts)."""
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest

SCANNER_PATH = os.path.join(os.path.dirname(os.path.realpath(__file__)), 'secret-scan.py')


def _load_scanner():
    spec = importlib.util.spec_from_file_location('secret_scan', SCANNER_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


SC = _load_scanner()

# Build synthetic secret tokens at runtime so this test file itself stays secret-scan clean.
FAKE_EMAIL = 'test.user' + '@' + 'gmail' + '.com'
FAKE_TOKEN = 'ghp_' + 'A1b2C3d4E5' * 4
FAKE_KEY_HDR = '-----BEGIN ' + 'RSA PRIVATE KEY-----'


class SecretScanTest(unittest.TestCase):
    def _init_repo(self, tmp):
        repo = os.path.join(tmp, 'repo')
        os.makedirs(repo)
        self._git(repo, 'init', '-q', '-b', 'main')
        return repo

    def _git(self, repo, *args):
        return subprocess.run(
            ['git', '-C', repo, '-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'core.hooksPath=/dev/null', *args],
            check=True,
            capture_output=True,
            text=True,
        )

    def test_staged_scans_index_blob_not_worktree(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._init_repo(tmp)
            p = os.path.join(repo, 'notes.txt')
            # Stage a secret in the index, then overwrite the working tree with clean text.
            with open(p, 'w') as fh:
                fh.write(f'leaked={FAKE_TOKEN}\n')
            self._git(repo, 'add', 'notes.txt')
            with open(p, 'w') as fh:
                fh.write('completely clean worktree\n')

            hits = SC.scan_staged(root=repo)
            self.assertTrue(any('[cloud-token]' in h and 'notes.txt' in h for h in hits), hits)

            # And via CLI --staged --root
            res = subprocess.run([sys.executable, SCANNER_PATH, '--staged', '--root', repo],
                                 capture_output=True, text=True)
            self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
            self.assertIn('[cloud-token]', res.stdout)

    def test_staged_ignores_unstaged_worktree_secret(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._init_repo(tmp)
            p = os.path.join(repo, 'notes.txt')
            with open(p, 'w') as fh:
                fh.write('clean staged version\n')
            self._git(repo, 'add', 'notes.txt')
            with open(p, 'w') as fh:
                fh.write(f'unstaged={FAKE_EMAIL}\n')

            hits = SC.scan_staged(root=repo)
            self.assertEqual(hits, [])

    def test_large_file_beyond_2mb_is_not_truncated(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = os.path.join(tmp, 'large.log')
            with open(p, 'wb') as fh:
                fh.write(b'x' * (2_500_000) + b'\n')
                fh.write((FAKE_EMAIL + '\n').encode('ascii'))
            hits = SC.scan_paths([p], root=tmp)
            self.assertTrue(any('[personal-email]' in h for h in hits), hits)

    def test_binary_with_nuls_is_scanned(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = os.path.join(tmp, 'blob.bin')
            with open(p, 'wb') as fh:
                fh.write(b'bplist00\x00\x01\x02\x00' + FAKE_KEY_HDR.encode('ascii') + b'\x00\xff')
            hits = SC.scan_paths([p], root=tmp)
            self.assertTrue(any('[private-key]' in h for h in hits), hits)

    def test_nami_xnu_paths_are_scanned(self):
        self.assertFalse(SC._skip_content('xnu/src/bsd/dev/nami/core/nami_kpi.c'))
        self.assertFalse(SC._skip_content('xnu/src/bsd/dev/nami/qcom/nami_usb.c'))
        self.assertTrue(SC._skip_content('xnu/src/bsd/kern/kern_exec.c'))

    def test_forbidden_apple_artifacts(self):
        must_block = [
            'iPhone12,3_27.3_24C69_Restore.ipsw',
            'blobs/058-12345.dmg',
            'blobs/058-12345.dmg.aea',
            'cache/dyld_shared_cache_arm64e',
            'cache/dyld_shared_cache_arm64e.01',
            'boot/kernelcache.release.iphone12b',
            'kernelcache',
            'dumps/com.apple.MobileGestalt.plist',
            'dumps/MobileGestalt.cache',
            'MobileGestaltCache',
        ]
        for path in must_block:
            self.assertIsNotNone(SC.FORBIDDEN_PATH_RE.search(path), f'should block {path}')

        must_allow = [
            'xnu/src/tests/vm_kern_count_wired_kernelcache.c',
            'xnu/src/osfmk/kdp/output_stages/out_aea.c',
            'xnu/src/bsd/sys/_types/_graftdmg_un.h',
            'docs/mobilegestalt-notes.md',
        ]
        for path in must_allow:
            self.assertIsNone(SC.FORBIDDEN_PATH_RE.search(path), f'should allow {path}')


if __name__ == '__main__':
    unittest.main()
