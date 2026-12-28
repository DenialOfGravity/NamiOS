"""Tests for `ios27-installer report` (SYS-36). Every log and every private value in here is made up."""

from __future__ import annotations

import struct
import subprocess
import zlib
from pathlib import Path

import pytest

from installer import InstallerError
from installer import report as R
from installer.cli import main

SHIM = """NamiOS shim v3 (FDT), entered at 8123 ms
boot: dtb a0000000 magic edfe0dd0 initrd a1000000-a4000000 shim 80080000
fdt: model="Example Phone" compat="example,phone"
fdt: mdp=ae00000 spmi=c440000 ufs=1d84000 wdt=17c10000 imem=146bf65c pshold=c264000 gicd=17a00000
ufs: userdata first=27d000 blocks=1b4697b scratch=1dc3bba+40
display: ready (sde) fb=a0000000 1080x2340 stride=4320 at 8200 ms
--- saved (before loading) at 8300 ms
"""
SHIM_JUMP = SHIM + """loader: boot_args 101234000 top 102c00000
--- saved (jumping to xnu) at 9456 ms
"""
KERNEL = [
    "Darwin Kernel Version 25.5.0: Sun Dec 27 18:38:34 UTC 2026; somebuilder:xnu-12377.121.6",
    'NAMI BOARD: example (Example Phone/sm9999) source=adt fdt=1000 B @0x1 (abl 0x2) model="Example Phone" [adt=1 fdt=0 fdt_resolved=1 diff=0]',
    "SWEET SHIM: entered at 8123 ms, started XNU at 9457 ms (1334 ms), log 700 bytes (kern.sweet_shimlog)",
    "NAMI IOS: image for iOS build 24C69, 21 sites, kernel uuid 11111111-2222-3333-4444-555555555555",
    "NAMI KEXT: loaded QcomSoC@1.0.0 (abi=1 text=0xfffffe00086dc000+0x4000 ro=0x4000 rw=0x5c000)",
    "NAMI KEXT: rejected NamiFoo@1.0.0 (abi=2 meta_abi=2 want=1 reason=abi)",
    "SWEET: starting device-tree platform expert (board=example source=adt)",
    "SWEET CPU: 8 CPU(s) running",
    "SWEET: platform expert registered",
    "NAMI STARTUP: running 3 entries",
    "NAMI STARTUP: [10] pmu",
    "SWEET WLAN: wmi: READY (02:aa:bb:cc:dd:ee)",
    "NAMI STARTUP: [40] gpu",
    "SWEET GPU: gmu firmware not found",
]
KERNEL_IOS = KERNEL + [
    "NAMI STARTUP: done (3 entries)",
    "BSD root: ufsroot0, major 1, minor 0",
    "load_init_program: attempting to load /sbin/launchd",
    "com.apple.xpc.launchd|2026-12-27 21:08:51.2 <Notice>: hello",
    "SecretDiary[501] triggered unnest of range 0x1f6000000->0x1fa000000",
    "EXIT SecretDiary[501] status 1",
    "SMP backboardd[65] slide 0x17c64000 mh 0x102f64000",
    "apple80211: wifid gets 1 (SSID), value MyHomeNetwork",
    "SWEET FRAME tx len 1405 dst 02:aa:bb:cc:dd:ee src 02:aa:bb:cc:dd:ef type 0800 45 00 40 00",
    "SWEET LOC: fix 51.123456, -1.234567",
]
PANIC = [
    "SWEET PANIC: Kernel data abort. at pc 0xfffffff009530fa4, lr 0xfffffff009530f8c (saved state: 0xfffffe6189e9b7a0)",
    "\t  x0:  0x0000000000000000 x1:  0x0000000000000000",
    "Panicked task 0xfffffe1b0c: 3221 pages, 14 threads: pid 501: SecretDiary",
    "SecretDiary said something private",
]


def klog(lines: list[str], start: float = 9.5) -> str:
    return "".join(f"[{start + i / 100:8.3f}] {ln}\n" for i, ln in enumerate(lines))


