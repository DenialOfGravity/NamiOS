#!/usr/bin/env python3
"""seed_check.py: check and rebuild the NamiMetal shader stage-cache seed ($PF27/hmetal-cache-seed.key).

Computes the expected `hm-stage-format <fmt> mesa 25.0.7+<sha12>` key from git at `--ref` (default HEAD)
using the exact same compiler_cache.cpp + compiler patch/AIR hash logic as `metal/build.sh` and `track.py`,
compares it against `$PF27/hmetal-cache-seed.key`, and optionally rebuilds via `mkseed.sh compile`.

CLI:
  python3 -I tools/agent/seed_check.py [--ref HEAD] [--json] [--rebuild] [--dry-run]
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys

HERE = os.path.dirname(os.path.realpath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
from pf_env import get_pf

SCRIPT_REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
MESA_VERSION = '25.0.7'
SEED_KEY_NAME = 'hmetal-cache-seed.key'
SEED_DIR_NAME = 'hmetal-cache-seed'
REBUILD_ENV = {
    'HM_SCRATCH_FOLD': '1',
    'HM_SCRATCH_PROMOTE': '1',
}


def default_repo() -> str:
    env_repo = os.environ.get('REPO') or os.environ.get('REPO_MAIN')
    if env_repo:
        return os.path.expanduser(env_repo)
    r = subprocess.run(
        ['git', 'rev-parse', '--show-toplevel'],
        capture_output=True,
        text=True,
    )
    if r.returncode == 0:
        top = r.stdout.strip()
        if top and (
            os.path.isfile(os.path.join(top, 'metal', 'core', 'compiler_cache.cpp'))
            or os.path.isfile(os.path.join(top, 'metal', 'bench', 'mkseed.sh'))
        ):
            return top
    return SCRIPT_REPO


def _git_rc(repo: str, *args: str) -> tuple[int, str]:
    r = subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


def compute_expected_key(repo: str, ref: str = 'HEAD') -> dict | None:
    """Compute the expected shader stage-cache key at git `ref` in `repo`.

    Returns a dict with keys `sha`, `format`, `mesa_id`, `want`, `compiler_dir`, or None
    if the Metal compiler sources cannot be read at `ref`.
    """
    rc, sha = _git_rc(repo, 'rev-parse', '--verify', '--quiet', f'{ref}^{{commit}}')
    if rc != 0 or not sha:
        return None

    rc, cc = _git_rc(repo, 'show', f'{sha}:metal/core/compiler_cache.cpp')
    cdir = 'metal/compiler'
    if rc != 0:
        # Pre-SYS-10 fallback (now metal/core and metal/compiler)
        rc, cc = _git_rc(repo, 'show', f'{sha}:phone/hmetal/upstream/src/compiler_cache.cpp')  # now metal/core
        cdir = 'phone/hmetal/mesa'  # now metal/compiler
    if rc != 0:
        return None

    m = re.search(r'^#define\s+HAKIOS_METAL_CACHE_FORMAT\s+(\d+)', cc, re.M)
    if not m:
        return None
    fmt = m.group(1)

    rc, tree = _git_rc(repo, 'ls-tree', '-r', '--name-only', sha, '--', cdir)
    if rc != 0:
        return None

    pats = []
    prefix = cdir + '/'
    for p in tree.splitlines():
        if not p.startswith(prefix):
            continue
        rel = p[len(prefix):]
        if ('/' not in rel and rel.endswith('.patch')) or (
            rel.startswith('air/')
            and '/' not in rel[4:]
            and (rel.endswith('.c') or rel.endswith('.h') or rel == 'air/meson.build')
        ):
            pats.append(p)

    ordered = (
        sorted(p for p in pats if p.endswith('.patch'))
        + sorted(p for p in pats if p.endswith('.c'))
        + sorted(p for p in pats if p.endswith('.h'))
        + sorted(p for p in pats if p.endswith('/meson.build'))
    )

    h = hashlib.sha256()
    for p in ordered:
        r = subprocess.run(['git', '-C', repo, 'show', f'{sha}:{p}'], capture_output=True)
        if r.returncode != 0:
            return None
        h.update(r.stdout)

    mesa_id = f'{MESA_VERSION}+{h.hexdigest()[:12]}'
    want = f'hm-stage-format {fmt} mesa {mesa_id}'
    return {
        'sha': sha,
        'format': fmt,
        'mesa_id': mesa_id,
        'want': want,
        'compiler_dir': cdir,
    }


def compute_seed_status(
    ref: str = 'HEAD',
    *,
    repo: str | None = None,
    pf: str | None = None,
) -> dict:
    """Compare `$PF27/hmetal-cache-seed.key` against the expected key at `ref`."""
    repo_dir = os.path.expanduser(repo) if repo else default_repo()
    pf_dir = os.path.expanduser(pf) if pf else get_pf()
    key_path = os.path.join(pf_dir, SEED_KEY_NAME)

    try:
        with open(key_path, encoding='utf-8', errors='replace') as fh:
            have = fh.read().strip()
    except OSError:
        have = ''

    exp = compute_expected_key(repo_dir, ref)
    if exp is None:
        return {
            'ok': False,
            'status': 'UNAVAILABLE',
            'ref': ref,
            'sha': '',
            'format': '',
            'mesa_id': '',
            'want': '',
            'have': have,
            'key_path': key_path,
            'repo': repo_dir,
            'pf': pf_dir,
        }

    ok = have == exp['want']
    return {
        'ok': ok,
        'status': 'OK' if ok else 'STALE',
        'ref': ref,
        'sha': exp['sha'],
        'format': exp['format'],
        'mesa_id': exp['mesa_id'],
        'want': exp['want'],
        'have': have,
        'key_path': key_path,
        'repo': repo_dir,
        'pf': pf_dir,
    }


def _read_text(path: str) -> str:
    try:
        with open(path, encoding='utf-8', errors='replace') as fh:
            return fh.read().strip()
    except OSError:
        return ''


def _is_executable(path: str) -> bool:
    return os.path.isfile(path) and os.access(path, os.X_OK)


def find_mkseed(
    repo: str,
    pf: str,
    mesa_id: str = '',
    explicit: str | None = None,
) -> tuple[str, str]:
    """Locate `mkseed.sh` and its companion `hm-seed` binary.

    `metal/bench/mkseed.sh` invokes `"$HERE/hm-seed"` from its own directory, so prefer a built
    `bench/seed/mkseed.sh` whose adjacent `hm-seed` is executable and whose `MESA_ID.txt` matches
    `mesa_id`. Falls back to `<repo>/metal/bench/mkseed.sh` when no built seed bundle is present.
    """
    if explicit:
        p = os.path.expanduser(explicit)
        return p, os.path.join(os.path.dirname(p), 'hm-seed')

    candidates = [
        os.path.join(repo, 'metal', 'out', 'bench', 'seed', 'mkseed.sh'),
    ]
    for sub in ('metal-mesa', 'hmetal-mesa'):
        candidates.extend(glob.glob(os.path.join(pf, 'builds', sub, '*', 'bench', 'seed', 'mkseed.sh')))
    repo_mkseed = os.path.join(repo, 'metal', 'bench', 'mkseed.sh')
    if os.path.isfile(repo_mkseed):
        candidates.append(repo_mkseed)

    scored = []
    for path in dict.fromkeys(candidates):
        if not os.path.isfile(path):
            continue
        sdir = os.path.dirname(path)
        hm_seed = os.path.join(sdir, 'hm-seed')
        has_bin = _is_executable(hm_seed)
        mid = _read_text(os.path.join(sdir, 'MESA_ID.txt'))
        exact_match = bool(mesa_id and mid == mesa_id)
        try:
            mt = os.path.getmtime(hm_seed if has_bin else path)
        except OSError:
            mt = 0.0
        scored.append((has_bin and exact_match, has_bin, exact_match, mt, path, hm_seed))

    if scored:
        scored.sort(reverse=True)
        top = scored[0]
        # Prefer a built bundle with matching hm-seed; if none has hm-seed, report the repo script.
        if top[1]:
            return top[4], top[5]

    return repo_mkseed, os.path.join(os.path.dirname(repo_mkseed), 'hm-seed')


def _is_valid_cache_dir(path: str) -> bool:
    return (
        os.path.isdir(path)
        and os.path.isdir(os.path.join(path, 'src'))
        and os.path.isdir(os.path.join(path, 'bc'))
    )


def find_cache_dir(pf: str, explicit: str | None = None) -> tuple[str, bool]:
    """Locate a pulled `/var/local/hmetal/cache` directory containing `src/` and `bc/`."""
    if explicit:
        p = os.path.expanduser(explicit)
        return p, _is_valid_cache_dir(p)

    env_cache = os.environ.get('HMETAL_CACHE_DIR', '').strip()
    if env_cache:
        p = os.path.expanduser(env_cache)
        return p, _is_valid_cache_dir(p)

    direct = [
        os.path.join(pf, 'hmetal-cache'),
        os.path.join(pf, 'cache'),
    ]
    for d in direct:
        if _is_valid_cache_dir(d):
            return d, True

    scratches = [d for d in glob.glob(os.path.join(pf, 'scratch-*', 'cache')) if _is_valid_cache_dir(d)]
    if scratches:
        scratches.sort(key=lambda d: os.path.getmtime(d), reverse=True)
        return scratches[0], True

    return os.path.join(pf, 'hmetal-cache'), False


def plan_rebuild(
    status: dict,
    *,
    cache_dir: str | None = None,
    seed_dir: str | None = None,
    mkseed_path: str | None = None,
) -> dict:
    """Build the verified `mkseed.sh compile` command and check all rebuild prerequisites."""
    repo = status['repo']
    pf = status['pf']
    mesa_id = status.get('mesa_id', '')

    mkseed, hm_seed = find_mkseed(repo, pf, mesa_id=mesa_id, explicit=mkseed_path)
    cache, cache_ok = find_cache_dir(pf, explicit=cache_dir)
    seed = os.path.expanduser(seed_dir) if seed_dir else os.path.join(pf, SEED_DIR_NAME)

    missing = []
    if not os.path.isfile(mkseed):
        missing.append(f'mkseed.sh not found at {mkseed}')
    if not _is_executable(hm_seed):
        missing.append(
            f'hm-seed binary not found beside mkseed.sh ({hm_seed}); '
            'build metal-mesa first (tools/agent/localbuild/build.sh metal-mesa) or pass --mkseed'
        )
    else:
        mid_path = os.path.join(os.path.dirname(mkseed), 'MESA_ID.txt')
        if os.path.isfile(mid_path) and mesa_id:
            got_mid = _read_text(mid_path)
            if got_mid and got_mid != mesa_id:
                missing.append(
                    f'hm-seed MESA_ID mismatch ({got_mid} != {mesa_id}); '
                    'rebuild metal-mesa for this commit first'
                )

    if not cache_ok:
        missing.append(
            f'pulled shader cache (with src/ and bc/) not found at {cache}; '
            'pass --cache DIR or set HMETAL_CACHE_DIR'
        )

    cmd = ['bash', mkseed, 'compile', cache, seed]
    env_prefix = ' '.join(f'{k}={v}' for k, v in REBUILD_ENV.items())
    shell_cmd = f'{env_prefix} {shlex.join(cmd)}'
    return {
        'mkseed_path': mkseed,
        'hm_seed_path': hm_seed,
        'cache_dir': cache,
        'seed_dir': seed,
        'env': dict(REBUILD_ENV),
        'command': cmd,
        'shell_command': shell_cmd,
        'missing_prereqs': missing,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument('--ref', default='HEAD', help='git ref to compute the expected key from (default: HEAD)')
    ap.add_argument('--json', action='store_true', help='emit machine-readable JSON')
    ap.add_argument('--rebuild', action='store_true', help='rebuild the shader cache seed with mkseed.sh compile')
    ap.add_argument('--dry-run', action='store_true', help='print the rebuild command without executing it')
    ap.add_argument('--force', action='store_true', help='rebuild even when hmetal-cache-seed.key already matches')
    ap.add_argument('--cache', default=None, help='pulled phone cache directory (containing src/ and bc/)')
    ap.add_argument('--seed', default=None, help='output seed directory (default: $PF27/hmetal-cache-seed)')
    ap.add_argument('--mkseed', default=None, help='explicit path to mkseed.sh (with companion hm-seed)')
    ap.add_argument('--repo', default=None, help='override repo path')
    ap.add_argument('--pf', default=None, help='override $PF27 workspace path')
    a = ap.parse_args(argv)

    st = compute_seed_status(ref=a.ref, repo=a.repo, pf=a.pf)
    if st['status'] == 'UNAVAILABLE':
        if a.json:
            print(json.dumps(st, indent=2))
        else:
            print(f"seed-check: unable to compute expected key at {a.ref} in {st['repo']}", file=sys.stderr)
        return 2

    if a.dry_run:
        plan = plan_rebuild(st, cache_dir=a.cache, seed_dir=a.seed, mkseed_path=a.mkseed)
        payload = {**st, 'dry_run': True, 'rebuild_plan': plan}
        if a.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"seed-check: {st['status']} (have={st['have'] or 'missing'} | want={st['want']})")
            print(f"dry-run: {plan['shell_command']}")
            for m in plan['missing_prereqs']:
                print(f'note: prereq missing: {m}')
        return 0

    if not a.rebuild:
        if a.json:
            print(json.dumps(st, indent=2))
        elif st['ok']:
            print(f"seed-check: OK ({st['want']})")
        else:
            print(f"seed-check: STALE {st['key_path']}")
            print(f"  have: {st['have'] or 'missing'}")
            print(f"  want: {st['want']}")
            print('  fix:  pa27 seed-check --rebuild')
        return 0 if st['ok'] else 1

    if st['ok'] and not a.force:
        if a.json:
            print(json.dumps({**st, 'rebuilt': False}, indent=2))
        else:
            print(f"seed-check: OK (already up to date: {st['want']})")
        return 0

    plan = plan_rebuild(st, cache_dir=a.cache, seed_dir=a.seed, mkseed_path=a.mkseed)
    if plan['missing_prereqs']:
        payload = {**st, 'rebuilt': False, 'rebuild_plan': plan}
        if a.json:
            print(json.dumps(payload, indent=2))
        else:
            print('seed-check: cannot rebuild — missing prerequisites:', file=sys.stderr)
            for m in plan['missing_prereqs']:
                print(f'  - {m}', file=sys.stderr)
        return 2

    run_env = {**os.environ, **plan['env']}
    print(f"seed-check: running {plan['shell_command']}", file=sys.stderr if a.json else sys.stdout)
    r = subprocess.run(plan['command'], env=run_env)
    if r.returncode != 0:
        if a.json:
            print(json.dumps({**st, 'rebuilt': False, 'returncode': r.returncode, 'rebuild_plan': plan}, indent=2))
        else:
            print(f'seed-check: mkseed.sh failed with exit code {r.returncode}', file=sys.stderr)
        return r.returncode

    # Verify the rebuilt seed key matches `want` (respecting custom --seed if specified)
    verify_pf = os.path.dirname(os.path.abspath(plan['seed_dir']))
    key_name = os.path.basename(os.path.abspath(plan['seed_dir'])) + '.key'
    rebuilt_key_path = os.path.join(verify_pf, key_name)
    rebuilt_have = _read_text(rebuilt_key_path)
    after = compute_seed_status(ref=a.ref, repo=st['repo'], pf=st['pf'])
    if a.seed and os.path.abspath(rebuilt_key_path) != os.path.abspath(after['key_path']):
        after['have'] = rebuilt_have
        after['key_path'] = rebuilt_key_path
        after['ok'] = rebuilt_have == after['want']
        after['status'] = 'OK' if after['ok'] else 'STALE'

    if a.json:
        print(json.dumps({**after, 'rebuilt': True, 'rebuild_plan': plan}, indent=2))
    elif after['ok']:
        print(f"seed-check: OK (rebuilt: {after['want']})")
    else:
        print(
            f"seed-check: FAILED verification after rebuild ({after['key_path']}: "
            f"{after['have'] or 'missing'} != {after['want']})",
            file=sys.stderr,
        )
    return 0 if after['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
