#!/usr/bin/env python3
"""test_sleep_ab.py: unit tests for sleep-ab.py multi-digit --order parsing and summary (PWR-03)."""
import contextlib
import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.realpath(__file__))
spec = importlib.util.spec_from_file_location('sleep_ab', os.path.join(HERE, 'sleep-ab.py'))
sa = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sa)


class ParseOrderTests(unittest.TestCase):
    def test_legacy_single_digits(self):
        self.assertEqual(sa.parse_order('0110'), [0, 1, 1, 0])
        self.assertEqual(sa.parse_order('7337'), [7, 3, 3, 7])
        self.assertEqual(sa.parse_order('07300370'), [0, 7, 3, 0, 0, 3, 7, 0])
        self.assertEqual(sa.parse_order('7'), [7])

    def test_comma_separated_multi_digit(self):
        self.assertEqual(sa.parse_order('7,15,15,7'), [7, 15, 15, 7])
        self.assertEqual(sa.parse_order('7, 15, 15, 7'), [7, 15, 15, 7])
        self.assertEqual(sa.parse_order('0,7,15,31'), [0, 7, 15, 31])
        self.assertEqual(sa.parse_order('15,7'), [15, 7])

    def test_invalid_orders(self):
        for bad in ('', '8', '78', 'abc', '7,', ',7', '7,,15', '7,-1', '7,abc', '7,70000', ','):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    sa.parse_order(bad)


class TotalAndMainTests(unittest.TestCase):
    def test_total_sorts_numerically(self):
        rows = [
            (15, {'sleeps': 2, 'total_ms': 88000, 'wlan': 1}, {'d/m/86dd/58/134': 1}, 4),
            (7, {'sleeps': 10, 'total_ms': 85000, 'wlan': 9}, {'d/o/86dd/58/135': 6}, 20),
            (15, {'sleeps': 3, 'total_ms': 89000, 'wlan': 2}, {'d/m/86dd/58/134': 2}, 6),
            (7, {'sleeps': 8, 'total_ms': 86000, 'wlan': 7}, {'d/o/86dd/58/135': 5}, 18),
        ]
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            sa.total(rows, 90)
        lines = [ln.strip() for ln in buf.getvalue().splitlines() if ln.strip().startswith(('7:', '15:'))]
        self.assertEqual(len(lines), 2)
        self.assertTrue(lines[0].startswith('7: 2 windows,'), lines[0])
        self.assertTrue(lines[1].startswith('15: 2 windows,'), lines[1])

    def test_main_multi_digit_order_mocked(self):
        with tempfile.TemporaryDirectory() as tmp:
            state_dir = os.path.join(tmp, 'state')
            out_dir = os.path.join(tmp, 'out')
            os.makedirs(state_dir)
            with open(os.path.join(state_dir, 'temp-overrides.json'), 'w') as f:
                json.dump({}, f)

            vals = {
                'nami.sched.syssleep_wake': 31,
                'nami.net.wlan_sleep_filter': 7,
                'nami.sched.sleep_on_ac': 0,
            }
            sleeps = [0]
            wlan_wakes = [0]
            set_history = []

            def fake_pa27(*args, t=40):
                if args[:2] == ('lease', 'acquire') or args[:2] == ('lease', 'renew') or args[:2] == ('lease', 'release'):
                    return 0, 'ok'
                if args[:3] == ('state', 'set', '--temp'):
                    k, v = args[3], int(args[4])
                    vals[k] = v
                    set_history.append((k, v))
                    return 0, 'ok'
                if args[:2] == ('state', 'revert'):
                    return 0, 'ok'
                if args[0] == 'sh':
                    cmd = args[1]
                    if 'kern.boottime' in cmd:
                        return 0, 'kern.boottime: 0000000000000000 1000000000'
                    if cmd.startswith(f'{sa.SC} {sa.AC} '):
                        secs = int(cmd.split()[-1])
                        if secs > 0:
                            sleeps[0] += 2
                            wlan_wakes[0] += 1 if vals['nami.net.wlan_sleep_filter'] == 15 else 5
                        vals[sa.AC] = 0
                        return 0, 'ok'
                    if cmd.startswith(f'{sa.SC} '):
                        parts = cmd.split()
                        k = parts[1]
                        if len(parts) == 3:
                            vals[k] = int(parts[2])
                            return 0, 'ok'
                        if k == 'kern.uuid':
                            return 0, 'kern.uuid: 3E201DCE-465E-3910-9EE5-70B57308FC5B'
                        if k in vals:
                            return 0, f'{k}: {vals[k]}'
                        if k == 'nami.sched.syssleep_stats':
                            return 0, (f'{k}: sleeps={sleeps[0]} total_ms={sleeps[0] * 40000} '
                                       f'pwr=0 alm=0 ipcc=0 usb=0 wlan={wlan_wakes[0]} oth=0 data=0 err=0')
                        if k == 'nami.sched.syssleep_log':
                            return 0, f'{k}: #{sleeps[0]} wake slept 40000 ms'
                        if k == 'nami.net.wlan_wakes':
                            flt = vals['nami.net.wlan_sleep_filter']
                            return 0, (f'{k}: wlan wakes {wlan_wakes[0]}, other kinds 0 | '
                                       f'filter {flt} svc 1/1/1 now {flt} on 1 off 0 err 0 | '
                                       f'kind/cast/ethertype/proto/port count\nd/o/86dd/58/135 {wlan_wakes[0]}')
                        if k == 'nami.net.wlan_stats':
                            return 0, f'{k}: tx 10/0 fail 0 rx 10 slp scan 0 stop 0 tmo 0 again 0 wd 0/0/0'
                        return 0, f'{k}: empty'
                return 1, f'unexpected: {args}'

            argv = [
                'sleep-ab.py', '3E201DCE', 'nami.net.wlan_sleep_filter',
                '--secs', '1', '--order', '7,15,15,7', '--mask', '31',
                '--out', out_dir, '--task', 'PWR-03', '--settle', '0',
            ]
            buf = io.StringIO()
            with mock.patch.object(sa, 'TOOL', 'fake-pa27'), \
                 mock.patch.object(sa, 'DATA', tmp), \
                 mock.patch.object(sa, 'pa27', side_effect=fake_pa27), \
                 mock.patch.object(sa.time, 'sleep', return_value=None), \
                 mock.patch.object(sys, 'argv', argv), \
                 contextlib.redirect_stdout(buf):
                sa.main()

            out = buf.getvalue()
            self.assertIn('value 7:', out)
            self.assertIn('value 15:', out)
            self.assertEqual(
                [v for k, v in set_history if k == 'nami.net.wlan_sleep_filter'],
                [7, 15, 7],
            )
            for name in ('0-7-before', '1-15-before', '2-15-before', '3-7-before'):
                self.assertTrue(os.path.isdir(os.path.join(out_dir, name)), name)


if __name__ == '__main__':
    unittest.main()