def tail(shim: str = "", ring: str = "", crash: str = "", rescue: str = "", wrap: int = 0) -> bytes:
    """The last blocks of a partition, as shim/ufs.h and core/nami_blkdev.h lay them out."""
    def pad(b: bytes, blocks: int) -> bytes:
        assert len(b) <= blocks * R.BLOCK
        return b.ljust(blocks * R.BLOCK, b"\0")

    out = b""
    raw = rescue.encode()
    out += pad(struct.pack("<8sQI", b"SWEETRSC", len(raw), len(raw)).ljust(R.BLOCK, b"\0") + raw if raw else b"", R.RESCUE_BLOCKS)
    raw = crash.encode()
    record = struct.pack("<8sIIIIQ32s40s", b"SWEETCR1", 1, len(raw), zlib.crc32(raw), 7, 0, b"panic", b"x").ljust(R.BLOCK, b"\0") + raw
    out += pad(shim.encode(), R.SHIM_BLOCKS - R.CRASH_BLOCKS) + pad(record if raw else b"", R.CRASH_BLOCKS)
    raw = ring.encode()
    if wrap:
        raw = b"z" * wrap + raw
    total = len(raw)
    if total > R.RING_BYTES:
        cut, body = total % R.RING_BYTES, raw[-R.RING_BYTES :]
        raw = body[-cut:] + body[:-cut]
    header = struct.pack("<8sIIQQ", b"SWEETLOG", 1, R.RING_BYTES, total, 3) if total else b""
    return out + pad(header, 1) + pad(raw, R.RING_BLOCKS - 1)


def report(tmp_path: Path, data: bytes | str, **kw) -> tuple[dict, str]:
    src = tmp_path / "userdata"
    src.write_bytes(data if isinstance(data, bytes) else data.encode())
    res = R.make_report(from_paths=[src], out=tmp_path / "r.md", log=lambda _s: None, **kw)
    return res, (tmp_path / "r.md").read_text()


def test_tail_layout_and_wrapped_ring():
    data = tail(SHIM_JUMP, klog(KERNEL), klog(PANIC), klog(["Darwin Kernel Version 1"]))
    assert len(data) == R.TAIL_BLOCKS * R.BLOCK
    logs = R.parse_tail(data, "p")
    assert [lg.kind for lg in logs] == ["shim", "kernel", "panic", "rescue"]
    assert logs[0].text == SHIM_JUMP and logs[1].text == klog(KERNEL) and logs[2].text == klog(PANIC)
    wrapped = R.parse_tail(tail(ring=klog(KERNEL), wrap=R.RING_BYTES), "p")[0].text
    assert wrapped.endswith(klog(KERNEL)) and len(wrapped) == R.RING_BYTES
    # only the ring, as tools/agent/crashdump.py saves it, and a partition that never had NamiOS on it
    assert [lg.kind for lg in R.parse_tail(data[-R.RING_BLOCKS * R.BLOCK :], "p")] == ["kernel"]
    assert R.parse_tail(b"\xff" * len(data), "p") == [] and R.parse_tail(b"short", "p") == []


def test_crash_while_a_driver_starts(tmp_path):
    ring = klog(KERNEL[:-1])
    crash = klog(KERNEL + PANIC)      # one line and the crash itself had not reached the ring yet
    res, text = report(tmp_path, tail(SHIM_JUMP, ring, crash))
    assert res["verdict"] == "The kernel crashed while starting the driver 'gpu'." and res["crashed"]
    assert "Kernel data abort" in text and "gmu firmware not found" in text
    assert "rejected NamiFoo@1.0.0" in text and "iOS build of the image: 24C69" in text
    assert "11111111-2222-3333-4444-555555555555" in text
    assert "| All hardware drivers were started | **no** |" in text


def test_driver_hang_and_success(tmp_path):
    res, _ = report(tmp_path, tail(SHIM_JUMP, klog(KERNEL)))
    assert res["verdict"] == "The log ends while the driver 'gpu' was starting." and not res["crashed"]
    res, _ = report(tmp_path, tail(SHIM_JUMP, klog(KERNEL_IOS)))
    assert res["verdict"].endswith("Last step reached: iOS opened the screen.")
    res, _ = report(tmp_path, tail(SHIM_JUMP, klog(KERNEL_IOS + ["SWEET SCANOUT: 5s: frames 67 flips 67"])))
    assert res["verdict"].startswith("This boot worked")


