#!/usr/bin/env python3
"""Host unit tests for AGT-14: $PF27/lab telemetry store, batched learnings, T3 worktrees, state promote, and record-check.

Runs 100% in /tmp sandboxes; never touches real $PF27, ~/ios27-redfin, ~/.claude, or the phone.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
PY = sys.executable


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _git(cwd: Path, *args: str, check: bool = True) -> str:
    r = subprocess.run(
        [
            'git', '-C', str(cwd),
            '-c', 'core.hooksPath=/dev/null',
            '-c', 'user.name=Nami Test',
            '-c', 'user.email=test@namios.local',
            *args,
        ],
        capture_output=True,
        text=True,
        check=check,
    )
    return r.stdout.strip()


SAMPLE_MANIFEST = '''# Top custom comment that must survive promote
[meta]
schema = 1
device = "redfin"

# Boot section comment
[boot]
image = "r27-test-1"
kernel_uuid = "11111111-2222-3333-4444-555555555555"

[flashed]
image = "r27-test-1"

[managed]
roots = ["/var/local"]
firmware = ["/dev/*"]

# Empty boot sysctl section comment
[sysctl]

# Expected runtime sysctls
[sysctl_expect]
"nami.gpu.dcvs_floor" = 275
"nami.display.fb_hz" = 90

# Existing file custom comment
[[file]]
path = "/var/local/bin/demo"
source = "builds/userland/main-1111111111/demo"
sha256 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
mode = "755"
owner = "0:0"
note = "keep this note intact"

# Flag section custom comment
[[flag]]
path = "/var/local/hmetal/env"
content = """
# comment inside flag
HM_BASE=1
HM_DEBUG=0
"""
mode = "644"
'''


class LabStoreSandboxBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='agt14-lab-')
        self.root = Path(self.tmp.name)
        self.repo = self.root / 'repo'
        self.pf = self.root / 'pf'
        self.wt = self.root / 'wt27'
        self.home = self.root / 'home'
        self.repo.mkdir()
        (self.pf / 'logs').mkdir(parents=True)
        (self.pf / 'state').mkdir(parents=True)
        self.wt.mkdir()
        self.home.mkdir()

        _git(self.repo, 'init', '-q', '-b', 'main')
        _git(self.repo, 'config', 'user.name', 'Nami Test')
        _git(self.repo, 'config', 'user.email', 'test@namios.local')
        _git(self.repo, 'config', 'core.hooksPath', '/dev/null')
        (self.repo / 'tasks' / 'archive').mkdir(parents=True)
        (self.repo / 'state').mkdir(parents=True)
        (self.repo / 'docs' / 'learnings').mkdir(parents=True)
        (self.repo / 'xnu' / 'src' / 'bsd' / 'dev' / 'nami' / 'core').mkdir(parents=True)
        (self.repo / '.claude' / 'skills' / 'gemini-tab').mkdir(parents=True)

        (self.repo / 'tasks' / 'TST-01.md').write_text(
            '# TST-01: Sample active task\n\n'
            '| | |\n|---|---|\n'
            '| State | doing |\n'
            '| Owner | TST-01/agent |\n'
            '| Branch | `task/TST-01` |\n'
            '| Learnings | `boot` |\n'
            '| Visual check | no |\n\n'
            '## Result log\n',
            encoding='utf-8',
        )
        (self.repo / 'tasks' / 'archive' / 'OLD-01.md').write_text(
            '# OLD-01: Archived done task\n\n| | |\n|---|---|\n| State | done |\n| Owner | OLD-01/agent |\n\n## Result log\n',
            encoding='utf-8',
        )
        (self.repo / 'state' / 'redfin.toml').write_text(SAMPLE_MANIFEST, encoding='utf-8')
        (self.repo / 'state' / 'redfin.example.toml').write_text(
            '[meta]\nschema = 1\ndevice = "redfin"\nnote = "example"\n',
            encoding='utf-8',
        )
        (self.repo / '.claude' / 'skills' / 'gemini-tab' / 'SKILL.md').write_text(
            '---\nname: gemini-tab\n---\n# Gemini Tab Skill\n',
            encoding='utf-8',
        )
        (self.repo / 'xnu' / 'src' / 'bsd' / 'dev' / 'nami' / 'core' / 'nami_kpi.c').write_text(
            'int kpi = 1;\n',
            encoding='utf-8',
        )
        (self.repo / 'docs' / 'learnings' / 'boot.md').write_text(
            '# Learnings: boot\n\n'
            '### L1 · 2026-12-20 10:00 · TST-00/agent · r27-base · observed\n'
            'Bootloader requires kernel page alignment at 0x4000 boundary because early MMU init maps fixed regions.\n'
            'Evidence: klog boot trace on r27-base\n',
            encoding='utf-8',
        )
        _git(self.repo, 'add', '-A')
        _git(self.repo, 'commit', '-q', '-m', 'initial repo')

        self.env = {
            **os.environ,
            'PF27': str(self.pf),
            'IOS27_PF': str(self.pf),
            'PF': str(self.pf),
            'P': str(self.pf),
            'REPO': str(self.repo),
            'REPO_MAIN': str(self.repo),
            'WT27': str(self.wt),
            'HOME': str(self.home),
            'PA_ACTOR': 'TST-01/tester',
        }

    def tearDown(self):
        self.tmp.cleanup()

    def run_py(self, script: str, *args: str, env_extra: dict | None = None):
        env = {**self.env, **(env_extra or {})}
        return subprocess.run(
            [PY, '-I', str(HERE / script), *args],
            env=env,
            capture_output=True,
            text=True,
        )


class TestLabstoreMigrationAndBootstrap(LabStoreSandboxBase):
    def test_ensure_lab_seeds_from_git_history_after_untrack_and_syncs_new_tasks(self):
        # Untrack state/redfin.toml and gemini-tab skill from repo HEAD (simulating AGT-14 merge)
        _git(self.repo, 'rm', '-q', 'state/redfin.toml', '.claude/skills/gemini-tab/SKILL.md')
        _git(self.repo, 'commit', '-q', '-m', 'untrack private files')
        self.assertFalse((self.repo / 'state' / 'redfin.toml').exists())

        r = self.run_py('labstore.py', 'bootstrap', '--home', str(self.home))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        lab = self.pf / 'lab'
        self.assertTrue((lab / '.git').is_dir())
        self.assertEqual(_git(lab, 'config', '--get', 'core.hooksPath'), '/dev/null')
        self.assertTrue((lab / 'tasks' / 'TST-01.md').is_file())
        self.assertTrue((lab / 'tasks' / 'archive' / 'OLD-01.md').is_file())
        self.assertTrue((lab / 'learnings-queue.jsonl').is_file())

        # state/redfin.toml recovered intact from git history!
        seeded_manifest = (lab / 'state' / 'redfin.toml').read_text(encoding='utf-8')
        self.assertIn('11111111-2222-3333-4444-555555555555', seeded_manifest)
        self.assertIn('keep this note intact', seeded_manifest)

        # gemini-tab skill recovered from git history into both ~/.claude and $PF27/lab/skills
        home_skill = self.home / '.claude' / 'skills' / 'gemini-tab' / 'SKILL.md'
        lab_skill = lab / 'skills' / 'gemini-tab' / 'SKILL.md'
        self.assertTrue(home_skill.is_file())
        self.assertTrue(lab_skill.is_file())
        self.assertIn('Gemini Tab Skill', home_skill.read_text(encoding='utf-8'))

        # GEMINI.local.md created in repo
        glocal = self.repo / 'GEMINI.local.md'
        self.assertTrue(glocal.is_file())
        self.assertEqual(glocal.read_text(encoding='utf-8').strip(), '@MAINTAINER.md')

        # Modify lab's TST-01.md and add a brand-new upstream task in repo/tasks/
        (lab / 'tasks' / 'TST-01.md').write_text('# TST-01: Local edit\n', encoding='utf-8')
        (self.repo / 'tasks' / 'TST-02.md').write_text('# TST-02: Upstream new task\n', encoding='utf-8')

        labstore = _load('labstore_mod', HERE / 'labstore.py')
        labstore.ensure_lab(pf=self.pf, repo=self.repo)
        # Local edit preserved; new upstream task synced!
        self.assertEqual((lab / 'tasks' / 'TST-01.md').read_text(encoding='utf-8'), '# TST-01: Local edit\n')
        self.assertTrue((lab / 'tasks' / 'TST-02.md').is_file())

        # Status JSON works
        st_r = self.run_py('labstore.py', 'status', '--json')
        self.assertEqual(st_r.returncode, 0, st_r.stderr)
        st = json.loads(st_r.stdout)
        self.assertTrue(st['initialized'])
        self.assertEqual(st['tasks_active'], 2)
        self.assertEqual(st['tasks_archived'], 1)
        self.assertTrue(st['manifest_present'])
        self.assertTrue(st['skill_present'])

    def test_ensure_lab_falls_back_to_example_manifest_when_no_history(self):
        fresh = self.root / 'fresh_repo'
        fresh.mkdir()
        _git(fresh, 'init', '-q', '-b', 'main')
        (fresh / 'state').mkdir()
        (fresh / 'state' / 'redfin.example.toml').write_text('[meta]\nschema = 1\nnote = "from-example"\n', encoding='utf-8')
        _git(fresh, 'add', '-A')
        _git(fresh, 'commit', '-q', '-m', 'fresh')

        pf2 = self.root / 'pf2'
        labstore = _load('labstore_mod2', HERE / 'labstore.py')
        lab = labstore.ensure_lab(pf=pf2, repo=fresh)
        self.assertIn('from-example', (lab / 'state' / 'redfin.toml').read_text(encoding='utf-8'))


class TestTrackCheckpointsAndLearnings(LabStoreSandboxBase):
    def test_newtask_and_checkpoint_never_touch_repo_main(self):
        head_before = _git(self.repo, 'rev-parse', 'HEAD')

        r_new = self.run_py('track.py', 'newtask', 'TST-09', 'Verify labstore separation')
        self.assertEqual(r_new.returncode, 0, r_new.stdout + r_new.stderr)
        self.assertEqual(_git(self.repo, 'rev-parse', 'HEAD'), head_before)
        self.assertFalse((self.repo / 'tasks' / 'TST-09.md').exists())
        self.assertFalse((self.repo / 'tasks' / 'INDEX.md').exists())
        self.assertTrue((self.pf / 'lab' / 'tasks' / 'TST-09.md').is_file())

        r_cp = self.run_py('track.py', 'checkpoint', 'TST-09', 'started work', '--state', 'doing')
        self.assertEqual(r_cp.returncode, 0, r_cp.stdout + r_cp.stderr)
        self.assertEqual(_git(self.repo, 'rev-parse', 'HEAD'), head_before)
        self.assertEqual(_git(self.repo, 'status', '--porcelain'), '')

        # Live `pa27 tasks` sees TST-09 as doing
        r_tasks = self.run_py('track.py', 'tasks')
        self.assertEqual(r_tasks.returncode, 0, r_tasks.stderr)
        self.assertIn('TST-09', r_tasks.stdout)
        self.assertIn('doing', r_tasks.stdout)

        # `track.py index --stdout` prints index without modifying repo
        r_idx = self.run_py('track.py', 'index', '--stdout')
        self.assertEqual(r_idx.returncode, 0, r_idx.stderr)
        self.assertIn('[TST-09](TST-09.md)', r_idx.stdout)
        self.assertFalse((self.repo / 'tasks' / 'INDEX.md').exists())

    def test_queued_learnings_visible_immediately_satisfy_closeout_and_flush_in_one_batch(self):
        head_before = _git(self.repo, 'rev-parse', 'HEAD')

        # Closing TST-01 without a learning is refused
        r_fail = self.run_py('track.py', 'checkpoint', 'TST-01', 'pausing now', '--state', 'paused')
        self.assertNotEqual(r_fail.returncode, 0)
        self.assertIn('recorded no learning', r_fail.stderr)

        # Record two learnings + one confirm: all queued in $PF27/lab, ZERO commits to repo main!
        r_l1 = self.run_py(
            'track.py', 'learn', 'boot',
            'Early panic buffer requires 0x4000 alignment because panic log writes directly via physical window before VM init.',
            '--evidence', 'observed in klog on r27-test-1',
        )
        self.assertEqual(r_l1.returncode, 0, r_l1.stdout + r_l1.stderr)
        self.assertEqual(_git(self.repo, 'rev-parse', 'HEAD'), head_before)

        r_l2 = self.run_py(
            'track.py', 'learn', 'gpu',
            'Shader cache header rejects mismatched Mesa format version because compiler_cache checks HAKIOS_METAL_CACHE_FORMAT strictly.',
            '--evidence', 'checked compiler_cache.cpp line 42',
        )
        self.assertEqual(r_l2.returncode, 0, r_l2.stdout + r_l2.stderr)

        r_c1 = self.run_py('track.py', 'learn', 'boot', '--confirm', '1')
        self.assertEqual(r_c1.returncode, 0, r_c1.stdout + r_c1.stderr)
        self.assertEqual(_git(self.repo, 'rev-parse', 'HEAD'), head_before)

        # `track.py learnings` immediately shows [queued] entries across topic view, list, and --grep
        r_list = self.run_py('track.py', 'learnings')
        self.assertEqual(r_list.returncode, 0, r_list.stderr)
        self.assertIn('queued', r_list.stdout)
        self.assertIn('gpu', r_list.stdout)

        r_gpu = self.run_py('track.py', 'learnings', 'gpu')
        self.assertEqual(r_gpu.returncode, 0, r_gpu.stderr)
        self.assertIn('[queued]', r_gpu.stdout)
        self.assertIn('HAKIOS_METAL_CACHE_FORMAT', r_gpu.stdout)

        r_grep = self.run_py('track.py', 'learnings', '--grep', 'panic buffer')
        self.assertEqual(r_grep.returncode, 0, r_grep.stderr)
        self.assertIn('[queued] boot', r_grep.stdout)

        # Now paused checkpoint succeeds because task_learnings_since sees queued learning!
        r_pause = self.run_py('track.py', 'checkpoint', 'TST-01', 'pausing after recording learning', '--state', 'paused')
        self.assertEqual(r_pause.returncode, 0, r_pause.stdout + r_pause.stderr)
        self.assertEqual(_git(self.repo, 'rev-parse', 'HEAD'), head_before)

        # Flush with --no-commit into a task worktree stages without committing
        wt_dir = self.root / 'flush_wt'
        _git(self.repo, 'worktree', 'add', '-q', str(wt_dir), '-b', 'task/TST-01', 'main')
        r_fl_wt = self.run_py('track.py', 'learn', '--flush', '--repo-dir', str(wt_dir), '--no-commit')
        self.assertEqual(r_fl_wt.returncode, 0, r_fl_wt.stdout + r_fl_wt.stderr)
        self.assertIn('staged', r_fl_wt.stdout)
        wt_status = _git(wt_dir, 'status', '--porcelain')
        self.assertIn('docs/learnings/boot.md', wt_status)
        self.assertIn('docs/learnings/gpu.md', wt_status)
        self.assertIn('docs/learnings/INDEX.md', wt_status)
        self.assertIn('- confirmed', (wt_dir / 'docs' / 'learnings' / 'boot.md').read_text(encoding='utf-8'))
        # Queue is now empty in $PF27/lab
        self.assertEqual((self.pf / 'lab' / 'learnings-queue.jsonl').read_text(encoding='utf-8').strip(), '')

        # Queue another entry and test batched commit flush directly onto main
        r_l3 = self.run_py(
            'track.py', 'learn', 'gpu',
            'Adreno GMU wake handshake requires HFI queue reset before submitting draw calls or firmware stalls permanently.',
            '--evidence', 'verified via klog trace',
        )
        self.assertEqual(r_l3.returncode, 0, r_l3.stdout + r_l3.stderr)
        r_fl_main = self.run_py('track.py', 'learn', '--flush')
        self.assertEqual(r_fl_main.returncode, 0, r_fl_main.stdout + r_fl_main.stderr)
        self.assertIn('committed', r_fl_main.stdout)
        head_after = _git(self.repo, 'rev-parse', 'HEAD')
        self.assertNotEqual(head_after, head_before)
        log_msg = _git(self.repo, 'log', '-1', '--format=%s')
        self.assertIn('learnings: flush 1 entry (gpu)', log_msg)
        self.assertTrue((self.repo / 'docs' / 'learnings' / 'INDEX.md').is_file())
        self.assertIn('`gpu`', (self.repo / 'docs' / 'learnings' / 'INDEX.md').read_text(encoding='utf-8'))

    def test_checkpoint_done_merged_regex_and_autoflush(self):
        # Create a non-kernel branch commit so merge_check passes without boot image
        _git(self.repo, 'checkout', '-q', '-b', 'task/TST-01')
        (self.repo / 'README_TST.txt').write_text('hello\n', encoding='utf-8')
        _git(self.repo, 'add', 'README_TST.txt')
        _git(self.repo, 'commit', '-q', '-m', 'TST-01: docs note')
        branch_sha = _git(self.repo, 'rev-parse', '--short', 'HEAD')
        _git(self.repo, 'checkout', '-q', 'main')
        _git(self.repo, 'merge', '-q', '--no-ff', 'task/TST-01', '-m', 'Merge task/TST-01')
        merge_sha = _git(self.repo, 'rev-parse', '--short', 'HEAD')
        _git(self.repo, 'branch', '-d', 'task/TST-01')

        # Queue a learning for TST-01
        r_l = self.run_py(
            'track.py', 'learn', 'boot',
            'Device tree chosen node requires nami-board property before driver probes run or nami_soc_pa returns zero.',
            '--evidence', 'checked nami_board.c',
        )
        self.assertEqual(r_l.returncode, 0, r_l.stdout + r_l.stderr)

        # Close with extra text inside parens: `task/TST-01 (<sha>, merge <merge_sha>)`
        r_done = self.run_py(
            'track.py', 'checkpoint', 'TST-01',
            f'merged: task/TST-01 ({branch_sha}, merge {merge_sha}) verified (host-only)',
            '--state', 'done',
        )
        self.assertEqual(r_done.returncode, 0, r_done.stdout + r_done.stderr)
        self.assertIn('auto-flushed 1 queued learning', r_done.stdout)
        # Queue was automatically flushed and committed to main!
        self.assertEqual((self.pf / 'lab' / 'learnings-queue.jsonl').read_text(encoding='utf-8').strip(), '')
        self.assertIn('learnings: flush 1 entry (boot)', _git(self.repo, 'log', '-1', '--format=%s'))


class TestT3WorktreesAndCanonicalMergeCheck(LabStoreSandboxBase):
    def test_t3_worktree_discovery_reuse_and_activity(self):
        # Create task SYS-60 in lab
        (self.repo / 'tasks' / 'SYS-60.md').write_text(
            '# SYS-60: Display pipeline\n\n| | |\n|---|---|\n| State | doing |\n| Owner | SYS-60/agent |\n\n## Result log\n',
            encoding='utf-8',
        )
        # Create a T3-style worktree under .t3/worktrees/ios27-redfin/t3-deadbeef on branch task/SYS-60-steps4-5
        t3_wt = self.root / '.t3' / 'worktrees' / 'ios27-redfin' / 't3-deadbeef'
        t3_wt.parent.mkdir(parents=True)
        _git(self.repo, 'worktree', 'add', '-q', str(t3_wt), '-b', 'task/SYS-60-steps4-5', 'main')
        (t3_wt / 'dirty_file.txt').write_text('wip\n', encoding='utf-8')

        # track.py worktree SYS-60 MUST reuse the existing T3 worktree rather than creating ~/wt27/SYS-60
        r_wt = self.run_py('track.py', 'worktree', 'SYS-60')
        self.assertEqual(r_wt.returncode, 0, r_wt.stdout + r_wt.stderr)
        self.assertIn(str(t3_wt), r_wt.stdout)
        self.assertIn('already there', r_wt.stdout)
        self.assertFalse((self.wt / 'SYS-60').exists())

        # track.py tasks reports 1 uncommitted edit from the T3 worktree
        r_tasks = self.run_py('track.py', 'tasks')
        self.assertEqual(r_tasks.returncode, 0, r_tasks.stderr)
        sys60_line = next(l for l in r_tasks.stdout.splitlines() if l.startswith('SYS-60'))
        self.assertIn('1 uncommitted', sys60_line)

        # track.py resume SYS-60 lists the T3 worktree and dirty file
        r_res = self.run_py('track.py', 'resume', 'SYS-60')
        self.assertEqual(r_res.returncode, 0, r_res.stderr)
        self.assertIn(str(t3_wt), r_res.stdout)
        self.assertIn('dirty_file.txt', r_res.stdout)

    def test_canonical_merge_check_catches_subbranch_kernel_commits(self):
        # Create branch task/SYS-60-steps4-5 with a kernel commit whose subject is `SYS-60: ...`
        _git(self.repo, 'checkout', '-q', '-b', 'task/SYS-60-steps4-5')
        (self.repo / 'xnu' / 'src' / 'bsd' / 'dev' / 'nami' / 'core' / 'nami_kpi.c').write_text(
            'int kpi = 2;\n', encoding='utf-8'
        )
        _git(self.repo, 'commit', '-q', '-am', 'SYS-60: update kpi for step 4')
        c1 = _git(self.repo, 'rev-parse', 'HEAD')
        _git(self.repo, 'checkout', '-q', 'main')

        # Without a verified boot of c1, merge-check SYS-60-steps4-5 MUST REFUSE (must NOT bypass task_kernel_files!)
        r_refuse = self.run_py('track.py', 'merge-check', 'SYS-60-steps4-5')
        self.assertEqual(r_refuse.returncode, 1, r_refuse.stdout + r_refuse.stderr)
        self.assertIn('REFUSED', r_refuse.stdout)
        self.assertIn('SYS-60', r_refuse.stdout)

        # Record a verified boot from c1 -> merge-check SYS-60-steps4-5 MUST PASS
        idir = self.pf / 'r27-sys60-1'
        idir.mkdir()
        (idir / 'README.txt').write_text(f'redfin-r27-sys60-1.img\nbuild source {c1}\n', encoding='utf-8')
        (self.pf / 'logs' / 'journal.jsonl').write_text(
            json.dumps({'ts': '2026-12-28T12:00:00', 'action': 'boot-seen', 'detail': 'r27-sys60-1 verified uuid=1234'}) + '\n',
            encoding='utf-8',
        )
        r_ok = self.run_py('track.py', 'merge-check', 'SYS-60-steps4-5')
        self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
        self.assertIn('ok: r27-sys60-1', r_ok.stdout)


class TestStatePromoteAndRecordCheck(LabStoreSandboxBase):
    def test_state_default_manifest_and_comment_preserving_promote_autocommit(self):
        # Untrack state/redfin.toml so state.py resolves $PF27/lab/state/redfin.toml via ensure_lab()
        _git(self.repo, 'rm', '-q', 'state/redfin.toml')
        _git(self.repo, 'commit', '-q', '-m', 'untrack manifest')

        # Seed temp overrides for sysctl, existing file, new file, and flag key
        new_sha = 'b' * 64
        added_sha = 'c' * 64
        temps = {
            'nami.gpu.dcvs_floor': {'value': '315', 'orig': 275, 'actor': 'TST-01/tester', 'at': '2026-12-28T10:00Z'},
            'file:/var/local/bin/demo': {
                'value': new_sha, 'local': 'builds/userland/tst01/demo', 'mode': '755',
                'actor': 'TST-01/tester', 'at': '2026-12-28T10:01Z',
            },
            'file:/var/local/bin/brandnew': {
                'value': added_sha, 'local': 'builds/userland/tst01/brandnew', 'mode': '755',
                'actor': 'TST-01/tester', 'at': '2026-12-28T10:02Z',
            },
            '/var/local/hmetal/env:HM_DEBUG': {
                'value': '1', 'orig': '0', 'actor': 'TST-01/tester', 'at': '2026-12-28T10:03Z',
            },
        }
        (self.pf / 'state' / 'temp-overrides.json').write_text(json.dumps(temps, indent=1), encoding='utf-8')

        # Promote all 4 without passing --manifest (defaults to $PF27/lab/state/redfin.toml!)
        r_p = self.run_py(
            'state.py', 'promote',
            'nami.gpu.dcvs_floor',
            'file:/var/local/bin/demo',
            'file:/var/local/bin/brandnew',
            '/var/local/hmetal/env:HM_DEBUG',
        )
        self.assertEqual(r_p.returncode, 0, r_p.stdout + r_p.stderr)
        self.assertIn('committed manifest update to $PF27/lab', r_p.stdout)

        lab = self.pf / 'lab'
        mpath = lab / 'state' / 'redfin.toml'
        raw = mpath.read_text(encoding='utf-8')
        # Custom comments and section order preserved verbatim!
        self.assertIn('# Top custom comment that must survive promote', raw)
        self.assertIn('# Existing file custom comment', raw)
        self.assertIn('# Flag section custom comment', raw)
        self.assertIn('# comment inside flag', raw)
        self.assertIn('note = "keep this note intact"', raw)
        self.assertLess(raw.index('[boot]'), raw.index('[flashed]'))
        self.assertLess(raw.index('[flashed]'), raw.index('[managed]'))

        parsed = tomllib.loads(raw)
        self.assertEqual(parsed['sysctl_expect']['nami.gpu.dcvs_floor'], 315)
        files_by_path = {f['path']: f for f in parsed['file']}
        self.assertEqual(files_by_path['/var/local/bin/demo']['sha256'], new_sha)
        self.assertEqual(files_by_path['/var/local/bin/demo']['note'], 'keep this note intact')
        self.assertEqual(files_by_path['/var/local/bin/brandnew']['sha256'], added_sha)
        flag_env = next(f for f in parsed['flag'] if f['path'] == '/var/local/hmetal/env')
        self.assertIn('HM_DEBUG=1', flag_env['content'])
        self.assertIn('HM_BASE=1', flag_env['content'])

        # Auto-committed in $PF27/lab git repo!
        self.assertEqual(_git(lab, 'status', '--porcelain'), '')
        self.assertIn('state: promote', _git(lab, 'log', '-1', '--format=%s'))

    def test_record_check_catches_unlisted_overrides_and_prunes_done(self):
        # Bootstrap lab so lab/tasks/ and lab/state/redfin.toml exist
        r_b = self.run_py('labstore.py', 'bootstrap', '--home', str(self.home))
        self.assertEqual(r_b.returncode, 0, r_b.stderr)
        lab = self.pf / 'lab'

        # Mark TST-01 as done ONLY in $PF27/lab/tasks/TST-01.md (repo still says doing!)
        p_t1 = lab / 'tasks' / 'TST-01.md'
        p_t1.write_text(p_t1.read_text(encoding='utf-8').replace('| State | doing |', '| State | done |'), encoding='utf-8')
        _git(lab, 'add', 'tasks/TST-01.md')
        _git(lab, 'commit', '-q', '-m', 'TST-01: mark done')

        # Create active task TST-02 (doing)
        (lab / 'tasks' / 'TST-02.md').write_text(
            '# TST-02: Active\n\n| | |\n|---|---|\n| State | doing |\n| Owner | TST-02/agent |\n',
            encoding='utf-8',
        )

        overrides = {
            # 1) Verified matching file from done task -> should NOT be flagged, SHOULD be pruned by --prune-done
            'file:/var/local/bin/demo': {
                'value': 'a' * 64, 'actor': 'TST-01/agent', 'at': '2026-12-20T10:00Z',
            },
            # 2) Unlisted NEW file left by done task -> MUST be flagged, must NOT be pruned
            'file:/var/local/bin/stray-tool': {
                'value': 'd' * 64, 'actor': 'TST-01/agent', 'at': '2026-12-28T10:00Z',
            },
            # 3) Unlisted temp sysctl left by done task -> MUST be flagged, must NOT be pruned
            'nami.debug.stray_knob': {
                'value': '1', 'actor': 'TST-01/agent', 'at': '2026-12-28T10:00Z',
            },
            # 4) Verified matching sysctl from done task -> should NOT be flagged, SHOULD be pruned by --prune-done
            'nami.display.fb_hz': {
                'value': '90', 'actor': 'OLD-01/agent', 'at': '2026-12-20T10:00Z',
            },
            # 5) Active task's unlisted temp file -> must NOT be flagged AND must NOT be pruned
            'file:/var/local/bin/wip-tool': {
                'value': 'e' * 64, 'actor': 'TST-02/agent', 'at': '2026-12-28T10:00Z',
            },
        }
        ov_path = self.pf / 'state' / 'temp-overrides.json'
        ov_path.write_text(json.dumps(overrides, indent=1), encoding='utf-8')

        # First run without --prune-done: must exit 1 and flag both unlisted file and unlisted sysctl
        r1 = self.run_py('record-check.py')
        self.assertEqual(r1.returncode, 1, r1.stdout + r1.stderr)
        self.assertIn('/var/local/bin/stray-tool', r1.stdout)
        self.assertIn('unlisted temp file', r1.stdout)
        self.assertIn('nami.debug.stray_knob', r1.stdout)
        self.assertIn('unlisted temp sysctl', r1.stdout)
        self.assertNotIn('/var/local/bin/demo', r1.stdout)
        self.assertNotIn('/var/local/bin/wip-tool', r1.stdout)

        # Now run with --prune-done: removes verified done entries, keeps unrecorded done + active entries
        r2 = self.run_py('record-check.py', '--prune-done')
        self.assertEqual(r2.returncode, 1, r2.stdout + r2.stderr)
        self.assertIn('pruned 2 stale temp-overrides', r2.stdout)
        after = json.loads(ov_path.read_text(encoding='utf-8'))
        self.assertNotIn('file:/var/local/bin/demo', after)
        self.assertNotIn('nami.display.fb_hz', after)
        self.assertIn('file:/var/local/bin/stray-tool', after)
        self.assertIn('nami.debug.stray_knob', after)
        self.assertIn('file:/var/local/bin/wip-tool', after)

        # Once the stray entries are reverted/removed, record-check exits 0
        after.pop('file:/var/local/bin/stray-tool')
        after.pop('nami.debug.stray_knob')
        ov_path.write_text(json.dumps(after, indent=1), encoding='utf-8')
        r3 = self.run_py('record-check.py', '--prune-done')
        self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)

    def test_record_check_prunes_superseded_and_learn_refuses_secrets_and_flushes_contradict(self):
        # 1) Secret-scan refuses personal email in queued learning
        fake_email = 'testuser' + '@' + 'gmail' + '.com'
        r_sec = self.run_py(
            'track.py', 'learn', 'boot',
            f'Account token parser expects {fake_email} in payload header before calling auth callback.',
            '--evidence', 'local trace',
        )
        self.assertNotEqual(r_sec.returncode, 0)
        self.assertIn('secret/PII', r_sec.stderr)

        # 2) Contradict satisfies close-out and flushes into docs/learnings/boot.md
        r_con = self.run_py(
            'track.py', 'learn', 'boot', '--contradict', '1',
            'Alignment requirement is 0x1000 on iOS 27.3 because early MMU uses 4K granule for bootstrap table',
        )
        self.assertEqual(r_con.returncode, 0, r_con.stdout + r_con.stderr)
        r_pause = self.run_py('track.py', 'checkpoint', 'TST-01', 'pausing after contradict', '--state', 'paused')
        self.assertEqual(r_pause.returncode, 0, r_pause.stdout + r_pause.stderr)
        r_fl = self.run_py('track.py', 'learn', '--flush')
        self.assertEqual(r_fl.returncode, 0, r_fl.stdout + r_fl.stderr)
        self.assertIn('- CONTRADICTED', (self.repo / 'docs' / 'learnings' / 'boot.md').read_text(encoding='utf-8'))

        # 3) Superseded done-task file override is pruned cleanly by record-check --prune-done
        lab = self.pf / 'lab'
        p_t1 = lab / 'tasks' / 'TST-01.md'
        p_t1.write_text(p_t1.read_text(encoding='utf-8').replace('| State | paused |', '| State | done |'), encoding='utf-8')
        _git(lab, 'add', 'tasks/TST-01.md')
        _git(lab, 'commit', '-q', '-m', 'TST-01: done')

        # Commit a newer manifest hash in $PF27/lab (current timestamp > 2025-01-01 override timestamp)
        mpath = lab / 'state' / 'redfin.toml'
        newer_sha = 'f' * 64
        mpath.write_text(mpath.read_text(encoding='utf-8').replace('a' * 64, newer_sha), encoding='utf-8')
        _git(lab, 'add', 'state/redfin.toml')
        _git(lab, 'commit', '-q', '-m', 'state: update demo sha')

        ov_path = self.pf / 'state' / 'temp-overrides.json'
        ov_path.write_text(json.dumps({
            'file:/var/local/bin/demo': {
                'value': '9' * 64,
                'actor': 'TST-01/agent',
                'at': '2025-01-01T00:00Z',
            },
        }), encoding='utf-8')
        r_pr = self.run_py('record-check.py', '--prune-done')
        self.assertEqual(r_pr.returncode, 0, r_pr.stdout + r_pr.stderr)
        self.assertIn('pruned 1 stale temp-overrides', r_pr.stdout)
        self.assertEqual(json.loads(ov_path.read_text(encoding='utf-8')), {})


if __name__ == '__main__':
    unittest.main(verbosity=2)
