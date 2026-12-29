#!/usr/bin/env python3
"""Does $PF27/lab/state/redfin.toml still say what finished tasks left on the phone? (SYS-49; the owner's PC only)

`pa27 put` / `pa27 set` record test overrides in PF/state/temp-overrides.json and `pa27 flashed` the boot slot.
When a task is done and its files or sysctls stay on the phone, they belong in $PF27/lab/state/redfin.toml (or must
be reverted). Otherwise the record is wrong for everything that reads it: `state apply` would put older state back.
This lists what is missing or left behind by completed tasks, including unlisted new files/sysctls. It reads files
only and never asks the phone.

  record-check.py [--ref REF] [--prune-done] [--prune-tasks ID[,ID...]] [--dry-run] [--group-by-task]
                  exit 1 when the record is behind; 0 without that data (another PC).
                  --prune-done removes stale temp-overrides.json entries owned by `done` tasks that are already
                  verified in the manifest or superseded by a newer manifest commit.
                  --prune-tasks ID[,ID...] surgically prunes stale entries owned by specific completed (`done`)
                  tasks, refusing any active/non-done task.
                  --dry-run previews which entries would be pruned vs kept without modifying temp-overrides.json.
                  --group-by-task prints a compact table of all temp-overrides grouped by task ID.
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
TASK_ID_RE = re.compile(r'^[A-Z]{2,5}-\d{2,3}[a-z]?$')
ACTIVE_STATES = frozenset({'doing', 'paused', 'blocked', 'todo'})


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


def _classify_entry(key, o, manifest, want, sc_all, recorded_at):
    """Classify a single override entry against the manifest -> (kind, status, behind_detail_or_None)."""
    val = o.get('value')
    ov_ts = _parse_override_ts(o)
    at_str = (o.get('at') or '?')[:10]
    task = (o.get('actor') or '').split('/')[0]

    if key.startswith('file:'):
        path = key[5:]
        msha = want.get(path)
        if msha is None:
            return 'file', 'unlisted', (
                f"{path}: {task} (done) left unlisted temp file ({str(val)[:12]}) on {at_str} (not in manifest)"
            )
        if msha == val:
            return 'file', 'promoted', None
        if ov_ts and recorded_at(msha) > ov_ts:
            return 'file', 'superseded', None
        return 'file', 'mismatch', (
            f"{path}: {task} (done) installed {str(val)[:12]} on {at_str}, the record has {msha[:12]}"
        )

    if SYSCTL_KEY_RE.fullmatch(key):
        if key in sc_all:
            if _sysctl_equal(sc_all[key], val):
                return 'sysctl', 'promoted', None
            return 'sysctl', 'mismatch', (
                f"{key}: {task} (done) left temp sysctl={val} on {at_str}, the record has {sc_all[key]}"
            )
        return 'sysctl', 'unlisted', (
            f"{key}: {task} (done) left unlisted temp sysctl={val} on {at_str} (not in manifest)"
        )

    if ':' in key:
        fpath, _, var = key.partition(':')
        if _flag_has_kv(manifest, fpath, var, val):
            return 'flag', 'promoted', None
        return 'flag', 'unlisted', (
            f"{key}: {task} (done) left temp flag={val} on {at_str} (not recorded in manifest)"
        )

    return 'other', 'unlisted', f"{key}: {task} (done) left temp override={val} on {at_str}"


def classify_overrides(manifest, overrides, task_state, recorded_at):
    """Return a list of structured classification dicts for every entry in `overrides`."""
    want = recorded(manifest)
    sc_all = {**manifest.get('sysctl_expect', {}), **manifest.get('sysctl', {})}
    items = []
    for key, o in overrides.items():
        if not isinstance(o, dict):
            continue
        task = (o.get('actor') or '').split('/')[0] or '<none>'
        state = task_state(task) if task != '<none>' else 'unknown'
        if state == 'done':
            bucket = 'done'
        elif state in ACTIVE_STATES:
            bucket = 'active'
        else:
            bucket = 'unknown'
        kind, status, behind_msg = _classify_entry(key, o, manifest, want, sc_all, recorded_at)
        prunable_done = (state == 'done') and (status in ('promoted', 'superseded'))
        items.append({
            'key': key,
            'task': task,
            'state': state,
            'bucket': bucket,
            'kind': kind,
            'status': status,
            'prunable_done': prunable_done,
            'behind_msg': behind_msg if state == 'done' else None,
            'at': (o.get('at') or '?')[:10],
        })
    return items


def format_group_by_task(items):
    """Format a compact grouped summary table of all overrides by task ID."""
    if not items:
        return 'temp-overrides: empty (0 entries)'

    groups = {}
    for it in items:
        g = groups.setdefault(it['task'], {
            'task': it['task'],
            'state': it['state'],
            'bucket': it['bucket'],
            'total': 0,
            'promoted': 0,
            'mismatch': 0,
            'unlisted': 0,
            'prunable': 0,
        })
        g['total'] += 1
        if it['status'] in ('promoted', 'superseded'):
            g['promoted'] += 1
        elif it['status'] == 'mismatch':
            g['mismatch'] += 1
        else:
            g['unlisted'] += 1
        if it['prunable_done']:
            g['prunable'] += 1

    bucket_order = {'done': 0, 'active': 1, 'unknown': 2}
    ordered = sorted(groups.values(), key=lambda g: (bucket_order.get(g['bucket'], 9), g['task']))

    lines = [
        f"{'task':<12} {'state':<9} {'bucket':<8} {'total':>5} {'promoted':>8} {'mismatch':>8} {'unlisted':>8} {'prunable':>8}",
        f"{'-' * 12} {'-' * 9} {'-' * 8} {'-' * 5} {'-' * 8} {'-' * 8} {'-' * 8} {'-' * 8}",
    ]
    for g in ordered:
        lines.append(
            f"{g['task']:<12} {g['state']:<9} {g['bucket']:<8} "
            f"{g['total']:>5} {g['promoted']:>8} {g['mismatch']:>8} {g['unlisted']:>8} {g['prunable']:>8}"
        )

    done_n = sum(g['total'] for g in ordered if g['bucket'] == 'done')
    done_prunable = sum(g['prunable'] for g in ordered if g['bucket'] == 'done')
    done_unlisted = sum(g['unlisted'] for g in ordered if g['bucket'] == 'done')
    active_n = sum(g['total'] for g in ordered if g['bucket'] == 'active')
    unknown_n = sum(g['total'] for g in ordered if g['bucket'] == 'unknown')
    lines.append(
        f"Totals: {len(items)} entries across {len(ordered)} task(s) "
        f"(done: {done_n} [{done_prunable} promoted/superseded, {done_unlisted} unlisted], "
        f"active: {active_n}, unknown: {unknown_n})"
    )
    return '\n'.join(lines)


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
        _kind, status, behind_msg = _classify_entry(key, o, manifest, want, sc_all, recorded_at)
        if status in ('promoted', 'superseded'):
            prunable.append(key)
        elif behind_msg:
            behind_msgs.append(behind_msg)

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


def _make_task_state(pf, ref):
    lab_tasks = os.path.join(pf, 'lab', 'tasks')
    cache = {}

    def task_state(task):
        if task in cache:
            return cache[task]
        if not TASK_ID_RE.fullmatch(task):
            cache[task] = 'unknown'
            return 'unknown'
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
        if not page:
            cache[task] = 'unknown'
            return 'unknown'
        m = re.search(r'^\|\s*State\s*\|\s*(\S+)', page, re.M)
        st = m.group(1).strip().lower() if m else 'unknown'
        cache[task] = st
        return st

    return task_state


def _make_task_done(pf, ref):
    task_state = _make_task_state(pf, ref)
    return lambda task: task_state(task) == 'done'


def _parse_task_ids(raw_list):
    out = []
    seen = set()
    for raw in raw_list or []:
        for tok in raw.split(','):
            t = tok.strip()
            if t and t not in seen:
                seen.add(t)
                out.append(t)
    return out


def select_prune_targets(items, *, prune_done=False, prune_tasks=None, task_state=None):
    """Select override keys to prune safely; never selects entries from active/non-done tasks.

    Returns (to_prune, refused_tasks) where:
      - `to_prune` is a list of `(key, task, reason)` tuples in input order.
      - `refused_tasks` is a list of `(task_id, state)` tuples for any requested task not in state `done`.
    """
    requested = _parse_task_ids(prune_tasks)
    allowed_tasks = set()
    refused = []
    for tid in requested:
        st = task_state(tid) if task_state else 'unknown'
        if st != 'done':
            refused.append((tid, st))
        else:
            allowed_tasks.add(tid)

    to_prune = []
    seen = set()
    for it in items:
        key = it['key']
        if key in seen:
            continue
        # Defense-in-depth: NEVER prune any entry unless its owning task is `done`.
        if it['state'] != 'done':
            continue
        if prune_done and it['prunable_done']:
            seen.add(key)
            to_prune.append((key, it['task'], it['status']))
        elif it['task'] in allowed_tasks:
            seen.add(key)
            to_prune.append((key, it['task'], f"task-prune:{it['status']}"))
    return to_prune, refused


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ref', default='HEAD')
    ap.add_argument('--prune-done', action='store_true',
                    help='remove verified or superseded temp-overrides.json entries owned by done tasks')
    ap.add_argument('--prune-tasks', action='append', default=[], metavar='ID[,ID...]',
                    help='surgically remove stale temp-overrides.json entries for specific completed (done) tasks')
    ap.add_argument('--dry-run', action='store_true',
                    help='show which entries would be pruned vs kept without modifying temp-overrides.json')
    ap.add_argument('--group-by-task', action='store_true',
                    help='print a grouped summary table of all temp-overrides by task ID')
    a = ap.parse_args(argv)
    ref = a.ref
    pf = get_pf()
    ov_path = os.path.join(pf, 'state', 'temp-overrides.json')
    overrides = load_json(ov_path)
    flashed = load_json(os.path.join(pf, 'state', 'flashed-boot.json'))
    text, manifest_label, lab_dir = _load_manifest_text(pf, ref)
    if not text or not (overrides or flashed):
        if a.group_by_task:
            print('temp-overrides: empty (0 entries)')
        return 0

    manifest = tomllib.loads(text)
    task_state = _make_task_state(pf, ref)
    task_done = lambda task: task_state(task) == 'done'

    def recorded_at(sha):
        if lab_dir and os.path.exists(os.path.join(lab_dir, '.git')):
            t = git('log', '-1', '--format=%ct', f'-S{sha}', '--', MANIFEST, cwd=lab_dir).strip()
            if t.isdigit():
                return int(t)
        t = git('log', '-1', '--format=%ct', f'-S{sha}', ref, '--', MANIFEST).strip()
        return int(t) if t.isdigit() else 0

    items = classify_overrides(manifest, overrides, task_state, recorded_at)

    if a.group_by_task:
        print(format_group_by_task(items))

    want_prune = bool(a.prune_done or a.prune_tasks)
    refused_tasks = []
    if want_prune:
        to_prune, refused_tasks = select_prune_targets(
            items,
            prune_done=a.prune_done,
            prune_tasks=a.prune_tasks,
            task_state=task_state,
        )
        for tid, st in refused_tasks:
            print(
                f"record-check: refusing to prune task {tid} (state={st}; only 'done' tasks may be pruned)",
                file=sys.stderr,
            )
        prune_keys = [k for k, _, _ in to_prune]
        prune_set = set(prune_keys)
        kept = [it for it in items if it['key'] not in prune_set]

        if a.dry_run:
            print(f'record-check: dry-run: would prune {len(to_prune)} entry/entries, keep {len(kept)} entry/entries:')
            for key, task, reason in to_prune:
                print(f'  WOULD PRUNE [{task}] ({reason}): {key}')
            if kept:
                print(f'  WOULD KEEP ({len(kept)}):')
                for it in kept[:20]:
                    print(f"    [{it['task']} {it['state']}] ({it['status']}): {it['key']}")
                if len(kept) > 20:
                    print(f'    ... and {len(kept) - 20} more')
        elif prune_keys:
            for k in prune_keys:
                overrides.pop(k, None)
            save_json_atomic(ov_path, overrides)
            print(f'record-check: pruned {len(prune_keys)} stale temp-overrides entry/entries from done tasks: '
                  + ', '.join(prune_keys))

    msgs, _ = analyze(manifest, overrides, flashed, task_done, recorded_at)
    if refused_tasks:
        return 1
    if not msgs:
        return 0
    if not a.group_by_task:
        print(f'record-check: {manifest_label} is behind what is on the phone:')
        for m in msgs:
            print(f'  {m}')
        print('  Record it (`pa27 keep KEY`, or edit `$PF27/lab/state/redfin.toml`) or undo it (`pa27 revert KEY`).')
    return 1


if __name__ == '__main__':
    sys.exit(main())