def test_an_older_kernel_log_is_not_passed_off_as_this_boot(tmp_path):
    old = klog([ln.replace("8123", "7001") for ln in KERNEL_IOS + PANIC])
    res, text = report(tmp_path, tail(SHIM_JUMP, old))
    assert "never reached the phone's storage" in res["verdict"] and not res["crashed"]
    assert "from an earlier boot, so it was not used" in text and "Kernel data abort" not in text
    # booted once more, as the report advises: that run's shim has saved the failed attempt's log from RAM
    second = SHIM_JUMP.replace("8123", "7555") + "ramlog: rescued 1600 bytes of 1600 from the previous kernel (uncached mirror)\n"
    res, text = report(tmp_path, tail(second, old, rescue=klog(KERNEL)))
    assert res["verdict"] == "The log ends while the driver 'gpu' was starting."
    assert "from the attempt before the last one" in text


@pytest.mark.parametrize("shim, verdict", [
    (SHIM + "loader: no SWEETXNU payload\n", "The boot shim did not start the kernel: no SWEETXNU payload."),
    (SHIM + "\n*** EXCEPTION slot 4 esr 96000046 elr 80081234\n", "The boot shim itself crashed, before the kernel."),
    (SHIM, "The boot shim stopped before it started the kernel. Last step: The shim read the phone's hardware description."),
])
def test_shim_failures(tmp_path, shim, verdict):
    assert report(tmp_path, tail(shim))[0]["verdict"] == verdict


def test_a_phone_with_another_clock(tmp_path):
    # Legacy pre-SYS-57 kernel always counted 19200 ticks/ms while shim used real cntfrq
    shim = SHIM_JUMP.replace("boot: dtb", "cpu: sctlr 30d00800 ctr 84448004 cntfrq 38400000 vbar 80080800\nboot: dtb")
    ring = klog([ln.replace("8123 ms", "16246 ms").replace("9457 ms", "18913 ms") for ln in KERNEL])
    assert "'gpu' was starting" in report(tmp_path, tail(shim, ring))[0]["verdict"]


def test_a_phone_with_another_clock_post_sys57_real_ms(tmp_path):
    # Post-SYS-57: both shim and nami_shimlog.c divide cntpct by dec_clock_rate_hz / 1000 (1:1 real ms)
    shim = SHIM_JUMP.replace("boot: dtb", "cpu: sctlr 30d00800 ctr 84448004 cntfrq 62500000 vbar 80080800\nboot: dtb")
    assert "'gpu' was starting" in report(tmp_path, tail(shim, klog(KERNEL)))[0]["verdict"]
    # Unrelated earlier boot on same non-19.2 MHz clock is still rejected
    old = klog([ln.replace("8123", "5001") for ln in KERNEL])
    assert "never reached the phone's storage" in report(tmp_path, tail(shim, old))[0]["verdict"]


def test_uncached_fdt_scan_delay_still_matches_the_same_boot(tmp_path):
    # shim_main saves ticks_enter before scanning a large uncached FDT (~300 ms) and prints ms_now() afterwards
    shim = SHIM_JUMP.replace("entered at 8123 ms", "entered at 8421 ms")
    res, _ = report(tmp_path, tail(shim, crash=klog(KERNEL + PANIC)))
    assert res["verdict"] == "The kernel crashed while starting the driver 'gpu'." and res["crashed"]


def test_serial_console_and_netlog(tmp_path):
    res, text = report(tmp_path, "noise\n" + SHIM_JUMP + klog(KERNEL))
    assert "'gpu' was starting" in res["verdict"] and "## Boot shim log" in text
    netlog = "".join(f"2026-12-27 21:09:07.{i:03} {ln}\n" for i, ln in enumerate(klog(KERNEL + PANIC).splitlines()))
    res, _ = report(tmp_path, netlog)
    assert res["verdict"] == "The kernel crashed while starting the driver 'gpu'."
    res, _ = report(tmp_path, "nothing of ours")
    assert res["verdict"] == "No log of a NamiOS boot was found."


