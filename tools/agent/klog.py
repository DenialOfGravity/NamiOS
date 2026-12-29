#!/usr/bin/env python3
"""Read the running kernel's log ring through the file server's /dev/pmem.
usage: klog.py [TOTAL_PA] [--out FILE] [--also-default] [--allow-unverified]
  (PA of _sweet_log_total; the ring pointer follows 8 bytes on)
  r9-r13 kernels: 0x101cee710   r14 (xnu 0915): 0x101d02710 (default); per build: builds/xnu/<ref>/KLOG_PA.txt
u-prof (2026-10-27): reads the 8-byte total first, then only the bytes in use (the whole ring once it wrapped)
in 1 MiB pieces, each tried 3 times with its own timeout, instead of one 4 MiB read.
HK-05 (2026-12-06): serialized under pmem-klog.lock, per-PID temp file, verified-boot check, atomic --out write."""
import argparse
import json
import os
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import palock

PF = palock.pf_dir()
DEFAULT_OUT = os.path.join(PF, 'logs', 'klog.txt')
SIZE = 4 << 20
PIECE = 1 << 20


def load_booted(pf_dir: str | None = None) -> dict:
    base = pf_dir or palock.pf_dir()
    booted_path = os.path.join(base, 'state', 'booted.json')
    if not os.path.exists(booted_path):
        return {}
    try:
        data = json.load(open(booted_path))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def check_boot_verified(allow_unverified: bool, pf_dir: str | None = None) -> None:
    if allow_unverified or os.environ.get('PA_KLOG_FORCE') == '1':
        return
    b = load_booted(pf_dir)
    if not b:
        return
    st = b.get('state', '')
    if st and st not in ('verified', 'verified-rebooted'):
        raise SystemExit(
            f"klog: refusing /dev/pmem read while boot state is {st!r} (probing wrong PA can reset the phone; "
            f"run `pa27 snap` first or pass --allow-unverified)"
        )


def count_klog_events(text: bytes | str) -> dict[str, int]:
    """Count panic/CRASH/watchdog lines while keeping benign ReportCrashService spawn lines separate."""
    s = text.decode('utf-8', errors='replace') if isinstance(text, bytes) else text
    lines = s.splitlines()
    panics = 0
    crashes = 0
    report_crash_spawns = 0
    watchdogs = 0
    for line in lines:
        has_panic = 'panic(' in line
        has_crash = 'CRASH' in line
        if 'ReportCrashService' in line and not has_panic and not has_crash:
            report_crash_spawns += 1
            continue
        if has_panic:
            panics += 1
        if has_crash:
            crashes += 1
        if 'watchdog' in line.lower():
            watchdogs += 1
    return {
        'lines': len(lines),
        'panic': panics,
        'crash': crashes,
        'report_crash_spawns': report_crash_spawns,
        'watchdog': watchdogs,
    }


def format_klog_header(
    text: bytes | str,
    pa: int | str,
    out_path: str,
    total_bytes: int | None = None,
    booted: dict | None = None,
) -> str:
    ev = count_klog_events(text)
    pa_str = hex(pa) if isinstance(pa, int) else str(pa)
    b = load_booted() if booted is None else booted
    img = (b.get('image') or b.get('requested') or '').strip() if isinstance(b, dict) else ''
    u = (b.get('uuid') or '').strip()[:8] if isinstance(b, dict) else ''
    if img and u:
        boot_tag = f' [boot {img}/{u}]'
    elif img:
        boot_tag = f' [boot {img}]'
    elif u:
        boot_tag = f' [boot {u}]'
    else:
        boot_tag = ''
    bytes_s = f' ({total_bytes} B)' if total_bytes is not None else ''
    return (
        f"klog PA {pa_str}{boot_tag}: {ev['lines']} lines{bytes_s}, "
        f"panic {ev['panic']}, CRASH {ev['crash']} "
        f"(ReportCrashService spawns {ev['report_crash_spawns']}), "
        f"watchdog {ev['watchdog']} -> {out_path}"
    )


