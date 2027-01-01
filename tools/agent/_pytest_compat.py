#!/usr/bin/env python3
"""Minimal stdlib pytest fallback for tools/agent/test_*.py (AGT-15).

Allows pytest-style tests under tools/agent/ to run both under `pytest` (when installed)
and directly via `python3 -I tools/agent/test_*.py` (used by `tools/hooks/agent-check.py`)
on hosts without `pytest`, while maintaining the same `$PF27` / `PA_LOCK_DIR` sandbox as
`tools/agent/conftest.py`.
"""
from __future__ import annotations

import atexit
import inspect
import io
import os
import re
import shutil
import sys
import tempfile
import traceback
import types
from collections import namedtuple
from contextlib import contextmanager
from pathlib import Path
from typing import Any

_PF_KEYS = ('PF27', 'IOS27_PF', 'PF', 'P', 'REDFIN_PF_ROOT')
_GIT_HOOK_KEYS = ('GIT_DIR', 'GIT_INDEX_FILE', 'GIT_WORK_TREE', 'GIT_COMMON_DIR', 'GIT_PREFIX')
_ALL_KEYS = _PF_KEYS + ('PA_LOCK_DIR', 'REDFIN_PF_ENV_FILE') + _GIT_HOOK_KEYS

CaptureResult = namedtuple('CaptureResult', ['out', 'err'])
_NOTSET = object()


class _SkipTest(Exception):
    pass


class _ExcInfo:
    def __init__(self) -> None:
        self.value: BaseException | None = None
        self.type: type[BaseException] | None = None


class MonkeyPatch:
    """Subset of pytest.MonkeyPatch (setenv, delenv, setattr, delattr, setitem, delitem, chdir, undo)."""

    def __init__(self) -> None:
        self._undo: list[Any] = []

    def setenv(self, name: str, value: str, prepend: str | None = None) -> None:
        old = os.environ.get(name, _NOTSET)
        self._undo.append(('env', name, old))
        if prepend and name in os.environ:
            value = value + prepend + os.environ[name]
        os.environ[name] = str(value)
        if name in _PF_KEYS or name == 'REDFIN_PF_ENV_FILE':
            pf_mod = sys.modules.get('pf_env')
            if pf_mod is not None and hasattr(pf_mod, '_CACHE'):
                pf_mod._CACHE = None

    def delenv(self, name: str, raising: bool = True) -> None:
        old = os.environ.get(name, _NOTSET)
        if old is _NOTSET:
            if raising:
                raise KeyError(name)
            return
        self._undo.append(('env', name, old))
        os.environ.pop(name, None)
        if name in _PF_KEYS or name == 'REDFIN_PF_ENV_FILE':
            pf_mod = sys.modules.get('pf_env')
            if pf_mod is not None and hasattr(pf_mod, '_CACHE'):
                pf_mod._CACHE = None

    def setattr(self, target: Any, name: Any, value: Any = _NOTSET, raising: bool = True) -> None:
        if value is _NOTSET:
            if not isinstance(target, str):
                raise TypeError('use setattr(target, name, value) or setattr("dotted.path", value)')
            dotted, value = target, name
            mod_name, attr_name = dotted.rsplit('.', 1)
            target = __import__(mod_name, fromlist=[attr_name])
            name = attr_name
        old = getattr(target, name, _NOTSET)
        if old is _NOTSET and raising:
            raise AttributeError(f'{target!r} has no attribute {name!r}')
        self._undo.append(('attr', target, name, old))
        setattr(target, name, value)

    def delattr(self, target: Any, name: str, raising: bool = True) -> None:
        old = getattr(target, name, _NOTSET)
        if old is _NOTSET:
            if raising:
                raise AttributeError(f'{target!r} has no attribute {name!r}')
            return
        self._undo.append(('attr', target, name, old))
        delattr(target, name)

    def setitem(self, dic: Any, name: Any, value: Any) -> None:
        old = dic[name] if name in dic else _NOTSET
        self._undo.append(('item', dic, name, old))
        dic[name] = value

    def delitem(self, dic: Any, name: Any, raising: bool = True) -> None:
        if name not in dic:
            if raising:
                raise KeyError(name)
            return
        self._undo.append(('item', dic, name, dic[name]))
        del dic[name]

    def chdir(self, path: str | os.PathLike[str]) -> None:
        old = os.getcwd()
        self._undo.append(('chdir', old))
        os.chdir(path)

    def undo(self) -> None:
        while self._undo:
            entry = self._undo.pop()
            kind = entry[0]
            if kind == 'env':
                _, name, old = entry
                if old is _NOTSET:
                    os.environ.pop(name, None)
                else:
                    os.environ[name] = old
                if name in _PF_KEYS or name == 'REDFIN_PF_ENV_FILE':
                    pf_mod = sys.modules.get('pf_env')
                    if pf_mod is not None and hasattr(pf_mod, '_CACHE'):
                        pf_mod._CACHE = None
            elif kind == 'attr':
                _, target, name, old = entry
                if old is _NOTSET:
                    try:
                        delattr(target, name)
                    except AttributeError:
                        pass
                else:
                    setattr(target, name, old)
            elif kind == 'item':
                _, dic, name, old = entry
                if old is _NOTSET:
                    dic.pop(name, None)
                else:
                    dic[name] = old
            elif kind == 'chdir':
                os.chdir(entry[1])


