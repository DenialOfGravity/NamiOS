#!/usr/bin/env python3
"""AGT-18 host unit tests:
  1. tools/agent/localbuild/env.sh & build.sh worktree REPO_URL auto-detection
     (worktree root & subdirs, explicit REPO_URL override, unrelated git repo & outside-checkout fallback).
  2. pa27 start --host-only (tools/agent/pa & tools/agent/phonelog.py) under an active exclusive phone lease
     (host-only succeeds without disturbing the lease; plain start still refuses; --host-only + --exclusive rejected).

Runs 100% in temp sandboxes; never touches $PF, /tmp/pa-locks, or the phone.

  python3 -I tools/agent/test_agt18.py
"""
from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOCALBUILD_DIR = HERE / 'localbuild'
ENV_SH = LOCALBUILD_DIR / 'env.sh'
BUILD_SH = LOCALBUILD_DIR / 'build.sh'
PA_SCRIPT = HERE / 'pa'
PHONELOG_PY = HERE / 'phonelog.py'


def _git_env(base_env: dict[str, str] | None = None) -> dict[str, str]:
    env = dict(os.environ if base_env is None else base_env)
    env['GIT_CONFIG_GLOBAL'] = '/dev/null'
    env['GIT_CONFIG_SYSTEM'] = '/dev/null'
    return env


def _git(cwd: Path, *args: str, env: dict[str, str] | None = None) -> str:
    r = subprocess.run(
        ['git', '-C', str(cwd), *args],
        env=_git_env(env),
        capture_output=True,
        text=True,
        check=True,
    )
    return r.stdout.strip()


def _commit_file(repo: Path, rel: str, content: str, msg: str) -> str:
    p = repo / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content, encoding='utf-8')
    _git(repo, 'add', rel)
    _git(repo, '-c', 'user.name=test', '-c', 'user.email=test@local', 'commit', '-qm', msg)
    return _git(repo, 'rev-parse', 'HEAD')


