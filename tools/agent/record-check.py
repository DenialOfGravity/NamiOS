#!/usr/bin/env python3
"""Does $PF27/lab/state/redfin.toml still say what finished tasks left on the phone? (SYS-49; the owner's PC only)

`pa27 put` / `pa27 set` record test overrides in PF/state/temp-overrides.json and `pa27 flashed` the boot slot.
When a task is done and its files or sysctls stay on the phone, they belong in $PF27/lab/state/redfin.toml (or must
be reverted). Otherwise the record is wrong for everything that reads it: `state apply` would put older state back.
This lists what is missing or left behind by completed tasks, including unlisted new files/sysctls. It reads files
only and never asks the phone.

  record-check.py [--ref REF] [--prune-done]
                  exit 1 when the record is behind; 0 without that data (another PC).
                  --prune-done removes stale temp-overrides.json entries owned by `done` tasks that are already
                  verified in the manifest or superseded by a newer manifest commit.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tomllib
from datetime import datetime

HERE = os.path.dirname(os.path.realpath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
from pf_env import get_pf

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MANIFEST = 'state/redfin.toml'
SYSCTL_KEY_RE = re.compile(r'^(?:nami|kern|vm|debug)\.[A-Za-z0-9_.]+$')


def _repo_root():
    return os.path.expanduser(os.environ.get('REPO_MAIN') or os.environ.get('REPO') or ROOT)


def git(*args, cwd=None):
    r = subprocess.run(['git', '-C', cwd or _repo_root(), *args], capture_output=True, text=True)
    return r.stdout if r.returncode == 0 else ''


def load_json(path):
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def save_json_atomic(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        json.dump(data, f, indent=1)
    os.replace(tmp, path)


def recorded(manifest):
    """{path on the phone: sha256} of every file and bundle member in the manifest."""
    out = {f['path']: f.get('sha256') for f in manifest.get('file', [])}
    for b in manifest.get('bundle', []):
        out.update({f"{b['path']}/{name}": sha for name, sha in b.get('files', {}).items()})
    return out


def _parse_override_ts(o):
    at = o.get('at') or ''
    if not at:
        return 0.0
    try:
        return datetime.fromisoformat(at.replace('Z', '+00:00')).timestamp()
    except ValueError:
        return 0.0


def _sysctl_equal(a, b):
    try:
        return int(str(a), 0) == int(str(b), 0)
    except (ValueError, TypeError):
        return str(a) == str(b)


def _flag_has_kv(manifest, fpath, var, value):
    for f in manifest.get('flag', []):
        if f.get('path') != fpath:
            continue
        content = f.get('content')
        if content is None:
            return False
        for line in content.splitlines():
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            for tok in s.split():
                if tok.startswith('#'):
                    break
                if '=' in tok:
                    k, v = tok.split('=', 1)
                    if k == var and v == str(value):
                        return True
    return False


def analyze(manifest, overrides, flashed, task_done, recorded_at):
    """Return (behind_msgs, prunable_keys) for what the manifest misses vs already-verified/superseded done overrides."""
    behind_msgs = []
    prunable = []

    image = manifest.get('flashed', {}).get('image')
    if flashed.get('image') and flashed['image'] != image:
        behind_msgs.append(
            f"[flashed] says {image}, but {flashed['image']} was flashed: pa27 flashed {flashed['image']} --manifest FILE"
        )

    want = recorded(manifest)
    sc_all = {**manifest.get('sysctl_expect', {}), **manifest.get('sysctl', {})}

    for key, o in overrides.items():
        if not isinstance(o, dict):
            continue
        task = (o.get('actor') or '').split('/')[0]
        if not task or not task_done(task):
            continue
        at_str = (o.get('at') or '?')[:10]
        ov_ts = _parse_override_ts(o)
        val = o.get('value')

        if key.startswith('file:'):
            path = key[5:]
            msha = want.get(path)
            if msha is None:
                behind_msgs.append(
                    f"{path}: {task} (done) left unlisted temp file ({str(val)[:12]}) on {at_str} (not in manifest)"
                )
            elif msha == val:
                prunable.append(key)
            elif ov_ts and recorded_at(msha) > ov_ts:
                prunable.append(key)
            else:
                behind_msgs.append(
                    f"{path}: {task} (done) installed {str(val)[:12]} on {at_str}, the record has {msha[:12]}"
                )
        elif SYSCTL_KEY_RE.fullmatch(key):
            if key in sc_all:
                if _sysctl_equal(sc_all[key], val):
                    prunable.append(key)
                else:
                    behind_msgs.append(
                        f"{key}: {task} (done) left temp sysctl={val} on {at_str}, the record has {sc_all[key]}"
                    )
            else:
                behind_msgs.append(
                    f"{key}: {task} (done) left unlisted temp sysctl={val} on {at_str} (not in manifest)"
                )
        elif ':' in key:
            fpath, _, var = key.partition(':')
            if _flag_has_kv(manifest, fpath, var, val):
                prunable.append(key)
            else:
                behind_msgs.append(
                    f"{key}: {task} (done) left temp flag={val} on {at_str} (not recorded in manifest)"
                )
        else:
            behind_msgs.append(
                f"{key}: {task} (done) left temp override={val} on {at_str}"
            )

    return behind_msgs, prunable


def behind(manifest, overrides, flashed, task_done, recorded_at):
    """Messages for what the manifest misses. task_done(ID) -> bool, recorded_at(sha) -> unix time it entered the manifest."""
    msgs, _ = analyze(manifest, overrides, flashed, task_done, recorded_at)
    return msgs


def _load_manifest_text(pf, ref):
    lab_manifest = os.path.join(pf, 'lab', 'state', 'redfin.toml')
    if os.path.isfile(lab_manifest):
        try:
            with open(lab_manifest, encoding='utf-8') as fh:
                return fh.read(), lab_manifest, os.path.join(pf, 'lab')
        except OSError:
            pass
    text = git('show', f'{ref}:{MANIFEST}')
    if text:
        return text, f'{MANIFEST} ({ref[:10]})', None
    return '', '', None


def _make_task_done(pf, ref):
    lab_tasks = os.path.join(pf, 'lab', 'tasks')

    def task_done(task):
        if not re.fullmatch(r'[A-Z]{2,5}-\d{2,3}[a-z]?', task):
            return False
        page = ''
        for cand in (os.path.join(lab_tasks, f'{task}.md'),
                     os.path.join(lab_tasks, 'archive', f'{task}.md')):
            if os.path.isfile(cand):
                try:
                    page = open(cand, encoding='utf-8', errors='replace').read()
                    break
                except OSError:
                    pass
        if not page:
            page = git('show', f'{ref}:tasks/{task}.md') or git('show', f'{ref}:tasks/archive/{task}.md')
        return bool(re.search(r'^\|\s*State\s*\|\s*done\b', page, re.M))

    return task_done


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ref', default='HEAD')
    ap.add_argument('--prune-done', action='store_true',
                    help='remove verified or superseded temp-overrides.json entries owned by done tasks')
    a = ap.parse_args(argv)
    ref = a.ref
    pf = get_pf()
    ov_path = os.path.join(pf, 'state', 'temp-overrides.json')
    overrides = load_json(ov_path)
    flashed = load_json(os.path.join(pf, 'state', 'flashed-boot.json'))
    text, manifest_label, lab_dir = _load_manifest_text(pf, ref)
    if not text or not (overrides or flashed):
        return 0

    task_done = _make_task_done(pf, ref)

    def recorded_at(sha):
        if lab_dir and os.path.exists(os.path.join(lab_dir, '.git')):
            t = git('log', '-1', '--format=%ct', f'-S{sha}', '--', MANIFEST, cwd=lab_dir).strip()
            if t.isdigit():
                return int(t)
        t = git('log', '-1', '--format=%ct', f'-S{sha}', ref, '--', MANIFEST).strip()
        return int(t) if t.isdigit() else 0

    msgs, prunable = analyze(tomllib.loads(text), overrides, flashed, task_done, recorded_at)

    if a.prune_done and prunable:
        for k in prunable:
            overrides.pop(k, None)
        save_json_atomic(ov_path, overrides)
        print(f'record-check: pruned {len(prunable)} stale temp-overrides entry/entries from done tasks: '
              + ', '.join(prunable))

    if not msgs:
        return 0
    print(f'record-check: {manifest_label} is behind what is on the phone:')
    for m in msgs:
        print(f'  {m}')
    print('  Record it (`pa27 keep KEY`, or edit `$PF27/lab/state/redfin.toml`) or undo it (`pa27 revert KEY`).')
    return 1


if __name__ == '__main__':
    sys.exit(main())
