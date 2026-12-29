#!/usr/bin/env python3
"""labstore.py: local $PF27/lab git store for maintainer tasks, phone manifest, and queued learnings.

Keeps high-churn maintainer telemetry (tasks/*.md, state/redfin.toml, learnings-queue.jsonl, and
maintainer-only skills) in a local git repository at $PF27/lab instead of committing mid-task noise
onto the code repo's main branch.

  labstore.py bootstrap [--pf DIR] [--repo DIR] [--home DIR]
  labstore.py status [--pf DIR] [--repo DIR] [--json]
  labstore.py flush-learnings [--into REPO_DIR] [--commit] [--pf DIR] [--repo DIR]
"""
from __future__ import annotations

import argparse
import contextlib
import fcntl
import glob
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = os.path.dirname(os.path.realpath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
from pf_env import get_pf

LHEAD = (
    '# Learnings: {topic}\n\n'
    'Hints from working sessions, not verified documentation: each entry says what was seen, on '
    'which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it '
    '(`pa27 learn {topic} --confirm N` / `--contradict N WHY`) instead of editing it.\n'
)


def default_pf() -> Path:
    return Path(get_pf()).expanduser()


def default_repo() -> Path:
    return Path(os.environ.get('REPO_MAIN') or os.environ.get('REPO') or '~/ios27-redfin').expanduser()


def lab_dir(pf=None) -> Path:
    return Path(pf).expanduser() / 'lab' if pf is not None else default_pf() / 'lab'


def check_no_secrets(text: str, label: str = '<lab>') -> None:
    ss = os.path.join(HERE, 'secret-scan.py')
    if not os.path.exists(ss):
        return
    spec = importlib.util.spec_from_file_location('secret_scan', ss)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    hits = mod.scan_text(text, label)
    if hits:
        sys.exit('labstore: refused — secret/PII detected (redact first):\n  ' + '\n  '.join(hits))


@contextlib.contextmanager
def lab_lock(pf_path: Path):
    pf_path.mkdir(parents=True, exist_ok=True)
    lock_path = pf_path / '.lab.lock'
    with open(lock_path, 'a', encoding='utf-8') as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lk, fcntl.LOCK_UN)


@contextlib.contextmanager
def repo_lock(repo_path: Path):
    digest = hashlib.sha256(os.path.realpath(str(repo_path)).encode('utf-8')).hexdigest()[:12]
    lock_path = os.path.join('/tmp', f'pa-repo-commit-{digest}.lock')
    with open(lock_path, 'a', encoding='utf-8') as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lk, fcntl.LOCK_UN)


