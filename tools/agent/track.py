#!/usr/bin/env python3
"""track: task checkpoints and learnings stored in $PF27/lab with batched learnings flush into the code repo.

Tasks and checkpoints live in the local $PF27/lab git store (one writer at a time via flock) so mid-task
checkpoints never commit onto the code repo's main branch. Learnings are queued in $PF27/lab/learnings-queue.jsonl
and flushed into docs/learnings/ in a single batched commit on `pa27 learn --flush` (or automatically when a
merged task closes with `checkpoint --state done` while main is clean).

  track.py tasks [--all]                         every task: state, owner, last activity, uncommitted files, STALE
  track.py newtask ID TITLE...                   a new task file in $PF27/lab/tasks/ID.md (state todo)
  track.py index [--stdout]                      render task index into $PF27/lab/tasks/INDEX.md (or --stdout)
  track.py checkpoint ID TEXT... [--state S]     a dated line in $PF27/lab/tasks/ID.md's result log (+ State: todo|doing|
                                                 blocked|paused|done); committed to $PF27/lab (never touches repo main)
  track.py resume ID                             what a session needs to pick ID up: last checkpoints, worktree status,
                                                 the task's journal lines (pa27 start ID --resume calls this)
  track.py merge-check ID [--ref REF]            merge rule (1): if the task changed xnu/src, an image built with the
                                                 task's kernel files as they are at REF (default task/ID) booted
                                                 `verified`. Canonicalizes sub-branch IDs (e.g. SYS-60-steps4-5 -> SYS-60)
  track.py learn TOPIC TEXT... --evidence E [--status observed|inferred|guess] [--not-state WHY]
                                                 queue a validated learning in $PF27/lab/learnings-queue.jsonl
  track.py learn TOPIC --confirm N | --contradict N WHY...
  track.py learn --flush [--repo-dir DIR] [--no-commit]
                                                 flush queued learnings into DIR/docs/learnings/ + regenerate INDEX.md once
  track.py learnings [TOPIC] [--grep RE] [--ios16]  topics with counts, or one topic newest first (includes [queued]
                                                 entries from $PF27/lab and the iOS 16 mirror docs/learnings/ios16/)
  checkpoint --state done|paused|blocked         session close-out: refused unless the task wrote a learning (or a
                                                 CONTRADICTED) since its last close-out, or --no-new-learnings WHY

Learnings are hints from working sessions, not verified documentation (docs/learnings/README.md).
"""
import argparse, fcntl, glob, json, os, re, subprocess, sys, time
from pathlib import Path

REPO = os.path.expanduser(os.environ.get('REPO_MAIN', '~/ios27-redfin'))
import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf
import labstore

PF = get_pf()
T = os.path.dirname(os.path.realpath(__file__))
WT = os.path.expanduser(os.environ.get('WT27', '~/wt27'))
LDIR = os.path.join(REPO, 'docs', 'learnings')
LINDEX = os.path.join(LDIR, 'INDEX.md')
L16DIR = os.path.join(LDIR, 'ios16')     # read-only iOS 16.7 mirror (mirror-ios16-learnings.py)
IOS16 = '[iOS 16]'
STALE_S = 2 * 3600
STATES = ('todo', 'doing', 'blocked', 'paused', 'done')
CLOSE_STATES = ('done', 'paused', 'blocked')
ORDER = {'doing': 0, 'blocked': 1, 'paused': 2, 'todo': 3, 'done': 4}


def _ldir():
    return os.path.join(REPO, 'docs', 'learnings')


def _lindex():
    return os.path.join(_ldir(), 'INDEX.md')


def _l16dir():
    return os.path.join(_ldir(), 'ios16')


def _lab() -> Path:
    return labstore.ensure_lab(pf=PF, repo=REPO)


def check_no_secrets(text, label):
    ss = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'secret-scan.py')
    if not os.path.exists(ss):
        return
    import importlib.util
    spec = importlib.util.spec_from_file_location('secret_scan', ss)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    hits = mod.scan_text(text, label)
    if hits:
        sys.exit('track: refused — secret/PII detected (redact first):\n  ' + '\n  '.join(hits))


def write_learnings_index(ldir=None):
    return str(labstore.write_learnings_index(ldir or _ldir()))


def topic_counts(d):
    return labstore.topic_counts(d)


def git(*a, check=True, cwd=None):
    return subprocess.run(['git', '-C', cwd or REPO, *a], capture_output=True, text=True, check=check).stdout.strip()


def actor():
    return os.environ.get('PA_ACTOR') or os.environ.get('PA_ACTOR_DEFAULT') or 'local'


def stamp(t=None):
    return time.strftime('%Y-%m-%d %H:%M', time.localtime(t or time.time()))


def ago(t):
    s = int(time.time() - t)
    return f'{s // 60} min' if s < 7200 else f'{s // 3600} h' if s < 172800 else f'{s // 86400} d'


def running():
    sys.path.insert(0, T)
    import phonelog
    b = phonelog.seed()
    img, u = phonelog.running_image() or '?', (b.get('uuid') or '')[:8]
    return f'{img} ({u})' if u else img


# ------------------------------------------------------------------------------------------- tasks
def _all_task_files():
    """Return [(tid, abs_path, rel)] merged from $PF27/lab/tasks/ (authoritative) and REPO/tasks/."""
    lab = _lab()
    by_tid = {}
    for base in (str(lab), REPO):
        for sub in ('', 'archive'):
            d = os.path.join(base, 'tasks', sub) if sub else os.path.join(base, 'tasks')
            for p in sorted(glob.glob(os.path.join(d, '*.md'))):
                tid = os.path.basename(p)[:-3]
                if tid in ('README', 'INDEX'):
                    continue
                if tid not in by_tid:
                    rel = f'{sub}/{tid}.md' if sub else f'{tid}.md'
                    by_tid[tid] = (tid, p, rel)
    return sorted(by_tid.values(), key=lambda x: x[0])


def task_file_optional(tid):
    lab = _lab()
    for base in (str(lab), REPO):
        for p in (os.path.join(base, 'tasks', f'{tid}.md'),
                  os.path.join(base, 'tasks', 'archive', f'{tid}.md')):
            if os.path.isfile(p):
                return p
    return None


def task_file(tid):
    p = task_file_optional(tid)
    if p:
        return p
    sys.exit(f'track: no tasks/{tid}.md (or tasks/archive/{tid}.md) in $PF27/lab or {REPO}')


def header(text, key):
    m = re.search(rf'^\|\s*{re.escape(key)}\s*\|\s*(.*?)\s*\|\s*$', text, re.M)
    return m.group(1) if m else ''


def find_task_worktrees(repo, tid):
    """Discover all git worktrees belonging to task `tid` (including ~/wt27/<tid> and .t3/worktrees/*).

    Returns a list of dicts: [{'path': str, 'branch': str, 'head': str}, ...].
    """
    results = []
    seen = set()
    repo_real = os.path.realpath(repo)
    wt_expected = os.path.realpath(os.path.join(WT, tid))
    branch_re = re.compile(rf'^(?:task|t3)/{re.escape(tid)}(?:-.*)?$', re.I)
    path_tok_re = re.compile(rf'(?:^|[/\\_-]){re.escape(tid)}(?:$|[/\\_-])', re.I)

    r = subprocess.run(['git', '-C', repo, 'worktree', 'list', '--porcelain'],
                       capture_output=True, text=True)
    if r.returncode == 0:
        blocks = []
        cur = {}
        for line in r.stdout.splitlines():
            if not line.strip():
                if cur:
                    blocks.append(cur)
                    cur = {}
                continue
            k, _, v = line.partition(' ')
            cur[k] = v.strip()
        if cur:
            blocks.append(cur)

        for blk in blocks:
            wpath = blk.get('worktree')
            if not wpath or not os.path.isdir(wpath):
                continue
            wreal = os.path.realpath(wpath)
            if wreal == repo_real:
                continue
            br = blk.get('branch', '')
            if br.startswith('refs/heads/'):
                br = br[len('refs/heads/'):]
            matched = (
                wreal == wt_expected
                or os.path.basename(wpath) == tid
                or (br and bool(branch_re.match(br)))
                or bool(path_tok_re.search(wpath))
            )
            if matched and wreal not in seen:
                seen.add(wreal)
                results.append({'path': wpath, 'branch': br, 'head': blk.get('HEAD', '')})

    wt_fallback = os.path.join(WT, tid)
    if os.path.isdir(wt_fallback):
        wreal = os.path.realpath(wt_fallback)
        if wreal not in seen and wreal != repo_real:
            br = subprocess.run(['git', '-C', wt_fallback, 'rev-parse', '--abbrev-ref', 'HEAD'],
                                capture_output=True, text=True).stdout.strip()
            seen.add(wreal)
            results.append({'path': wt_fallback, 'branch': br, 'head': ''})
    return results