def _ssh_host(host: str) -> str:
    if host:
        return host
    env_h = os.environ.get('PA_HOST', '').strip()
    if env_h:
        return env_h
    return '192.168.7.2'


def _rd_ssh_pmem_dump(pa: int, n: int, host: str) -> bytes:
    key = os.path.expanduser('~/.ssh/redfin-claude')
    cmd = [
        'ssh', '-i', key,
        '-o', 'StrictHostKeyChecking=no',
        '-o', 'UserKnownHostsFile=/dev/null',
        '-o', 'ConnectTimeout=10',
        '-o', 'ServerAliveInterval=5',
        '-o', 'ServerAliveCountMax=3',
        '-o', 'TCPKeepAlive=yes',
        '-o', 'LogLevel=ERROR',
        '-o', 'BatchMode=yes',
        f'root@{host}',
        f'/var/local/bin/pmem-dump {hex(pa)} {n}',
    ]
    r = subprocess.run(cmd, check=True, timeout=30 + n // 50000, capture_output=True)
    return r.stdout


def rd(pa: int, n: int, tmp_bin: str, host: str = '') -> bytes:
    ssh_h = _ssh_host(host)
    has_flame_files = os.path.exists('tools/flame-files.py')
    for k in range(3):
        try:
            d = _rd_ssh_pmem_dump(pa, n, ssh_h)
            if len(d) == n:
                return d
            print('klog: pmem-dump 0x%x+%d short read (%d B), try %d' % (pa, n, len(d), k + 1), file=sys.stderr)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError) as e:
            if has_flame_files:
                try:
                    subprocess.run(
                        ['python3', '-I', 'tools/flame-files.py', 'read', '/dev/pmem', hex(pa), str(n), tmp_bin],
                        check=True,
                        timeout=30 + n // 50000,
                        stdout=subprocess.DEVNULL,
                    )
                    d = open(tmp_bin, 'rb').read()
                    if len(d) == n:
                        return d
                except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError):
                    pass
            print('klog: read 0x%x+%d failed (%s), try %d' % (pa, n, type(e).__name__, k + 1), file=sys.stderr)
        time.sleep(1 + k)
    raise SystemExit('klog: /dev/pmem read 0x%x+%d failed 3 times' % (pa, n))


def ring(total_pa: int, off: int, n: int, tmp_bin: str, host: str = '') -> bytes:
    out = b''
    while n > 0:
        m = min(n, PIECE)
        out += rd(total_pa + 8 + off, m, tmp_bin, host=host)
        off += m
        n -= m
    return out


def atomic_write(path: str, data: bytes) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = f'{path}.tmp.{os.getpid()}'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def main() -> None:
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument('pa', nargs='?', default='0x101d02710')
    ap.add_argument('--out', default='')
    ap.add_argument('--host', default='')
    ap.add_argument('--also-default', action='store_true')
    ap.add_argument('--allow-unverified', action='store_true')
    a = ap.parse_args()

    total_pa = int(a.pa, 0)
    out_path = a.out or DEFAULT_OUT
    check_boot_verified(a.allow_unverified)

    tmp_bin = f'/tmp/klog-{os.getpid()}.bin'
    try:
        with palock.acquire('pmem', need_pmem=True, label=f'klog {hex(total_pa)}'):
            total = struct.unpack('<Q', rd(total_pa, 8, tmp_bin, host=a.host))[0]
            if total <= SIZE:
                text = ring(total_pa, 0, total, tmp_bin, host=a.host)
            else:
                pos = total % SIZE
                text = ring(total_pa, pos, SIZE - pos, tmp_bin, host=a.host) + ring(total_pa, 0, pos, tmp_bin, host=a.host)
    finally:
        try:
            os.unlink(tmp_bin)
        except OSError:
            pass

    atomic_write(out_path, text)
    if a.also_default and os.path.abspath(out_path) != os.path.abspath(DEFAULT_OUT):
        atomic_write(DEFAULT_OUT, text)
    print(format_klog_header(text, total_pa, out_path, total_bytes=total))


if __name__ == '__main__':
    main()
