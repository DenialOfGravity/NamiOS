#!/usr/bin/env python3
"""Host unit tests for kext_cycle.py, mkimage cmdline overflow handling, and build.sh --help."""
from __future__ import annotations

import importlib.util
import json
import os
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


class _FakeStatVfs:
    def __init__(self, free_gb: float, frsize: int = 4096):
        self.f_frsize = frsize
        self.f_bavail = int((free_gb * (1024 ** 3)) // frsize)


def _load_mkimage_module():
    spec = importlib.util.spec_from_file_location('mkimage_qw3', str(AGENT_DIR / 'mkimage.py'))
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def test_mkimage_disk_space_gate(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]):
    mod = _load_mkimage_module()
    monkeypatch.delenv('PA_IGNORE_DISK_LOW', raising=False)
    monkeypatch.delenv('PA_DISK_WARN_GB', raising=False)
    monkeypatch.delenv('PA_DISK_MIN_GB', raising=False)
    monkeypatch.setenv('PA_HOST_DISK_PATH', str(tmp_path))

    # Healthy free space -> ok, no warning
    monkeypatch.setattr(os, 'statvfs', lambda _p: _FakeStatVfs(50.0))
    status, free_gb = mod.check_host_disk_space()
    assert status == 'ok'
    assert free_gb is not None and free_gb >= 49.0
    captured = capsys.readouterr()
    assert captured.err == ''

    # Between min (12) and warn (30) -> warn on stderr, do not exit
    monkeypatch.setattr(os, 'statvfs', lambda _p: _FakeStatVfs(20.0))
    status, free_gb = mod.check_host_disk_space()
    assert status == 'warn'
    assert free_gb is not None and 19.0 <= free_gb <= 21.0
    captured = capsys.readouterr()
    assert 'WARNING: low host disk space' in captured.err

    # Below min (12) -> die (SystemExit 1) with actionable message
    monkeypatch.setattr(os, 'statvfs', lambda _p: _FakeStatVfs(8.0))
    with pytest.raises(SystemExit) as exc:
        mod.check_host_disk_space()
    assert exc.value.code == 1
    captured = capsys.readouterr()
    assert 'REFUSED: low host disk space' in captured.out
    assert 'pa27 cleanup <ID> --prune-builds' in captured.out

    # PA_IGNORE_DISK_LOW=1 skips the gate even when critically low
    monkeypatch.setenv('PA_IGNORE_DISK_LOW', '1')
    status, free_gb = mod.check_host_disk_space()
    assert status == 'skipped'
    assert free_gb is None


def test_build_sh_disk_space_gate(tmp_path: Path):
    bsh = REPO_ROOT / 'tools' / 'agent' / 'localbuild' / 'build.sh'
    base_env = {
        k: v for k, v in os.environ.items()
        if k not in ('PA_IGNORE_DISK_LOW', 'PA_HOST_DISK_PATH', 'PA_DISK_WARN_GB', 'PA_DISK_MIN_GB')
    }
    base_env.update({
        'BR': str(tmp_path / 'br'),
        'P': str(tmp_path / 'pf'),
        'PF': str(tmp_path / 'pf'),
        'REPO_URL': str(tmp_path / 'no-such-repo'),
        'PA_HOST_DISK_PATH': str(tmp_path),
    })

    # 1) Refusal when free space < PA_DISK_MIN_GB (must exit 1 BEFORE creating build work dir)
    env_refuse = dict(base_env, PA_DISK_MIN_GB='999999999', PA_DISK_WARN_GB='999999999')
    r = subprocess.run(['bash', str(bsh), 'dummy', 'main'], capture_output=True, text=True, env=env_refuse)
    assert r.returncode == 1
    assert 'low host disk space' in r.stderr
    assert 'pa27 cleanup <ID> --prune-builds' in r.stderr
    assert not (tmp_path / 'br' / 'work' / 'dummy').exists()

    # 2) Warning when free space < PA_DISK_WARN_GB and >= PA_DISK_MIN_GB (warns and proceeds past gate)
    env_warn = dict(base_env, PA_DISK_MIN_GB='0', PA_DISK_WARN_GB='999999999')
    r = subprocess.run(['bash', str(bsh), 'dummy', 'main'], capture_output=True, text=True, env=env_warn)
    assert 'WARNING: low host disk space' in r.stderr
    assert 'cannot fetch' in r.stderr

    # 3) PA_IGNORE_DISK_LOW=1 skips the gate completely (no disk warning/refusal)
    env_ignore = dict(base_env, PA_IGNORE_DISK_LOW='1', PA_DISK_MIN_GB='999999999', PA_DISK_WARN_GB='999999999')
    r = subprocess.run(['bash', str(bsh), 'dummy', 'main'], capture_output=True, text=True, env=env_ignore)
    assert 'low host disk space' not in r.stderr
    assert 'cannot fetch' in r.stderr