class CaptureFixture:
    """Minimal capsys fixture capturing sys.stdout and sys.stderr."""

    def __init__(self) -> None:
        self._orig_out = sys.stdout
        self._orig_err = sys.stderr
        self._out = io.StringIO()
        self._err = io.StringIO()

    def start(self) -> None:
        sys.stdout = self._out
        sys.stderr = self._err

    def readouterr(self) -> CaptureResult:
        out = self._out.getvalue()
        err = self._err.getvalue()
        self._out = io.StringIO()
        self._err = io.StringIO()
        sys.stdout = self._out
        sys.stderr = self._err
        return CaptureResult(out, err)

    def stop(self) -> None:
        sys.stdout = self._orig_out
        sys.stderr = self._orig_err


class TempPathFactory:
    def __init__(self, base: Path) -> None:
        self._base = base
        self._n = 0

    def mktemp(self, basename: str, numbered: bool = True) -> Path:
        self._n += 1
        name = f'{basename}{self._n}' if numbered else basename
        p = self._base / name
        p.mkdir(parents=True, exist_ok=True)
        return p


class Config:
    pass


@contextmanager
def _raises(expected_exc: type[BaseException] | tuple[type[BaseException], ...], match: str | None = None):
    info = _ExcInfo()
    try:
        yield info
    except expected_exc as exc:
        info.value = exc
        info.type = type(exc)
        if match is not None and not re.search(match, str(exc)):
            raise AssertionError(f'Regex {match!r} did not match {str(exc)!r}') from exc
        return
    raise AssertionError(f'DID NOT RAISE {expected_exc!r}')


def _skip(msg: str = '') -> None:
    raise _SkipTest(msg)


def _fail(msg: str = '') -> None:
    raise AssertionError(msg)


def _fixture(*args: Any, **kwargs: Any):
    if len(args) == 1 and callable(args[0]) and not kwargs:
        return args[0]
    def _dec(fn: Any) -> Any:
        return fn
    return _dec


def _make_shim_module() -> types.ModuleType:
    mod = types.ModuleType('pytest')
    mod.MonkeyPatch = MonkeyPatch  # type: ignore[attr-defined]
    mod.CaptureFixture = CaptureFixture  # type: ignore[attr-defined]
    mod.TempPathFactory = TempPathFactory  # type: ignore[attr-defined]
    mod.Config = Config  # type: ignore[attr-defined]
    mod.raises = _raises  # type: ignore[attr-defined]
    mod.skip = _skip  # type: ignore[attr-defined]
    mod.fail = _fail  # type: ignore[attr-defined]
    mod.fixture = _fixture  # type: ignore[attr-defined]
    mod._namios_compat_shim = True  # type: ignore[attr-defined]
    return mod


try:
    import pytest as _real_pytest  # type: ignore[import-not-found]
    pytest = _real_pytest
    HAS_REAL_PYTEST = True
except ImportError:
    pytest = _make_shim_module()
    sys.modules.setdefault('pytest', pytest)
    HAS_REAL_PYTEST = False


_SANDBOX_DIR: str | None = None
_SANDBOX_SAVED: dict[str, str | None] = {}


def _apply_pf_sandbox(pf_dir: str, lock_dir: str) -> None:
    for k in _PF_KEYS:
        os.environ[k] = pf_dir
    os.environ['PA_LOCK_DIR'] = lock_dir
    os.environ['REDFIN_PF_ENV_FILE'] = '/dev/null'
    for gk in _GIT_HOOK_KEYS:
        os.environ.pop(gk, None)
    pf_mod = sys.modules.get('pf_env')
    if pf_mod is not None and hasattr(pf_mod, '_CACHE'):
        pf_mod._CACHE = None


