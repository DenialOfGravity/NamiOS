#!/usr/bin/env python3
"""selftest.py: host wrapper for on-device closed-loop `namiselftest` (`pa27 selftest`).

Invokes `/var/local/bin/namiselftest --json ...` over `pa27 sh`, checks `pa27 klog --count 'panic|CRASH'`
delta before and after so any kernel/userland crash triggered during the self-test fails the run, and
prints a compact summary table + `SELFTEST PASS|WARN|FAIL`.

Exit codes:
  0  PASS or WARN (zero failures and zero new panic/CRASH lines)
  1  FAIL (any subsystem failed, new panic/CRASH lines appeared, or execution/JSON failed)
  2  CLI usage error
"""
import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

VALID_SUBSYSTEMS = (
    'kexts', 'audio', 'haptics', 'torch', 'camera', 'video',
    'gpu', 'display', 'storage', 'net', 'power', 'apps', 'all',
)

CRASH_PATTERN = 'panic|CRASH'


def default_pa_cmd() -> str:
    found = shutil.which('pa27')
    if found:
        return found
    here = os.path.dirname(os.path.abspath(__file__))
    local_pa = os.path.join(here, 'pa')
    if os.path.isfile(local_pa):
        return local_pa
    return 'pa27'


def parse_klog_crash_count(output: str) -> Optional[int]:
    """Parse `pa27 klog` output into an integer panic+CRASH count (ignores benign ReportCrashService spawn lines)."""
    if not output:
        return None
    # Prefer pa_klog's authoritative header counts: "PA 0x...: N lines, panic P, CRASH C, watchdog W -> logs/klog.txt"
    m2 = re.search(r'\bpanic\s+(\d+)\s*,\s*CRASH\s+(\d+)\b', output)
    if m2:
        return int(m2.group(1)) + int(m2.group(2))
    # Fallback for mocked/filtered count output: "count /panic|CRASH/: 3"
    m = re.search(r'^count\s+/[^/]+/:\s*(\d+)\s*$', output, re.M)
    if m:
        return int(m.group(1))
    # Bare integer output (e.g. simplified mocks)
    stripped = output.strip()
    if re.fullmatch(r'\d+', stripped):
        return int(stripped)
    return None


def extract_json_payload(stdout: str) -> Dict[str, Any]:
    """Extract and validate the JSON object emitted by `namiselftest --json`."""
    if not stdout or not stdout.strip():
        raise ValueError('empty stdout from namiselftest')
    dec = json.JSONDecoder()
    # Try parsing from every '{' (usually index 0; tolerates stray framework log lines before JSON)
    idx = stdout.find('{')
    last_err: Optional[Exception] = None
    while idx != -1:
        try:
            obj, _ = dec.raw_decode(stdout, idx)
            if isinstance(obj, dict) and isinstance(obj.get('tests'), list):
                return obj
        except json.JSONDecodeError as e:
            last_err = e
        idx = stdout.find('{', idx + 1)
    raise ValueError(f'failed to parse namiselftest JSON payload ({last_err or "no valid object with tests[]"})')


def build_remote_cmd(quick: bool = False, full: bool = False,
                     subsystems: Sequence[str] = ()) -> str:
    argv = ['/var/local/bin/namiselftest', '--json']
    if quick:
        argv.append('--quick')
    if full:
        argv.append('--full')
    argv.extend(subsystems)
    return ' '.join(shlex.quote(a) for a in argv)