def test_kext_cycle_disk_space_gate(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]):
    monkeypatch.delenv('PA_IGNORE_DISK_LOW', raising=False)
    monkeypatch.delenv('PA_DISK_WARN_GB', raising=False)
    monkeypatch.delenv('PA_DISK_MIN_GB', raising=False)
    monkeypatch.setenv('PA_HOST_DISK_PATH', str(tmp_path))

    # Warning threshold (< 30 GB, >= 12 GB)
    monkeypatch.setattr(os, 'statvfs', lambda _p: _FakeStatVfs(20.0))
    status, _ = kext_cycle.check_host_disk_space()
    assert status == 'warn'
    assert 'WARNING: low host disk space' in capsys.readouterr().err

    # Refusal threshold (< 12 GB) causes `pa27 kext-cycle` to refuse immediately with rc=1
    monkeypatch.setattr(os, 'statvfs', lambda _p: _FakeStatVfs(5.0))
    rc = kext_cycle.main(['QcomSoC', '--no-reboot'])
    assert rc == 1
    assert 'REFUSED: low host disk space' in capsys.readouterr().err

    # Override skips the check
    monkeypatch.setenv('PA_IGNORE_DISK_LOW', '1')
    status, _ = kext_cycle.check_host_disk_space()
    assert status == 'skipped'


def _make_macho_with_uuid(uuid_hex: str) -> bytes:
    """Minimal 64-bit Mach-O header + LC_UUID load command for UUID protection tests."""
    import struct
    raw_uuid = bytes.fromhex(uuid_hex.replace('-', ''))
    assert len(raw_uuid) == 16
    lc_uuid = struct.pack('<II', 0x1B, 24) + raw_uuid
    hdr = struct.pack('<IIIIIIII', 0xFEEDFACF, 0x0100000C, 0, 2, 1, len(lc_uuid), 0, 0)
    return hdr + lc_uuid


def test_cleanup_prune_builds_skips_booted_and_flashed(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]):
    repo = tmp_path / 'repo'
    repo.mkdir()
    subprocess.run(['git', 'init', '-q', '-b', 'main'], cwd=repo, check=True)

    pf = tmp_path / 'pf'
    xnu_builds = pf / 'builds' / 'xnu'
    state_dir = pf / 'state'
    state_dir.mkdir(parents=True)

    superseded = xnu_builds / 'task_SYS-88-1111111111-nodrivers'
    booted_dir = xnu_builds / 'task_SYS-88-2222222222-nodrivers'
    flashed_dir = xnu_builds / 'task_SYS-88-3333333333'
    uuid_dir = xnu_builds / 'task_SYS-88-4444444444-nodrivers'
    other_task = xnu_builds / 'task_SYS-880-5555555555'
    for d in (superseded, booted_dir, flashed_dir, uuid_dir, other_task):
        d.mkdir(parents=True)
        (d / 'BUILD.txt').write_text('result ok\n', encoding='utf-8')

    # Write a kernel Mach-O with matching UUID into uuid_dir (even without a README pointing to it)
    protected_uuid = '11223344-5566-7788-99AA-BBCCDDEEFF00'
    (uuid_dir / 'kernel.development.nami').write_bytes(_make_macho_with_uuid(protected_uuid))

    # Create booted and flashed images referencing booted_dir and flashed_dir in their README.txt
    (pf / 'r27-booted').mkdir(parents=True)
    (pf / 'r27-booted' / 'README.txt').write_text(
        'kernel         builds/xnu/task_SYS-88-2222222222-nodrivers/kernel.development.nami  sha256 abc\n',
        encoding='utf-8',
    )
    (pf / 'r27-flashed').mkdir(parents=True)
    (pf / 'r27-flashed' / 'README.txt').write_text(
        'kernel         builds/xnu/task_SYS-88-3333333333/kernel.development.nami  sha256 def\n',
        encoding='utf-8',
    )
    (state_dir / 'booted.json').write_text(json.dumps({
        'image': 'r27-booted',
        'uuid': protected_uuid,
    }), encoding='utf-8')
    (state_dir / 'flashed-boot.json').write_text(json.dumps({
        'image': 'r27-flashed',
    }), encoding='utf-8')

    monkeypatch.setattr(kext_cycle, 'PF', str(pf))

    # 1) Without --prune-builds: no xnu build dir is touched
    assert kext_cycle.main(['cleanup', 'SYS-88', '--repo', str(repo)]) == 0
    assert superseded.is_dir()

    # 2) With --prune-builds --dry-run: reports deletions and protections without removing anything
    capsys.readouterr()
    assert kext_cycle.main(['cleanup', 'SYS-88', '--repo', str(repo), '--prune-builds', '--dry-run']) == 0
    out = capsys.readouterr().out
    assert 'task_SYS-88-1111111111-nodrivers' in out
    assert 'keeping protected kernel build dir' in out
    assert superseded.is_dir()

    # 3) With --prune-builds: deletes ONLY superseded; keeps booted, flashed, UUID-matched, and SYS-880
    assert kext_cycle.main(['cleanup', 'SYS-88', '--repo', str(repo), '--prune-builds']) == 0
    assert not superseded.exists()
    assert booted_dir.is_dir()
    assert flashed_dir.is_dir()
    assert uuid_dir.is_dir()
    assert other_task.is_dir()


if __name__ == '__main__':
    sys.exit(run_module(globals()))