def task_activity(tid, text):
    """-> (last activity epoch, what, uncommitted file count or None)"""
    acts = []
    log = re.findall(r'^- (\d{4}-\d\d-\d\d \d\d:\d\d) ', text, re.M)
    if log:
        acts.append((time.mktime(time.strptime(log[-1], '%Y-%m-%d %H:%M')), 'checkpoint'))
    wts = find_task_worktrees(REPO, tid)
    branches = [f'task/{tid}'] + [w['branch'] for w in wts if w.get('branch') and w['branch'] != 'HEAD']
    for br in dict.fromkeys(branches):
        ct = subprocess.run(['git', '-C', REPO, 'log', '-1', '--format=%ct', br],
                            capture_output=True, text=True).stdout.strip()
        if ct and ct.isdigit():
            acts.append((int(ct), f'commit on {br}'))
    try:
        for line in open(os.path.join(PF, 'logs', 'journal.jsonl')):
            if tid in line:
                e = json.loads(line)
                acts.append((time.mktime(time.strptime(e['ts'], '%Y-%m-%dT%H:%M:%S')), f"pa {e.get('action')}"))
    except (OSError, ValueError, KeyError):
        pass
    dirty = None
    for w in wts:
        wt = w['path']
        st = subprocess.run(['git', '-C', wt, 'status', '--porcelain'], capture_output=True, text=True).stdout.splitlines()
        dirty = (dirty or 0) + len(st)
        for line in st:
            try:
                acts.append((os.path.getmtime(os.path.join(wt, line[3:].strip())), 'uncommitted edit'))
            except OSError:
                pass
    return (max(acts) if acts else (0, '')), dirty


def cmd_tasks(a):
    rows = []
    for tid, p, _rel in _all_task_files():
        text = open(p, errors='replace').read()
        state, owner = header(text, 'State') or '?', header(text, 'Owner') or '?'
        if state == 'done' and not a.all:
            continue
        (t, what), dirty = task_activity(tid, text)
        stale = state == 'doing' and t and time.time() - t > STALE_S
        title = text.splitlines()[0].lstrip('# ').split(':', 1)[-1].strip()[:46]
        rows.append(f"{tid:<9} {('STALE ' if stale else '') + state:<13} {owner[:22]:<22} "
                    f"{(ago(t) + ' ago (' + what + ')') if t else 'no activity':<34} "
                    f"{'' if dirty is None else str(dirty) + ' uncommitted':<14} {title}")
    print(f"{'task':<9} {'state':<13} {'owner':<22} {'last activity':<34} {'worktree':<14} title")
    print('\n'.join(rows) or '(no open tasks)')
    if any(' STALE ' in f' {r} ' for r in rows):
        print('STALE = doing, but quiet for 2 h (its session probably died). Leave it alone unless the owner assigns it to '
              'you; then: pa27 start ID --resume')


# ---------------------------------------------------------------- merge gate (HK-07)
# MAINTAINER.md merge rule (1): merge task/<ID> only once its image booted `verified`. PWR-09 was merged at e2af32e5
# (2026-12-10) although only c97533d9 (rtr-0057) had booted; e2af32e5 changed xnu/src again and never ran.