def evaluate_run(
    payload: Optional[Dict[str, Any]],
    pre_crashes: Optional[int],
    post_crashes: Optional[int],
    cmd_rc: int,
    check_klog: bool = True,
    error_msg: str = '',
) -> Tuple[Dict[str, Any], int]:
    """Combine on-device selftest JSON with klog crash-delta gating and compute overall verdict."""
    tests: List[Dict[str, Any]] = []
    duration_ms = 0.0
    if payload is not None:
        for t in payload.get('tests', []):
            tests.append({
                'name': str(t.get('name', '?')),
                'status': str(t.get('status', 'FAIL')).upper(),
                'duration_ms': float(t.get('duration_ms', 0.0)),
                'summary': str(t.get('summary', '')),
                'metrics': t.get('metrics', {}) if isinstance(t.get('metrics'), dict) else {},
            })
        duration_ms = float(payload.get('duration_ms', sum(t['duration_ms'] for t in tests)))

    if error_msg or payload is None:
        tests.append({
            'name': 'runner',
            'status': 'FAIL',
            'duration_ms': 0.0,
            'summary': error_msg or f'namiselftest failed (rc={cmd_rc})',
            'metrics': {'cmd_rc': cmd_rc},
        })
    elif cmd_rc not in (0, 1):
        tests.append({
            'name': 'runner',
            'status': 'FAIL',
            'duration_ms': 0.0,
            'summary': f'unexpected namiselftest exit code {cmd_rc}',
            'metrics': {'cmd_rc': cmd_rc},
        })

    crash_delta: Optional[int] = None
    if check_klog:
        if pre_crashes is not None and post_crashes is not None:
            crash_delta = post_crashes - pre_crashes
            if crash_delta > 0:
                tests.append({
                    'name': 'klog',
                    'status': 'FAIL',
                    'duration_ms': 0.0,
                    'summary': f'+{crash_delta} new panic/CRASH line(s) during selftest (pre={pre_crashes}, post={post_crashes})',
                    'metrics': {'pre': pre_crashes, 'post': post_crashes, 'delta': crash_delta},
                })
            elif crash_delta < 0:
                tests.append({
                    'name': 'klog',
                    'status': 'WARN',
                    'duration_ms': 0.0,
                    'summary': f'klog count decreased (ring wrap/reset: pre={pre_crashes}, post={post_crashes})',
                    'metrics': {'pre': pre_crashes, 'post': post_crashes, 'delta': crash_delta},
                })
            else:
                tests.append({
                    'name': 'klog',
                    'status': 'PASS',
                    'duration_ms': 0.0,
                    'summary': f'0 new panic/CRASH lines (count={post_crashes})',
                    'metrics': {'pre': pre_crashes, 'post': post_crashes, 'delta': 0},
                })
        else:
            tests.append({
                'name': 'klog',
                'status': 'WARN',
                'duration_ms': 0.0,
                'summary': f'klog count unavailable (pre={pre_crashes}, post={post_crashes})',
                'metrics': {'pre': pre_crashes, 'post': post_crashes, 'delta': None},
            })

    counts = {'pass': 0, 'warn': 0, 'fail': 0, 'skip': 0}
    for t in tests:
        st = t['status']
        if st == 'PASS':
            counts['pass'] += 1
        elif st == 'WARN':
            counts['warn'] += 1
        elif st == 'FAIL':
            counts['fail'] += 1
        else:
            counts['skip'] += 1

    if counts['fail'] > 0:
        overall = 'FAIL'
        exit_code = 1
    elif counts['warn'] > 0:
        overall = 'WARN'
        exit_code = 0
    else:
        overall = 'PASS'
        exit_code = 0

    result = {
        'schema_version': 1,
        'overall': overall,
        'duration_ms': round(duration_ms, 1),
        'cmd_rc': cmd_rc,
        'klog_pre': pre_crashes,
        'klog_post': post_crashes,
        'crash_delta': crash_delta,
        'counts': counts,
        'tests': tests,
    }
    return result, exit_code


def format_table(result: Dict[str, Any]) -> str:
    lines = [
        f"{'SUBSYSTEM':<10} {'STATUS':<6} {'TIME(ms)':>8}  SUMMARY",
        f"{'-' * 10} {'-' * 6} {'-' * 8}  {'-' * 40}",
    ]
    for t in result.get('tests', []):
        lines.append(
            f"{t['name']:<10} {t['status']:<6} {t['duration_ms']:8.1f}  {t['summary']}"
        )
    c = result['counts']
    cd = result.get('crash_delta')
    cd_str = f'crash_delta={cd}' if cd is not None else 'crash_delta=n/a'
    lines.append('')
    lines.append(
        f"SELFTEST {result['overall']} "
        f"(pass={c['pass']} warn={c['warn']} fail={c['fail']} skip={c['skip']}, "
        f"{cd_str}, {result['duration_ms']:.1f} ms)"
    )
    return '\n'.join(lines)