class BuildShRepoUrlTests(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix='agt18-buildsh-')
        self.addCleanup(self.td.cleanup)
        self.root = Path(self.td.name).resolve()
        self.fake_home = self.root / 'home'
        self.fake_home.mkdir()
        self.main_repo = self.fake_home / 'ios27-redfin'
        self.main_repo.mkdir()
        _git(self.main_repo, 'init', '-q', '-b', 'main')
        (self.main_repo / 'xnu' / 'src').mkdir(parents=True)
        self.main_sha = _commit_file(self.main_repo, 'xnu/src/marker.txt', 'main-commit\n', 'main init')

        # Linked worktrees mirroring ~/wt27/<ID> and ~/.t3/worktrees/ios27-redfin/<name>
        self.wt27 = self.root / 'wt27' / 'AGT-18'
        self.wt27.parent.mkdir(parents=True)
        _git(self.main_repo, 'worktree', 'add', '-q', '-b', 'task/AGT-18', str(self.wt27), 'main')
        self.wt27_sha = _commit_file(self.wt27, 'xnu/src/marker.txt', 'wt27-commit\n', 'wt27 edit')

        self.wt_t3 = self.fake_home / '.t3' / 'worktrees' / 'ios27-redfin' / 't3-deadbeef'
        self.wt_t3.parent.mkdir(parents=True)
        _git(self.main_repo, 'worktree', 'add', '-q', '-b', 't3/agt-18-test', str(self.wt_t3), 'main')
        self.wt_t3_sha = _commit_file(self.wt_t3, 'xnu/src/marker.txt', 't3-commit\n', 't3 edit')

        # Repo with only tools/agent/localbuild/build.sh (no xnu/src)
        self.buildsh_only_repo = self.root / 'buildsh-only'
        self.buildsh_only_repo.mkdir()
        _git(self.buildsh_only_repo, 'init', '-q', '-b', 'main')
        _commit_file(self.buildsh_only_repo, 'tools/agent/localbuild/build.sh', '#!/bin/bash\n', 'add build.sh')

        # Unrelated git repo (neither xnu/src nor tools/agent/localbuild/build.sh)
        self.other_repo = self.root / 'other-repo'
        self.other_repo.mkdir()
        _git(self.other_repo, 'init', '-q', '-b', 'main')
        _commit_file(self.other_repo, 'README.md', 'unrelated\n', 'init')

        # Plain directory outside any git repo
        self.outside_dir = self.root / 'outside'
        self.outside_dir.mkdir()

    def _base_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items() if k not in ('REPO_URL', 'GIT_DIR', 'GIT_WORK_TREE')}
        pf = self.root / 'pf'
        br = self.root / 'br'
        env.update({
            'HOME': str(self.fake_home),
            'BR': str(br),
            'PF27': str(pf),
            'IOS27_PF': str(pf),
            'PF': str(pf),
            'P': str(pf),
            'PA_IGNORE_DISK_LOW': '1',
        })
        if extra:
            env.update(extra)
        return env

    def _resolve_env_repo_url(self, cwd: Path, repo_url: str | None = None) -> str:
        extra = {'REPO_URL': repo_url} if repo_url is not None else None
        r = subprocess.run(
            ['bash', '-euo', 'pipefail', '-c', f'. "{ENV_SH}"; printf "%s" "$REPO_URL"'],
            cwd=str(cwd),
            env=self._base_env(extra),
            capture_output=True,
            text=True,
            timeout=15,
        )
        self.assertEqual(r.returncode, 0, f'env.sh failed: stderr={r.stderr!r}')
        return r.stdout

    def test_env_sh_repo_url_detection_cases(self):
        # 1. Linked worktrees (wt27 and .t3/worktrees) -> resolve to calling worktree root
        self.assertEqual(self._resolve_env_repo_url(self.wt27), str(self.wt27))
        self.assertEqual(self._resolve_env_repo_url(self.wt_t3), str(self.wt_t3))

        # 2. Nested subdirectory inside a worktree -> resolves to calling worktree root
        nested = self.wt_t3 / 'xnu' / 'src'
        self.assertEqual(self._resolve_env_repo_url(nested), str(self.wt_t3))

        # 3. Repo identified by tools/agent/localbuild/build.sh alone -> resolves to repo root
        self.assertEqual(self._resolve_env_repo_url(self.buildsh_only_repo), str(self.buildsh_only_repo))

        # 4. Explicit REPO_URL always wins even inside a worktree
        explicit = str(self.root / 'explicit-custom-repo')
        self.assertEqual(self._resolve_env_repo_url(self.wt_t3, repo_url=explicit), explicit)

        # 5. Unrelated git repo -> falls back to $HOME/ios27-redfin
        self.assertEqual(self._resolve_env_repo_url(self.other_repo), str(self.main_repo))

        # 6. Outside any git checkout -> falls back to $HOME/ios27-redfin
        self.assertEqual(self._resolve_env_repo_url(self.outside_dir), str(self.main_repo))

    def _run_build_sh_fetch(self, cwd: Path, target: str, ref: str = 'HEAD', repo_url: str | None = None) -> tuple[str, str]:
        extra = {'REPO_URL': repo_url} if repo_url is not None else None
        r = subprocess.run(
            ['bash', str(BUILD_SH), target, ref],
            cwd=str(cwd),
            env=self._base_env(extra),
            capture_output=True,
            text=True,
            timeout=30,
        )
        # Target `noop*` has no `build_noop*` function so it exits 1 AFTER fetching, checking out, and stamping BUILD.txt
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn('cannot fetch', r.stderr, f'fetch failed: {r.stderr}')
        builds_root = self.root / 'pf' / 'builds' / target
        out_dirs = sorted(builds_root.glob('*'))
        self.assertEqual(len(out_dirs), 1, f'expected 1 build dir under {builds_root}, got {out_dirs}; stdout={r.stdout!r} stderr={r.stderr!r}')
        build_txt = (out_dirs[0] / 'BUILD.txt').read_text(encoding='utf-8')
        source_line = next((ln for ln in build_txt.splitlines() if ln.startswith('source ')), '')
        sha = source_line.split()[1] if source_line else ''
        marker = (self.root / 'br' / 'work' / target / 'repo' / 'xnu' / 'src' / 'marker.txt').read_text(encoding='utf-8').strip()
        return sha, marker

    def test_build_sh_end_to_end_worktree_explicit_and_fallback(self):
        # Inside T3 worktree with REPO_URL unset -> builds T3 worktree's HEAD (NOT main!)
        sha_wt, marker_wt = self._run_build_sh_fetch(self.wt_t3, 'noop_wt', 'HEAD')
        self.assertEqual(sha_wt, self.wt_t3_sha)
        self.assertEqual(marker_wt, 't3-commit')

        # Inside T3 worktree with explicit REPO_URL pointing to main -> honors explicit REPO_URL
        sha_exp, marker_exp = self._run_build_sh_fetch(self.wt_t3, 'noop_exp', 'HEAD', repo_url=str(self.main_repo))
        self.assertEqual(sha_exp, self.main_sha)
        self.assertEqual(marker_exp, 'main-commit')

        # Outside any checkout with REPO_URL unset -> falls back to $HOME/ios27-redfin
        sha_out, marker_out = self._run_build_sh_fetch(self.outside_dir, 'noop_out', 'HEAD')
        self.assertEqual(sha_out, self.main_sha)
        self.assertEqual(marker_out, 'main-commit')


