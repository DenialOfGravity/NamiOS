#!/usr/bin/env python3
"""Unit & integration tests for AGT-14 Quick Wins #4 + #5a:
  - pa-cap.py: zero 0-byte capture files on empty input, clean flush on large output, BrokenPipeError resilience
  - phonelog.py slot-check: single retry after 2s on TimeoutExpired / rc=124 (usbipd re-enumeration)
  - klog.py: booted.json image+uuid attribution and clean panic/CRASH vs benign ReportCrashService separation
  - lastlog.sh: prominent [PREVIOUS BOOT — NOT CURRENT RUNNING KERNEL <img/uuid>] banner & UUID attribution
  - palock.py lease acquire --wait: blocks on conflicting leases AND active perf.lock / train.lock EX flocks,
    emits one initial wait line, and prints actionable hint on exit 75 timeout
  - SSH keepalives (-o ServerAliveInterval=5 -o ServerAliveCountMax=3 -o TCPKeepAlive=yes) in
    pa, phone-agent.sh, and ui_recover.py
  - pa_snap /mnt/c low-disk warning check

Runs 100% in /tmp sandboxes; never touches $PF, /tmp/pa-locks, or the phone.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from types import SimpleNamespace

HERE = os.path.dirname(os.path.realpath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

import klog
import palock
import phonelog
import selftest
import ui_recover


def _sandbox_env(tmp_path: Path, extra: dict[str, str] | None = None) -> dict[str, str]:
    pf = tmp_path / 'pf'
    ldir = tmp_path / 'locks'
    (pf / 'logs').mkdir(parents=True, exist_ok=True)
    (pf / 'state').mkdir(parents=True, exist_ok=True)
    ldir.mkdir(parents=True, exist_ok=True)
    env = {
        **os.environ,
        'PF27': str(pf),
        'IOS27_PF': str(pf),
        'PF': str(pf),
        'P': str(pf),
        'PA_LOCK_DIR': str(ldir),
        'PA_BRIDGE_LEGACY_LOCKS': '0',
    }
    if extra:
        env.update(extra)
    return env


# --------------------------------------------------------------------------- 1. pa-cap.py
def test_pa_cap_empty_input_leaves_no_zero_byte_file(tmp_path):
    env = _sandbox_env(tmp_path)
    cap_file = tmp_path / 'pf' / 'logs' / 'pa-out' / 'empty-run.txt'
    r = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'pa-cap.py'), str(cap_file), '200'],
        input='',
        env=env,
        capture_output=True,
        text=True,
        timeout=10,
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout == ''
    assert not cap_file.exists(), 'pa-cap.py must not create a 0-byte capture file on empty input'


def test_pa_cap_short_input_unlinks_file(tmp_path):
    env = _sandbox_env(tmp_path)
    cap_file = tmp_path / 'pf' / 'logs' / 'pa-out' / 'short-run.txt'
    payload = ''.join(f'line {i}\n' for i in range(10))
    r = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'pa-cap.py'), str(cap_file), '50'],
        input=payload,
        env=env,
        capture_output=True,
        text=True,
        timeout=10,
    )
    assert r.returncode == 0, r.stderr
    assert r.stdout == payload
    assert not cap_file.exists()


def test_pa_cap_large_output_flushes_cleanly_and_keeps_full_file(tmp_path):
    env = _sandbox_env(tmp_path)
    cap_file = tmp_path / 'pf' / 'logs' / 'pa-out' / 'large-run.txt'
    total_lines = 1500
    payload = ''.join(f'row-{i:04d} payload-data\n' for i in range(total_lines))
    r = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'pa-cap.py'), str(cap_file), '40'],
        input=payload,
        env=env,
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert r.returncode == 0, r.stderr
    assert cap_file.exists()
    saved = cap_file.read_text()
    assert saved == payload
    assert saved.endswith(f'row-{total_lines - 1:04d} payload-data\n')
    assert '[pa: 1460 of 1500 lines cut;' in r.stdout
    assert 'row-0000 payload-data' in r.stdout
    assert f'row-{total_lines - 1:04d} payload-data' in r.stdout


def test_pa_cap_broken_pipe_leaves_no_zero_byte_file_or_traceback(tmp_path):
    env = _sandbox_env(tmp_path)
    cap_file = tmp_path / 'pf' / 'logs' / 'pa-out' / 'broken-pipe.txt'
    # Pipe into `head -n 1` so pa-cap.py gets BrokenPipeError immediately on stdout
    proc_cap = subprocess.Popen(
        [sys.executable, '-I', os.path.join(HERE, 'pa-cap.py'), str(cap_file), '200'],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        text=True,
    )
    proc_head = subprocess.Popen(
        ['head', '-n', '1'],
        stdin=proc_cap.stdout,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc_cap.stdout is not None
    proc_cap.stdout.close()
    assert proc_cap.stdin is not None
    try:
        for i in range(50):
            proc_cap.stdin.write(f'entry {i}\n')
        proc_cap.stdin.flush()
    except BrokenPipeError:
        pass
    finally:
        try:
            proc_cap.stdin.close()
        except OSError:
            pass
    head_out, _ = proc_head.communicate(timeout=10)
    _, cap_err = proc_cap.communicate(timeout=10)
    assert head_out.strip() == 'entry 0'
    assert 'Traceback' not in cap_err
    assert 'BrokenPipeError' not in cap_err
    assert not cap_file.exists() or cap_file.stat().st_size > 0


# --------------------------------------------------------------------------- 2. phonelog.py slot-check retry
def test_slot_check_retries_once_on_timeout_expired_unit(tmp_path, monkeypatch, capsys):
    env = _sandbox_env(tmp_path)
    monkeypatch.setattr(phonelog, 'PF', env['PF'])
    monkeypatch.setattr(phonelog, 'BOOTED', os.path.join(env['PF'], 'state', 'booted.json'))
    monkeypatch.setattr(phonelog, 'fastboot', lambda: '/fake/fastboot')

    calls = []
    sleeps = []

    def fake_fb_var(fb, var):
        calls.append(var)
        if len(calls) == 1:
            raise subprocess.TimeoutExpired([fb, 'getvar', var], 15)
        return {
            'current-slot': 'a',
            'slot-unbootable:a': 'no',
            'slot-successful:a': 'yes',
            'slot-retry-count:a': '3',
        }[var]

    monkeypatch.setattr(phonelog, 'fb_var', fake_fb_var)
    monkeypatch.setattr(phonelog.time, 'sleep', lambda s: sleeps.append(s))

    args = SimpleNamespace(when='test', verbose=True, reset=False)
    phonelog.cmd_slot_check(args)
    captured = capsys.readouterr()

    assert sleeps == [phonelog.SLOT_CHECK_RETRY_DELAY_S]
    assert phonelog.SLOT_CHECK_RETRY_DELAY_S == 2.0
    assert calls == ['current-slot', 'current-slot', 'slot-unbootable:a', 'slot-successful:a', 'slot-retry-count:a']
    assert 'retrying once' in captured.err
    assert 'slot a bootable' in captured.out


def test_slot_check_retries_once_on_rc124_subprocess(tmp_path):
    env = _sandbox_env(tmp_path)
    state_file = tmp_path / 'attempt.txt'
    state_file.write_text('0')
    fake_fb = tmp_path / 'fake-fastboot'
    fake_fb.write_text(
        '#!/usr/bin/env python3\n'
        'import sys\n'
        f'sf = {str(state_file)!r}\n'
        'n = int(open(sf).read().strip())\n'
        'open(sf, "w").write(str(n + 1))\n'
        'if n == 0:\n'
        '    sys.exit(124)\n'
        'vals = {\n'
        '    "current-slot": "b",\n'
        '    "slot-unbootable:b": "no",\n'
        '    "slot-successful:b": "yes",\n'
        '    "slot-retry-count:b": "2",\n'
        '}\n'
        'if len(sys.argv) >= 3 and sys.argv[1] == "getvar" and sys.argv[2] in vals:\n'
        '    sys.stderr.write(f"{sys.argv[2]}: {vals[sys.argv[2]]}\\nFinished.\\n")\n'
        'sys.exit(0)\n'
    )
    fake_fb.chmod(0o755)
    env['FB'] = str(fake_fb)

    t0 = time.monotonic()
    r = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'phonelog.py'), 'slot-check', '--when', 'before boot', '--verbose'],
        env=env,
        capture_output=True,
        text=True,
        timeout=15,
    )
    elapsed = time.monotonic() - t0
    assert r.returncode == 0, r.stderr
    assert elapsed >= 1.8, f'expected ~2s retry wait, got {elapsed:.2f}s'
    assert 'retrying once' in r.stderr
    assert 'slot b bootable (successful=yes, retry count 2)' in r.stdout


def test_slot_check_gives_up_after_second_timeout(tmp_path, monkeypatch, capsys):
    env = _sandbox_env(tmp_path)
    monkeypatch.setattr(phonelog, 'PF', env['PF'])
    monkeypatch.setattr(phonelog, 'fastboot', lambda: '/fake/fastboot')
    sleeps = []
    monkeypatch.setattr(phonelog.time, 'sleep', lambda s: sleeps.append(s))

    def always_timeout(fb, var):
        raise subprocess.TimeoutExpired([fb, 'getvar', var], 15)

    monkeypatch.setattr(phonelog, 'fb_var', always_timeout)
    phonelog.cmd_slot_check(SimpleNamespace(when='test', verbose=True, reset=False))
    captured = capsys.readouterr()

    assert len(sleeps) == 1
    assert 'fastboot did not answer' in captured.out


# --------------------------------------------------------------------------- 3. klog.py & lastlog.sh attribution
def test_klog_header_includes_booted_info_and_excludes_report_crash_spawns(tmp_path, monkeypatch):
    env = _sandbox_env(tmp_path)
    monkeypatch.setenv('PF', env['PF'])
    monkeypatch.setenv('P', env['PF'])
    booted = {
        'state': 'verified',
        'image': 'r27-205-net',
        'uuid': 'AABBCCDD-1122-3344-5566-778899001122',
    }
    Path(env['PF'], 'state', 'booted.json').write_text(json.dumps(booted))

    sample = '\n'.join([
        '[  10.100] NAMI boot ok',
        '[  12.200] Allowing spawn: /System/Library/CoreServices/ReportCrashService',
        '[  12.250] ReportCrashService[412] started',
        '[  15.300] CRASH WeatherPoster[301] sig 11',
        '[  20.400] watchdog: mild stall',
        '[  25.500] panic(cpu 0 caller 0xfffffe001234): test panic',
    ])

    ev = klog.count_klog_events(sample)
    assert ev == {
        'lines': 6,
        'panic': 1,
        'crash': 1,
        'report_crash_spawns': 2,
        'watchdog': 1,
    }

    hdr = klog.format_klog_header(sample, 0x101d02710, '/tmp/klog.txt', total_bytes=len(sample))
    assert '[boot r27-205-net/AABBCCDD]' in hdr
    assert 'panic 1, CRASH 1' in hdr
    assert 'ReportCrashService spawns 2' in hdr
    # Must match selftest.py's authoritative crash parser cleanly (1 panic + 1 CRASH = 2, ignoring 2 ReportCrashService spawns)
    assert selftest.parse_klog_crash_count(hdr) == 2

    # Zero-crash log with ReportCrashService spawns must parse as 0
    benign = '\n'.join([
        '[  10.000] boot ok',
        '[  11.000] Allowing spawn: ReportCrashService',
        '[  11.500] ReportCrashService[100] Capture Complete',
    ])
    hdr_clean = klog.format_klog_header(benign, 0x101d02710, '/tmp/klog.txt', total_bytes=len(benign))
    assert 'panic 0, CRASH 0 (ReportCrashService spawns 2)' in hdr_clean
    assert selftest.parse_klog_crash_count(hdr_clean) == 0


def test_lastlog_sh_prints_previous_boot_attribution_banner(tmp_path):
    env = _sandbox_env(tmp_path)
    Path(env['PF'], 'state', 'booted.json').write_text(json.dumps({
        'state': 'verified',
        'image': 'r27-current-good',
        'uuid': 'DEADBEEF-0000-1111-2222-333344445555',
        'boottime': 1798000000,
    }))

    mock_pa = tmp_path / 'mock-pa'
    mock_pa.write_text(
        '#!/bin/bash\n'
        'if [[ "$*" == *"nami.ufs.lastlog_text"* ]]; then\n'
        '  echo "nami.ufs.lastlog_text: SWEET LASTLOG boot 42 uuid 11112222-3333-4444-5555-666677778888"\n'
        '  echo "[  99.100] panic(cpu 0 caller 0xffff): old panic from prior boot"\n'
        '  echo "[  99.200] SWEET STALL cpu 0"\n'
        'elif [[ "$*" == *"nami.ufs.lastlog"* ]]; then\n'
        '  echo "nami.ufs.lastlog: ufs crash #7 (12345 bytes)"\n'
        'fi\n'
    )
    mock_pa.chmod(0o755)
    env['PA_BIN'] = str(mock_pa)

    r = subprocess.run(
        ['bash', os.path.join(HERE, 'lastlog.sh'), '--lines', '10'],
        env=env,
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert r.returncode == 0, r.stderr
    lines = r.stdout.splitlines()
    assert lines[0] == '=== UFS PERSISTENT LASTLOG [PREVIOUS BOOT — NOT CURRENT RUNNING KERNEL r27-current-good/DEADBEEF] ==='
    assert 'current boot: image=r27-current-good uuid=DEADBEEF state=verified' in r.stdout
    assert 'lastlog desc: nami.ufs.lastlog: ufs crash #7' in r.stdout
    assert 'SWEET LASTLOG boot 42' in r.stdout
    assert '11112222 != current running kernel uuid DEADBEEF' in r.stdout

    # Also works cleanly when booted.json is absent
    Path(env['PF'], 'state', 'booted.json').unlink()
    r2 = subprocess.run(
        ['bash', os.path.join(HERE, 'lastlog.sh'), '--lines', '5'],
        env=env,
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert r2.returncode == 0, r2.stderr
    assert '=== UFS PERSISTENT LASTLOG [PREVIOUS BOOT — NOT CURRENT RUNNING KERNEL unknown] ===' in r2.stdout


# --------------------------------------------------------------------------- 4. palock.py blocking lease acquire --wait
def test_palock_lease_acquire_waits_for_conflicting_lease(tmp_path):
    env = _sandbox_env(tmp_path)
    # Task A acquires an exclusive lease
    r_a = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'acquire', 'TASK-A', '--class', 'exclusive', '--ttl', '30'],
        env=env, capture_output=True, text=True, timeout=10,
    )
    assert r_a.returncode == 0, r_a.stderr

    # Release TASK-A after 0.6s in a background thread
    def release_later():
        time.sleep(0.6)
        subprocess.run(
            [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'release', 'TASK-A'],
            env=env, capture_output=True, text=True, timeout=10,
        )

    t = threading.Thread(target=release_later, daemon=True)
    t.start()
    t0 = time.monotonic()
    r_b = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'acquire', 'TASK-B', '--class', 'exclusive', '--ttl', '30', '--wait', '5'],
        env=env, capture_output=True, text=True, timeout=10,
    )
    elapsed = time.monotonic() - t0
    t.join(timeout=5)

    assert r_b.returncode == 0, r_b.stderr
    assert elapsed >= 0.5
    assert 'lease acquired: TASK-B class=exclusive' in r_b.stdout
    wait_lines = [l for l in r_b.stderr.splitlines() if l.startswith('waiting up to ')]
    assert len(wait_lines) == 1, f'expected exactly 1 wait line, got: {r_b.stderr!r}'
    assert 'TASK-A' in wait_lines[0]


def test_palock_lease_acquire_waits_for_active_perf_and_train_flocks(tmp_path):
    env = _sandbox_env(tmp_path)

    # 1) Hold perf.lock EX for 0.7s via palock exec --class perf; lease acquire --class perf --wait 5 MUST wait
    holder_perf = subprocess.Popen(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'perf', '--task', 'BENCH-1', '--', 'sleep', '0.7'],
        env=env,
    )
    time.sleep(0.2)
    t0 = time.monotonic()
    r_perf = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'acquire', 'GPU-99', '--class', 'perf', '--ttl', '30', '--wait', '5'],
        env=env, capture_output=True, text=True, timeout=10,
    )
    elapsed_perf = time.monotonic() - t0
    assert holder_perf.wait(timeout=5) == 0
    assert r_perf.returncode == 0, r_perf.stderr
    assert elapsed_perf >= 0.4, f'lease acquired before perf.lock released ({elapsed_perf:.2f}s)'
    assert 'lease acquired: GPU-99 class=perf' in r_perf.stdout
    wait_lines = [l for l in r_perf.stderr.splitlines() if l.startswith('waiting up to ')]
    assert len(wait_lines) == 1, f'expected 1 wait line, got: {r_perf.stderr!r}'
    assert 'perf.lock' in wait_lines[0]

    # Release GPU-99
    subprocess.run([sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'release', 'GPU-99'], env=env, check=True)

    # 2) Hold train.lock EX for 0.7s via palock exec --class reboot; lease acquire --class exclusive --wait 5 MUST wait
    holder_train = subprocess.Popen(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'reboot', '--task', 'BOOT-1', '--', 'sleep', '0.7'],
        env=env,
    )
    time.sleep(0.2)
    t1 = time.monotonic()
    r_excl = subprocess.run(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'acquire', 'SYS-99', '--class', 'exclusive', '--ttl', '30', '--wait', '5'],
        env=env, capture_output=True, text=True, timeout=10,
    )
    elapsed_train = time.monotonic() - t1
    assert holder_train.wait(timeout=5) == 0
    assert r_excl.returncode == 0, r_excl.stderr
    assert elapsed_train >= 0.4, f'lease acquired before train.lock released ({elapsed_train:.2f}s)'
    assert 'lease acquired: SYS-99 class=exclusive' in r_excl.stdout
    wait_lines2 = [l for l in r_excl.stderr.splitlines() if l.startswith('waiting up to ')]
    assert len(wait_lines2) == 1
    assert 'train.lock' in wait_lines2[0]


def test_palock_lease_acquire_timeout_prints_actionable_hint(tmp_path):
    env = _sandbox_env(tmp_path)
    holder = subprocess.Popen(
        [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'perf', '--task', 'BENCH-2', '--', 'sleep', '2'],
        env=env,
    )
    time.sleep(0.2)
    try:
        r = subprocess.run(
            [sys.executable, '-I', os.path.join(HERE, 'palock.py'), 'lease', 'acquire', 'NET-50', '--class', 'perf', '--wait', '0.3'],
            env=env, capture_output=True, text=True, timeout=10,
        )
        assert r.returncode == 75
        assert 'lease refused: conflicts with perf.lock' in r.stderr
        assert "hint: run 'pa27 lease acquire NET-50 --class perf --wait 600' as a single background command instead of polling in a timer loop" in r.stderr
    finally:
        holder.terminate()
        holder.wait(timeout=5)


# --------------------------------------------------------------------------- 5. SSH keepalives & /mnt/c warning
KEEPALIVE_TOKENS = (
    'ServerAliveInterval=5',
    'ServerAliveCountMax=3',
    'TCPKeepAlive=yes',
)


def test_ssh_keepalives_present_in_ui_recover_pa_and_phone_agent():
    # 1) ui_recover.ssh_base_cmd() runtime check
    cmd = ui_recover.ssh_base_cmd('192.168.7.2')
    joined = ' '.join(cmd)
    for tok in KEEPALIVE_TOKENS:
        assert f'-o {tok}' in joined, f'missing -o {tok} in ui_recover.ssh_base_cmd(): {cmd}'

    # 2) tools/agent/pa: ssh_to and pa27_phone_os
    pa_src = Path(HERE, 'pa').read_text()
    for fn_name in ('ssh_to()', 'pa27_phone_os()'):
        idx = pa_src.index(fn_name)
        block = pa_src[idx:idx + 600]
        for tok in KEEPALIVE_TOKENS:
            assert f'-o {tok}' in block, f'missing -o {tok} in pa:{fn_name}'

    # 3) tools/agent/phone-agent.sh: PSSH, to_fastboot_any (both SSH calls), phone, putw, phonew
    sh_src = Path(HERE, 'phone-agent.sh').read_text()
    for anchor in ('PSSH=(', 'soft reattach over Wi-Fi', 'namictl reboot-fastboot over Wi-Fi', '\tphone)', '\tputw)', '\tphonew)'):
        idx = sh_src.index(anchor)
        block = sh_src[idx:idx + 500]
        for tok in KEEPALIVE_TOKENS:
            assert f'-o {tok}' in block, f'missing -o {tok} in phone-agent.sh near {anchor!r}'


def test_pa_snap_win_c_low_space_warning_snippet(tmp_path):
    # Verify the /mnt/c check block in tools/agent/pa is present and behaves cleanly for missing & low-threshold dirs
    pa_src = Path(HERE, 'pa').read_text()
    assert 'WARNING: Windows C: low (' in pa_src
    assert 'WSL ext4.vhdx risk' in pa_src
    assert 'df -BG' in pa_src

    # Verify missing mount produces empty warning and exit 0
    missing = tmp_path / 'no-such-mnt-c'
    r_miss = subprocess.run(
        ['bash', '-c', f'''
c_mount={missing}
c_low=30
c_free_gb=""
c_warn=""
if [ -d "$c_mount" ]; then
    c_free_gb=$(df -BG --output=avail "$c_mount" 2>/dev/null | awk 'NR==2 {{gsub(/[^0-9]/, "", $1); print $1}}')
    if [[ $c_free_gb =~ ^[0-9]+$ ]] && [ "$c_free_gb" -lt "$c_low" ]; then
        c_warn="WARNING: Windows C: low (${{c_free_gb}} GB free; WSL ext4.vhdx risk)"
    fi
fi
printf '%s' "$c_warn"
'''],
        capture_output=True, text=True, timeout=5,
    )
    assert r_miss.returncode == 0
    assert r_miss.stdout == ''

    # Verify existing dir with very high threshold triggers the exact warning format
    r_low = subprocess.run(
        ['bash', '-c', f'''
c_mount={tmp_path}
c_low=999999999
c_free_gb=""
c_warn=""
if [ -d "$c_mount" ]; then
    c_free_gb=$(df -BG --output=avail "$c_mount" 2>/dev/null | awk 'NR==2 {{gsub(/[^0-9]/, "", $1); print $1}}')
    if [[ $c_free_gb =~ ^[0-9]+$ ]] && [ "$c_free_gb" -lt "$c_low" ]; then
        c_warn="WARNING: Windows C: low (${{c_free_gb}} GB free; WSL ext4.vhdx risk)"
    fi
fi
printf '%s' "$c_warn"
'''],
        capture_output=True, text=True, timeout=5,
    )
    assert r_low.returncode == 0
    assert re.fullmatch(r'WARNING: Windows C: low \(\d+ GB free; WSL ext4\.vhdx risk\)', r_low.stdout)


def test_maintainer_md_has_anti_polling_guidance():
    md = Path(HERE).parent.parent.joinpath('MAINTAINER.md').read_text()
    idx = md.index('**The phone is shared.**')
    section = md[idx:idx + 1200]
    assert 'pa27 lease acquire ID --class perf|exclusive --wait 600' in section
    assert 'schedule' in section


if __name__ == '__main__':
    sys.exit(run_module(globals()))