def _git_lab(lab: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    cmd = [
        'git', '-C', str(lab),
        '-c', 'core.hooksPath=/dev/null',
        '-c', 'user.name=namios-lab',
        '-c', 'user.email=lab@namios.local',
        *args,
    ]
    return subprocess.run(cmd, capture_output=True, text=True, check=check)


def _git_repo(repo: Path, *args: str, check: bool = False, text: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(['git', '-C', str(repo), *args], capture_output=True, text=text, check=check)


def _recover_repo_file(repo_path: Path, rel_path: str) -> bytes | None:
    """Return file bytes from working tree or most recent git commit that contained rel_path."""
    direct = repo_path / rel_path
    if direct.is_file():
        return direct.read_bytes()
    if not (repo_path / '.git').exists():
        return None
    r = _git_repo(
        repo_path,
        'log', '-1', '--full-history', '--diff-filter=AMCR', '--format=%H', '--', rel_path,
        check=False, text=True,
    )
    sha = (r.stdout or '').strip() if r.returncode == 0 else ''
    if not sha:
        return None
    show = _git_repo(repo_path, 'show', f'{sha}:{rel_path}', check=False, text=False)
    if show.returncode == 0:
        return show.stdout
    return None


def _lab_commit_unlocked(lab: Path, rel_paths: list[str], message: str, *, scan: bool = True) -> bool:
    if not rel_paths:
        return False
    norm_paths = [os.path.relpath(str(lab / p), str(lab)) if not os.path.isabs(p) else os.path.relpath(p, str(lab))
                  for p in rel_paths]
    if scan:
        for rel in norm_paths:
            full = lab / rel
            if full.is_file():
                raw = full.read_bytes()
                if b'\x00' not in raw[:8192]:
                    check_no_secrets(raw.decode('utf-8', errors='replace'), f'$PF27/lab/{rel}')
    _git_lab(lab, 'add', '--', *norm_paths, check=True)
    diff_rc = _git_lab(lab, 'diff', '--cached', '--quiet', '--', *norm_paths, check=False).returncode
    if diff_rc == 0:
        return False
    r = _git_lab(lab, 'commit', '-q', '-m', message, '--', *norm_paths, check=False)
    if r.returncode != 0 and 'nothing to commit' not in (r.stdout + r.stderr):
        sys.exit(f'labstore: commit failed in {lab}: {(r.stderr or r.stdout).strip()[:300]}')
    return r.returncode == 0


def lab_commit(lab: Path, rel_paths: list[str], message: str, *, scan: bool = True) -> bool:
    """Atomically commit rel_paths inside $PF27/lab under flock, running secret-scan first."""
    with lab_lock(lab.parent):
        return _lab_commit_unlocked(lab, rel_paths, message, scan=scan)


def ensure_lab(pf=None, repo=None) -> Path:
    """Ensure $PF27/lab git repo exists and is seeded with tasks, state/redfin.toml, and learnings-queue.jsonl."""
    pf_path = Path(pf).expanduser() if pf is not None else default_pf()
    repo_path = Path(repo).expanduser() if repo is not None else default_repo()
    lab = pf_path / 'lab'

    with lab_lock(pf_path):
        created_repo = False
        if not (lab / '.git').exists():
            lab.mkdir(parents=True, exist_ok=True)
            _git_lab(lab, 'init', '-q', '-b', 'main', check=True)
            _git_lab(lab, 'config', 'core.hooksPath', '/dev/null', check=True)
            _git_lab(lab, 'config', 'user.name', 'namios-lab', check=True)
            _git_lab(lab, 'config', 'user.email', 'lab@namios.local', check=True)
            created_repo = True

        (lab / 'tasks' / 'archive').mkdir(parents=True, exist_ok=True)
        (lab / 'state').mkdir(parents=True, exist_ok=True)

        seeded: list[str] = []

        # 1) Seed/sync tasks/*.md and tasks/archive/*.md without overwriting existing lab task files.
        known_tids: set[str] = set()
        for sub in ('', 'archive'):
            ld = (lab / 'tasks' / sub) if sub else (lab / 'tasks')
            if ld.is_dir():
                for p in ld.glob('*.md'):
                    known_tids.add(p.stem)

        for sub in ('', 'archive'):
            src_dir = (repo_path / 'tasks' / sub) if sub else (repo_path / 'tasks')
            dst_dir = (lab / 'tasks' / sub) if sub else (lab / 'tasks')
            if not src_dir.is_dir():
                continue
            for src in sorted(src_dir.glob('*.md')):
                if src.name in ('INDEX.md', 'README.md'):
                    continue
                if src.stem in known_tids:
                    continue
                dst = dst_dir / src.name
                shutil.copyfile(src, dst)
                known_tids.add(src.stem)
                seeded.append(os.path.relpath(str(dst), str(lab)))

        # 2) Seed $PF27/lab/state/redfin.toml from repo working tree, git history, or redfin.example.toml.
        manifest_dst = lab / 'state' / 'redfin.toml'
        if not manifest_dst.is_file():
            data = _recover_repo_file(repo_path, 'state/redfin.toml')
            if data is None:
                ex = repo_path / 'state' / 'redfin.example.toml'
                if ex.is_file():
                    data = ex.read_bytes()
            if data is not None:
                manifest_dst.write_bytes(data)
                seeded.append('state/redfin.toml')

        # 3) Ensure learnings-queue.jsonl exists.
        qpath = lab / 'learnings-queue.jsonl'
        if not qpath.is_file():
            qpath.write_text('', encoding='utf-8')
            seeded.append('learnings-queue.jsonl')

        if seeded:
            msg = 'lab: initialize telemetry store' if created_repo else f'lab: sync {len(seeded)} upstream file(s)'
            _lab_commit_unlocked(lab, seeded, msg, scan=True)

    return lab


def queue_path(lab: Path) -> Path:
    return lab / 'learnings-queue.jsonl'


def read_queue(lab: Path) -> list[dict]:
    qp = queue_path(lab)
    if not qp.is_file():
        return []
    out: list[dict] = []
    for raw in qp.read_text(encoding='utf-8', errors='replace').splitlines():
        line = raw.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except ValueError:
            continue
        if isinstance(obj, dict):
            out.append(obj)
    return out


def append_queue_entry(lab: Path, entry: dict, commit_msg: str) -> Path:
    check_no_secrets((entry.get('text') or '') + '\n' + (entry.get('evidence') or ''),
                     f"docs/learnings/{entry.get('topic', 'unknown')}.md")
    qp = queue_path(lab)
    with lab_lock(lab.parent):
        with open(qp, 'a', encoding='utf-8') as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + '\n')
        _lab_commit_unlocked(lab, ['learnings-queue.jsonl'], commit_msg, scan=False)
    return qp


def entries(text: str):
    """Parse `### L<n> ...` entries from a learnings markdown file -> [(n, header, body_lines)]."""
    out, cur = [], None
    for line in text.splitlines():
        m = re.match(r'^### L(\d+) ', line)
        if m:
            cur = [int(m.group(1)), line, []]
            out.append(cur)
        elif cur is not None:
            cur[2].append(line)
    return out


def topic_counts(d: str | Path) -> list[tuple[str, int]]:
    out = []
    for f in sorted(glob.glob(os.path.join(str(d), '*.md'))):
        if os.path.basename(f) in ('README.md', 'INDEX.md'):
            continue
        n = len(re.findall(r'^### L\d+ ', open(f, errors='replace').read(), re.M))
        if n:
            out.append((os.path.basename(f)[:-3], n))
    return out


def write_learnings_index(ldir: str | Path) -> Path:
    """Regenerate docs/learnings/INDEX.md inside ldir."""
    ldir_s = str(ldir)
    lindex = os.path.join(ldir_s, 'INDEX.md')
    l16dir = os.path.join(ldir_s, 'ios16')
    fs = sorted(glob.glob(os.path.join(ldir_s, '*.md')))
    fs = [f for f in fs if os.path.basename(f) not in ('README.md', 'INDEX.md')]
    rows = []
    for f in fs:
        topic = os.path.basename(f)[:-3]
        es = entries(open(f, encoding='utf-8', errors='replace').read())
        if not es:
            continue
        latest = es[-1][1].split(' · ')[1][:10] if es[-1][1].count(' · ') >= 2 else '?'
        active = [e for e in es if not any(l.startswith('- CONTRADICTED') for l in e[2])]
        pick = active[-1] if active else es[-1]
        snippet = (pick[2][0] if pick[2] else '').replace('|', '/').strip()
        if len(snippet) > 105:
            snippet = snippet[:102].rstrip() + '...'
        rows.append(f'| `{topic}` | {len(es)} | {latest} | {snippet} |')
    doc = (
        '# Learnings Index\n\n'
        'Auto-generated by `pa27 learn` (`tools/agent/track.py`). Read this index first, then query only the '
        'relevant topic with `pa27 learnings TOPIC` or search across topics with `pa27 learnings --grep RE` — '
        'do not read every file in `docs/learnings/`.\n\n'
        '| Topic | Entries | Latest | Latest highlight |\n'
        '|---|---:|---|---|\n'
        + '\n'.join(rows) + '\n'
    )
    old = topic_counts(l16dir)
    if old:
        doc += (
            '\n## iOS 16.7 mirror (`ios16/`, read-only, less certain on iOS 27.3)\n\n'
            'Leads from the ios-redfin bring-up (`docs/learnings/ios16/README.md`). `pa27 learnings --grep RE` and '
            '`pa27 learnings TOPIC` include them tagged [iOS 16]; check one on iOS 27 before relying on it, then record '
            'the iOS 27 result here.\n\n'
            + ', '.join(f'`{t}` ({n})' for t, n in old) + '\n'
        )
    Path(lindex).write_text(doc, encoding='utf-8')
    return Path(lindex)


def _apply_note_to_md(text: str, target_n: int, note: str, topic: str) -> str:
    es = entries(text)
    if not any(e[0] == target_n for e in es):
        sys.exit(f'labstore: cannot flush note — no L{target_n} in {topic}')
    lines, out, inside = text.splitlines(), [], False
    for line in lines:
        if re.match(r'^### L(\d+) ', line):
            if inside:
                while out and not out[-1].strip():
                    out.pop()
                out += [note, '']
            inside = line.startswith(f'### L{target_n} ')
        out.append(line)
    if inside:
        while out and not out[-1].strip():
            out.pop()
        out.append(note)
    return '\n'.join(out) + '\n'


def flush_learnings(pf=None, repo=None, into_repo=None, commit: bool = True) -> dict:
    """Flush queued learnings from $PF27/lab/learnings-queue.jsonl into into_repo/docs/learnings/."""
    lab = ensure_lab(pf=pf, repo=repo)
    target = Path(into_repo).expanduser() if into_repo else (Path(repo).expanduser() if repo else default_repo())
    ldir = target / 'docs' / 'learnings'

    with lab_lock(lab.parent), repo_lock(target):
        items = read_queue(lab)
        if not items:
            return {'flushed': 0, 'topics': [], 'committed': False, 'staged': False, 'target': str(target)}

        for item in items:
            check_no_secrets((item.get('text') or '') + '\n' + (item.get('evidence') or ''),
                             f"docs/learnings/{item.get('topic', 'unknown')}.md")

        ldir.mkdir(parents=True, exist_ok=True)
        touched_paths: list[Path] = []
        touched_set: set[Path] = set()
        topics_order: list[str] = []

        for item in items:
            topic = item['topic']
            if not re.fullmatch(r'[a-z0-9][a-z0-9-]{1,40}', topic):
                sys.exit(f'labstore: invalid queued topic {topic!r}')
            p = ldir / f'{topic}.md'
            s = p.read_text(encoding='utf-8', errors='replace') if p.is_file() else LHEAD.format(topic=topic)
            action = item.get('action') or 'add'
            ts = item.get('ts') or ''
            who = item.get('actor') or 'local'
            img = item.get('running') or '?'
            if action == 'confirm':
                note = f'- confirmed {ts} by {who} on {img}'
                s = _apply_note_to_md(s, int(item['target_n']), note, topic)
            elif action == 'contradict':
                note = f"- CONTRADICTED {ts} by {who} on {img}: {item.get('text', '')}"
                s = _apply_note_to_md(s, int(item['target_n']), note, topic)
            else:
                es = entries(s)
                n = max([e[0] for e in es] or [0]) + 1
                status = item.get('status') or 'observed'
                text = item.get('text') or ''
                evidence = item.get('evidence') or ''
                s = (
                    s.rstrip('\n')
                    + f'\n\n### L{n} · {ts} · {who} · {img} · {status}\n{text}\nEvidence: {evidence}\n'
                )
            p.write_text(s, encoding='utf-8')
            if p not in touched_set:
                touched_set.add(p)
                touched_paths.append(p)
            if topic not in topics_order:
                topics_order.append(topic)

        lindex = write_learnings_index(ldir)
        if lindex not in touched_set:
            touched_set.add(lindex)
            touched_paths.append(lindex)

        rel_paths = [os.path.relpath(str(p), str(target)) for p in touched_paths]
        staged = False
        committed = False

        if (target / '.git').exists():
            add_r = _git_repo(target, 'add', '--', *rel_paths, check=False, text=True)
            if add_r.returncode != 0:
                sys.exit(f'labstore: git add failed in {target}: {(add_r.stderr or add_r.stdout).strip()[:300]}')
            staged = True
            if commit:
                diff_r = _git_repo(target, 'diff', '--cached', '--quiet', '--', *rel_paths, check=False, text=True)
                if diff_r.returncode != 0:
                    noun = 'entry' if len(items) == 1 else 'entries'
                    msg = f"learnings: flush {len(items)} {noun} ({', '.join(topics_order)})"
                    com_r = _git_repo(target, 'commit', '-q', '-m', msg, '--', *rel_paths, check=False, text=True)
                    if com_r.returncode != 0 and 'nothing to commit' not in (com_r.stdout + com_r.stderr):
                        sys.exit(f'labstore: commit failed in {target}: {(com_r.stderr or com_r.stdout).strip()[:300]}')
                    committed = com_r.returncode == 0

        # Clear flushed entries in $PF27/lab only after target write/stage/commit succeeded.
        queue_path(lab).write_text('', encoding='utf-8')
        _lab_commit_unlocked(
            lab,
            ['learnings-queue.jsonl'],
            f"learnings: flushed {len(items)} entry/entries ({', '.join(topics_order)})",
            scan=False,
        )

    return {
        'flushed': len(items),
        'topics': topics_order,
        'committed': committed,
        'staged': staged,
        'target': str(target),
    }


def bootstrap(pf=None, repo=None, home=None) -> dict:
    """Initialize $PF27/lab, install gemini-tab skill to ~/.claude and $PF27/lab/skills, and seed GEMINI.local.md."""
    lab = ensure_lab(pf=pf, repo=repo)
    repo_path = Path(repo).expanduser() if repo is not None else default_repo()
    home_path = Path(home).expanduser() if home is not None else Path.home()

    result = {
        'lab': str(lab),
        'lab_skill': 'missing',
        'home_skill': 'missing',
        'gemini_local': 'unchanged',
    }

    skill_rel = '.claude/skills/gemini-tab/SKILL.md'
    lab_skill = lab / 'skills' / 'gemini-tab' / 'SKILL.md'
    home_skill = home_path / '.claude' / 'skills' / 'gemini-tab' / 'SKILL.md'

    skill_bytes = _recover_repo_file(repo_path, skill_rel)
    if skill_bytes is None and lab_skill.is_file():
        skill_bytes = lab_skill.read_bytes()
    if skill_bytes is None and home_skill.is_file():
        skill_bytes = home_skill.read_bytes()

    if skill_bytes is not None:
        if lab_skill.is_file():
            result['lab_skill'] = 'exists'
        else:
            lab_skill.parent.mkdir(parents=True, exist_ok=True)
            lab_skill.write_bytes(skill_bytes)
            lab_commit(lab, ['skills/gemini-tab/SKILL.md'], 'lab: seed gemini-tab skill', scan=True)
            result['lab_skill'] = 'created'

        if home_skill.is_file():
            result['home_skill'] = 'exists'
        else:
            home_skill.parent.mkdir(parents=True, exist_ok=True)
            home_skill.write_bytes(skill_bytes)
            result['home_skill'] = 'created'

    gemini_local = repo_path / 'GEMINI.local.md'
    if gemini_local.is_file():
        result['gemini_local'] = 'exists'
    elif repo_path.is_dir():
        gemini_local.write_text('@MAINTAINER.md\n', encoding='utf-8')
        result['gemini_local'] = 'created'

    return result


def get_status(pf=None, repo=None) -> dict:
    lab = lab_dir(pf)
    initialized = (lab / '.git').exists()
    head = ''
    commits = 0
    if initialized:
        r = _git_lab(lab, 'rev-parse', '--short', 'HEAD', check=False)
        head = r.stdout.strip() if r.returncode == 0 else ''
        rc = _git_lab(lab, 'rev-list', '--count', 'HEAD', check=False)
        commits = int(rc.stdout.strip()) if rc.returncode == 0 and rc.stdout.strip().isdigit() else 0
    active_tasks = len([p for p in (lab / 'tasks').glob('*.md') if p.name not in ('INDEX.md', 'README.md')]) if (lab / 'tasks').is_dir() else 0
    archived_tasks = len(list((lab / 'tasks' / 'archive').glob('*.md'))) if (lab / 'tasks' / 'archive').is_dir() else 0
    queued = read_queue(lab) if initialized else []
    q_topics = sorted({e.get('topic', '?') for e in queued})
    return {
        'lab': str(lab),
        'initialized': initialized,
        'head': head,
        'commits': commits,
        'tasks_active': active_tasks,
        'tasks_archived': archived_tasks,
        'manifest_present': (lab / 'state' / 'redfin.toml').is_file(),
        'queued_learnings': len(queued),
        'queued_topics': q_topics,
        'skill_present': (lab / 'skills' / 'gemini-tab' / 'SKILL.md').is_file(),
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_boot = sub.add_parser('bootstrap', help='Initialize $PF27/lab, install gemini-tab skill, and create GEMINI.local.md')
    p_boot.add_argument('--pf', default=None)
    p_boot.add_argument('--repo', default=None)
    p_boot.add_argument('--home', default=None)

    p_st = sub.add_parser('status', help='Show $PF27/lab telemetry store status')
    p_st.add_argument('--pf', default=None)
    p_st.add_argument('--repo', default=None)
    p_st.add_argument('--json', action='store_true')

    p_fl = sub.add_parser('flush-learnings', help='Flush queued learnings into a repo checkout')
    p_fl.add_argument('--into', dest='into_repo', default=None, help='Target repo/worktree directory (default REPO_MAIN)')
    p_fl.add_argument('--commit', action='store_true', help='Commit the flushed learnings batch in --into')
    p_fl.add_argument('--pf', default=None)
    p_fl.add_argument('--repo', default=None)

    a = ap.parse_args(argv)
    if a.cmd == 'bootstrap':
        res = bootstrap(pf=a.pf, repo=a.repo, home=a.home)
        print(
            f"labstore bootstrap: lab={res['lab']} "
            f"lab_skill={res['lab_skill']} home_skill={res['home_skill']} gemini_local={res['gemini_local']}"
        )
        return 0
    if a.cmd == 'status':
        st = get_status(pf=a.pf, repo=a.repo)
        if a.json:
            print(json.dumps(st, indent=2))
        else:
            print(
                f"lab: {st['lab']} ({'initialized' if st['initialized'] else 'NOT initialized'}, "
                f"HEAD {st['head'] or '-'}, {st['commits']} commit(s))\n"
                f"tasks: {st['tasks_active']} active, {st['tasks_archived']} archived\n"
                f"manifest: {'present' if st['manifest_present'] else 'missing'}\n"
                f"queued learnings: {st['queued_learnings']}"
                + (f" ({', '.join(st['queued_topics'])})" if st['queued_topics'] else '')
            )
        return 0
    if a.cmd == 'flush-learnings':
        res = flush_learnings(pf=a.pf, repo=a.repo, into_repo=a.into_repo, commit=a.commit)
        if not res['flushed']:
            print('labstore: learnings queue is empty; nothing to flush')
        else:
            action = 'committed' if res['committed'] else ('staged' if res['staged'] else 'written')
            print(
                f"labstore: flushed {res['flushed']} learning(s) ({', '.join(res['topics'])}) "
                f"into {res['target']} ({action})"
            )
        return 0
    return 2


if __name__ == '__main__':
    sys.exit(main())
