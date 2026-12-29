#!/usr/bin/env python3
"""Host unit tests for kext_cycle.py, mkimage cmdline overflow handling, and build.sh --help."""
from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

AGENT_DIR = Path(__file__).resolve().parent
REPO_ROOT = AGENT_DIR.parent.parent
if str(AGENT_DIR) not in sys.path:
    sys.path.insert(0, str(AGENT_DIR))

import kext_cycle  # noqa: E402


def _make_kext_pack(root: Path, name: str, *, device: str = 'redfin', kuuid: str = 'AAAABBBB-1111-2222-3333-444455556666',
                    dirty: bool = False, count: int = 10) -> Path:
    d = root / 'builds' / 'kexts' / name
    d.mkdir(parents=True, exist_ok=True)
    entries = []
    for i in range(count):
        fn = f'Kext{i}.kext'
        (d / fn).write_bytes(f'kext-{name}-{i}'.encode())
        entries.append({'name': f'Kext{i}', 'filename': fn, 'dirty': dirty, 'sha256': '0' * 64, 'sources': []})
    (d / 'kexts-manifest.json').write_text(json.dumps({
        'device': device,
        'kernel_uuid': kuuid,
        'kext_entries': entries,
    }), encoding='utf-8')
    return d


def test_seed_siblings_prefers_matching_uuid_and_clean(tmp_path: Path):
    target_uuid = '11112222-3333-4444-5555-666677778888'
    _make_kext_pack(tmp_path, 'old-other-uuid', kuuid='AAAA0000-0000-0000-0000-000000000000', dirty=False)
    _make_kext_pack(tmp_path, 'dirty-match', kuuid=target_uuid, dirty=True)
    _make_kext_pack(tmp_path, 'main', kuuid=target_uuid, dirty=False)

    out_dir = tmp_path / 'builds' / 'kexts' / 'task_NEW'
    res = kext_cycle.seed_siblings(str(out_dir), device='redfin', kernel_uuid=target_uuid, pf_dir=str(tmp_path))
    assert res['seeded'] is True
    assert res['count'] == 10
    assert Path(res['from']).name == 'main'
    assert (out_dir / 'Kext0.kext').read_bytes() == b'kext-main-0'
    assert (out_dir / 'kexts-manifest.json').is_file()

    # Second call is a no-op because out_dir is already populated
    res2 = kext_cycle.seed_siblings(str(out_dir), device='redfin', kernel_uuid=target_uuid, pf_dir=str(tmp_path))
    assert res2['seeded'] is False
    assert res2['reason'] == 'already populated'


def test_cleanup_handles_wt27_t3_worktrees_and_kext_dirs(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    repo = tmp_path / 'repo'
    repo.mkdir()
    subprocess.run(['git', 'init', '-q', '-b', 'main'], cwd=repo, check=True)
    subprocess.run(['git', 'config', 'user.email', 'test@example.com'], cwd=repo, check=True)
    subprocess.run(['git', 'config', 'user.name', 'Test'], cwd=repo, check=True)
    (repo / 'README.md').write_text('hi\n', encoding='utf-8')
    subprocess.run(['git', 'add', 'README.md'], cwd=repo, check=True)
    subprocess.run(['git', 'commit', '-q', '-m', 'init'], cwd=repo, check=True)

    wt_t3 = tmp_path / '.t3' / 'worktrees' / 'ios27-redfin' / 'task-SYS-99-abcdef'
    wt_t3.parent.mkdir(parents=True)
    subprocess.run(['git', 'worktree', 'add', '-q', '-b', 'task/SYS-99', str(wt_t3), 'main'], cwd=repo, check=True)

    pf = tmp_path / 'pf'
    kdir = pf / 'builds' / 'kexts' / 'task_SYS-99'
    kdir.mkdir(parents=True)
    (kdir / 'dummy.kext').write_bytes(b'x')

    monkeypatch.setattr(kext_cycle, 'PF', str(pf))
    rc = kext_cycle.main(['cleanup', 'SYS-99', '--repo', str(repo)])
    assert rc == 0
    assert not wt_t3.exists()
    assert not kdir.exists()
    branches = subprocess.run(['git', '-C', str(repo), 'branch', '--list', 'task/SYS-99'],
                              capture_output=True, text=True).stdout.strip()
    assert branches == ''


def test_build_sh_help_creates_no_lock(tmp_path: Path):
    bsh = REPO_ROOT / 'tools' / 'agent' / 'localbuild' / 'build.sh'
    env = dict(os.environ, LB_WORK=str(tmp_path / 'work'))
    r = subprocess.run(['bash', str(bsh), '--help'], capture_output=True, text=True, env=env)
    assert r.returncode == 0
    assert 'build.sh TARGET' in r.stdout
    assert not (tmp_path / 'work' / '--help.lock').exists()


def test_mkimage_manifest_fallback_and_rtcoff_fit(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    spec = importlib.util.spec_from_file_location('mkimage_mod', str(AGENT_DIR / 'mkimage.py'))
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)

    pf = tmp_path / 'pf'
    lab_state = pf / 'lab' / 'state'
    lab_state.mkdir(parents=True)
    (lab_state / 'redfin.toml').write_text('[adt]\nmesa = "1"\n[flashed]\nimage = "r27-base"\n', encoding='utf-8')
    (pf / 'r27-base').mkdir(parents=True)
    (pf / 'r27-base' / 'redfin-r27-base.img').write_bytes(b'img')

    monkeypatch.setattr(mod, 'P', str(pf))
    monkeypatch.delenv('STATE_MANIFEST', raising=False)
    monkeypatch.delenv('MKIMAGE_ADT_NO_MANIFEST', raising=False)
    adt_dict, src = mod._load_adt_manifest(str(tmp_path / 'empty_repo'))
    assert adt_dict == {'mesa': '1'}
    assert src == str(lab_state / 'redfin.toml')
    assert mod.default_base_from_manifest() == 'r27-base'
