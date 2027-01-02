#!/usr/bin/env python3
"""AGT-15 regression tests: PA_ACTOR auto-inference in tools/agent/pa across ~/wt27 and T3 worktrees.

Exercises the exact bash block from tools/agent/pa using POSIX ERE (no PCRE `(?:...)` errors)
in isolated temp directories; never touches $PF or the phone.

  python3 -I tools/agent/test_pa_actor_infer.py
"""
import json
import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PA_SCRIPT = os.path.join(HERE, 'pa')


def _extract_actor_block() -> str:
    with open(PA_SCRIPT, encoding='utf-8') as fh:
        src = fh.read()
    start = src.index('if [ -z "${PA_ACTOR:-}" ]; then')
    end = src.index('\nT=${T:-', start)
    return src[start:end]


class PaActorInference(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(prefix='agt15-pa-actor-')
        self.addCleanup(self.td.cleanup)
        self.pf = os.path.join(self.td.name, 'pf')
        os.makedirs(os.path.join(self.pf, 'state'), exist_ok=True)
        sessions = {
            'SYS-60': {'task': 'SYS-60', 'agent': 'claude'},
            'SYS-78': {'task': 'SYS-78', 'agent': 'antigravity'},
            'PWR-03': {'task': 'PWR-03', 'agent': 'codex'},
        }
        with open(os.path.join(self.pf, 'state', 'sessions.json'), 'w', encoding='utf-8') as fh:
            json.dump(sessions, fh)
        self.block = _extract_actor_block()

    def _init_git_branch(self, path: str, branch: str) -> None:
        os.makedirs(path, exist_ok=True)
        env = {
            **os.environ,
            'GIT_CONFIG_GLOBAL': '/dev/null',
            'GIT_CONFIG_SYSTEM': '/dev/null',
        }
        subprocess.run(['git', '-C', path, 'init', '-q', '-b', branch], check=True, env=env, capture_output=True)
        subprocess.run(
            ['git', '-C', path, '-c', 'user.name=t', '-c', 'user.email=t@t',
             'commit', '--allow-empty', '-qm', 'init'],
            check=True, env=env, capture_output=True,
        )

    def _infer(self, cwd: str, existing_actor: str | None = None) -> tuple[str, str]:
        script = 'set -uo pipefail\n' + self.block + '\nprintf "%s" "${PA_ACTOR:-}"\n'
        env = {k: v for k, v in os.environ.items() if k != 'PA_ACTOR'}
        env['PF'] = self.pf
        if existing_actor is not None:
            env['PA_ACTOR'] = existing_actor
        r = subprocess.run(['bash', '-c', script], cwd=cwd, env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, f'bash failed: stderr={r.stderr!r}')
        return r.stdout, r.stderr

    def test_wt27_worktree_and_subdir(self):
        wt = os.path.join(self.td.name, 'wt27', 'SYS-60')
        sub = os.path.join(wt, 'tools', 'agent')
        os.makedirs(sub)
        for d in (wt, sub):
            actor, err = self._infer(d)
            self.assertEqual(err, '')
            self.assertEqual(actor, 'SYS-60/claude')

    def test_t3_worktree_name_task_and_t3_prefixes(self):
        for name in ('task-SYS-78', 't3-sys-78', 'SYS-78'):
            wt = os.path.join(self.td.name, '.t3', 'worktrees', 'ios27-redfin', name)
            os.makedirs(wt, exist_ok=True)
            actor, err = self._infer(wt)
            self.assertEqual(err, '', name)
            self.assertEqual(actor, 'SYS-78/antigravity', name)

    def test_t3_random_worktree_falls_back_to_branch_t3_and_task(self):
        wt1 = os.path.join(self.td.name, '.t3', 'worktrees', 'ios27-redfin', 't3-deadbeef')
        self._init_git_branch(wt1, 't3/sys-78-foo')
        actor, err = self._infer(wt1)
        self.assertEqual(err, '')
        self.assertEqual(actor, 'SYS-78/antigravity')

        wt2 = os.path.join(self.td.name, '.t3', 'worktrees', 'ios27-redfin', 't3-deadbeef2')
        self._init_git_branch(wt2, 'task/PWR-03')
        actor, err = self._infer(wt2)
        self.assertEqual(err, '')
        self.assertEqual(actor, 'PWR-03/codex')

    def test_t3_random_worktree_non_task_branch_no_regex_error(self):
        wt = os.path.join(self.td.name, '.t3', 'worktrees', 'ios27-redfin', 't3-deadbeef3')
        self._init_git_branch(wt, 'main')
        actor, err = self._infer(wt)
        self.assertEqual(err, '')
        self.assertEqual(actor, '')

    def test_explicit_pa_actor_not_overwritten(self):
        wt = os.path.join(self.td.name, '.t3', 'worktrees', 'ios27-redfin', 'task-SYS-78')
        os.makedirs(wt, exist_ok=True)
        actor, err = self._infer(wt, existing_actor='AGT-15/antigravity')
        self.assertEqual(err, '')
        self.assertEqual(actor, 'AGT-15/antigravity')

    def test_pa_has_no_pcre_non_capturing_groups(self):
        with open(PA_SCRIPT, encoding='utf-8') as fh:
            src = fh.read()
        self.assertNotIn('(?:', src)


if __name__ == '__main__':
    unittest.main(verbosity=1)
