"""Pytest sandbox for tools/agent/: redirect $PF27/$PF/$P and PA_LOCK_DIR away from live workspace data.

Prevents host unit tests from accidentally reading or mutating `~/ios27-redfin-data` or `/tmp/pa-locks`.
Opt out explicitly (e.g. for read-only live checks) with `REDFIN_TEST_ALLOW_LIVE_PF=1`.
"""
from __future__ import annotations

import os
import shutil
import sys
import tempfile

import pytest

_PF_KEYS = ('PF27', 'IOS27_PF', 'PF', 'P', 'REDFIN_PF_ROOT')
_GIT_HOOK_KEYS = ('GIT_DIR', 'GIT_INDEX_FILE', 'GIT_WORK_TREE', 'GIT_COMMON_DIR', 'GIT_PREFIX')
_ALL_KEYS = _PF_KEYS + ('PA_LOCK_DIR', 'REDFIN_PF_ENV_FILE') + _GIT_HOOK_KEYS
_SAVED_ENV: dict[str, str | None] = {}
_EARLY_TMPDIR: str | None = None
_OWNED_BY_THIS = False


def _allow_live_pf() -> bool:
    return os.environ.get('REDFIN_TEST_ALLOW_LIVE_PF') == '1'


def _apply_sandbox_env(pf_path: str, lock_path: str) -> None:
    for k in _PF_KEYS:
        os.environ[k] = pf_path
    os.environ['PA_LOCK_DIR'] = lock_path
    os.environ['REDFIN_PF_ENV_FILE'] = '/dev/null'
    for gk in _GIT_HOOK_KEYS:
        os.environ.pop(gk, None)
    pf_mod = sys.modules.get('pf_env')
    if pf_mod is not None and hasattr(pf_mod, '_CACHE'):
        pf_mod._CACHE = None


def pytest_configure(config: pytest.Config) -> None:
    """Isolate PF env vars before test module imports bind module-level `PF = get_pf()`."""
    global _EARLY_TMPDIR, _OWNED_BY_THIS
    if _allow_live_pf() or getattr(config, '_namios_pf_sandbox_ready', False):
        return
    config._namios_pf_sandbox_ready = True  # type: ignore[attr-defined]
    _OWNED_BY_THIS = True
    for k in _ALL_KEYS:
        _SAVED_ENV[k] = os.environ.get(k)
    _EARLY_TMPDIR = tempfile.mkdtemp(prefix='namios-pytest-pf27-')
    locks = os.path.join(_EARLY_TMPDIR, 'locks')
    os.makedirs(locks, exist_ok=True)
    _apply_sandbox_env(_EARLY_TMPDIR, locks)


def pytest_unconfigure(config: pytest.Config) -> None:
    global _EARLY_TMPDIR, _OWNED_BY_THIS
    if not _OWNED_BY_THIS:
        return
    _OWNED_BY_THIS = False
    for k, old in _SAVED_ENV.items():
        if old is None:
            os.environ.pop(k, None)
        else:
            os.environ[k] = old
    _SAVED_ENV.clear()
    if _EARLY_TMPDIR:
        shutil.rmtree(_EARLY_TMPDIR, ignore_errors=True)
        _EARLY_TMPDIR = None


@pytest.fixture(scope='session', autouse=True)
def _sandbox_pf27_session(tmp_path_factory: pytest.TempPathFactory):
    """Session-scoped isolated `$PF27` directory (keeps session-wide fixtures off live data)."""
    if _allow_live_pf():
        yield None
        return
    base = tmp_path_factory.mktemp('pf27-session')
    locks = base / 'locks'
    locks.mkdir(exist_ok=True)
    mp = pytest.MonkeyPatch()
    for k in _PF_KEYS:
        mp.setenv(k, str(base))
    mp.setenv('PA_LOCK_DIR', str(locks))
    mp.setenv('REDFIN_PF_ENV_FILE', '/dev/null')
    try:
        yield base
    finally:
        mp.undo()


@pytest.fixture(autouse=True)
def _sandbox_pf27(tmp_path_factory: pytest.TempPathFactory, monkeypatch: pytest.MonkeyPatch):
    """Per-test isolated `$PF27`, `$PF`, `$P`, and `PA_LOCK_DIR` (tests may still override via monkeypatch)."""
    if _allow_live_pf():
        yield None
        return
    pf = tmp_path_factory.mktemp('pf27')
    locks = pf / 'locks'
    locks.mkdir(exist_ok=True)
    for k in _PF_KEYS:
        monkeypatch.setenv(k, str(pf))
    monkeypatch.setenv('PA_LOCK_DIR', str(locks))
    monkeypatch.setenv('REDFIN_PF_ENV_FILE', '/dev/null')
    yield pf