PRIVATE = ("SecretDiary", "MyHomeNetwork", "02:aa:bb", "51.123456", "somebuilder", "something private")


def test_private_data_is_left_out(tmp_path):
    for data in (tail(SHIM_JUMP, klog(KERNEL_IOS + PANIC)),             # normal
                 klog(KERNEL_IOS + PANIC),                              # no shim log
                 klog(KERNEL_IOS[-9:] + PANIC)):                        # no start: iOS already runs in the first line
        _, text = report(tmp_path, data)
        assert "Kernel data abort" in text
        assert [p for p in PRIVATE if p in text] == []


@pytest.mark.parametrize("line, secret", [
    ("androidboot.serialno=0A1B2C3D4E5F6G x", "0A1B2C3D4E5F6G"),
    ("Serial number: ZZ99XX88", "ZZ99XX88"),
    ("imei 1: 356938035643809", "356938035643809"),
    ("iccid=12345678901234567890", "12345678901234567890"),
    ("call from +447700900123", "447700900123"),
    ("bssid 02aabbccddee", "02aabbccddee"),
    ("peer 02-AA-BB-CC-DD-EE up", "02-AA-BB-CC-DD-EE"),
    ("gateway 10.34.40.234 ok", "10.34.40.234"),
    ("addr fe80::1c2b:3aff:fe4d:5e6f", "5e6f"),
    ("addr 2001:db8:1:2:3:4:5:6", "db8"),
    ("account jane.doe@example.co.uk", "jane"),
    ("at 51.123456, -1.234567 now", "51.12"),
    ('ssid="My Home"', "Home"),
    ("/home/jane/x /Users/jane/y C:\\Users\\jane\\z", "jane"),
    ("volume 0A0B0C0D-1111-2222-3333-444455556666", "0A0B0C0D"),
    ("data 45 00 40 00 05 5b 00 00 40 06", "05 5b"),
    ("phone FAKESERIAL1 on fakehost", "FAKESERIAL1"),
    ("phone FAKESERIAL1 on fakehost", "fakehost"),
])
def test_redactor_removes(line, secret):
    out = R.Redactor({"FAKESERIAL1", "fakehost"})(line)
    assert secret not in out and "[" in out


@pytest.mark.parametrize("line", [
    "NAMI KEXT: loaded NamiAMFI@1.0.0 (abi=1)",
    "[  29.216] boot serial=1 debug=12",
    "SWEET GPU: opp 4 levels [275@64 400@128 500@192 625@256] MHz",
    "SWEET GOV: gold 652:1231 940:186 1094:1730 1478:31 1728:1657 ms",
    "x4:  0x00000000000dfb3b x5:  0x0000000000000033",
    "zone_init: map VM 0xfffffe100011c000:0xfffffe14ccde8000 (19G, 19G usable)",
    "IOServicePH::systemPowerChange to 0x30",
    "Kernel UUID: 0A0B0C0D-1111-2222-3333-444455556666",
])
def test_redactor_keeps_what_explains_a_boot(line):
    assert R.Redactor({"FAKESERIAL1"})(line) == line


def fake_phone(monkeypatch, mode: str, data: bytes = b""):
    monkeypatch.setattr("installer.device.find_executable", lambda names: f"/mock/{names[0]}")
    monkeypatch.setattr("installer.report.shutil.which", lambda name: None)
    seen: list[str] = []
    state = {"mode": mode}

    def run(cmd, timeout=30):
        j = " ".join(cmd)
        seen.append(j)
        out, err = b"", b""
        if j.endswith("devices -l") and state["mode"] in ("recovery", "device"):
            out = f"List\nFAKESERIAL1 {state['mode']} product:x\n".encode()
        elif j.endswith("fastboot devices") and state["mode"] == "fastboot":
            out = b"FAKESERIAL1\tfastboot\n"
        elif j.endswith("getvar product"):
            err = b"product: redfin\n"
        elif j.endswith("getvar unlocked"):
            err = b"unlocked: yes\n"
        elif j.endswith("getvar all"):
            err = b"(bootloader) product:redfin\n(bootloader) serialno:FAKESERIAL1\n(bootloader) hw-revision:PVT1.0\n"
        elif " boot " in j:
            state["mode"] = "recovery"
        elif "ro.product.device" in j:
            out = b"redfin\n"
        elif "device-tree/model" in j:
            out = b"Example Phone FAKESERIAL1\0"
        elif "blockdev" in j and "userdata" in j:
            out = b"%d\n" % (1000 * 1024 * 1024)
        elif "dd if=" in j:
            assert f"skip={1000 * 256 - R.TAIL_BLOCKS} count={R.TAIL_BLOCKS}" in j
            out = data
        return subprocess.CompletedProcess(cmd, 0, out, err)

    return run, seen


