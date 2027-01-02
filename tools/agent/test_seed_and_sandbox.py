#!/usr/bin/env python3
"""Host unit tests for Quick Wins #2 (seed_check), #5b (pytest PF27 sandbox), and #6 (record-check pruner).

Runs 100% on host in isolated temporary sandboxes; never touches live ~/ios27-redfin-data or the phone.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import stat
import subprocess
import sys
from pathlib import Path

AGENT_DIR = Path(__file__).resolve().parent
REPO_ROOT = AGENT_DIR.parent.parent
if str(AGENT_DIR) not in sys.path:
    sys.path.insert(0, str(AGENT_DIR))

from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

import palock
import pf_env
import seed_check
import track


def _git(cwd: Path, *args: str) -> str:
    r = subprocess.run(
        ['git', '-C', str(cwd), *args],
        capture_output=True,
        text=True,
        check=True,
    )
    return r.stdout.strip()


def _init_git_repo(repo: Path) -> None:
    repo.mkdir(parents=True, exist_ok=True)
    _git(repo, 'init', '-q', '-b', 'main')
    _git(repo, 'config', 'user.name', 'Test Bot')
    _git(repo, 'config', 'user.email', 'test@namios.local')
    _git(repo, 'config', 'core.hooksPath', '/dev/null')


def _make_metal_repo(repo: Path, fmt: int = 10, patch_body: bytes = b'patch-v1\n') -> tuple[str, str]:
    """Create a minimal git repo with metal/core/compiler_cache.cpp, compiler files, and mkseed.sh.

    Returns (expected_mesa_id, expected_want_key).
    """
    _init_git_repo(repo)
    (repo / 'metal' / 'core').mkdir(parents=True, exist_ok=True)
    (repo / 'metal' / 'compiler' / 'air').mkdir(parents=True, exist_ok=True)
    (repo / 'metal' / 'bench').mkdir(parents=True, exist_ok=True)

    (repo / 'metal' / 'core' / 'compiler_cache.cpp').write_text(
        f'// test\n#define HAKIOS_METAL_CACHE_FORMAT {fmt}\n',
        encoding='utf-8',
    )
    a_patch = patch_body
    b_c = b'int air_compile(void) { return 0; }\n'
    c_h = b'int air_compile(void);\n'
    meson = b"files('air.c')\n"

    (repo / 'metal' / 'compiler' / '001-ir3.patch').write_bytes(a_patch)
    (repo / 'metal' / 'compiler' / 'air' / 'air.c').write_bytes(b_c)
    (repo / 'metal' / 'compiler' / 'air' / 'air.h').write_bytes(c_h)
    (repo / 'metal' / 'compiler' / 'air' / 'meson.build').write_bytes(meson)

    # Copy the real repo's mkseed.sh so tests validate its real CLI signature
    real_mkseed = REPO_ROOT / 'metal' / 'bench' / 'mkseed.sh'
    dst_mkseed = repo / 'metal' / 'bench' / 'mkseed.sh'
    dst_mkseed.write_text(real_mkseed.read_text(encoding='utf-8'), encoding='utf-8')
    dst_mkseed.chmod(0o755)

    _git(repo, 'add', '.')
    _git(repo, 'commit', '-q', '-m', 'init metal fixture')

    h = hashlib.sha256()
    h.update(a_patch)
    h.update(b_c)
    h.update(c_h)
    h.update(meson)
    mesa_id = f'25.0.7+{h.hexdigest()[:12]}'
    want = f'hm-stage-format {fmt} mesa {mesa_id}'
    return mesa_id, want


# --------------------------------------------------------------------------- Quick Win #5b: PF27 sandbox
class TestPytestPf27Sandbox:
    def test_conftest_redirects_pf_and_locks_away_from_live_workspace(self):
        live_pf = os.path.realpath(os.path.expanduser('~/ios27-redfin-data'))
        for key in ('PF27', 'IOS27_PF', 'PF', 'P', 'REDFIN_PF_ROOT'):
            val = os.environ.get(key, '')
            assert val, f'{key} must be set by conftest sandbox'
            assert os.path.realpath(val) != live_pf, f'{key} still points to live workspace!'

        assert os.environ.get('REDFIN_PF_ENV_FILE') == '/dev/null'
        assert os.path.realpath(os.environ.get('PA_LOCK_DIR', '')) != '/tmp/pa-locks'

        # Verify pf_env and palock honor the sandbox over ~/.config/ios27-redfin/env
        assert os.path.realpath(pf_env.get_pf()) == os.path.realpath(os.environ['PF27'])
        assert os.path.realpath(pf_env.env_pf()) == os.path.realpath(os.environ['PF27'])
        assert os.path.realpath(palock.pf_dir()) == os.path.realpath(os.environ['PF'])
        assert os.path.realpath(palock.lock_dir()) == os.path.realpath(os.environ['PA_LOCK_DIR'])

    def test_explicit_monkeypatch_overrides_conftest_sandbox(self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
        custom = tmp_path / 'custom-pf'
        custom.mkdir()
        monkeypatch.setenv('PF27', str(custom))
        monkeypatch.setenv('PF', str(custom))
        assert os.path.realpath(pf_env.get_pf()) == os.path.realpath(str(custom))
        assert os.path.realpath(palock.pf_dir()) == os.path.realpath(str(custom))

    def test_tools_tests_conftest_exists_and_sandboxes(self):
        tests_conftest = REPO_ROOT / 'tools' / 'tests' / 'conftest.py'
        assert tests_conftest.is_file()
        spec = importlib.util.spec_from_file_location('tools_tests_conftest', tests_conftest)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        assert hasattr(mod, '_sandbox_pf27')
        assert hasattr(mod, 'pytest_configure')


# --------------------------------------------------------------------------- Quick Win #2: seed_check.py
class TestSeedCheck:
    def test_computes_expected_key_detects_stale_vs_fresh_and_json(self, tmp_path: Path):
        repo = tmp_path / 'repo'
        pf = tmp_path / 'pf'
        pf.mkdir()
        mesa_id, want = _make_metal_repo(repo, fmt=10)

        # Missing key -> STALE (exit 1)
        r_missing = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf), '--ref', 'HEAD'],
            capture_output=True, text=True,
        )
        assert r_missing.returncode == 1
        assert 'STALE' in r_missing.stdout
        assert 'missing' in r_missing.stdout
        assert want in r_missing.stdout
        assert 'pa27 seed-check --rebuild' in r_missing.stdout

        # Stale key -> STALE (exit 1) with exact have vs want in JSON
        (pf / 'hmetal-cache-seed.key').write_text('hm-stage-format 10 mesa 25.0.7+000000000000\n', encoding='utf-8')
        r_stale = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf), '--json'],
            capture_output=True, text=True,
        )
        assert r_stale.returncode == 1
        data = json.loads(r_stale.stdout)
        assert data['status'] == 'STALE'
        assert data['ok'] is False
        assert data['mesa_id'] == mesa_id
        assert data['want'] == want
        assert data['have'] == 'hm-stage-format 10 mesa 25.0.7+000000000000'

        # Fresh key -> OK (exit 0)
        (pf / 'hmetal-cache-seed.key').write_text(want + '\n', encoding='utf-8')
        r_ok = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf)],
            capture_output=True, text=True,
        )
        assert r_ok.returncode == 0
        assert 'OK' in r_ok.stdout
        assert want in r_ok.stdout

    def test_dry_run_prints_verified_mkseed_command(self, tmp_path: Path):
        repo = tmp_path / 'repo'
        pf = tmp_path / 'pf'
        pf.mkdir()
        _mesa_id, want = _make_metal_repo(repo, fmt=10)

        r = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf), '--rebuild', '--dry-run'],
            capture_output=True, text=True,
        )
        assert r.returncode == 0, r.stderr
        assert 'HM_SCRATCH_FOLD=1 HM_SCRATCH_PROMOTE=1 bash ' in r.stdout
        assert 'mkseed.sh compile ' in r.stdout
        assert str(pf / 'hmetal-cache-seed') in r.stdout
        assert want in r.stdout

    def test_rebuild_invokes_mkseed_and_verifies_key(self, tmp_path: Path):
        repo = tmp_path / 'repo'
        pf = tmp_path / 'pf'
        pf.mkdir()
        mesa_id, want = _make_metal_repo(repo, fmt=10)

        # Create a mock built bench/seed bundle (like metal/build.sh produces) with fake hm-seed
        seed_bundle = pf / 'builds' / 'metal-mesa' / 'main-abc1234567' / 'bench' / 'seed'
        seed_bundle.mkdir(parents=True)
        (seed_bundle / 'MESA_ID.txt').write_text(mesa_id + '\n', encoding='utf-8')
        mkseed_copy = seed_bundle / 'mkseed.sh'
        mkseed_copy.write_text((repo / 'metal' / 'bench' / 'mkseed.sh').read_text(encoding='utf-8'), encoding='utf-8')
        mkseed_copy.chmod(0o755)

        fake_hm_seed = seed_bundle / 'hm-seed'
        fake_hm_seed.write_text(
            '#!/bin/sh\n'
            'set -eu\n'
            'if [ "$1" = "build" ]; then\n'
            '  [ "${HM_SCRATCH_FOLD:-}" = "1" ] || { echo "missing HM_SCRATCH_FOLD=1"; exit 9; }\n'
            '  [ "${HM_SCRATCH_PROMOTE:-}" = "1" ] || { echo "missing HM_SCRATCH_PROMOTE=1"; exit 9; }\n'
            '  SEED="$3"\n'
            '  mkdir -p "$SEED"\n'
            '  printf "stage-bytes" > "$SEED/test.stage"\n'
            f'  echo \'hm-seed: key "{want}" compiled 1 stages\'\n'
            'elif [ "$1" = "pack" ]; then\n'
            '  printf "pack-bytes" > "$2/cache-seed.pack"\n'
            'fi\n',
            encoding='utf-8',
        )
        fake_hm_seed.chmod(fake_hm_seed.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

        # Create a pulled cache dir with src/ and bc/
        cache_dir = pf / 'scratch-test' / 'cache'
        (cache_dir / 'src').mkdir(parents=True)
        (cache_dir / 'bc').mkdir(parents=True)

        # Run --rebuild and verify key + tgz + exit 0
        r = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf), '--rebuild'],
            capture_output=True, text=True,
        )
        assert r.returncode == 0, r.stdout + r.stderr
        assert f'OK (rebuilt: {want})' in r.stdout
        assert (pf / 'hmetal-cache-seed.key').read_text(encoding='utf-8').strip() == want
        assert (pf / 'hmetal-cache-seed.tgz').is_file()

    def test_rebuild_fails_cleanly_when_prereqs_missing(self, tmp_path: Path):
        repo = tmp_path / 'repo'
        pf = tmp_path / 'pf'
        pf.mkdir()
        _make_metal_repo(repo, fmt=10)

        r = subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'seed_check.py'),
             '--repo', str(repo), '--pf', str(pf), '--rebuild'],
            capture_output=True, text=True,
        )
        assert r.returncode == 2
        assert 'missing prerequisites' in r.stderr

    def test_track_check_hmetal_seed_key_reuses_seed_check(self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
        repo = tmp_path / 'repo'
        pf = tmp_path / 'pf'
        pf.mkdir()
        _mesa_id, want = _make_metal_repo(repo, fmt=10)

        monkeypatch.setattr(track, 'REPO', str(repo))
        monkeypatch.setattr(track, 'PF', str(pf))

        warn = track.check_hmetal_seed_key('HEAD')
        assert warn is not None
        assert 'pa27 seed-check --rebuild' in warn
        assert want in warn

        (pf / 'hmetal-cache-seed.key').write_text(want + '\n', encoding='utf-8')
        assert track.check_hmetal_seed_key('HEAD') is None


# --------------------------------------------------------------------------- Quick Win #6: record-check.py
def _make_record_check_sandbox(tmp_path: Path) -> tuple[Path, Path, Path]:
    """Create a sandbox repo + $PF27/lab with done, active, and unknown task overrides."""
    repo = tmp_path / 'repo'
    _init_git_repo(repo)
    (repo / 'README.md').write_text('test\n', encoding='utf-8')
    _git(repo, 'add', '.')
    _git(repo, 'commit', '-q', '-m', 'init')

    pf = tmp_path / 'pf'
    lab = pf / 'lab'
    _init_git_repo(lab)
    (lab / 'tasks').mkdir(parents=True, exist_ok=True)
    (lab / 'state').mkdir(parents=True, exist_ok=True)

    (lab / 'tasks' / 'DONE-01.md').write_text(
        '# DONE-01: Finished A\n\n| | |\n|---|---|\n| State | done |\n| Owner | DONE-01/agent |\n',
        encoding='utf-8',
    )
    (lab / 'tasks' / 'DONE-02.md').write_text(
        '# DONE-02: Finished B\n\n| | |\n|---|---|\n| State | done |\n| Owner | DONE-02/agent |\n',
        encoding='utf-8',
    )
    (lab / 'tasks' / 'ACT-01.md').write_text(
        '# ACT-01: Active work\n\n| | |\n|---|---|\n| State | doing |\n| Owner | ACT-01/agent |\n',
        encoding='utf-8',
    )
    (lab / 'tasks' / 'PAU-01.md').write_text(
        '# PAU-01: Paused work\n\n| | |\n|---|---|\n| State | paused |\n| Owner | PAU-01/agent |\n',
        encoding='utf-8',
    )

    manifest = (
        '[sysctl]\n'
        '"nami.display.fb_hz" = 90\n\n'
        '[[file]]\n'
        'path = "/var/local/bin/kept"\n'
        'sha256 = "' + ('a' * 64) + '"\n'
    )
    (lab / 'state' / 'redfin.toml').write_text(manifest, encoding='utf-8')
    _git(lab, 'add', '.')
    _git(lab, 'commit', '-q', '-m', 'lab init')

    overrides = {
        # DONE-01: 1 promoted file (prunable by --prune-done) + 1 unlisted scratch file
        'file:/var/local/bin/kept': {
            'value': 'a' * 64, 'actor': 'DONE-01/agent', 'at': '2026-12-26T10:00Z',
        },
        'file:/var/local/scratch/done01-probe': {
            'value': 'b' * 64, 'actor': 'DONE-01/agent', 'at': '2026-12-26T10:05Z',
        },
        # DONE-02: 1 unlisted scratch file + 1 promoted sysctl
        'file:/var/local/scratch/done02-tmp': {
            'value': 'c' * 64, 'actor': 'DONE-02/agent', 'at': '2026-12-27T10:00Z',
        },
        'nami.display.fb_hz': {
            'value': '90', 'actor': 'DONE-02/agent', 'at': '2026-12-27T10:01Z',
        },
        # ACT-01 (doing): MUST NEVER BE TOUCHED
        'file:/var/local/bin/wip-active': {
            'value': 'd' * 64, 'actor': 'ACT-01/agent', 'at': '2026-12-28T10:00Z',
        },
        # PAU-01 (paused): MUST NEVER BE TOUCHED
        'file:/var/local/bin/wip-paused': {
            'value': 'e' * 64, 'actor': 'PAU-01/agent', 'at': '2026-12-28T10:00Z',
        },
        # Unknown actor: MUST NEVER BE TOUCHED
        'file:/var/local/bin/misc-unknown': {
            'value': 'f' * 64, 'actor': 'STAGED/agent', 'at': '2026-12-28T10:00Z',
        },
    }
    ov_path = pf / 'state' / 'temp-overrides.json'
    ov_path.parent.mkdir(parents=True, exist_ok=True)
    ov_path.write_text(json.dumps(overrides, indent=1), encoding='utf-8')
    return repo, pf, ov_path


class TestRecordCheckPruner:
    def _run(self, repo: Path, pf: Path, *args: str) -> subprocess.CompletedProcess:
        env = {
            **os.environ,
            'REPO': str(repo),
            'REPO_MAIN': str(repo),
            'PF27': str(pf),
            'IOS27_PF': str(pf),
            'PF': str(pf),
            'P': str(pf),
        }
        return subprocess.run(
            [sys.executable, '-I', str(AGENT_DIR / 'record-check.py'), *args],
            capture_output=True, text=True, env=env,
        )

    def test_prune_done_dry_run_does_not_modify_file(self, tmp_path: Path):
        repo, pf, ov_path = _make_record_check_sandbox(tmp_path)
        before_raw = ov_path.read_text(encoding='utf-8')

        r = self._run(repo, pf, '--prune-done', '--dry-run')
        assert r.returncode == 1  # still has unlisted done entries
        assert 'dry-run: would prune 2 entry/entries, keep 5 entry/entries' in r.stdout
        assert 'WOULD PRUNE [DONE-01] (promoted): file:/var/local/bin/kept' in r.stdout
        assert 'WOULD PRUNE [DONE-02] (promoted): nami.display.fb_hz' in r.stdout
        assert 'ACT-01' in r.stdout
        assert ov_path.read_text(encoding='utf-8') == before_raw

    def test_group_by_task_prints_done_active_and_unknown_buckets(self, tmp_path: Path):
        repo, pf, _ov_path = _make_record_check_sandbox(tmp_path)

        r = self._run(repo, pf, '--group-by-task')
        assert r.returncode == 1
        out = r.stdout
        assert 'DONE-01' in out and 'done' in out
        assert 'DONE-02' in out
        assert 'ACT-01' in out and 'doing' in out and 'active' in out
        assert 'PAU-01' in out and 'paused' in out
        assert 'STAGED' in out and 'unknown' in out
        assert 'Totals: 7 entries across 5 task(s)' in out

    def test_prune_tasks_surgically_prunes_done_and_refuses_active(self, tmp_path: Path):
        repo, pf, ov_path = _make_record_check_sandbox(tmp_path)

        # Dry-run with one done task + one active task: refuses active, previews done, writes nothing
        before = json.loads(ov_path.read_text(encoding='utf-8'))
        r_dry = self._run(repo, pf, '--prune-tasks', 'DONE-01,ACT-01', '--dry-run')
        assert r_dry.returncode == 1
        assert 'refusing to prune task ACT-01 (state=doing' in r_dry.stderr
        assert 'WOULD PRUNE [DONE-01]' in r_dry.stdout
        assert 'WOULD PRUNE [ACT-01]' not in r_dry.stdout
        assert json.loads(ov_path.read_text(encoding='utf-8')) == before

        # Real surgical prune of DONE-01 + PAU-01 + STAGED: removes ONLY DONE-01, refuses PAU-01 & STAGED
        r_mix = self._run(repo, pf, '--prune-tasks', 'DONE-01,PAU-01,STAGED')
        assert r_mix.returncode == 1
        assert 'refusing to prune task PAU-01 (state=paused' in r_mix.stderr
        assert 'refusing to prune task STAGED (state=unknown' in r_mix.stderr
        after1 = json.loads(ov_path.read_text(encoding='utf-8'))
        assert 'file:/var/local/bin/kept' not in after1
        assert 'file:/var/local/scratch/done01-probe' not in after1
        assert 'file:/var/local/scratch/done02-tmp' in after1
        assert 'file:/var/local/bin/wip-active' in after1
        assert 'file:/var/local/bin/wip-paused' in after1
        assert 'file:/var/local/bin/misc-unknown' in after1

        # Surgical prune of DONE-02: removes remaining DONE-02 entries, exits 0 (no behind done entries left!),
        # and still leaves ACT-01, PAU-01, STAGED completely intact!
        r_done2 = self._run(repo, pf, '--prune-tasks', 'DONE-02')
        assert r_done2.returncode == 0, r_done2.stdout + r_done2.stderr
        after2 = json.loads(ov_path.read_text(encoding='utf-8'))
        assert set(after2.keys()) == {
            'file:/var/local/bin/wip-active',
            'file:/var/local/bin/wip-paused',
            'file:/var/local/bin/misc-unknown',
        }


if __name__ == '__main__':
    sys.exit(run_module(globals()))
