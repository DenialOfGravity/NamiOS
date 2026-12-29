#!/usr/bin/env python3
"""kext_cycle.py: Kext-native single-kext rebuild, sibling auto-seed, repack, RAM-boot, and worktree cleanup.

  pa27 kext-cycle <KEXT...> [--name r27-...] [--base BASE] [--kernel KDIR] [--device redfin]
                            [--dirty] [--no-reboot] [--force] [--check CMD]
  pa27 kext-cycle seed-siblings --out DIR [--device redfin] [--kernel PATH]
  pa27 cleanup <TASK_ID> [--force] [--dry-run]

Eliminates manual sibling `.kext` copying, worktree `REPO` drift, `to-fastboot` sequencing, and
stale worktree/kext-dir litter for single-kext driver development on NamiOS.
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

HERE = os.path.dirname(os.path.realpath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from pf_env import get_pf as _get_pf

PF = _get_pf()
DEFAULT_REPO = os.path.expanduser(os.environ.get('REPO', '~/ios27-redfin'))
WORK = os.path.expanduser(os.environ.get('REDFIN27_WORK', '~/redfin27-build/work'))


def _detect_caller_repo(explicit: str | None = None) -> str:
    if explicit:
        return os.path.abspath(os.path.expanduser(explicit))
    r = subprocess.run(['git', 'rev-parse', '--show-toplevel'], capture_output=True, text=True)
    if r.returncode == 0:
        top = r.stdout.strip()
        if top and os.path.isfile(os.path.join(top, 'tools', 'build-device-kexts.py')):
            return top
    return DEFAULT_REPO


def read_macho_uuid(path: str) -> str | None:
    """Return uppercase dashed LC_UUID from a 64-bit Mach-O file, or None."""
    try:
        with open(path, 'rb') as fh:
            hdr = fh.read(32)
            if len(hdr) < 32:
                return None
            magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack('<IIIIIIII', hdr)
            if magic != 0xFEEDFACF:
                return None
            cmds = fh.read(sizeofcmds)
        off = 0
        for _ in range(ncmds):
            if off + 8 > len(cmds):
                break
            cmd, cmdsize = struct.unpack_from('<II', cmds, off)
            if cmd == 0x1B and cmdsize >= 24 and off + 24 <= len(cmds):
                b = cmds[off + 8:off + 24]
                h = b.hex().upper()
                return f'{h[0:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:32]}'
            if cmdsize < 8:
                break
            off += cmdsize
    except OSError:
        return None
    return None


def find_kernel_in_dir(kdir: str) -> str | None:
    for cand in ('kernel.development.nami', 'kernel.release.nami',
                 'kernel.development.sweet', 'kernel.release.sweet'):
        p = os.path.join(kdir, cand)
        if os.path.isfile(p):
            return p
    # build.sh stores kernel.*.nami.gz; decompress alongside once so --kernel / LC_UUID work directly
    import gzip
    for cand in ('kernel.development.nami', 'kernel.release.nami',
                 'kernel.development.sweet', 'kernel.release.sweet'):
        gz = os.path.join(kdir, cand + '.gz')
        if os.path.isfile(gz):
            p = os.path.join(kdir, cand)
            tmp = p + f'.tmp.{os.getpid()}'
            try:
                with gzip.open(gz, 'rb') as fin, open(tmp, 'wb') as fout:
                    shutil.copyfileobj(fin, fout)
                os.replace(tmp, p)
                return p
            except OSError:
                if os.path.exists(tmp):
                    os.unlink(tmp)
    return None


def _peek_kernel_candidate(kdir: str) -> tuple[float, str] | None:
    """Return `(mtime, path)` of kernel binary or .gz inside `kdir` without decompressing."""
    for cand in ('kernel.development.nami', 'kernel.release.nami',
                 'kernel.development.sweet', 'kernel.release.sweet'):
        p = os.path.join(kdir, cand)
        if os.path.isfile(p):
            return os.path.getmtime(p), p
        gz = p + '.gz'
        if os.path.isfile(gz):
            return os.path.getmtime(gz), gz
    return None


def find_nodrivers_kernel_dir(pf_dir: str = PF, explicit: str | None = None, repo: str | None = None) -> tuple[str, str]:
    """Return `(kernel_dir, kernel_binary_path)` for the newest valid NAMI_NO_DRIVERS=1 build."""
    if explicit:
        p = os.path.expanduser(explicit)
        if not os.path.isabs(p):
            cand = os.path.join(pf_dir, p)
            if os.path.exists(cand):
                p = cand
        if os.path.isfile(p):
            return os.path.dirname(p), p
        if os.path.isdir(p):
            kb = find_kernel_in_dir(p)
            if kb:
                return p, kb
        raise FileNotFoundError(f'kernel not found at {explicit}')

    recent_shas: list[str] = []
    if repo:
        recent_shas = [
            ln.strip()[:10]
            for ln in subprocess.run(
                ['git', '-C', repo, 'rev-list', '-n', '20', 'HEAD'],
                capture_output=True, text=True,
            ).stdout.splitlines()
            if ln.strip()
        ]

    cands: list[tuple[int, float, str]] = []
    for d in glob.glob(os.path.join(pf_dir, 'builds', 'xnu', '*-nodrivers')):
        if not os.path.isdir(d) or os.path.exists(os.path.join(d, 'DO-NOT-BOOT.txt')):
            continue
        if not os.path.exists(os.path.join(d, 'COMPILER.txt')):
            continue
        peek = _peek_kernel_candidate(d)
        if not peek:
            continue
        mtime, _ = peek
        btxt = os.path.join(d, 'BUILD.txt')
        score = 0
        if os.path.isfile(btxt):
            # Use BUILD.txt mtime (not decompressed kernel mtime, which changes when gunzipped later)
            mtime = os.path.getmtime(btxt)
            btext = open(btxt, errors='replace').read()
            if 'result ok' not in btext:
                continue
            for idx, sha10 in enumerate(recent_shas):
                if sha10 in btext:
                    score = 100 - idx
                    break
        cands.append((score, mtime, d))
    if cands:
        cands.sort(reverse=True)
        _, _, d = cands[0]
        kb = find_kernel_in_dir(d)
        if kb:
            return d, kb
    raise FileNotFoundError(
        f'no finished NAMI_NO_DRIVERS=1 kernel dir found under {pf_dir}/builds/xnu/*-nodrivers; '
        'build one with `NAMI_NO_DRIVERS=1 LB_SUFFIX=-nodrivers tools/agent/localbuild/build.sh xnu main`'
    )


def seed_siblings(
    out_dir: str,
    *,
    device: str = 'redfin',
    kernel_uuid: str | None = None,
    pf_dir: str = PF,
    min_kexts: int = 8,
) -> dict[str, Any]:
    """Copy unmodified sibling `.kext` files + `kexts-manifest.json` into `out_dir` if empty/unseeded.

    Searches `$PF27/builds/kexts/*` for the newest complete pack for `device` whose `kernel_uuid`
    matches (when known), falling back to the newest complete pack for `device`.
    """
    out_p = os.path.abspath(os.path.expanduser(out_dir))
    manifest_dst = os.path.join(out_p, 'kexts-manifest.json')
    if os.path.isfile(manifest_dst):
        existing = glob.glob(os.path.join(out_p, '*.kext'))
        if len(existing) >= min_kexts:
            return {'seeded': False, 'reason': 'already populated', 'count': len(existing), 'from': out_p}

    want_uuid = kernel_uuid.upper() if kernel_uuid else None
    kexts_root = os.path.join(pf_dir, 'builds', 'kexts')
    candidates: list[tuple[int, float, str, int]] = []
    if os.path.isdir(kexts_root):
        for entry in os.scandir(kexts_root):
            if not entry.is_dir():
                continue
            cand_dir = os.path.abspath(entry.path)
            if cand_dir == out_p:
                continue
            mpath = os.path.join(cand_dir, 'kexts-manifest.json')
            if not os.path.isfile(mpath):
                continue
            try:
                data = json.load(open(mpath, encoding='utf-8'))
            except Exception:
                continue
            if data.get('device') and data.get('device') != device:
                continue
            kfiles = glob.glob(os.path.join(cand_dir, '*.kext'))
            if len(kfiles) < min_kexts:
                continue
            cuuid = (data.get('kernel_uuid') or '').upper()
            # Prefer exact kernel UUID match + clean pack + main branch
            score = 0
            if want_uuid and cuuid == want_uuid:
                score += 100
            elif not want_uuid:
                score += 50
            if not any(bool(e.get('dirty')) for e in (data.get('kext_entries') or [])):
                score += 10
            if entry.name == 'main':
                score += 5
            candidates.append((score, os.path.getmtime(mpath), cand_dir, len(kfiles)))

    if not candidates:
        return {'seeded': False, 'reason': 'no complete sibling kext pack found', 'count': 0, 'from': None}

    candidates.sort(reverse=True)
    _, _, src_dir, _ = candidates[0]
    os.makedirs(out_p, exist_ok=True)
    copied = 0
    for kp in sorted(glob.glob(os.path.join(src_dir, '*.kext'))):
        shutil.copy2(kp, os.path.join(out_p, os.path.basename(kp)))
        copied += 1
    shutil.copy2(os.path.join(src_dir, 'kexts-manifest.json'), manifest_dst)
    return {'seeded': True, 'reason': 'ok', 'count': copied, 'from': src_dir}


def _next_image_name(prefix: str, pf_dir: str = PF) -> str:
    clean = re.sub(r'[^a-z0-9-]+', '-', prefix.lower()).strip('-')
    if not clean.startswith('r'):
        clean = 'r27-' + clean
    clean = re.sub(r'-+', '-', clean)[:28].rstrip('-')
    for i in range(1, 100):
        cand = f'{clean}-{i}'
        if not os.path.exists(os.path.join(pf_dir, cand)):
            return cand
    return f'{clean}-{int(time.time()) % 10000}'


def cmd_seed_siblings(a: argparse.Namespace) -> int:
    kuuid = None
    if a.kernel:
        kpath = os.path.expanduser(a.kernel)
        if os.path.isdir(kpath):
            kpath = find_kernel_in_dir(kpath) or ''
        if kpath and os.path.isfile(kpath):
            kuuid = read_macho_uuid(kpath)
    else:
        try:
            _, kb = find_nodrivers_kernel_dir(PF)
            kuuid = read_macho_uuid(kb)
        except FileNotFoundError:
            pass
    res = seed_siblings(a.out, device=a.device, kernel_uuid=kuuid, pf_dir=PF)
    if res['seeded']:
        print(f"kext-cycle: seeded {res['count']} sibling kexts into {a.out} from {res['from']}")
    elif not a.quiet:
        print(f"kext-cycle: seed-siblings skipped ({res['reason']})")
    return 0


def cmd_cycle(a: argparse.Namespace) -> int:
    repo = _detect_caller_repo(a.repo)
    branch = subprocess.run(
        ['git', '-C', repo, 'rev-parse', '--abbrev-ref', 'HEAD'],
        capture_output=True, text=True,
    ).stdout.strip() or 'local'
    safe_branch = re.sub(r'[/ ]+', '_', branch)

    kdir, kbin = find_nodrivers_kernel_dir(PF, a.kernel, repo=repo)
    kuuid = read_macho_uuid(kbin)
    out_dir = os.path.expanduser(a.out) if a.out else os.path.join(PF, 'builds', 'kexts', safe_branch)

    # 1. Auto-seed unmodified siblings when using --only (specific kexts)
    if a.kexts:
        sres = seed_siblings(out_dir, device=a.device, kernel_uuid=kuuid, pf_dir=PF)
        if sres['seeded']:
            print(f"[1/4] seeded {sres['count']} unmodified sibling kexts from {os.path.basename(sres['from'])}")
        elif sres['count'] > 0:
            print(f"[1/4] reusing {sres['count']} existing kexts in {out_dir}")
        else:
            print('[1/4] no sibling pack found: building full device kext set once to seed')
            a.kexts = []

    # 2. Rebuild requested kext(s) (or full device set)
    bdk = os.path.join(repo, 'tools', 'build-device-kexts.py')
    bcmd = [sys.executable, bdk, '--device', a.device, '--kernel', kbin, '--out', out_dir]
    for k in a.kexts:
        bcmd += ['--only', k]
    print(f"[2/4] building {' '.join(a.kexts) if a.kexts else 'all ' + a.device + ' kexts'} (kernel UUID {kuuid or '?'})")
    r = subprocess.run(bcmd, cwd=repo)
    if r.returncode != 0:
        return r.returncode

    if not a.dirty:
        mpath = os.path.join(out_dir, 'kexts-manifest.json')
        if os.path.isfile(mpath):
            mdata = json.load(open(mpath, encoding='utf-8'))
            dirty_list = [e['name'] for e in (mdata.get('kext_entries') or []) if e.get('dirty')]
            if dirty_list:
                print(
                    f"kext-cycle: WARNING: dirty kext(s) ({', '.join(dirty_list)}). "
                    "Pass --dirty for mid-edit iteration, or commit first for a mergeable boot.",
                    file=sys.stderr,
                )
                return 2

    # 3. Pack image using caller's worktree tools/configs
    img_name = a.name or _next_image_name(f"r27-{safe_branch.replace('task_', '')}", PF)
    rel_kdir = os.path.relpath(kdir, PF) if os.path.abspath(kdir).startswith(os.path.abspath(PF) + os.sep) else kdir
    env = dict(os.environ)
    env['PF'] = PF
    env['P'] = PF
    env['REPO'] = repo
    env['MKPAYLOAD_DIR'] = os.path.join(repo, 'tools')
    env['MKIMAGE_KEXTS'] = out_dir
    mcmd = [sys.executable, '-I', os.path.join(HERE, 'mkimage.py'), img_name, rel_kdir]
    if a.base:
        mcmd.append(a.base)
    print(f"[3/4] packing {img_name} (REPO={repo}, MKIMAGE_KEXTS={out_dir})")
    r = subprocess.run(mcmd, env=env)
    if r.returncode != 0:
        return r.returncode

    if a.no_reboot:
        print(f"[4/4] packed {img_name} (--no-reboot). Boot with: pa27 boot {img_name} --reboot")
        return 0

    # 4. Boot with owner-idle guard + wait + verify nami.board.kexts
    pa_bin = os.path.join(HERE, 'pa')
    boot_cmd = [pa_bin, 'boot', img_name, '--reboot']
    if a.force:
        boot_cmd.append('--force')
    print(f"[4/4] RAM-booting {img_name}...")
    r = subprocess.run(boot_cmd, env=env)
    if r.returncode != 0:
        return r.returncode

    # Wait up to 180s for iOS SSH + verify kern.uuid & nami.board.kexts
    deadline = time.time() + a.wait
    up = False
    while time.time() < deadline:
        chk = subprocess.run([pa_bin, 'sh', '/var/local/bin/sctl -n kern.uuid; /var/local/bin/sctl -n nami.board.kexts'],
                             capture_output=True, text=True, env=env)
        if chk.returncode == 0 and chk.stdout.strip():
            lines = [ln.strip() for ln in chk.stdout.splitlines() if ln.strip()]
            got_uuid = lines[0].upper() if lines else ''
            kext_line = lines[1] if len(lines) > 1 else ''
            print(f"phone up: kern.uuid={got_uuid}")
            print(f"nami.board.kexts: {kext_line}")
            if kuuid and got_uuid and got_uuid != kuuid:
                print(f"kext-cycle: ERROR: booted kern.uuid {got_uuid} != expected {kuuid}", file=sys.stderr)
                return 1
            if '(rejected:' in kext_line:
                print(f"kext-cycle: ERROR: rejected kext(s) in {kext_line}", file=sys.stderr)
                return 1
            up = True
            break
        time.sleep(3)

    if not up:
        print(f"kext-cycle: timed out waiting {a.wait}s for SSH on {img_name}", file=sys.stderr)
        return 1

    if a.check:
        print(f"running check: {a.check}")
        rc = subprocess.run(a.check, shell=True, env=env).returncode
        if rc != 0:
            print(f"kext-cycle: check FAILED (rc={rc})", file=sys.stderr)
            return rc

    print(f"kext-cycle: PASS ({img_name}, kernel {kuuid or '?'}, 0 rejected kexts)")
    return 0


def find_matching_worktrees(repo: str, task_id: str) -> list[tuple[str, str]]:
    """Return [(worktree_path, branch_name)] matching `task_id` across ~/wt27 and ~/.t3/worktrees."""
    r = subprocess.run(['git', '-C', repo, 'worktree', 'list', '--porcelain'], capture_output=True, text=True)
    if r.returncode != 0:
        return []
    main_real = os.path.realpath(repo)
    tid_low = task_id.lower()
    out: list[tuple[str, str]] = []
    cur_path = ''
    cur_branch = ''
    for line in r.stdout.splitlines() + ['']:
        if line.startswith('worktree '):
            cur_path = line[9:].strip()
            cur_branch = ''
        elif line.startswith('branch refs/heads/'):
            cur_branch = line[len('branch refs/heads/'):].strip()
        elif line == '':
            if cur_path and os.path.realpath(cur_path) != main_real:
                base = os.path.basename(cur_path).lower()
                br_low = cur_branch.lower()
                if (
                    base == tid_low
                    or base.startswith(f'task-{tid_low}-')
                    or base.startswith(f't3-{tid_low}-')
                    or br_low == f'task/{tid_low}'
                    or br_low.startswith(f'task/{tid_low}-')
                    or br_low.startswith(f't3/{tid_low}-')
                ):
                    out.append((cur_path, cur_branch))
            cur_path = cur_branch = ''
    return out


def cmd_cleanup(a: argparse.Namespace) -> int:
    repo = os.path.expanduser(a.repo) if a.repo else DEFAULT_REPO
    tid = a.task_id
    wts = find_matching_worktrees(repo, tid)
    removed_any = False

    for wt_path, wt_branch in wts:
        dirty = subprocess.run(['git', '-C', wt_path, 'status', '--porcelain'], capture_output=True, text=True).stdout.strip()
        if dirty and not a.force:
            print(f"cleanup: REFUSED: {wt_path} has uncommitted changes (pass --force to override)", file=sys.stderr)
            return 1
        if a.dry_run:
            print(f"[dry-run] git worktree remove {'--force ' if a.force else ''}{wt_path}")
        else:
            cmd = ['git', '-C', repo, 'worktree', 'remove']
            if a.force:
                cmd.append('--force')
            cmd.append(wt_path)
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                print(f"cleanup: failed to remove {wt_path}: {(r.stderr or r.stdout).strip()}", file=sys.stderr)
                return r.returncode
            print(f"cleanup: removed worktree {wt_path}")
            removed_any = True
        if wt_branch:
            if a.dry_run:
                print(f"[dry-run] git branch {'-D' if a.force else '-d'} {wt_branch}")
            else:
                flag = '-D' if a.force else '-d'
                r = subprocess.run(['git', '-C', repo, 'branch', flag, wt_branch], capture_output=True, text=True)
                if r.returncode == 0:
                    print(f"cleanup: deleted branch {wt_branch}")
                else:
                    print(f"cleanup: kept branch {wt_branch} ({(r.stderr or r.stdout).strip()})")

    # Clean task kext build folders ($PF27/builds/kexts/task_<ID>*)
    kext_globs = [
        os.path.join(PF, 'builds', 'kexts', f'task_{tid}'),
        os.path.join(PF, 'builds', 'kexts', f'task_{tid}-*'),
        os.path.join(PF, 'builds', 'kexts', f't3_{tid.lower()}-*'),
    ]
    seen_dirs: set[str] = set()
    for pat in kext_globs:
        for d in sorted(glob.glob(pat)):
            real_d = os.path.realpath(d)
            if real_d in seen_dirs or not os.path.isdir(d):
                continue
            seen_dirs.add(real_d)
            if a.dry_run:
                print(f"[dry-run] rm -rf {d}")
            else:
                shutil.rmtree(d)
                print(f"cleanup: removed kext build dir {d}")
                removed_any = True

    if not removed_any and not a.dry_run:
        print(f"cleanup: nothing to remove for {tid}")
    return 0


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == 'seed-siblings':
        ap = argparse.ArgumentParser(prog='pa27 kext-cycle seed-siblings')
        ap.add_argument('--out', required=True)
        ap.add_argument('--device', default='redfin')
        ap.add_argument('--kernel', default='')
        ap.add_argument('--quiet', action='store_true')
        return cmd_seed_siblings(ap.parse_args(argv[1:]))
    if argv and argv[0] == 'cleanup':
        ap = argparse.ArgumentParser(prog='pa27 cleanup')
        ap.add_argument('task_id')
        ap.add_argument('--repo', default='')
        ap.add_argument('--force', action='store_true')
        ap.add_argument('--dry-run', action='store_true')
        return cmd_cleanup(ap.parse_args(argv[1:]))

    ap = argparse.ArgumentParser(prog='pa27 kext-cycle', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('kexts', nargs='*', help='One or more kext names to rebuild (empty = all device kexts)')
    ap.add_argument('--name', default='', help='Boot image name (default: auto r27-<branch>-N)')
    ap.add_argument('--base', default='', help='Base boot image name (default: from manifest)')
    ap.add_argument('--kernel', default='', help='NAMI_NO_DRIVERS=1 kernel dir or binary (default: newest *-nodrivers)')
    ap.add_argument('--device', default='redfin', help='Target device (default: redfin)')
    ap.add_argument('--out', default='', help='Kext pack output dir (default: $PF27/builds/kexts/<branch>)')
    ap.add_argument('--repo', default='', help='Repo/worktree path (default: calling git worktree)')
    ap.add_argument('--dirty', action='store_true', help='Allow dirty working-tree kexts (fast iteration)')
    ap.add_argument('--no-reboot', action='store_true', help='Build and pack image only; do not reboot phone')
    ap.add_argument('--force', action='store_true', help='Bypass owner-idle check on reboot')
    ap.add_argument('--wait', type=int, default=180, help='Seconds to wait for phone SSH after boot')
    ap.add_argument('--check', default='', help='Optional post-boot shell command to verify on host')
    return cmd_cycle(ap.parse_args(argv))


if __name__ == '__main__':
    sys.exit(main())