def ensure_pf_sandbox() -> None:
    """Install the PF27/PA_LOCK_DIR sandbox once when running standalone (without pytest's conftest.py)."""
    global _SANDBOX_DIR
    if _SANDBOX_DIR is not None or os.environ.get('REDFIN_TEST_ALLOW_LIVE_PF') == '1':
        return
    for k in _ALL_KEYS:
        _SANDBOX_SAVED[k] = os.environ.get(k)
    _SANDBOX_DIR = tempfile.mkdtemp(prefix='namios-standalone-pf27-')
    locks = os.path.join(_SANDBOX_DIR, 'locks')
    os.makedirs(locks, exist_ok=True)
    _apply_pf_sandbox(_SANDBOX_DIR, locks)

    def _cleanup() -> None:
        global _SANDBOX_DIR
        for k, old in _SANDBOX_SAVED.items():
            if old is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = old
        _SANDBOX_SAVED.clear()
        if _SANDBOX_DIR:
            shutil.rmtree(_SANDBOX_DIR, ignore_errors=True)
            _SANDBOX_DIR = None

    atexit.register(_cleanup)


def run_module(mod_globals: dict[str, Any]) -> int:
    """Discover and run all pytest-style test_* functions and Test* classes in `mod_globals`."""
    if HAS_REAL_PYTEST:
        mod_file = mod_globals.get('__file__')
        if mod_file:
            return int(pytest.main(['-q', mod_file]))

    ensure_pf_sandbox()
    cases: list[tuple[str, Any]] = []
    for name, obj in list(mod_globals.items()):
        if name.startswith('test_') and callable(obj):
            cases.append((name, obj))
        elif name.startswith('Test') and isinstance(obj, type):
            for mname, mobj in list(obj.__dict__.items()):
                if mname.startswith('test_') and callable(mobj):
                    cases.append((f'{name}.{mname}', (obj, mname)))

    passed = 0
    skipped = 0
    failed = 0
    allow_live = os.environ.get('REDFIN_TEST_ALLOW_LIVE_PF') == '1'

    for label, target in cases:
        if isinstance(target, tuple):
            cls, mname = target
            inst = cls()
            fn = getattr(inst, mname)
        else:
            fn = target
        sig = inspect.signature(fn)
        td = tempfile.TemporaryDirectory(prefix='namios-test-')
        mp = MonkeyPatch()
        cap: CaptureFixture | None = None
        try:
            if not allow_live:
                pf = Path(td.name) / 'pf27'
                locks = pf / 'locks'
                locks.mkdir(parents=True, exist_ok=True)
                for k in _PF_KEYS:
                    mp.setenv(k, str(pf))
                mp.setenv('PA_LOCK_DIR', str(locks))
                mp.setenv('REDFIN_PF_ENV_FILE', '/dev/null')
            kwargs: dict[str, Any] = {}
            for pname in sig.parameters:
                if pname == 'tmp_path':
                    tp = Path(td.name) / 'tmp'
                    tp.mkdir(exist_ok=True)
                    kwargs['tmp_path'] = tp
                elif pname == 'monkeypatch':
                    kwargs['monkeypatch'] = mp
                elif pname == 'capsys':
                    cap = CaptureFixture()
                    cap.start()
                    kwargs['capsys'] = cap
                else:
                    raise RuntimeError(f'unsupported fixture {pname!r} in {label}')
            fn(**kwargs)
            passed += 1
        except _SkipTest as exc:
            skipped += 1
            if cap is not None:
                cap.stop()
                cap = None
            print(f'SKIP {label}: {exc}')
        except BaseException:
            failed += 1
            if cap is not None:
                cap.stop()
                cap = None
            print(f'FAIL {label}:', file=sys.stderr)
            traceback.print_exc()
        finally:
            if cap is not None:
                cap.stop()
            mp.undo()
            td.cleanup()

    total = passed + skipped + failed
    if failed:
        print(f'FAILED ({failed} failed, {passed} passed, {skipped} skipped of {total})', file=sys.stderr)
        return 1
    suffix = f' ({skipped} skipped)' if skipped else ''
    print(f'OK ({passed} passed{suffix})')
    return 0