RunnerFn = Callable[[List[str], int], Tuple[int, str, str]]


def _subprocess_runner(cmd: List[str], timeout: int) -> Tuple[int, str, str]:
    try:
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as e:
        out = e.stdout if isinstance(e.stdout, str) else (e.stdout.decode(errors='replace') if e.stdout else '')
        err = e.stderr if isinstance(e.stderr, str) else (e.stderr.decode(errors='replace') if e.stderr else '')
        return 124, out, f'timeout after {timeout}s: {err}'.strip()
    except OSError as e:
        return 127, '', str(e)


def run_selftest(
    pa_cmd: str,
    quick: bool = False,
    full: bool = False,
    subsystems: Sequence[str] = (),
    check_klog: bool = True,
    timeout: int = 120,
    runner: RunnerFn = _subprocess_runner,
) -> Tuple[Dict[str, Any], int]:
    pre_crashes: Optional[int] = None
    post_crashes: Optional[int] = None

    if check_klog:
        rc_pre, out_pre, _ = runner([pa_cmd, 'klog', '--count', CRASH_PATTERN], 30)
        if rc_pre == 0 or out_pre:
            pre_crashes = parse_klog_crash_count(out_pre)

    remote_cmd = build_remote_cmd(quick=quick, full=full, subsystems=subsystems)
    cmd_rc, out_sh, err_sh = runner([pa_cmd, 'sh', remote_cmd], timeout)

    if check_klog:
        rc_post, out_post, _ = runner([pa_cmd, 'klog', '--count', CRASH_PATTERN], 30)
        if rc_post == 0 or out_post:
            post_crashes = parse_klog_crash_count(out_post)

    payload: Optional[Dict[str, Any]] = None
    error_msg = ''
    try:
        payload = extract_json_payload(out_sh)
    except ValueError as e:
        tail_err = (err_sh or out_sh).strip().splitlines()
        hint = tail_err[-1][:160] if tail_err else ''
        error_msg = f'{e} (rc={cmd_rc}' + (f': {hint})' if hint else ')')

    return evaluate_run(
        payload=payload,
        pre_crashes=pre_crashes,
        post_crashes=post_crashes,
        cmd_rc=cmd_rc,
        check_klog=check_klog,
        error_msg=error_msg,
    )


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        prog='selftest.py',
        description='Run on-device closed-loop namiselftest over pa27 sh with klog crash-delta gating.',
    )
    ap.add_argument('--quick', action='store_true', help='Run shortened capture windows')
    ap.add_argument('--full', action='store_true', help='Exercise full suite including app launch')
    ap.add_argument('--json', action='store_true', dest='json_out', help='Emit machine-readable JSON result')
    ap.add_argument('--no-klog', action='store_true', help='Skip before/after pa27 klog crash-delta check')
    ap.add_argument('--pa', default=default_pa_cmd(), help='Path to pa27 executable')
    ap.add_argument('--timeout', type=int, default=120, help='Command timeout in seconds (default 120)')
    ap.add_argument('subsystems', nargs='*', help='Optional subsystem subset: ' + ', '.join(VALID_SUBSYSTEMS))
    args = ap.parse_args(argv)

    bad = [s for s in args.subsystems if s not in VALID_SUBSYSTEMS]
    if bad:
        print(f'selftest: unknown subsystem(s): {", ".join(bad)}', file=sys.stderr)
        print(f'valid: {", ".join(VALID_SUBSYSTEMS)}', file=sys.stderr)
        return 2

    result, rc = run_selftest(
        pa_cmd=args.pa,
        quick=args.quick,
        full=args.full,
        subsystems=args.subsystems,
        check_klog=not args.no_klog,
        timeout=args.timeout,
    )
    if args.json_out:
        print(json.dumps(result, indent=2))
    else:
        print(format_table(result))
    return rc


if __name__ == '__main__':
    sys.exit(main())
