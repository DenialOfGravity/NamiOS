#!/usr/bin/env python3
"""Unit tests for tools/agent/selftest.py (JSON parsing, crash-delta gating, CLI/table output)."""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

import selftest  # noqa: E402


def _sample_payload(overrides=None):
    tests = [
        {'name': 'kexts', 'status': 'PASS', 'duration_ms': 1.5, 'summary': '18 kexts loaded', 'metrics': {'loaded': 18}},
        {'name': 'audio', 'status': 'PASS', 'duration_ms': 660.2, 'summary': '1 kHz SNR 24.3 dB', 'metrics': {'snr_offband_db': 24.3}},
        {'name': 'gpu', 'status': 'PASS', 'duration_ms': 42.0, 'summary': 'NamiMetalDevice ok', 'metrics': {'max_lsb_err': 0}},
    ]
    if overrides:
        for t in tests:
            if t['name'] in overrides:
                t.update(overrides[t['name']])
    return {
        'schema_version': 1,
        'overall': 'FAIL' if any(t['status'] == 'FAIL' for t in tests)
                   else ('WARN' if any(t['status'] == 'WARN' for t in tests) else 'PASS'),
        'duration_ms': 703.7,
        'counts': {'pass': 3, 'warn': 0, 'fail': 0, 'skip': 0},
        'tests': tests,
    }


def test_parse_klog_crash_count_formats():
    pa_out = (
        'klog: ok\n'
        'PA 0xa2000000: 1400 lines, panic 0, CRASH 2, watchdog 0 -> logs/klog.txt\n'
        'count /panic|CRASH/: 2\n'
    )
    assert selftest.parse_klog_crash_count(pa_out) == 2

    pa_zero = (
        'PA 0xa2000000: 900 lines, panic 0, CRASH 0, watchdog 0 -> logs/klog.txt\n'
        'count /panic|CRASH/: 0\n'
    )
    assert selftest.parse_klog_crash_count(pa_zero) == 0

    # Fallback when count line has no number
    pa_fallback = (
        'PA 0xa2000000: 900 lines, panic 1, CRASH 3, watchdog 0 -> logs/klog.txt\n'
        'count /panic|CRASH/: \n'
    )
    assert selftest.parse_klog_crash_count(pa_fallback) == 4
    assert selftest.parse_klog_crash_count('7\n') == 7
    assert selftest.parse_klog_crash_count('no numbers here') is None


def test_extract_json_payload_tolerates_leading_noise():
    payload = _sample_payload()
    noisy = '2026-12-29 CoreAudio[123]: route changed\n' + json.dumps(payload) + '\ntrailing note\n'
    parsed = selftest.extract_json_payload(noisy)
    assert parsed['overall'] == 'PASS'
    assert len(parsed['tests']) == 3

    with pytest.raises(ValueError):
        selftest.extract_json_payload('not json at all')


def test_run_selftest_pass_and_warn_exit_zero():
    calls = []

    def fake_runner(cmd, timeout):
        calls.append(cmd)
        if cmd[1] == 'klog':
            return 0, 'PA 0xa2000000: 100 lines, panic 0, CRASH 1, watchdog 0 -> logs/klog.txt\ncount /panic|CRASH/: 1\n', ''
        assert cmd[1] == 'sh'
        assert '--json' in cmd[2] and '--quick' in cmd[2]
        return 0, json.dumps(_sample_payload({'audio': {'status': 'WARN', 'summary': 'mic-alive-noisy-env'}})), ''

    res, rc = selftest.run_selftest('pa27', quick=True, subsystems=['kexts', 'audio', 'gpu'], runner=fake_runner)
    assert rc == 0
    assert res['overall'] == 'WARN'
    assert res['crash_delta'] == 0
    assert len(calls) == 3
    table = selftest.format_table(res)
    assert 'SELFTEST WARN' in table
    assert 'mic-alive-noisy-env' in table
    assert 'crash_delta=0' in table


def test_run_selftest_fails_on_klog_crash_delta():
    klog_seq = iter([
        (0, 'count /panic|CRASH/: 2\n', ''),
        (0, 'count /panic|CRASH/: 3\n', ''),
    ])

    def fake_runner(cmd, timeout):
        if cmd[1] == 'klog':
            return next(klog_seq)
        return 0, json.dumps(_sample_payload()), ''

    res, rc = selftest.run_selftest('pa27', runner=fake_runner)
    assert rc == 1
    assert res['overall'] == 'FAIL'
    assert res['crash_delta'] == 1
    klog_row = [t for t in res['tests'] if t['name'] == 'klog'][0]
    assert klog_row['status'] == 'FAIL'
    assert '+1 new panic/CRASH' in klog_row['summary']
    assert 'SELFTEST FAIL' in selftest.format_table(res)


def test_run_selftest_fails_on_subsystem_failure():
    def fake_runner(cmd, timeout):
        if cmd[1] == 'klog':
            return 0, 'count /panic|CRASH/: 0\n', ''
        return 1, json.dumps(_sample_payload({'audio': {'status': 'FAIL', 'summary': 'all-zero digital silence'}})), ''

    res, rc = selftest.run_selftest('pa27', runner=fake_runner)
    assert rc == 1
    assert res['overall'] == 'FAIL'
    assert res['counts']['fail'] == 1


def test_run_selftest_fails_on_missing_json_or_transport_error():
    def fake_runner(cmd, timeout):
        if cmd[1] == 'klog':
            return 0, 'count /panic|CRASH/: 0\n', ''
        return 127, '', '/var/local/bin/namiselftest: not found\n'

    res, rc = selftest.run_selftest('pa27', runner=fake_runner)
    assert rc == 1
    assert res['overall'] == 'FAIL'
    runner_row = [t for t in res['tests'] if t['name'] == 'runner'][0]
    assert runner_row['status'] == 'FAIL'
    assert 'not found' in runner_row['summary']


def test_cli_rejects_unknown_subsystem(capsys):
    rc = selftest.main(['--no-klog', 'bogus_subsys'])
    assert rc == 2
    assert 'unknown subsystem' in capsys.readouterr().err


if __name__ == '__main__':
    sys.exit(run_module(globals()))