def test_phone_in_fastboot_goes_through_a_recovery_and_is_only_read(tmp_path, monkeypatch):
    run, seen = fake_phone(monkeypatch, "fastboot", tail(SHIM_JUMP, klog(KERNEL)))
    with pytest.raises(InstallerError, match="--recovery"):
        R.make_report(runner=run, out=tmp_path / "x.md", log=lambda _s: None)
    img = tmp_path / "twrp.img"
    img.write_bytes(b"ANDROID!" + b"\0" * 64)
    res = R.make_report(recovery=img, runner=run, out=tmp_path / "x.md", log=lambda _s: None, wait_s=5)
    text = (tmp_path / "x.md").read_text()
    assert "'gpu' was starting" in res["verdict"] and "FAKESERIAL1" not in text and "PVT1.0" in text
    assert "- Phone codename: redfin" in text
    assert not [c for c in seen if any(w in c for w in (" flash", " erase", "of=", "reboot", " push", " rm "))]


def test_rooted_android_and_no_phone(tmp_path, monkeypatch):
    run, seen = fake_phone(monkeypatch, "device", tail(SHIM_JUMP, klog(KERNEL)))
    R.make_report(runner=run, out=tmp_path / "x.md", log=lambda _s: None)
    assert any("su -c 'dd if=" in c for c in seen)
    run, _ = fake_phone(monkeypatch, "none")
    with pytest.raises(InstallerError, match="No phone answered"):
        R.make_report(runner=run, out=tmp_path / "x.md", log=lambda _s: None)


def test_running_namios_over_ssh(tmp_path, monkeypatch):
    monkeypatch.setattr("installer.device.find_executable", lambda names: None)
    monkeypatch.setattr("installer.report.shutil.which", lambda name: "/mock/ssh")
    blocks = 40 * 256 * 1024

    def run(cmd, timeout=30):
        script = cmd[-1]
        if "namictl get" in script:
            values = {"kern.version": KERNEL[0], "kern.osversion": "24C69", "nami.debug.shimlog": SHIM_JUMP,
                      "nami.storage.info": f"ready=1 backend=ufs part=userdata bs=4096 sec=512 first=0x1 nblocks={blocks}"}
            out = "".join(f"@@ {n}\n{values.get(n, '')}\n" for n in R.SYSCTLS).encode()
        else:
            assert "toybox dd" not in script
            assert "dev=/dev/rnamiroot0; [ -e \"$dev\" ] || dev=/dev/rufsroot0;" in script
            assert f'dd if="$dev" bs={R.BLOCK} skip={blocks - R.RING_BLOCKS} ' in script
            out = tail(ring=klog(KERNEL_IOS))[-R.RING_BLOCKS * R.BLOCK :]
        return subprocess.CompletedProcess(cmd, 0, out, b"")

    res = R.make_report(runner=run, out=tmp_path / "x.md", log=lambda _s: None)
    assert res["running"] and res["verdict"] == "NamiOS is running. It got as far as: iOS opened the screen."
    assert "iOS build running: 24C69" in (tmp_path / "x.md").read_text()


def test_cli(tmp_path, capsys):
    src = tmp_path / "log.txt"
    src.write_text(SHIM_JUMP + klog(KERNEL))
    out = tmp_path / "out.md"
    assert main(["report", "--from", str(src), "--out", str(out), "--screen", "black, mail me@example.org"]) == 0
    assert str(out) in capsys.readouterr().out
    assert "> black, mail [email]" in out.read_text()
    assert main(["report", "--from", str(tmp_path / "missing")]) == 1