class PaStartHostOnlyTests(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix='agt18-hostonly-')
        self.addCleanup(self.td.cleanup)
        self.root = Path(self.td.name).resolve()
        self.pf = self.root / 'pf'
        self.ldir = self.root / 'locks'
        (self.pf / 'logs').mkdir(parents=True)
        (self.pf / 'state').mkdir(parents=True)
        self.ldir.mkdir(parents=True)
        self.env = {
            k: v for k, v in os.environ.items()
            if k not in ('PA_ACTOR', 'PA_ACTOR_DEFAULT', 'PA_AGENT')
        }
        self.env.update({
            'PF27': str(self.pf),
            'IOS27_PF': str(self.pf),
            'PF': str(self.pf),
            'P': str(self.pf),
            'PA_LOCK_DIR': str(self.ldir),
            'PA_BRIDGE_LEGACY_LOCKS': '0',
            'PA_FULL': '1',
            'PA_CAP_SKIP': '1',
        })

    def _run_pa(self, *args: str, actor: str | None = None) -> subprocess.CompletedProcess[str]:
        env = dict(self.env)
        if actor is not None:
            env['PA_ACTOR'] = actor
        return subprocess.run(
            [str(PA_SCRIPT), *args],
            cwd=str(self.root),
            env=env,
            capture_output=True,
            text=True,
            timeout=20,
        )

    def _read_json(self, rel: str) -> dict:
        p = self.pf / rel
        return json.loads(p.read_text(encoding='utf-8')) if p.is_file() else {}

    def test_host_only_succeeds_under_exclusive_lease_while_plain_refuses(self):
        # 1. Session SYS-81 holds an exclusive phone lease
        r_excl = self._run_pa('start', 'SYS-81', '--no-worktree', '--agent', 'claude', '--exclusive', '--ttl', '300')
        self.assertEqual(r_excl.returncode, 0, r_excl.stdout + r_excl.stderr)
        leases_before = self._read_json('state/leases.json')
        self.assertIn('SYS-81', leases_before)
        self.assertEqual(leases_before['SYS-81']['class'], 'exclusive')
        holder_before = self._read_json('state/phone-holder.json')
        self.assertEqual(holder_before.get('task'), 'SYS-81')

        # 2. Plain `pa27 start` (without --host-only) MUST still refuse!
        r_plain = self._run_pa('start', 'AGT-18', '--no-worktree', '--agent', 'antigravity')
        self.assertEqual(r_plain.returncode, 1, r_plain.stdout + r_plain.stderr)
        self.assertIn('phone exclusively leased by SYS-81', r_plain.stdout)
        self.assertIn('--host-only', r_plain.stdout)
        self.assertNotIn('AGT-18', self._read_json('state/sessions.json'))

        # 3. `pa27 start --host-only` succeeds cleanly without disturbing SYS-81's exclusive lease!
        r_ho = self._run_pa('start', 'AGT-18', '--host-only', '--no-worktree', '--agent', 'antigravity')
        self.assertEqual(r_ho.returncode, 0, r_ho.stdout + r_ho.stderr)
        self.assertIn('session registered: AGT-18/antigravity [host-only session (no phone access)]', r_ho.stdout)

        sessions = self._read_json('state/sessions.json')
        self.assertIn('AGT-18', sessions)
        self.assertTrue(sessions['AGT-18'].get('host_only'))
        self.assertFalse(sessions['AGT-18'].get('exclusive'))
        self.assertEqual(sessions['AGT-18'].get('agent'), 'antigravity')
        self.assertIn('SYS-81', sessions)

        # Exclusive lease & phone-holder are completely untouched
        self.assertEqual(self._read_json('state/leases.json'), leases_before)
        self.assertEqual(self._read_json('state/phone-holder.json'), holder_before)

        # 4. Flag order: `--host-only` before TASK ID also works through `pa`
        r_ho2 = self._run_pa('start', '--host-only', 'AGT-19', '--no-worktree', '--agent', 'codex')
        self.assertEqual(r_ho2.returncode, 0, r_ho2.stdout + r_ho2.stderr)
        self.assertIn('AGT-19', self._read_json('state/sessions.json'))

        # 5. `pa27 holder` reports host-only tag alongside exclusive lease
        r_hold = self._run_pa('holder')
        self.assertEqual(r_hold.returncode, 0, r_hold.stdout + r_hold.stderr)
        self.assertIn('AGT-18/antigravity [host-only]', r_hold.stdout)
        self.assertIn('lease: SYS-81 class=exclusive', r_hold.stdout)

        # 6. `--host-only` + `--exclusive` is rejected and does not touch SYS-81's lease
        r_bad = self._run_pa('start', 'AGT-20', '--host-only', '--exclusive', '--no-worktree', '--agent', 'gemini')
        self.assertEqual(r_bad.returncode, 2)
        self.assertIn('--host-only cannot be combined with --exclusive', r_bad.stderr)
        self.assertEqual(self._read_json('state/leases.json'), leases_before)

        # 7. Ending the host-only session removes only AGT-18 and leaves SYS-81's exclusive lease intact
        r_end = self._run_pa('end', 'AGT-18', actor='AGT-18/antigravity')
        self.assertEqual(r_end.returncode, 0, r_end.stdout + r_end.stderr)
        self.assertNotIn('AGT-18', self._read_json('state/sessions.json'))
        self.assertIn('SYS-81', self._read_json('state/sessions.json'))
        self.assertEqual(self._read_json('state/leases.json'), leases_before)
        self.assertEqual(self._read_json('state/phone-holder.json'), holder_before)


if __name__ == '__main__':
    unittest.main(verbosity=2)