def git_rc(*args, cwd=None):
    r = subprocess.run(['git', '-C', cwd or REPO, *args], capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


def canonical_task_id(raw_tid):
    """Map sub-branch IDs like SYS-60-steps4-5 -> SYS-60 when no task file exists for raw_tid."""
    if task_file_optional(raw_tid):
        return raw_tid
    m = re.match(r'^([A-Z]{2,5}-\d{2,3}[a-z]?)-.+$', raw_tid)
    return m.group(1) if m else raw_tid


def task_kernel_files(tid, ref):
    """xnu/src files changed by the task's own commits (subject 'ID: ...') reachable from ref."""
    rc, out = git_rc('log', '--format=%H', '-E', f'--grep=^{re.escape(tid)}[:( ]', ref, '--', 'xnu/src')
    if rc != 0:
        return None
    files = set()
    for c in out.split():
        _, f = git_rc('diff-tree', '--no-commit-id', '--name-only', '-r', c, '--', 'xnu/src')
        files.update(x for x in f.splitlines() if x)
    return sorted(files)


def load_image_kexts_manifest(img_dir):
    """Read and minimally validate `KEXTS-MANIFEST.json` inside an image directory.

    Returns None when the image has no `KEXTS-MANIFEST.json` (monolithic kernel image),
    `{'_invalid': True}` if the file exists but is unreadable/malformed, or the parsed dict.
    """
    kp = os.path.join(img_dir, 'KEXTS-MANIFEST.json')
    if not os.path.exists(kp):
        return None
    try:
        with open(kp, encoding='utf-8') as fh:
            data = json.load(fh)
    except (OSError, ValueError):
        return {'_invalid': True}
    if not isinstance(data, dict) or not isinstance(data.get('kexts'), list):
        return {'_invalid': True}
    return data


_KEXT_HEADER_EXTS = ('.h', '.hh', '.hpp', '.hxx', '.inc')
_KEXT_HEADER_PREFIXES = (
    'xnu/src/bsd/dev/nami/qcom/',
    'xnu/src/bsd/dev/nami/periph/',
    'xnu/src/iokit/Kernel/arm/nami/qcom/',
    'kexts/',
)
_C_LIKE_EXTS = ('.c', '.cc', '.cpp', '.cxx', '.m', '.mm', '.h', '.hh', '.hpp', '.hxx', '.inc', '.s', '.S')
_INCLUDE_LINE_RE = re.compile(r'^\s*#\s*include\s*["<]([^">]+)[">]')
_ERE_META = frozenset(r'\.^$*+?()[]{}|')
_BASE_INCLUDE_ROOTS = (
    'xnu/src',
    'xnu/src/bsd',
    'xnu/src/bsd/dev/nami',
    'xnu/src/iokit',
    'xnu/src/iokit/Kernel/arm/nami',
    'xnu/src/osfmk',
    'xnu/src/pexpert',
)
_NAMI_DRIVER_INCLUDE_ROOTS = (
    'xnu/src/bsd/dev/nami/qcom',
    'xnu/src/bsd/dev/nami/periph',
    'xnu/src/bsd/dev/nami/core',
    'xnu/src/iokit/Kernel/arm/nami/qcom',
)
_NAMI_TREE_PREFIXES = (
    'xnu/src/bsd/dev/nami/',
    'xnu/src/iokit/Kernel/arm/nami/',
    'xnu/src/osfmk/platform/nami/',
    'kexts/',
)


def _ere_escape(text):
    return ''.join(('\\' + ch) if ch in _ERE_META else ch for ch in text)


def _is_candidate_kext_header(path):
    """True iff `path` is a header under a kext-private directory (never core/osfmk/general iokit/bsd)."""
    return (
        isinstance(path, str)
        and path.endswith(_KEXT_HEADER_EXTS)
        and path.startswith(_KEXT_HEADER_PREFIXES)
    )


def _kext_registry_in_repo(sha=None):
    """Return `(ext_xnu_sources, source_to_kexts, kext_include_dirs)` from `kexts/**/kext.toml` at `sha`.

    - `ext_xnu_sources`: set of `xnu/src/...` compilation units claimed by kexts (with pre-SYS-75 fallback).
    - `source_to_kexts`: dict mapping repo-relative kext source paths (`xnu/src/...` and `kexts/...`) -> set of kext names.
    - `kext_include_dirs`: dict mapping kext name -> set of repo-relative include directories.
    """
    import posixpath
    import tomllib

    ext_xnu_sources = set()
    source_to_kexts = {}
    kext_include_dirs = {}

    def _norm_rel(kdir, raw):
        if raw.startswith(('xnu/src/', 'kexts/')):
            return posixpath.normpath(raw)
        return posixpath.normpath(posixpath.join(kdir, raw)) if kdir else posixpath.normpath(raw)

    def _collect_from_toml(rel_toml, text):
        try:
            cfg = tomllib.loads(text)
        except tomllib.TOMLDecodeError:
            return
        kd = cfg.get('kext') if isinstance(cfg.get('kext'), dict) else cfg
        kdir = posixpath.dirname(rel_toml)
        kname = kd.get('name') if isinstance(kd.get('name'), str) and kd.get('name').strip() else posixpath.basename(kdir)
        inc_set = kext_include_dirs.setdefault(kname, set())
        if kdir:
            inc_set.add(kdir)
        for raw_inc in kd.get('include_dirs') or ():
            if isinstance(raw_inc, str) and raw_inc.strip():
                inc_set.add(_norm_rel(kdir, raw_inc.strip()))
        for raw in kd.get('sources') or ():
            if not isinstance(raw, str) or not raw.strip():
                continue
            norm = _norm_rel(kdir, raw.strip())
            if norm.startswith('xnu/src/'):
                ext_xnu_sources.add(norm)
            if norm.startswith(('xnu/src/', 'kexts/')):
                source_to_kexts.setdefault(norm, set()).add(kname)

    if sha:
        rc, listing = git_rc('ls-tree', '-r', '--name-only', sha, '--', 'kexts')
        if rc == 0 and listing:
            for rel in listing.splitlines():
                rel = rel.strip()
                if rel.endswith('/kext.toml') or rel == 'kext.toml':
                    rc_b, blob = git_rc('show', f'{sha}:{rel}')
                    if rc_b == 0:
                        _collect_from_toml(rel, blob)
    else:
        kexts_root = os.path.join(REPO, 'kexts')
        if os.path.isdir(kexts_root):
            for folder, _dirs, files in os.walk(kexts_root):
                if 'kext.toml' not in files:
                    continue
                fp = os.path.join(folder, 'kext.toml')
                rel = os.path.relpath(fp, REPO).replace(os.sep, '/')
                try:
                    with open(fp, encoding='utf-8', errors='replace') as fh:
                        _collect_from_toml(rel, fh.read())
                except OSError:
                    continue

    if ext_xnu_sources or source_to_kexts:
        return ext_xnu_sources, source_to_kexts, kext_include_dirs

    # Legacy fallback for historical pre-SYS-75 commits without kexts/**/kext.toml
    opts = {'config_nami_drivers', 'config_nami_corecrypto', 'config_nami_amfi'}
    for rel_conf in (
        'xnu/src/bsd/conf/files',
        'xnu/src/iokit/conf/files.arm64',
        'xnu/src/libkern/conf/files',
    ):
        text = None
        if sha:
            rc, blob = git_rc('show', f'{sha}:{rel_conf}')
            if rc == 0:
                text = blob
        if text is None:
            p = os.path.join(REPO, rel_conf)
            if not os.path.isfile(p):
                continue
            try:
                with open(p, encoding='utf-8', errors='replace') as fh:
                    text = fh.read()
            except OSError:
                continue
        for line in text.splitlines():
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            toks = s.split()
            if any(o in opts for o in toks[1:]):
                ext_xnu_sources.add(f'xnu/src/{toks[0]}')
    return ext_xnu_sources, source_to_kexts, kext_include_dirs


def _external_kext_sources_in_repo(sha=None):
    """Return external kext source paths claimed by `kexts/**/kext.toml` at `sha` (or REPO).

    Falls back to legacy `xnu/src/{bsd,iokit,libkern}/conf/files*` `config_nami_*` parsing
    only when `kexts/` has no `kext.toml` manifests (historical pre-SYS-75 commits).
    """
    return _kext_registry_in_repo(sha)[0]


def _device_kext_names_in_repo(sha, device):
    """Return set of kext names selected in `devices/<device>/kexts.toml` at `sha`, or None."""
    if not isinstance(device, str) or not device.strip():
        return None
    import tomllib

    rel = f'devices/{device.strip()}/kexts.toml'
    rc, blob = git_rc('show', f'{sha}:{rel}')
    if rc != 0 or not blob:
        return None
    try:
        cfg = tomllib.loads(blob)
    except tomllib.TOMLDecodeError:
        return None
    pack = cfg.get('pack') if isinstance(cfg.get('pack'), dict) else cfg
    names = pack.get('kexts')
    if not isinstance(names, list):
        return None
    out = {n.strip() for n in names if isinstance(n, str) and n.strip()}
    return out or None


def _include_resolves_to(includer_path, inc_raw, target_path, source_to_kexts, all_kext_inc_dirs):
    """True iff `#include` target `inc_raw` from `includer_path` can resolve to `target_path`."""
    import posixpath

    inc = inc_raw.strip()
    if not inc:
        return False
    inc_dir = posixpath.dirname(includer_path)
    if posixpath.normpath(posixpath.join(inc_dir, inc)) == target_path:
        return True
    for root in _BASE_INCLUDE_ROOTS:
        if posixpath.normpath(posixpath.join(root, inc)) == target_path:
            return True
    if includer_path in source_to_kexts or includer_path.startswith(_NAMI_TREE_PREFIXES):
        for root in _NAMI_DRIVER_INCLUDE_ROOTS:
            if posixpath.normpath(posixpath.join(root, inc)) == target_path:
                return True
        for root in all_kext_inc_dirs:
            if posixpath.normpath(posixpath.join(root, inc)) == target_path:
                return True
    return False


def _find_includers_at_commit(sha, target_headers, search_roots, source_to_kexts, all_kext_inc_dirs):
    """Return `{header: set(includer_paths)}` at commit `sha`, or None on git error."""
    import posixpath

    by_bn = {}
    for hdr in target_headers:
        by_bn.setdefault(posixpath.basename(hdr), []).append(hdr)
    if not by_bn:
        return {}
    alt = '|'.join(_ere_escape(bn) for bn in sorted(by_bn))
    pattern = r'^[[:space:]]*#[[:space:]]*include[[:space:]]*["<]([^">]*/)?(' + alt + r')[">]'
    r = subprocess.run(
        ['git', '-C', REPO, 'grep', '-z', '-I', '-n', '-E', pattern, sha, '--', *search_roots],
        capture_output=True,
        text=True,
        errors='replace',
    )
    if r.returncode not in (0, 1):
        return None
    out = {hdr: set() for hdr in target_headers}
    if r.returncode == 1 or not r.stdout:
        return out

    prefix = f'{sha}:'
    for raw_line in r.stdout.splitlines():
        parts = raw_line.split('\x00', 2)
        if len(parts) != 3:
            continue
        sha_path, _lineno, content = parts
        if not sha_path.startswith(prefix):
            continue
        includer = sha_path[len(prefix):]
        if not includer.endswith(_C_LIKE_EXTS):
            continue
        m = _INCLUDE_LINE_RE.match(content)
        if not m:
            continue
        inc_raw = m.group(1)
        bn = posixpath.basename(inc_raw)
        for tgt in by_bn.get(bn, ()):
            if includer == tgt:
                continue
            if _include_resolves_to(includer, inc_raw, tgt, source_to_kexts, all_kext_inc_dirs):
                out[tgt].add(includer)
    return out


def _classify_kext_headers_in_repo(sha, files, ext_kext_sources, source_to_kexts, kext_include_dirs):
    """Map kext-private headers in `files` at `sha` to their sorted owning kext name list.

    Conservative & sound:
    - Only headers under `xnu/src/bsd/dev/nami/{qcom,periph}/`, `xnu/src/iokit/Kernel/arm/nami/qcom/`,
      or `kexts/` are candidates. Headers under `core/`, `osfmk/`, general `iokit/`, `bsd/`, etc.
      are never mapped here and remain base-kernel files.
    - Walks `#include` includers recursively (transitively through intermediate headers) at `sha`.
    - If ANY base-kernel file (source or header outside kext sources and candidate kext headers)
      includes the header directly or transitively, it is omitted so it remains a base-kernel file.
    - If zero kext sources include the header (or the header does not exist at `sha`), it is omitted
      so `merge-check` stays conservative.
    """
    if not source_to_kexts:
        return {}
    candidates = [
        f for f in files
        if f not in ext_kext_sources
        and _is_candidate_kext_header(f)
        and git_rc('cat-file', '-e', f'{sha}:{f}')[0] == 0
    ]
    if not candidates:
        return {}

    search_roots = [d for d in ('xnu/src', 'kexts') if git_rc('cat-file', '-e', f'{sha}:{d}')[0] == 0]
    if not search_roots:
        return {}

    all_kext_inc_dirs = sorted({d for ds in kext_include_dirs.values() for d in ds})
    includers_cache = {}
    pending_lookup = set(candidates)

    while pending_lookup:
        found = _find_includers_at_commit(sha, sorted(pending_lookup), search_roots, source_to_kexts, all_kext_inc_dirs)
        if found is None:
            return {}
        includers_cache.update(found)
        next_lookup = set()
        for incs in found.values():
            for inc_f in incs:
                if inc_f not in source_to_kexts and _is_candidate_kext_header(inc_f) and inc_f not in includers_cache:
                    next_lookup.add(inc_f)
        pending_lookup = next_lookup

    header_owners = {}
    for hdr in candidates:
        visited = {hdr}
        queue = [hdr]
        owner_kexts = set()
        base_included = False
        while queue:
            cur = queue.pop()
            for inc_f in includers_cache.get(cur, ()):
                if inc_f in source_to_kexts:
                    owner_kexts.update(source_to_kexts[inc_f])
                elif _is_candidate_kext_header(inc_f):
                    if inc_f not in visited:
                        visited.add(inc_f)
                        queue.append(inc_f)
                else:
                    base_included = True
                    break
            if base_included:
                break
        if not base_included and owner_kexts:
            header_owners[hdr] = sorted(owner_kexts)
    return header_owners


def _git_diff_files(rev_a, rev_b, paths):
    """Return list of files in `paths` that differ between `rev_a` and `rev_b` (None on git error)."""
    if not paths:
        return []
    r = subprocess.run(
        ['git', '-C', REPO, 'diff', '--name-only', rev_a, rev_b, '--', *paths],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        return None
    return [ln for ln in r.stdout.splitlines() if ln]


def verified_images():
    """[(image, source sha, when, kexts_manifest)] for every image the journal saw boot `verified`, newest first."""
    seen = {}
    for jp in sorted(glob.glob(os.path.join(PF, 'logs', 'journal*.jsonl'))):
        with open(jp, errors='replace') as f:
            for ln in f:
                if '"boot-seen"' not in ln or ' verified' not in ln:
                    continue
                try:
                    r = json.loads(ln)
                except ValueError:
                    continue
                m = re.match(r'(\S+) verified\b', r.get('detail') or '')
                if m:
                    seen[m.group(1)] = r.get('ts', '')
    out = []
    for img, ts in sorted(seen.items(), key=lambda kv: kv[1], reverse=True):
        img_dir = os.path.join(PF, img)
        src = ''
        try:
            with open(os.path.join(img_dir, 'README.txt'), encoding='utf-8', errors='replace') as fh:
                m = re.search(r'^\s*(?:build\s+)?source\s+([0-9a-f]{7,40})[ \t]*$', fh.read(), re.M)
            src = m.group(1) if m else ''
        except OSError:
            pass
        if not src:
            try:
                with open(os.path.join(img_dir, 'TRAIN-MANIFEST.json'), encoding='utf-8') as fh:
                    src = json.load(fh).get('train_sha', '')
            except (OSError, ValueError):
                pass
        if src:
            km = load_image_kexts_manifest(img_dir)
            out.append((img, src, ts, km))
    return out


def _eval_image_for_merge(
    tid,
    sha,
    files,
    img,
    src,
    ts,
    km,
    ext_kext_sources,
    header_owners=None,
    device_kexts_cache=None,
):
    """Evaluate one verified image against `files` at `sha`.

    Returns `(ok, pass_message, fail_reason)`.
    """
    if git_rc('cat-file', '-e', f'{src}^{{commit}}')[0] != 0:
        return False, None, f'{img}: base commit {src[:8]} not present in repo'

    when = ts.replace('T', ' ')[:16]
    if km is None:
        diff = _git_diff_files(src, sha, files)
        if diff == []:
            return True, (
                f'merge-check {tid}: ok: {img} (built from {src[:8]}) booted verified {when} '
                f'with the kernel files of {sha[:8]} ({len(files)} files)'
            ), None
        shown = ', '.join((diff or files)[:4])
        return False, None, f'{img} (monolithic {src[:8]}): differs in {len(diff or files)} file(s): {shown}'

    if km.get('_invalid'):
        return False, None, f'{img}: corrupt or invalid KEXTS-MANIFEST.json'

    if header_owners is None:
        _ext, _src_to_k, _k_inc = _kext_registry_in_repo(sha)
        header_owners = _classify_kext_headers_in_repo(sha, files, ext_kext_sources, _src_to_k, _k_inc)

    source_to_entries = {}
    name_to_entries = {}
    for ent in km.get('kexts', []):
        if not isinstance(ent, dict):
            continue
        kname = ent.get('name')
        if isinstance(kname, str) and kname:
            name_to_entries.setdefault(kname, []).append(ent)
        for sp in ent.get('sources') or []:
            if isinstance(sp, str) and sp:
                source_to_entries.setdefault(sp, []).append(ent)

    dev_name = km.get('device') if isinstance(km.get('device'), str) else None
    dev_kexts = None
    if dev_name:
        if device_kexts_cache is not None and dev_name in device_kexts_cache:
            dev_kexts = device_kexts_cache[dev_name]
        else:
            dev_kexts = _device_kext_names_in_repo(sha, dev_name)
            if device_kexts_cache is not None:
                device_kexts_cache[dev_name] = dev_kexts

    base_files = []
    unbundled_kext_files = []
    kext_groups = {}  # kext_name -> (entry, [files])
    kext_files_seen = set()
    reasons = []

    for f in files:
        owners = source_to_entries.get(f)
        if owners:
            if len(owners) > 1:
                reasons.append(f'duplicate kext ownership for {f}')
                continue
            ent = owners[0]
            kname = ent.get('name') or ent.get('filename') or '?'
            kext_groups.setdefault(kname, (ent, []))[1].append(f)
            kext_files_seen.add(f)
            continue

        hdr_kexts = header_owners.get(f)
        if hdr_kexts:
            required_kexts = hdr_kexts
            if dev_kexts:
                in_dev = [kn for kn in hdr_kexts if kn in dev_kexts]
                if in_dev:
                    required_kexts = in_dev
            missing_kexts = []
            for kn in required_kexts:
                ents = name_to_entries.get(kn)
                if not ents:
                    missing_kexts.append(kn)
                    continue
                if len(ents) > 1:
                    reasons.append(f'duplicate kext manifest entry for {kn}')
                    continue
                kext_groups.setdefault(kn, (ents[0], []))[1].append(f)
                kext_files_seen.add(f)
            if missing_kexts:
                unbundled_kext_files.append(f'{f} (missing {", ".join(missing_kexts)})')
            continue

        if f in ext_kext_sources:
            unbundled_kext_files.append(f)
        else:
            base_files.append(f)

    if unbundled_kext_files:
        shown = ', '.join(unbundled_kext_files[:4])
        reasons.append(f'external kext source(s) not bundled in KEXTS-MANIFEST.json: {shown}')

    if base_files:
        bdiff = _git_diff_files(src, sha, base_files)
        if bdiff != []:
            shown = ', '.join((bdiff or base_files)[:4])
            reasons.append(f'base-kernel file(s) differ from booted base {src[:8]}: {shown}')

    verified_kexts = []
    for kname, (ent, raw_kfiles) in sorted(kext_groups.items()):
        kfiles = sorted(set(raw_kfiles))
        if ent.get('dirty') is not False:
            reasons.append(f'kext {kname} was built dirty (dirty={ent.get("dirty")!r}); commit and rebuild cleanly')
            continue
        ksha = ent.get('git_sha')
        khash = ent.get('sha256')
        if (
            not isinstance(khash, str)
            or not re.fullmatch(r'[0-9a-f]{64}', khash)
            or not isinstance(ksha, str)
            or not re.fullmatch(r'[0-9a-f]{7,40}', ksha)
            or git_rc('cat-file', '-e', f'{ksha}^{{commit}}')[0] != 0
        ):
            reasons.append(f'kext {kname} lacks valid provenance/commit ({ksha!r})')
            continue
        kdiff = _git_diff_files(ksha, sha, kfiles)
        if kdiff != []:
            shown = ', '.join((kdiff or kfiles)[:4])
            reasons.append(f'kext {kname} (built from {ksha[:8]}) differs from {sha[:8]} in: {shown}')
            continue
        verified_kexts.append((kname, ksha[:8], len(kfiles)))

    if reasons:
        return False, None, f'{img} (base {src[:8]}): ' + '; '.join(reasons)

    kext_file_count = len(kext_files_seen)
    if verified_kexts:
        kdesc = ', '.join(f'{kn}@{ks}' for kn, ks, _ in verified_kexts)
        if base_files:
            scope = f'{len(base_files)} base, {kext_file_count} kext files'
        else:
            scope = f'{kext_file_count} kext file{"s" if kext_file_count != 1 else ""}'
        return True, (
            f'merge-check {tid}: ok: {img} (base {src[:8]}, kexts: {kdesc}) booted verified {when} '
            f'with the files of {sha[:8]} ({scope})'
        ), None

    return True, (
        f'merge-check {tid}: ok: {img} (built from {src[:8]}) booted verified {when} '
        f'with the kernel files of {sha[:8]} ({len(base_files)} base files)'
    ), None


def merge_check(tid, ref=None):
    """(ok, message) for merge rule (1)."""
    raw_tid = tid
    canon_tid = canonical_task_id(raw_tid)
    ref = ref or f'task/{raw_tid}'
    rc, sha = git_rc('rev-parse', '--verify', '--quiet', f'{ref}^{{commit}}')
    if rc != 0:
        return False, f'merge-check {raw_tid}: {ref} is not a commit here (pass --ref SHA)'
    files = task_kernel_files(canon_tid, sha)
    if files is None:
        return False, f'merge-check {raw_tid}: git log failed for {ref}'
    if canon_tid != raw_tid:
        raw_files = task_kernel_files(raw_tid, sha)
        if raw_files:
            files = sorted(set(files) | set(raw_files))
    label = f'{raw_tid} ({canon_tid})' if canon_tid != raw_tid else raw_tid
    if not files:
        return True, f'merge-check {label}: no xnu/src commits of its own at {sha[:8]}; rule (1) is the boot of whatever it changed'
    imgs = verified_images()
    ext_kext_sources, src_to_kexts, kext_inc_dirs = _kext_registry_in_repo(sha)
    header_owners = _classify_kext_headers_in_repo(sha, files, ext_kext_sources, src_to_kexts, kext_inc_dirs)
    device_kexts_cache = {}
    fail_notes = []
    for entry in imgs:
        img, src, ts = entry[0], entry[1], entry[2]
        km = entry[3] if len(entry) > 3 else None
        ok, msg, reason = _eval_image_for_merge(
            label,
            sha,
            files,
            img,
            src,
            ts,
            km,
            ext_kext_sources,
            header_owners=header_owners,
            device_kexts_cache=device_kexts_cache,
        )
        if ok:
            return True, msg
        if reason and len(fail_notes) < 3:
            fail_notes.append(reason)
    detail = (' Latest checked: ' + ' | '.join(fail_notes) + '.') if fail_notes else ''
    return False, (
        f'merge-check {label}: REFUSED: no verified boot of the task\'s kernel/kext files as they are at {sha[:8]} '
        f'({len(files)} files under xnu/src; checked {len(imgs)} verified images).{detail} '
        f'MAINTAINER.md merge rule (1): boot the current {ref} (for kext-only edits: pa27 kexts --only <Kext> '
        f'+ MKIMAGE_KEXTS=... pa27 mkimage ... + pa27 boot; for base-kernel edits: pa27 train enqueue {canon_tid} + '
        f'pa27 train boot), see it verified, run the smoke test, then merge.'
    )


def check_hmetal_seed_key(sha):
    """Warn if $PF/hmetal-cache-seed.key does not match the format/Mesa key at sha (GPU-23)."""
    import seed_check
    st = seed_check.compute_seed_status(ref=sha, repo=REPO, pf=PF)
    if st['status'] == 'UNAVAILABLE' or st['ok']:
        return None
    return (f"WARNING: stale $PF27/hmetal-cache-seed.key ({st['have'] or 'missing'} != {st['want']}); "
            'rebuild with: pa27 seed-check --rebuild')


def cmd_merge_check(a):
    ok, msg = merge_check(a.id, a.ref)
    print(msg)
    ref = a.ref or f'task/{a.id}'
    rc, sha = git_rc('rev-parse', '--verify', '--quiet', f'{ref}^{{commit}}')
    if rc == 0:
        warn = check_hmetal_seed_key(sha)
        if warn:
            print(warn)
    sys.exit(0 if ok else 1)


def _repo_is_clean_on_main():
    if not os.path.exists(os.path.join(REPO, '.git')):
        return False
    br = git('branch', '--show-current', check=False)
    if br != 'main':
        return False
    st = git('status', '--porcelain', check=False)
    return st == ''


def cmd_checkpoint(a):
    check_no_secrets(' '.join(a.text), f'tasks/{a.id}.md')
    lab = _lab()
    p = task_file(a.id)
    text = ' '.join(a.text)
    is_merged_done = bool(a.state == 'done' and re.match(r'\s*merged\b', text, re.I))
    if is_merged_done:
        m = re.search(r'task/' + re.escape(a.id) + r'(?:-[\w-]+)?\s*\(([0-9a-f]{7,40})\b[^)]*\)', text)
        ref = f'task/{a.id}' if git_rc('rev-parse', '--verify', '--quiet', f'task/{a.id}')[0] == 0 else (m.group(1) if m else None)
        ok, msg = merge_check(a.id, ref) if ref else (False, f'merge-check {a.id}: name the merged commit as '
                                                             f'"task/{a.id} (SHA)" in the text')
        if not ok and not a.owner_approved:
            sys.exit(msg + '\ncheckpoint NOT written. If the owner approved this merge anyway: --owner-approved "WHO: WHY"')
        if not ok:
            text += f' [merge gate overridden: {a.owner_approved}]'
    if a.state in CLOSE_STATES:
        since = last_closeout(a.id)
        n = task_learnings_since(a.id, since)
        if not n and not a.no_new_learnings:
            sys.exit(f'checkpoint NOT written: {a.id} recorded no learning since '
                     f'{"its last close-out (" + stamp(since) + ")" if since else "it started"}.\n'
                     'Close out with what you found out about how something works that the next session would otherwise '
                     'rediscover (a prerequisite, ABI, address, constraint, cause -> effect, dead end):\n'
                     f'  pa27 learn TOPIC "..." --evidence "..."      (MAINTAINER.md "Learnings"; not state: that is this checkpoint)\n'
                     f'If there was genuinely nothing new: --no-new-learnings "WHY"')
        if not n:
            text += f' [no new learnings: {a.no_new_learnings}]'
    verification_hints(text)
    old_name_note(text)
    line = f"- {stamp()} {actor()} [{running()}]: {text}\n"

    # Ensure task file lives inside $PF27/lab/tasks/ before editing
    lab_real = os.path.realpath(str(lab))
    if not os.path.realpath(p).startswith(lab_real + os.sep):
        rel_sub = 'archive' if os.path.basename(os.path.dirname(p)) == 'archive' else ''
        dst = os.path.join(str(lab), 'tasks', rel_sub, os.path.basename(p)) if rel_sub else os.path.join(str(lab), 'tasks', os.path.basename(p))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'w', encoding='utf-8').write(open(p, encoding='utf-8', errors='replace').read())
        p = dst

    rel_p = os.path.relpath(p, str(lab))
    with labstore.lab_lock(lab.parent):
        s = open(p, encoding='utf-8', errors='replace').read()
        if a.state:
            s = re.sub(r'^(\|\s*State\s*\|\s*).*?(\s*\|\s*)$', rf'\g<1>{a.state}\g<2>', s, count=1, flags=re.M)
            if a.state == 'doing':
                s = re.sub(r'^(\|\s*Owner\s*\|\s*).*?(\s*\|\s*)$', rf'\g<1>{actor()}\g<2>', s, count=1, flags=re.M)
        if '## Result log' not in s:
            s = s.rstrip('\n') + '\n\n## Result log\n\n'
        open(p, 'w', encoding='utf-8').write(s.rstrip('\n') + '\n' + line)
        labstore._lab_commit_unlocked(
            lab,
            [rel_p],
            f'{a.id}: checkpoint{" (" + a.state + ")" if a.state else ""}: {text[:60]}',
            scan=True,
        )

    print(f'checkpoint in $PF27/lab/{rel_p} (committed to $PF27/lab){"; state " + a.state if a.state else ""}')

    if is_merged_done and labstore.read_queue(lab):
        if _repo_is_clean_on_main():
            fl = labstore.flush_learnings(pf=PF, repo=REPO, into_repo=REPO, commit=True)
            if fl['flushed']:
                print(f"auto-flushed {fl['flushed']} queued learning(s) ({', '.join(fl['topics'])}) to main")
        else:
            print('note: queued learnings remain in $PF27/lab (repo is not clean on main); run `pa27 learn --flush` when ready')

    if a.state == 'done':
        print(f'Next: pa27 end {a.id}, then remove the merged worktree ~/wt27/{a.id} (git worktree remove + git branch -d)')


def last_closeout(tid):
    """epoch of the task's last done/paused/blocked checkpoint commit in $PF27/lab or REPO (0: none)"""
    lab = _lab()
    pat = f'^{tid}: checkpoint \\((paused|blocked|done)\\)'
    best = 0
    for cwd in (str(lab), REPO):
        if not os.path.exists(os.path.join(cwd, '.git')):
            continue
        out = git('log', '-1', '--format=%ct', '-E', f'--grep={pat}', '--',
                  f'tasks/{tid}.md', f'tasks/archive/{tid}.md', check=False, cwd=cwd)
        if out.isdigit():
            best = max(best, int(out))
    return best


def _epoch(st):
    try:
        return time.mktime(time.strptime(st.strip(), '%Y-%m-%d %H:%M'))
    except ValueError:
        return 0


def task_learnings_since(tid, since):
    """new entries and CONTRADICTED notes written by TID/* after the minute of SINCE (stamps have minute resolution;
    a learning written in the same minute as the last close-out belonged to it). Confirms alone do not count.
    Checks BOTH committed REPO/docs/learnings/*.md and queued $PF27/lab/learnings-queue.jsonl."""
    n, after = 0, (since - since % 60 + 60) if since else 0
    for f in glob.glob(os.path.join(_ldir(), '*.md')):
        for _, h, body in entries(open(f, errors='replace').read()):
            p = h.split(' · ')
            if len(p) >= 3 and p[2].startswith(tid + '/') and _epoch(p[1]) >= after:
                n += 1
            for l in body:
                m = re.match(r'- CONTRADICTED (\d{4}-\d\d-\d\d \d\d:\d\d) by (\S+)', l)
                if m and m.group(2).startswith(tid + '/') and _epoch(m.group(1)) >= after:
                    n += 1
    lab = _lab()
    for item in labstore.read_queue(lab):
        action = item.get('action') or 'add'
        if action not in ('add', 'contradict'):
            continue
        who = item.get('actor') or ''
        itask = item.get('task') or ''
        if (who.startswith(tid + '/') or itask == tid) and _epoch(item.get('ts') or '') >= after:
            n += 1
    return n


def verification_hints(text):
    """MAINTAINER.md "Verification levels": never blocks, only reminds"""
    if re.search(r'human[- ]verified', text, re.I) and not re.search(r'\bowner\b', text, re.I):
        print('note: "human-verified" is only for what the owner confirmed: say so (e.g. "owner confirmed haptic feel")',
              file=sys.stderr)
    for m in re.finditer(r'(?<!human-)(?<!human )\bverified\b(.{0,60})', text, re.I):
        ctx = text[max(0, m.start() - 60):m.end() + 60]
        if not re.search(r'userland|driver|host|owner|human|from iOS|in iOS|screenshot|shot|oslog|klog|sysctl|probe|'
                         r'test|bench|app|UI|\.png', ctx, re.I):
            print('note: say how it was verified: (userland) seen from iOS, (driver) probe/sysctl/klog only, or '
                  'human-verified (owner). MAINTAINER.md "Verification levels"', file=sys.stderr)
            break


def render_index():
    """Render a Markdown table of all tasks from $PF27/lab/tasks/ merged with REPO/tasks/."""
    rows = []
    for tid, p, rel in _all_task_files():
        t = open(p, errors='replace').read()
        title = t.splitlines()[0].lstrip('# ').split(':', 1)[-1].strip()
        pr = header(t, 'Priority')
        rows.append((ORDER.get(header(t, 'State'), 9), pr.split(' of ')[0] if pr.startswith('tier') else 'tier ?', tid,
                     f"| [{tid}]({rel}) | {title} | {header(t, 'Owner')} | {pr.split(' (')[0] or '-'} | "
                     f"{header(t, 'Value / complexity') or '-'} | {header(t, 'Phone use') or '-'} | "
                     f"{header(t, 'Owner needed') or '-'} | {header(t, 'Depends on') or '-'} |", header(t, 'State')))
    out = ['# Task index', '',
           'Generated on demand from `$PF27/lab/tasks/` (`track.py index`).',
           'The task file is the truth. Live view with activity and STALE flags: `pa27 tasks` (`--all` for done ones).', '']
    for st in ORDER:
        rs = sorted(r for r in rows if r[4] == st)
        if not rs:
            continue
        out += [f'## {st} ({len(rs)})', '', '| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |',
                '|---|---|---|---|---|---|---|---|'] + [r[3] for r in rs] + ['']
    return '\n'.join(out)


def cmd_index(a):
    doc = render_index()
    if getattr(a, 'stdout', False):
        sys.stdout.write(doc)
        return
    lab = _lab()
    idx_path = lab / 'tasks' / 'INDEX.md'
    with labstore.lab_lock(lab.parent):
        idx_path.write_text(doc, encoding='utf-8')
        labstore._lab_commit_unlocked(lab, ['tasks/INDEX.md'], 'tasks: regenerate INDEX.md', scan=False)
    print(f'$PF27/lab/tasks/INDEX.md rewritten (committed to $PF27/lab if it changed)')


TEMPLATE = '''# {id}: {title}

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/{id}` (worktree `~/wt27/{id}`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task {id}` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/{id}` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{{core,qcom,periph}}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

(say how each item is checked: human-verified = the owner confirmed it; verified (userland) = seen working from iOS;
verified (driver) = probe/sysctl/klog only. MAINTAINER.md "Verification levels")

## Stop and report if

## Result log

'''


def cmd_newtask(a):
    if not re.fullmatch(r'[A-Z]{2,4}-\d{2}[a-z]?', a.id):
        sys.exit('track: ID = area + number, e.g. TEL-12, PWR-07, SYS-07 (run `pa27 tasks --all` for existing IDs)')
    lab = _lab()
    if task_file_optional(a.id):
        sys.exit(f'track: tasks/{a.id}.md exists (or archived)')
    title = ' '.join(a.title)
    check_no_secrets(title, f'tasks/{a.id}.md')
    p = lab / 'tasks' / f'{a.id}.md'
    with labstore.lab_lock(lab.parent):
        p.write_text(TEMPLATE.format(id=a.id, title=title), encoding='utf-8')
        labstore._lab_commit_unlocked(lab, [f'tasks/{a.id}.md'], f'{a.id}: new task: {title[:60]}', scan=True)
    print(f'$PF27/lab/tasks/{a.id}.md created (committed to $PF27/lab): fill in the brief, then pa27 checkpoint {a.id} ... --state doing')


def warn_before_nami(wt, tid):
    """a branch cut before the NamiOS rename has the old layout and switches"""
    if not os.path.exists(os.path.join(wt, 'xnu', 'src', 'bsd', 'dev', 'nami')):
        print(f'NAMES: task/{tid} is from before the NamiOS rename (old folders, kern.sweet_*): merge main into it before '
              'you go on, then pa27 names --rewrite the files it changed (MAINTAINER.md "A branch from before the rename")')


def cmd_worktree(a):
    """`pa27 start`: reuse an existing worktree (incl. .t3/worktrees/*) or create ~/wt27/<ID> if missing."""
    if not task_file_optional(a.id):
        return                              # not a task of ours (or a typo): nothing to make
    existing = find_task_worktrees(REPO, a.id)
    if existing:
        for w in existing:
            print(f"worktree: {w['path']} (already there, on {w['branch'] or '?'})")
            warn_before_nami(w['path'], a.id)
        return
    wt, branch = os.path.join(WT, a.id), f'task/{a.id}'
    git_cmd = ['git', '-C', REPO]
    has = subprocess.run(git_cmd + ['rev-parse', '-q', '--verify', f'refs/heads/{branch}'], capture_output=True).returncode == 0
    r = subprocess.run(git_cmd + ['worktree', 'add', wt] + ([branch] if has else ['-b', branch, 'main']), capture_output=True, text=True)
    if r.returncode:
        print(f'worktree: NOT made: {(r.stderr or r.stdout).strip().splitlines()[-1][:200]}')
    else:
        print(f'worktree: {wt} made on {branch} ({"the existing branch" if has else "new, from main"}): cd there')
        warn_before_nami(wt, a.id)


def cmd_resume(a):
    p = task_file(a.id)
    text = open(p, errors='replace').read()
    print(f"{text.splitlines()[0]}\nstate {header(text, 'State')}, owner {header(text, 'Owner')}, branch {header(text, 'Branch')}")
    log = re.findall(r'^- \d{4}-.*$', text, re.M)
    print('last checkpoints:' if log else 'no checkpoints yet: read the brief above the result log')
    for l in log[-6:]:
        print('  ' + l[2:][:200])
    wts = find_task_worktrees(REPO, a.id)
    if wts:
        for w in wts:
            wt = w['path']
            head_info = subprocess.run(['git', '-C', wt, 'log', '-1', '--format=%h %cr: %s'], capture_output=True, text=True).stdout.strip()
            print(f"worktree {wt} ({w['branch'] or '?'}): {head_info}")
            st = subprocess.run(['git', '-C', wt, 'status', '--short'], capture_output=True, text=True).stdout.splitlines()
            print(f'  {len(st)} uncommitted: ' + ', '.join(s[3:] for s in st[:12]) if st else '  clean')
    else:
        wt = os.path.join(WT, a.id)
        print(f'no worktree yet: git -C {REPO} worktree add {wt} -b task/{a.id} main')
    try:
        js = [json.loads(l) for l in open(os.path.join(PF, 'logs', 'journal.jsonl')) if a.id in l]
        if js:
            print('phone actions for this task (pa27 log --task):')
            for e in js[-6:]:
                print(f"  {e['ts'][5:16]} {e.get('action')} {e.get('args', '')} {e.get('detail', '')}"[:200])
    except (OSError, ValueError):
        pass
    print('Check pa27 snap for temp overrides and the boot it left. Continue, then pa27 checkpoint as you go.')


# ------------------------------------------------------------------------------------------- learnings
def nami():
    """the old -> NamiOS name table (None if it cannot be read: it only decorates output)"""
    global _NAMI
    if _NAMI is None:
        try:
            import nami_names
            _NAMI = nami_names.Names()
        except (ImportError, OSError, ValueError, re.error):
            _NAMI = False
    return _NAMI or None


_NAMI = None


def now(text):
    n = nami()
    return n.now(text) if n else text


def old_name_note(text):
    """never blocks: new records should use today's names (AGENTS.md "NamiOS names and architecture")"""
    n = nami()
    seen = dict((o, w) for _, o, w in n.left(text)) if n else {}
    if seen:
        print('note: old names in this text: ' + ', '.join(f'{o} is now {w}' for o, w in list(seen.items())[:6])
              + ' (pa27 names NAME)', file=sys.stderr)


LHEAD = labstore.LHEAD


def topic_file(topic):
    if not re.fullmatch(r'[a-z0-9][a-z0-9-]{1,40}', topic):
        sys.exit('track: topic = lowercase words joined by -, e.g. cellular, boot, toybox, metal, bluetooth')
    return os.path.join(_ldir(), f'{topic}.md')


def entries(text):
    """[(n, header line, body lines)]"""
    return labstore.entries(text)


def _known_entry_numbers(topic, queued):
    nums = set()
    p = topic_file(topic)
    if os.path.exists(p):
        nums.update(e[0] for e in entries(open(p, errors='replace').read()))
    next_n = max(nums or {0})
    for q in queued:
        if q.get('topic') == topic and (q.get('action') or 'add') == 'add':
            next_n += 1
            nums.add(next_n)
    return nums


def cmd_learn(a):
    if getattr(a, 'flush', False):
        target = a.repo_dir or REPO
        res = labstore.flush_learnings(pf=PF, repo=REPO, into_repo=target, commit=not a.no_commit)
        if not res['flushed']:
            print('learnings queue is empty; nothing to flush')
            return
        how = 'committed' if res['committed'] else ('staged' if res['staged'] else 'written')
        print(
            f"flushed {res['flushed']} learning(s) ({', '.join(res['topics'])}) into {res['target']}/docs/learnings/ "
            f"({how}; INDEX.md regenerated)"
        )
        return

    if not a.topic:
        sys.exit('track: pa27 learn TOPIC "what you found" --evidence "..." (or pa27 learn --flush [--repo-dir DIR])')

    topic_file(a.topic)  # validates topic format
    raw_text = ' '.join(a.text or [])
    check_no_secrets(raw_text + '\n' + (a.evidence or ''), f'docs/learnings/{a.topic}.md')
    lab = _lab()
    queued_before = labstore.read_queue(lab)
    who, img = actor(), running()
    task_id = who.split('/')[0] if '/' in who else ''
    old_name_note(raw_text + '\n' + (a.evidence or ''))

    if a.confirm or a.contradict:
        n = a.confirm or a.contradict
        if n not in _known_entry_numbers(a.topic, queued_before):
            sys.exit(f'track: no L{n} in {a.topic}')
        if a.contradict and not raw_text:
            sys.exit('track: --contradict N requires a reason (WHY...)')
        what = 'confirm' if a.confirm else 'contradict'
        entry = {
            'ts': stamp(),
            'actor': who,
            'task': task_id,
            'running': img,
            'topic': a.topic,
            'action': what,
            'target_n': n,
            'text': raw_text,
            'evidence': a.evidence or '',
            'status': a.status,
        }
    else:
        if not a.text or not a.evidence:
            sys.exit('track: pa27 learn TOPIC "what you found" --evidence "the command or log that shows it"')
        why = not_a_learning(raw_text)
        if why and not a.not_state:
            sys.exit(f'track: refused: {why}\n' + LEARN_RULE +
                     '\nIf it really explains how something works, rephrase it to lead with that, or pass '
                     '--not-state "WHY".')
        what = 'add'
        entry = {
            'ts': stamp(),
            'actor': who,
            'task': task_id,
            'running': img,
            'topic': a.topic,
            'action': 'add',
            'text': raw_text,
            'evidence': a.evidence,
            'status': a.status,
        }

    # Check related entries BEFORE appending so we compare against committed + previously queued entries
    rel = related(raw_text, queued_override=queued_before) if what == 'add' else []

    labstore.append_queue_entry(
        lab,
        entry,
        f'learnings/{a.topic}: {what}{": " + raw_text[:60] if raw_text else ""}',
    )
    print(f'queued learning ({what}) for docs/learnings/{a.topic}.md in $PF27/lab/learnings-queue.jsonl '
          f'(run `pa27 learn --flush` to commit to repo)')
    if rel:
        print('Related entries: if one says the same, confirm it (--confirm N) instead of keeping both; if yours '
              'disagrees, --contradict it:')
        for line in rel:
            print('  ' + line)


LEARN_RULE = ('A learning explains how something works so a later session can reason with it: what a service needs to '
              'launch or not crash, an ABI/struct layout or API parameters, an address/zone that must not be touched, a '
              'cause -> effect, a dead end and why. State and progress ("sound works now", "merged X", "ported Y", '
              '"verified live") go in pa27 checkpoint, not here.')

_STATE = re.compile(r"""(?ix)
    ^\s*(fixed|fix(es)?|merged|ported|added|implemented|enabled|updated|rebuilt|deployed|installed|verified|done|
          completed|resolved|works|working)\b
  | \b(now\s+(works?|working|plays?|boots?|shows?|loads?|runs?|live|ok|fixed|stable)
     | (works|working|fixed|live|ok|stable|plays)\s+now
     | (is|are)\s+(now\s+)?(working|fixed|live|ok|done|stable)
     | verified\s+live | all\s+good | no\s+longer\s+(crash(es)?|broken|fails?))\b""")
_LEAD = re.compile(r'(?i)^\s*(fixed|fix(?:es)?|merged|ported|added|implemented|enabled|updated|rebuilt|deployed|installed|'
                   r'verified|done|completed|resolved)\b')
_MECH = re.compile(r"""(?ix)\b(because|requires?|needs?|must|only\s+(when|if|after)|until|unless|before|after|waits?\s+for|
    blocks?|calls?|reads?|writes?|returns?|expects?|layout|offset|size|selector|abi|struct|address|zone|prerequisite|
    depends|triggers?|causes?|caused|root|so\s+that|otherwise|instead\s+of|matches|registers?|checks?)\b|->|0x[0-9a-f]+""")


def not_a_learning(text):
    """-> why TEXT reads as state/progress rather than how something works ('' = fine)"""
    t = text.strip()
    if len(t) < 40:
        return f'{len(t)} characters is a status line, not an explanation'
    if _LEAD.search(t):
        return (f'it opens with what was done ("{_LEAD.search(t).group(1)}"): lead with how the system works and why; '
                'the change itself goes in the checkpoint')
    if _STATE.search(t) and not _MECH.search(t):
        return 'it reads as state or progress and says nothing about how or why'
    return ''


def _words(text):
    stop = {'should', 'before', 'after', 'because', 'without', 'within', 'between', 'through', 'which', 'their', 'there',
            'where', 'while', 'other', 'these', 'those', 'about', 'every', 'never', 'always', 'still', 'first'}
    return {w for w in re.findall(r'[A-Za-z_][A-Za-z0-9_.]{5,}', text.lower()) if w not in stop}


def related(text, skip=(None, None), limit=4, min_hits=4, queued_override=None):
    """entries (committed iOS 27, queued $PF27/lab, and iOS 16 mirror) sharing the most distinctive words with TEXT"""
    want, out = _words(text), []
    ldir, l16dir = _ldir(), _l16dir()
    for d, tag in ((ldir, ''), (l16dir, IOS16 + ' ')):
        for f in glob.glob(os.path.join(d, '*.md')):
            topic = os.path.basename(f)[:-3]
            if topic in ('README', 'INDEX'):
                continue
            es = entries(open(f, errors='replace').read())
            for n, h, body in es:
                if not tag and skip[0] and topic == skip[0] and (skip[1] is None or n == skip[1]):
                    if skip[1] is None and n == max(e[0] for e in es):
                        continue
                    if skip[1] is not None and n == skip[1]:
                        continue
                hits = len(want & _words('\n'.join(body)))
                if hits >= min_hits:
                    out.append((hits, f"{tag}{'ios16/' if tag else ''}{topic} L{n}: " + (body[0] if body else '')[:130]))
    queued = queued_override if queued_override is not None else labstore.read_queue(_lab())
    for idx, item in enumerate(queued, 1):
        if (item.get('action') or 'add') != 'add':
            continue
        qtext = item.get('text') or ''
        hits = len(want & _words(qtext))
        if hits >= min_hits:
            out.append((hits, f"[queued] {item.get('topic', '?')} Q{idx}: {qtext[:130]}"))
    return [l for _, l in sorted(out, reverse=True)[:limit]]


def task_topics(tid):
    """-> (topics named in the task's Learnings row, Visual check row text)"""
    text = open(task_file(tid), errors='replace').read()
    row = header(text, 'Learnings')
    if row.startswith('-') or 'topics this task touches' in row:     # the template's placeholder, not real topics
        row = ''
    names = re.findall(r'`([a-z0-9][a-z0-9-]{1,40})`', row) or re.findall(r'\b([a-z0-9][a-z0-9-]{1,40})\b', row)
    have = {os.path.basename(f)[:-3] for f in glob.glob(os.path.join(_ldir(), '*.md'))}
    have.update(q.get('topic') for q in labstore.read_queue(_lab()) if q.get('topic'))
    return [n for n in dict.fromkeys(names) if n in have], header(text, 'Visual check')


def learnings_for_task(tid):
    """HK-09: what a session on TID should read first (pa27 start, pa27 learnings --task ID)"""
    topics, visual = task_topics(tid)
    queued = labstore.read_queue(_lab())
    if topics:
        print(f'{tid}: learnings to read first (Learnings row): ' + ', '.join(topics))
        for t in topics:
            tp = topic_file(t)
            es = entries(open(tp).read()) if os.path.exists(tp) else []
            q_adds = [q for q in queued if q.get('topic') == t and (q.get('action') or 'add') == 'add']
            active = [e for e in es if not any(l.startswith('- CONTRADICTED') for l in e[2])]
            qtag = f' + {len(q_adds)} queued' if q_adds else ''
            print(f'  {t} ({len(es)}{qtag}): pa27 learnings {t}')
            for q in reversed(q_adds[-2:]):
                print(f'    [queued]: ' + (q.get('text') or '')[:130])
            for n, h, body in reversed(active[-3:]):
                print(f'    L{n}: ' + (body[0] if body else '')[:130])
            old = os.path.join(_l16dir(), f'{t}.md')
            if os.path.exists(old):
                print(f'    + {len(entries(open(old).read()))} iOS 16 entries (less certain): pa27 learnings {t} --ios16')
    else:
        names = sorted(os.path.basename(f)[:-3] for f in glob.glob(os.path.join(_ldir(), '*.md'))
                       if os.path.basename(f) not in ('README.md', 'INDEX.md'))
        print(f'{tid}: no topics in its Learnings row. Pick the ones it touches and read them (pa27 learnings TOPIC): '
              + ' '.join(names))
    if visual.lower().startswith('yes'):
        print(f'{tid}: Visual check = yes: turn UBWC scanout off for the checks and back on when done '
              '(MAINTAINER.md "Visual checks"); never benchmark with it off')
    print('Before guessing how something works: pa27 learnings --grep RE (iOS 27 + iOS 16). '
          'Name the entries you read (or "none relevant") in your first checkpoint.')


def cmd_learnings(a):
    if a.task:
        learnings_for_task(a.task)
        return
    ldir, l16dir = _ldir(), _l16dir()
    queued = labstore.read_queue(_lab())

    if not a.topic:
        fs = sorted(glob.glob(os.path.join(ldir, '*.md')))
        fs = [f for f in fs if os.path.basename(f) not in ('README.md', 'INDEX.md')]
        if a.grep:
            hits16 = 0
            for idx, q in enumerate(queued, 1):
                if (q.get('action') or 'add') != 'add':
                    continue
                topic = q.get('topic', '?')
                hay = f"{topic} {q.get('ts', '')} {q.get('actor', '')}\n{q.get('text', '')}\n{q.get('evidence', '')}"
                if re.search(a.grep, hay, re.I) or re.search(a.grep, now(hay), re.I):
                    print(f"[queued] {topic} Q{idx}: " + now((q.get('text') or '')[:150]))
            for d, tag in ((ldir, ''), (l16dir, IOS16 + ' ios16/')):
                for f in sorted(glob.glob(os.path.join(d, '*.md'))):
                    topic = os.path.basename(f)[:-3]
                    if topic in ('README', 'INDEX'):
                        continue
                    for n, h, body in entries(open(f, errors='replace').read()):
                        hay = topic + ' ' + h + '\n' + '\n'.join(body)
                        if re.search(a.grep, hay, re.I) or re.search(a.grep, now(hay), re.I):
                            hits16 += bool(tag)
                            print(f'{tag}{topic} L{n}: ' + now((body[0] if body else '')[:150]))
            if hits16:
                print(f'{IOS16} = the iOS 16.7 mirror: a lead, less certain on iOS 27.3 (docs/learnings/ios16/README.md)')
            return

        q_by_topic = {}
        for q in queued:
            if (q.get('action') or 'add') == 'add':
                q_by_topic.setdefault(q.get('topic', '?'), []).append(q)
        seen_topics = set()
        for f in fs:
            tname = os.path.basename(f)[:-3]
            seen_topics.add(tname)
            es = entries(open(f).read())
            q_list = q_by_topic.get(tname, [])
            active = [e for e in es if not any(l.startswith('- CONTRADICTED') for l in e[2])]
            if q_list:
                snip = (q_list[-1].get('text') or '').strip()
            else:
                pick = active[-1] if active else (es[-1] if es else None)
                snip = (pick[2][0] if pick and pick[2] else '').strip()
            if len(snip) > 88:
                snip = snip[:85].rstrip() + '...'
            qbadge = f' [+{len(q_list)} queued]' if q_list else ''
            print(f'{tname:<14} ({len(es):>2}){qbadge:<13}  {snip}')
        for tname in sorted(set(q_by_topic) - seen_topics):
            q_list = q_by_topic[tname]
            snip = (q_list[-1].get('text') or '').strip()
            if len(snip) > 88:
                snip = snip[:85].rstrip() + '...'
            qbadge = f' [+{len(q_list)} queued]'
            print(f'{tname:<14} ( 0){qbadge:<13}  {snip}')
        print('(none yet)' if not fs and not q_by_topic else 'pa27 learnings TOPIC | --grep RE.  Hints, not facts: check before relying on one.')
        old = topic_counts(l16dir)
        if old:
            print(f'{IOS16} mirror, less certain on iOS 27.3 (pa27 learnings TOPIC --ios16): '
                  + ' '.join(f'{t}({n})' for t, n in old))
        return

    p = topic_file(a.topic)
    p16 = os.path.join(l16dir, f'{a.topic}.md')
    if a.ios16:
        if not os.path.exists(p16):
            sys.exit(f'no iOS 16 learnings on {a.topic}')
        print(f'{IOS16} {a.topic}: iOS 16.7 entries, newest first. A lead, less certain on iOS 27.3: check it, then '
              f'record the iOS 27 result with pa27 learn {a.topic}.')
        for n, h, body in reversed(entries(open(p16, errors='replace').read())):
            print(f"ios16/{a.topic} L{n} {h.split(' ', 2)[2]}")
            for l in body:
                if l.strip():
                    print('   ' + now(l[:220]))
        return

    q_topic = [q for q in queued if q.get('topic') == a.topic]
    if not os.path.exists(p) and not q_topic:
        print(f'no iOS 27 learnings on {a.topic} yet')
        if os.path.exists(p16):
            print(f'{IOS16} {len(entries(open(p16).read()))} iOS 16 entries: pa27 learnings {a.topic} --ios16')
        return

    img_now = running().split(' ')[0]
    print(f'{a.topic}: hints from earlier sessions, newest first. Not authoritative: check the evidence.')
    for idx, q in enumerate(reversed(q_topic), 1):
        action = q.get('action') or 'add'
        if action == 'add':
            hdr = f"{q.get('ts', '')} · {q.get('actor', '')} · {q.get('running', '')} · {q.get('status', 'observed')}"
            print(f"[queued] Q{len(q_topic) - idx + 1} · {hdr}")
            print('   ' + now((q.get('text') or '')[:220]))
            if q.get('evidence'):
                print('   Evidence: ' + now(q['evidence'][:200]))
        else:
            print(f"[queued] {action} L{q.get('target_n')} · {q.get('ts', '')} · {q.get('actor', '')}"
                  + (f": {q.get('text', '')}" if q.get('text') else ''))

    if os.path.exists(p):
        for n, h, body in reversed(entries(open(p).read())):
            flags = []
            if any(l.startswith('- CONTRADICTED') for l in body):
                flags.append('CONTRADICTED')
            c = sum(l.startswith('- confirmed') for l in body)
            if c:
                flags.append(f'confirmed x{c}')
            seen = h.split(' · ')[3] if h.count(' · ') >= 4 else ''
            if seen and not seen.startswith(img_now):
                flags.append(f'seen on {seen.split(" ")[0]}, now {img_now}')
            print(f"L{n} {h.split(' ', 2)[2]}{'  [' + '; '.join(flags) + ']' if flags else ''}")
            for l in body:
                if l.strip():
                    print('   ' + now(l[:220]))
    if os.path.exists(p16):
        es = entries(open(p16, errors='replace').read())
        print(f'{IOS16} {len(es)} iOS 16.7 entries on {a.topic} (less certain on iOS 27.3; full: pa27 learnings {a.topic} --ios16):')
        for n, h, body in reversed(es[-3:]):
            print(f'   ios16/{a.topic} L{n}: ' + (body[0] if body else '')[:150])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('tasks'); p.add_argument('--all', action='store_true'); p.set_defaults(f=cmd_tasks)
    p = sp.add_parser('checkpoint'); p.add_argument('id'); p.add_argument('text', nargs='+')
    p.add_argument('--state', choices=STATES)
    p.add_argument('--owner-approved', metavar='WHO: WHY', help='record a merge the merge gate refused, approved by the owner')
    p.add_argument('--no-new-learnings', metavar='WHY', help='close out (done/paused/blocked) without a learning from this task')
    p.set_defaults(f=cmd_checkpoint)
    p = sp.add_parser('merge-check'); p.add_argument('id'); p.add_argument('--ref'); p.set_defaults(f=cmd_merge_check)
    p = sp.add_parser('resume'); p.add_argument('id'); p.set_defaults(f=cmd_resume)
    p = sp.add_parser('worktree'); p.add_argument('id'); p.set_defaults(f=cmd_worktree)
    p = sp.add_parser('newtask'); p.add_argument('id'); p.add_argument('title', nargs='+'); p.set_defaults(f=cmd_newtask)
    p = sp.add_parser('index'); p.add_argument('--stdout', action='store_true'); p.set_defaults(f=cmd_index)
    p = sp.add_parser('learn'); p.add_argument('topic', nargs='?'); p.add_argument('text', nargs='*')
    p.add_argument('--evidence'); p.add_argument('--status', choices=('observed', 'inferred', 'guess'), default='observed')
    p.add_argument('--confirm', type=int); p.add_argument('--contradict', type=int)
    p.add_argument('--not-state', metavar='WHY', help='keep text the state/progress check refused (say why it explains a mechanism)')
    p.add_argument('--flush', action='store_true', help='flush queued learnings from $PF27/lab into docs/learnings/')
    p.add_argument('--repo-dir', metavar='DIR', help='target repo/worktree directory for --flush (default REPO_MAIN)')
    p.add_argument('--no-commit', action='store_true', help='with --flush: stage into --repo-dir without committing')
    p.set_defaults(f=cmd_learn)
    p = sp.add_parser('learnings'); p.add_argument('topic', nargs='?'); p.add_argument('--grep'); p.add_argument('--task')
    p.add_argument('--ios16', action='store_true', help='TOPIC: print its iOS 16 mirror entries in full')
    p.set_defaults(f=cmd_learnings)
    a = ap.parse_args()
    a.f(a)


if __name__ == '__main__':
    main()
