"""Safe USB operations on a phone NamiOS knows: probe, read-only pull, and flash.

Hard safety guardrails:
  - Checks that the connected phone is the one asked for before any write or pull.
  - NEVER touches firmware partitions (abl, xbl, tz, modem, vendor, persist, bootloader, etc.), whatever a device pack says.
  - NEVER locks the bootloader.
  - Writes ONLY to boot, userdata and ios27, and to init_boot or vendor_boot on a v4 phone whose device pack keeps NamiOS there.
  - Supports dry_run=True and injectable CommandRunner for deterministic host testing.
"""

from __future__ import annotations

import gzip
import hashlib
import io
import json
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import InstallerError, phone
from .bootimg import dtb_in, partition_of
from .catalog import ACTIVE_DEVICE, DeviceProfile, add_device_pack, find_executable, known_codename, list_device_profiles, load_device_profile
from .extract import DTB_NAME
from .firmware import UNIQUE_DIR, FileRule
from .native import NO_WINDOW
from .tools import run_tool

LogFn = Callable[[str], None]
RunnerFn = Callable[[list[str], int], subprocess.CompletedProcess[bytes]]

Device = DeviceProfile | str | None                    # a phone's profile, its codename, or the default phone

ROOTFS_PARTITIONS = ("userdata", "ios27")
FORBIDDEN_PARTITION_RE = re.compile(
    r"^(?:abl|xbl|tz|hyp|aop|devcfg|keymaster|modem|bluetooth|dsp|vendor|system|product|"
    r"dtbo|vbmeta|bootloader|radio|persist|modemst[12]|fsg|fsc|frp|misc|metadata|super)(?:_[ab])?$",
    re.I,
)


def _default_runner(cmd: list[str], timeout: int = 30) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, capture_output=True, timeout=timeout, **NO_WINDOW)


def _winpath_if_exe(exe: str, path: Path) -> str:
    """Convert WSL Linux paths to Windows paths when calling Windows adb.exe / fastboot.exe."""
    if exe.lower().endswith(".exe") and shutil.which("wslpath"):
        r = subprocess.run(["wslpath", "-w", str(path)], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return str(path)


def profile(device: Device) -> DeviceProfile:
    if isinstance(device, DeviceProfile):
        return device
    try:
        return load_device_profile(device.strip()) if device else ACTIVE_DEVICE
    except FileNotFoundError as exc:
        raise InstallerError(f"NamiOS does not support the phone '{device}'.") from exc


def validate_write_partition(partition: str, device: Device = None) -> None:
    """Refuse everything but the few partitions NamiOS uses on this phone, and firmware partitions always."""
    allowed = profile(device).write_partitions
    if FORBIDDEN_PARTITION_RE.match(partition) or partition not in allowed:
        raise InstallerError(f"SAFETY REFUSAL: writing to partition '{partition}' is forbidden. Allowed partitions: {sorted(allowed)}.")


def _validate_rootfs_partition(partition: str, device: Device) -> None:
    validate_write_partition(partition, device)
    if partition not in ROOTFS_PARTITIONS:
        raise InstallerError(f"SAFETY REFUSAL: iOS goes to one of {', '.join(ROOTFS_PARTITIONS)}, not to '{partition}'.")


NO_USB_RIGHTS = ("The phone is connected, but this user may not use it. Install your system's Android USB rules "
                 "(Debian and Ubuntu: sudo apt install android-sdk-platform-tools-common), then connect the phone again.")


@dataclass
class DeviceStatus:
    connected: bool = False
    mode: str = "none"  # "none" | "android" | "twrp" | "fastboot"
    serial: str = ""
    product: str = ""
    target_device: str = ACTIVE_DEVICE.codename
    matches_device: bool = False
    unlocked: bool | None = None
    slot: str = ""
    partitions: dict[str, int] = field(default_factory=dict)  # partition_name -> size_bytes
    adb_path: str | None = None
    fastboot_path: str | None = None
    note: str = ""
    hint: str = ""      # why a connected phone may not show up

    def to_dict(self) -> dict[str, Any]:
        return {
            "connected": self.connected,
            "mode": self.mode,
            "serial": self.serial,
            "product": self.product,
            "target_device": self.target_device,
            "matches_device": self.matches_device,
            "unlocked": self.unlocked,
            "slot": self.slot,
            "partitions": self.partitions,
            "adb_available": self.adb_path is not None,
            "fastboot_available": self.fastboot_path is not None,
            "note": self.note,
            "hint": self.hint,
        }


def probe_device(runner: RunnerFn = _default_runner, expected_device: Device = None) -> DeviceStatus:
    """Inspect connected USB devices over adb and fastboot (strictly read-only).

    In WSL the phone is visible to the Windows tools, or to the Linux ones once usbipd has attached it, and both sets can
    be installed: ask the Linux tools first, then the Windows ones.
    """
    want = _codename(expected_device)
    found: DeviceStatus | None = None
    asked: set[tuple[str | None, str | None]] = set()
    for adb_names, fb_names in ((("adb", "adb.exe"), ("fastboot", "fastboot.exe")), (("adb.exe",), ("fastboot.exe",))):
        tools = (find_executable(adb_names), find_executable(fb_names))
        if tools in asked or (asked and tools == (None, None)):
            continue
        asked.add(tools)
        st = _probe_with(*tools, runner, expected_device=want)
        if st.connected:
            return st
        if found is None or (st.hint and not found.hint):
            found = st
    assert found is not None
    return found


def _codename(device: Device) -> str:
    return device.codename if isinstance(device, DeviceProfile) else (device or ACTIVE_DEVICE.codename).strip()


def _probe_with(adb: str | None, fb: str | None, runner: RunnerFn, expected_device: str) -> DeviceStatus:
    """What one adb and one fastboot see."""
    want = expected_device
    st = DeviceStatus(adb_path=adb, fastboot_path=fb, target_device=want)

    # 1. Check ADB (Android or TWRP recovery)
    if adb:
        try:
            r = runner([adb, "devices", "-l"], 10)
            if r.returncode == 0:
                text = r.stdout.decode("utf-8", errors="replace")
                for line in text.splitlines()[1:]:
                    parts = line.strip().split()
                    if len(parts) < 2:
                        continue
                    serial, state = parts[0], parts[1]
                    if state == "unauthorized":
                        st.hint = "Allow USB debugging on the phone's screen."
                    elif state == "no":     # "no permissions (...)"
                        st.hint = NO_USB_RIGHTS
                    if state not in ("device", "recovery"):
                        continue
                    st.connected = True
                    st.serial = serial
                    st.mode = "twrp" if state == "recovery" else "android"
                    # Read device codename & slot
                    pr = runner(
                        [
                            adb,
                            "-s",
                            serial,
                            "shell",
                            "getprop ro.product.device; getprop ro.build.product; getprop ro.boot.slot_suffix",
                        ],
                        10,
                    )
                    lines = [ln.strip() for ln in pr.stdout.decode(errors="replace").splitlines()]
                    dev = next((x for x in lines[:2] if x), "")
                    st.product = dev = known_codename(dev)
                    st.matches_device = dev == want
                    if len(lines) >= 3 and lines[2] in ("_a", "_b"):
                        st.slot = lines[2]

                    # In TWRP, query available userdata & ios27 partition sizes (read-only)
                    if st.mode == "twrp":
                        sz_r = runner(
                            [
                                adb,
                                "-s",
                                serial,
                                "shell",
                                "for p in userdata ios27; do d=/dev/block/by-name/$p; "
                                "[ -e $d ] && echo $p $(blockdev --getsize64 $(readlink -f $d)); done",
                            ],
                            10,
                        )
                        for ln in sz_r.stdout.decode(errors="replace").splitlines():
                            ps = ln.strip().split()
                            if len(ps) == 2 and ps[1].isdigit():
                                st.partitions[ps[0]] = int(ps[1])
                    st.note = (
                        f"Device '{want}' connected in {'TWRP recovery' if st.mode == 'twrp' else 'Android ADB'}"
                        if st.matches_device
                        else f"Connected device '{st.product or 'unknown'}' does not match target '{want}'"
                    )
                    return st
        except Exception as e:
            st.note = f"adb probe error: {e}"

    # 2. Check Fastboot
    if fb:
        try:
            r = runner([fb, "devices"], 10)
            if r.returncode == 0:
                for line in r.stdout.decode("utf-8", errors="replace").splitlines():
                    parts = line.strip().split()
                    if parts[1:2] == ["no"]:
                        st.hint = NO_USB_RIGHTS
                    if len(parts) >= 2 and parts[1] == "fastboot":
                        st.connected = True
                        st.mode = "fastboot"
                        st.serial = parts[0]
                        for var in ("product", "unlocked", "current-slot"):
                            vr = runner([fb, "-s", st.serial, "getvar", var], 10)
                            out = (vr.stderr + vr.stdout).decode("utf-8", errors="replace")
                            m = re.search(rf"^{re.escape(var)}:\s*(.+)$", out, re.M)
                            if not m:
                                continue
                            val = m.group(1).strip()
                            if var == "product":
                                st.product = val = known_codename(val)
                                st.matches_device = val == want
                            elif var == "unlocked":
                                st.unlocked = val.lower() == "yes"
                            elif var == "current-slot":
                                st.slot = f"_{val.lstrip('_')}" if val else ""
                        st.note = (
                            f"Device '{want}' in Fastboot (slot {st.slot or '?'}, unlocked={'yes' if st.unlocked else 'NO'})"
                            if st.matches_device
                            else f"Fastboot device '{st.product or 'unknown'}' does not match target '{want}'"
                        )
                        return st
        except Exception as e:
            st.note = f"fastboot probe error: {e}"

    if not st.hint and sys.platform == "win32":
        st.hint = ("If it is connected, Windows may be missing the driver for it: install Google's USB driver "
                   "(developer.android.com/studio/run/win-usb), then connect the phone again.")
    if not st.note:
        st.note = f"No '{want}' device detected over USB (connect in Android USB Debugging, TWRP, or Fastboot)."
    return st


def restart_to_fastboot(want: str, log: LogFn = print, runner: RunnerFn = _default_runner, wait_s: float = 90) -> DeviceStatus:
    """Bring the phone into fastboot mode from TWRP, Android or iOS, and wait for it."""
    st = probe_device(runner=runner, expected_device=want)
    if st.connected and not st.matches_device:
        raise InstallerError(f"Expected '{want}', but the connected phone is '{st.product or 'unknown'}'.")
    if st.mode == "fastboot":
        return st
    if st.mode in ("twrp", "android"):
        assert st.adb_path
        log("Rebooting the phone to fastboot...")
        r = runner([st.adb_path, "-s", st.serial, "reboot", "bootloader"], 30)
        if r.returncode != 0:
            raise InstallerError(f"Rebooting to fastboot failed: {(r.stderr + r.stdout).decode(errors='replace').strip()}")
    elif runner is _default_runner and phone.ask().state != "none" and phone.restart():      # never from a test
        log("Rebooting iOS to fastboot...")
    else:
        raise InstallerError(f"Connect '{want}' in fastboot mode or TWRP.")
    until = time.monotonic() + wait_s
    while st.mode != "fastboot":
        if time.monotonic() > until:
            raise InstallerError("The phone did not appear in fastboot. Check the cable. " + st.hint)
        time.sleep(1)
        st = probe_device(runner=runner, expected_device=want)
    if not st.matches_device:
        raise InstallerError(f"Expected '{want}', but the connected phone is '{st.product or 'unknown'}'.")
    return st


def _fastboot_for_boot(want: str, log: LogFn, runner: RunnerFn) -> str:
    """The fastboot that sees the phone, once it can start an image from memory."""
    st = restart_to_fastboot(want, log, runner)
    if st.unlocked is False:
        raise InstallerError(f"The bootloader of '{want}' is locked. Unlock it first.")
    assert st.fastboot_path
    return st.fastboot_path


def boot_checksum(st: DeviceStatus, runner: RunnerFn = _default_runner) -> str:
    """SHA-256 of the image NamiOS starts from in the slot the phone uses, read in TWRP; "" if it cannot be had."""
    if st.mode != "twrp" or st.slot not in ("_a", "_b", "") or not st.adb_path:
        return ""
    try:
        prof = profile(st.product)
        is_a_only = st.slot == "" and (
            prof.ab_backend == "none" or ("boot" in st.partitions and "boot_a" not in st.partitions)
        )
        if st.slot not in ("_a", "_b") and not is_a_only:
            return ""
        part = prof.payload_partition
        slot = _effective_slot_suffix(st, prof)
        r = runner([st.adb_path, "-s", st.serial, "shell", f"sha256sum /dev/block/by-name/{part}{slot}"], 60)
    except (InstallerError, OSError, subprocess.SubprocessError):
        return ""
    m = re.match(rb"([0-9a-f]{64})\s", r.stdout)
    return m[1].decode() if m else ""


def pack_from_phone(log: LogFn = print, runner: RunnerFn = _default_runner) -> str:
    """Make a device pack for a connected phone that has none, from its device tree. Only reads from the phone."""
    st = probe_device(runner=runner)
    if not st.connected or st.mode not in ("twrp", "android") or not st.product:
        raise InstallerError("Connect the phone in TWRP, or in Android with root.")
    if st.product in list_device_profiles():
        raise InstallerError(f"There is already a device pack for {st.product}.")
    adb = [str(st.adb_path), "-s", st.serial]

    def read(cmd: str) -> bytes:
        return runner([*adb, "exec-out", cmd if st.mode == "twrp" else f"su -c '{cmd}'"], 60).stdout

    log("Reading the device tree...")
    fdt, boot = read("cat /sys/firmware/fdt"), f"/dev/block/by-name/boot{st.slot}"
    if fdt[:4] != b"\xd0\x0d\xfe\xed":
        raise InstallerError("The phone's device tree could not be read. " + ("" if st.mode == "twrp" else "Android needs root for this. ") + "Try TWRP.")
    head, size = read(f"dd if={boot} bs=4096 count=1 2>/dev/null"), read(f"blockdev --getsize64 {boot}").strip()
    names = runner([*adb, "shell", "getprop ro.product.model; getprop ro.product.manufacturer"], 10).stdout.decode(errors="replace").splitlines()
    model, vendor = (re.sub(r"[^\w .()+,/-]", "", n).strip()[:60] for n in [*names, "", ""][:2])
    code = re.sub(r"[^a-z0-9_-]+", "-", st.product.lower()).strip("-_")
    args: list[object] = ["--codename", code, "--check-adt", *(["--vendor", vendor] if vendor else []), *(["--model", model] if model else [])]
    if head[:8] == b"ANDROID!" and (version := int.from_bytes(head[40:44], "little")) in (0, 1, 2, 3, 4):
        args += ["--header-version", version]
    if size.isdigit():
        args += ["--partition-size", int(size)]
    log(f"Creating a device pack for {model or code}...")
    with tempfile.TemporaryDirectory(prefix="nami-fdt-") as td:             # the device tree holds the phone's serial number: it does not stay
        (Path(td) / "fdt").write_bytes(fdt)
        run_tool("tools/fdt-to-device.py", [Path(td) / "fdt", "--write", Path(td) / code, *args])
        return add_device_pack(Path(td) / code)


def boot_twrp_ram(
    twrp_img: Path,
    log: LogFn = print,
    dry_run: bool = False,
    runner: RunnerFn = _default_runner,
    expected_device: Device = None,
) -> None:
    """RAM-boot TWRP over fastboot (never writes flash). A phone in Android restarts into fastboot mode for it."""
    if not twrp_img.is_file():
        raise InstallerError(f"TWRP image not found: {twrp_img}")
    if twrp_img.read_bytes()[:8] != b"ANDROID!":
        raise InstallerError(f"{twrp_img} is not a valid Android boot image (missing ANDROID! magic)")

    fb = find_executable(("fastboot", "fastboot.exe"))
    if not fb:
        raise InstallerError("fastboot is missing. Get Android platform-tools first.")

    want = _codename(expected_device)
    if not dry_run:
        fb = _fastboot_for_boot(want, log, runner)

    cmd = [fb, "boot", _winpath_if_exe(fb, twrp_img)]
    log(f"RAM-booting TWRP: {' '.join(cmd)}")
    if dry_run:
        return
    r = runner(cmd, 120)
    if r.returncode != 0:
        err = (r.stderr + r.stdout).decode("utf-8", errors="replace").strip()
        raise InstallerError(f"fastboot boot TWRP failed: {err}")
    log("TWRP RAM-boot sent! Waiting for TWRP ADB to come online...")


def pull_from_device(
    dest_dir: Path,
    log: LogFn = print,
    dry_run: bool = False,
    runner: RunnerFn = _default_runner,
    expected_device: Device = None,
) -> dict[str, Any]:
    """Read-only pull of target device firmware + per-device calibration/EFS over ADB (Android or TWRP).

    What to copy, and where to in dest_dir, comes from the phone's firmware rules (firmware.py). The folder has the
    layout the builder uses: fw/, gpufw/, hexagon/, fpc/, tz/.
    """
    adb = find_executable(("adb", "adb.exe"))
    if not adb:
        raise InstallerError("adb is missing. Get Android platform-tools first.")

    prof = profile(expected_device)
    want, rules = prof.codename, prof.firmware
    st = probe_device(runner=runner, expected_device=want)
    if not dry_run:
        if not st.connected or st.mode not in ("android", "twrp"):
            raise InstallerError(
                f"Device '{want}' must be connected in Android (ADB) or TWRP recovery to pull files (current: {st.mode})."
            )
        if not st.matches_device:
            raise InstallerError(f"Refusing to pull from mismatched device '{st.product}' (expected '{want}').")

    dest_dir = Path(dest_dir)
    if dry_run:
        log(f"[dry-run] Would pull '{want}' firmware + calibration (mode={st.mode or 'twrp'}) into {dest_dir}")
        return {"dest_dir": str(dest_dir), "device": want, "mode": st.mode or "dry-run", "dry_run": True, "pulled_groups": []}

    dest_dir.mkdir(parents=True, exist_ok=True)
    serial_args = ["-s", st.serial] if st.serial else []
    slot = _effective_slot_suffix(st, prof)

    def ash(cmd_str: str, timeout: int = 60) -> str:
        r = runner([adb, *serial_args, "shell", cmd_str], timeout)
        return r.stdout.decode("utf-8", errors="replace").replace("\r", "")

    def pull_tar(remote_cmd: str, target_dir: Path, label: str, timeout: int = 240) -> int:
        log(f"  pulling {label}...")
        r = runner([adb, *serial_args, "exec-out", remote_cmd], timeout)
        if r.returncode != 0 or not r.stdout:
            log(f"    (skipped/unavailable: {label})")
            return 0
        target_dir.mkdir(parents=True, exist_ok=True)
        count = 0
        try:
            with tarfile.open(fileobj=io.BytesIO(r.stdout), mode="r:*") as tf:
                members = [
                    m for m in tf.getmembers() if not m.name.startswith("/") and ".." not in Path(m.name).parts
                ]
                tf.extractall(target_dir, members=members)
                count = sum(1 for m in members if m.isfile())
        except tarfile.TarError:
            log(f"    (warning: unreadable tar stream for {label})")
            return 0
        log(f"    got {count} file(s)")
        return count

    def pull_rule(rule: FileRule, root: str) -> int:
        src = f"{root}/{rule.source}"
        if rule.match:                                  # the names and folders are plain ones, see firmware.py
            cmd = f"cd {src} && ls {' '.join(rule.match)} 2>/dev/null | xargs tar cf -"
        else:
            cmd = f"cd {src} && tar cf - . 2>/dev/null"
        with tempfile.TemporaryDirectory(prefix="nami-pull-", dir=dest_dir) as td:
            if not pull_tar(cmd, Path(td), rule.label):
                return 0
            return _merge_tree(Path(td), [dest_dir / to for to in rule.to], lower=rule.lower, only_missing=rule.only_missing)

    def pull_folder(root: str, name: str, to: str, label: str) -> int:
        return pull_tar(f"cd {root}/{name} && tar cf - . 2>/dev/null", dest_dir / to, label)

    pulled_groups: list[str] = []
    mounted_tmp = False
    try:
        if st.mode == "twrp":
            log(f"Mounting the phone's vendor, modem ({slot}), and persist strictly READ-ONLY in TWRP...")
            mounts = [f"mount -o ro /dev/block/mapper/vendor{slot} /tmp/i27_v 2>/dev/null || mount -o ro /vendor 2>/dev/null || true"]
            if rules.modem_partition:
                mounts.append(f"mount -t vfat -o ro /dev/block/by-name/{rules.modem_partition}{slot} /tmp/i27_m 2>/dev/null || true")
            if rules.persist_partition:
                mounts.append(f"mount -o ro /dev/block/by-name/{rules.persist_partition} /tmp/i27_p 2>/dev/null || true")
            ash("mkdir -p /tmp/i27_v /tmp/i27_m /tmp/i27_p; " + "; ".join(mounts))
            mounted_tmp = True
            roots = {"vendor": "/tmp/i27_v" if ash("ls /tmp/i27_v 2>/dev/null | head -1").strip() else "/vendor", "modem": "/tmp/i27_m"}
        else:
            roots = {"vendor": "/vendor", "modem": "/vendor/firmware_mnt"}

        for rule in rules.files:
            if pull_rule(rule, roots[rule.image]):
                pulled_groups.append(rule.id)

        # soc0 sysfs values
        soc0_out = ash("cd /sys/devices/soc0 2>/dev/null && for f in *; do [ -f \"$f\" ] && printf '%s\\t' \"$f\" && cat \"$f\" 2>/dev/null && echo ''; done") if rules.soc0 else ""
        if soc0_out.strip():
            soc0_dir = dest_dir / rules.soc0
            soc0_dir.mkdir(parents=True, exist_ok=True)
            for line in soc0_out.splitlines():
                if "\t" in line:
                    k, v = line.split("\t", 1)
                    if k and "/" not in k:
                        (soc0_dir / k).write_text(v + "\n", encoding="utf-8")
            pulled_groups.append("soc0")

        # What belongs to this one phone needs root, so TWRP: calibration, and copies of the modem's own partitions
        if st.mode == "twrp":
            for name, to in rules.persist_folders.items() if rules.persist_partition else ():
                if pull_folder("/tmp/i27_p", name, to, f"Calibration data ({name})"):
                    pulled_groups.append(f"persist_{name}")
            if prof.boot_header_version == "2":         # its boot images need the phone's own device trees
                r = runner([adb, *serial_args, "exec-out", f"cat /dev/block/by-name/boot{slot}"], 180)
                if dtb := dtb_in(r.stdout) if r.returncode == 0 else b"":
                    (dest_dir / DTB_NAME).write_bytes(dtb)
                    pulled_groups.append("dtb")
            for part in rules.unique:
                log(f"  reading partition {part}...")
                r = runner([adb, *serial_args, "exec-out", f"cat /dev/block/by-name/{part}"], 120)
                if r.returncode == 0 and len(r.stdout) >= 4096:
                    (dest_dir / UNIQUE_DIR).mkdir(parents=True, exist_ok=True)
                    (dest_dir / UNIQUE_DIR / f"{part}.img").write_bytes(r.stdout)
                    pulled_groups.append(part)
                else:
                    log(f"    (warning: could not read partition {part})")
        else:
            log("  Calibration and modem data can only be copied in TWRP. Boot TWRP and copy again to include them.")
    finally:
        if mounted_tmp:
            ash("umount /tmp/i27_p /tmp/i27_m /tmp/i27_v 2>/dev/null || true")

    log(f"Device pull complete -> {dest_dir} (groups: {', '.join(pulled_groups) or 'none'})")
    return {
        "dest_dir": str(dest_dir),
        "mode": st.mode,
        "pulled_groups": pulled_groups,
        "dry_run": False,
    }


def _merge_tree(src: Path, into: list[Path], *, lower: bool, only_missing: bool) -> int:
    """Copy the files of a folder into others; the number copied."""
    count = 0
    for f in sorted(p for p in src.rglob("*") if p.is_file()):
        rel = f.relative_to(src)
        rel = rel.with_name(rel.name.lower()) if lower else rel
        wanted = [d / rel for d in into if not (only_missing and (d / rel).is_file())]
        for dst in wanted:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(f, dst)
        count += bool(wanted)
    return count


def _verify_twrp_chunk(
    gz_bytes: bytes,
    *,
    idx_str: str,
    expected_raw_bytes: int | None,
    expected_gz_sha: str,
    expected_raw_sha: str,
) -> None:
    """Verify compressed & decompressed chunk SHA-256 (and byte length) before streaming to device."""
    if expected_gz_sha:
        got_gz = hashlib.sha256(gz_bytes).hexdigest()
        if got_gz != expected_gz_sha:
            raise InstallerError(
                f"Chunk {idx_str} compressed SHA-256 mismatch ({got_gz} != {expected_gz_sha}); aborting flash."
            )
    if expected_raw_sha or expected_raw_bytes is not None:
        h = hashlib.sha256()
        total = 0
        try:
            with gzip.GzipFile(fileobj=io.BytesIO(gz_bytes), mode="rb") as gf:
                while True:
                    block = gf.read(1 << 20)
                    if not block:
                        break
                    h.update(block)
                    total += len(block)
        except (OSError, EOFError, zlib.error) as exc:
            raise InstallerError(f"Chunk {idx_str} failed gzip integrity check: {exc}") from exc
        if expected_raw_bytes is not None and total != expected_raw_bytes:
            raise InstallerError(
                f"Chunk {idx_str} decompressed size mismatch ({total} != {expected_raw_bytes}); aborting flash."
            )
        if expected_raw_sha and h.hexdigest() != expected_raw_sha:
            raise InstallerError(
                f"Chunk {idx_str} raw SHA-256 mismatch ({h.hexdigest()} != {expected_raw_sha}); aborting flash."
            )


def _twrp_gzip_dd_cmd(target_dev: str, off_mib_s: str) -> str:
    """POSIX /sbin/sh pipeline without `pipefail` that surfaces both gzip and dd failures."""
    return (
        'rcf="${TMPDIR:-/tmp}/ios27-gz.$$"; rm -f "$rcf"; '
        '(gzip -dc; echo $? > "$rcf") | '
        f'dd of={target_dev} bs=1048576 seek={off_mib_s} conv=notrunc 2>/dev/null; '
        'drc=$?; grc=$(cat "$rcf" 2>/dev/null || echo 1); rm -f "$rcf"; '
        '[ "$grc" = 0 ] && [ "$drc" = 0 ]'
    )


def _payload_for(prof: DeviceProfile, boot_img: Path, payload_img: Path | None) -> Path | None:
    """The second image a full install needs, on a phone that keeps NamiOS outside boot; checks that the images fit it."""
    part, filled = partition_of(boot_img)
    if part != "boot":
        raise InstallerError(f"{boot_img.name} is an image for {part}, not for boot.")
    if prof.payload_partition == "boot":
        if not filled:
            raise InstallerError(f"{boot_img.name} does not contain NamiOS, only the boot shim.")
        return None
    if payload_img is None or not payload_img.is_file():
        raise InstallerError(f"The {prof.model} also needs the {prof.payload_partition} image of this build, and it is missing.")
    _fits(prof, payload_img)
    return payload_img


def _fits(prof: DeviceProfile, image: Path) -> None:
    """Refuse an image that is not the one NamiOS starts from on this phone."""
    part, filled = partition_of(image)
    if part != prof.payload_partition or not filled:
        raise InstallerError(f"{image.name} is an image for {part}. The {prof.model} starts NamiOS from {prof.payload_partition}.")


def _slot_note(prof: DeviceProfile, log: LogFn) -> None:
    if prof.ab_backend not in ("qcom_gpt", "android_misc"):
        log("Note: NamiOS cannot mark a boot slot as working on this phone yet. After several boots the phone may change to the other slot.")


def _effective_slot_suffix(st: DeviceStatus, prof: DeviceProfile) -> str:
    """Return '_a'/'_b' for A/B devices, or '' for A-only phones (ab_backend=='none' or unsuffixed boot partition)."""
    if st.slot in ("_a", "_b"):
        return st.slot
    if prof.ab_backend == "none" or ("boot" in st.partitions and "boot_a" not in st.partitions):
        return ""
    return "_a"


def _write_image_in_twrp(adb: str, serial_args: list[str], image: Path, part: str, prof: DeviceProfile, log: LogFn, runner: RunnerFn) -> None:
    """Push a boot image, check it there, and write it to `part` (with its slot)."""
    validate_write_partition(part, prof)
    base = re.sub(r"_[ab]$", "", part)
    tmp, dev = f"/tmp/ios27-{base}.img", f"/dev/block/by-name/{part}"
    sha = hashlib.sha256(image.read_bytes()).hexdigest()
    room = runner([adb, *serial_args, "shell", f"blockdev --getsize64 {dev}"], 30).stdout.strip()
    if room.isdigit() and int(room) < image.stat().st_size:
        raise InstallerError(f"{image.name} ({image.stat().st_size >> 20} MiB) does not fit into {part} ({int(room) >> 20} MiB).")
    log(f"Pushing and verifying {image.name} -> {dev}...")
    r = runner([adb, *serial_args, "push", _winpath_if_exe(adb, image), tmp], 120)
    if r.returncode != 0:
        raise InstallerError(f"Failed to push {base}.img to TWRP: {r.stderr.decode(errors='replace')}")
    vr = runner([adb, *serial_args, "shell", f"sha256sum {tmp}"], 30)
    got_sha = vr.stdout.decode(errors="replace").strip().split()[0] if vr.stdout else ""
    if got_sha != sha:
        raise InstallerError(f"{base}.img SHA-256 mismatch in TWRP ({got_sha} != {sha}); aborting before flash!")
    fr = runner([adb, *serial_args, "shell", f"dd if={tmp} of={dev} bs=1048576 conv=fsync && sync && rm -f {tmp}"], 120)
    if fr.returncode != 0:
        raise InstallerError(f"Failed flashing {base}.img to {part}: {fr.stderr.decode(errors='replace')}")


def _reset_slot_in_twrp(adb: str, serial_args: list[str], slot: str, prof: DeviceProfile, log: LogFn, runner: RunnerFn) -> bool:
    """KRN-22 Option A: reset slot tries & clear slot-successful, if this TWRP has bootctl."""
    if not slot:
        log("A-only device (no boot slot suffix); skipping TWRP bootctl slot reset.")
        return False
    slot_num = 1 if slot == "_b" else 0
    bc = runner(
        [
            adb,
            *serial_args,
            "shell",
            f"if command -v bootctl >/dev/null 2>&1; then bootctl set-active-boot-slot {slot_num} && echo BOOTCTL_OK; fi",
        ],
        30,
    )
    reset = bc.returncode == 0 and b"BOOTCTL_OK" in bc.stdout
    if reset:
        log(f"Reset active slot {slot} (slot {slot_num}) tries via TWRP bootctl.")
    else:
        log(f"Note: TWRP bootctl slot reset unavailable or skipped for slot {slot}.")
    _slot_note(prof, log)
    return reset


def _ready(st: DeviceStatus, want: str, modes: tuple[str, ...], prof: DeviceProfile | None = None) -> None:
    """Refuse unless the right phone is connected in one of these modes, with a known boot slot (or A-only)."""
    if not st.connected or st.mode not in modes:
        raise InstallerError(f"Connect the phone in {' or '.join({'twrp': 'TWRP', 'fastboot': 'fastboot mode'}[m] for m in modes)}.")
    if not st.matches_device:
        raise InstallerError(f"Expected '{want}', but the connected phone is '{st.product or 'unknown'}'.")
    is_a_only = (
        prof is not None
        and st.slot not in ("_a", "_b")
        and (prof.ab_backend == "none" or ("boot" in st.partitions and "boot_a" not in st.partitions))
    )
    if st.slot not in ("_a", "_b") and not is_a_only:
        raise InstallerError("Could not determine the active boot slot.")


def read_boot_image(folder: Path, expected_device: Device, log: LogFn = print, runner: RunnerFn = _default_runner) -> Path:
    """Copy the image NamiOS starts from (boot, or on some v4 phones init_boot or vendor_boot), in TWRP. Only reads."""
    want = _codename(expected_device)
    prof = profile(expected_device)
    st = probe_device(runner=runner, expected_device=want)
    _ready(st, want, ("twrp",), prof)
    assert st.adb_path
    slot = _effective_slot_suffix(st, prof)
    part = f"{prof.payload_partition}{slot}"
    log(f"Reading {part} from the phone...")
    r = runner([st.adb_path, "-s", st.serial, "exec-out", f"cat /dev/block/by-name/{part}"], 180)
    vr = runner([st.adb_path, "-s", st.serial, "shell", f"sha256sum /dev/block/by-name/{part}"], 60)
    sha = hashlib.sha256(r.stdout).hexdigest()
    if r.returncode != 0 or not vr.stdout.startswith(sha.encode()):
        raise InstallerError("The boot image read from the phone is not complete. Check the cable and try again.")
    folder.mkdir(parents=True, exist_ok=True)
    out = folder / f"{want}-{part}-{sha[:8]}.img"
    out.write_bytes(r.stdout)
    log(f"Saved {out}")
    return out


def flash_boot_image(boot_img: Path, expected_device: Device, confirmed: bool, backup_dir: Path, log: LogFn = print,
                     runner: RunnerFn = _default_runner) -> dict[str, Any]:
    """Write the image that holds NamiOS to the slot the phone uses, and nothing else. In TWRP it saves the old one first."""
    if not confirmed:
        raise InstallerError("Flashing requires confirmation.")
    prof = profile(expected_device)
    _fits(prof, boot_img)
    st = probe_device(runner=runner, expected_device=prof.codename)
    _ready(st, prof.codename, ("fastboot", "twrp"), prof)
    slot = _effective_slot_suffix(st, prof)
    part, backup = f"{prof.payload_partition}{slot}", None
    validate_write_partition(part, prof)
    if st.mode == "twrp":
        assert st.adb_path
        backup = read_boot_image(backup_dir, prof, log=log, runner=runner)
        serial = ["-s", st.serial]
        _write_image_in_twrp(st.adb_path, serial, boot_img, part, prof, log, runner)
        _reset_slot_in_twrp(st.adb_path, serial, slot, prof, log, runner)
        runner([st.adb_path, *serial, "reboot"], 30)
    else:
        assert st.fastboot_path
        fb = [st.fastboot_path, "-s", st.serial]
        if st.unlocked is False:
            raise InstallerError("The phone's bootloader is locked.")
        fb_steps = [["flash", part, _winpath_if_exe(st.fastboot_path, boot_img)]]
        if slot:
            fb_steps.append([f"--set-active={slot[1:]}"])
        fb_steps.append(["reboot"])
        for args in fb_steps:
            log(f"fastboot {' '.join(args)}")
            r = runner([*fb, *args], 300)
            if r.returncode != 0:
                raise InstallerError(f"fastboot {args[0]} failed: {(r.stderr + r.stdout).decode(errors='replace').strip()}")
        if slot:
            _slot_note(prof, log)
    log("Flashed. Rebooting the phone.")
    return {"serial": st.serial, "slot": slot, "boot_partition": part, "boot_img": str(boot_img), "backup": str(backup) if backup else None}


def flash_device(
    mode: str,
    boot_img: Path | None = None,
    rootfs_img: Path | None = None,
    twrp_zip: Path | None = None,
    sparse_img: Path | None = None,
    partition_name: str = "userdata",
    confirmed: bool = False,
    dry_run: bool = False,
    log: LogFn = print,
    runner: RunnerFn = _default_runner,
    expected_device: Device = None,
    payload_img: Path | None = None,
) -> dict[str, Any]:
    """Flash or test-boot NamiOS outputs onto a connected target device.

    Modes:
      - 'ram-boot'      : Safe RAM-only test boot (`fastboot boot boot.img`). Writes NOTHING to flash.
                          From TWRP or Android the phone restarts into fastboot mode first.
      - 'push-twrp-zip' : Pushes the TWRP flashable ZIP to /sdcard/Download/ (or /tmp/) in TWRP.
      - 'flash-full'    : Direct USB install (streams rootfs to userdata/ios27 + flashes active boot slot).
                          Requires confirmed=True and verified unlocked target device!

    `payload_img` is the init_boot or vendor_boot image of phones that keep NamiOS there; boot.img then has only the shim.
    """
    if mode not in ("ram-boot", "push-twrp-zip", "flash-full"):
        raise InstallerError(f"Unknown flash mode '{mode}' (expected ram-boot, push-twrp-zip, or flash-full).")
    prof = profile(expected_device)
    _validate_rootfs_partition(partition_name, prof)

    want = prof.codename
    adb = find_executable(("adb", "adb.exe"))
    fb = find_executable(("fastboot", "fastboot.exe"))
    st = probe_device(runner=runner, expected_device=want)

    if mode == "ram-boot":
        if not boot_img or not boot_img.is_file():
            raise InstallerError("Missing boot.img for RAM boot.")
        if partition_of(boot_img) != ("boot", True):
            raise InstallerError(f"The {prof.model} starts NamiOS from {prof.payload_partition}, which fastboot cannot boot from RAM. Flash the image instead.")
        if not fb:
            raise InstallerError("fastboot is missing. Get Android platform-tools first.")
        if not dry_run:
            fb = _fastboot_for_boot(want, log, runner)
        cmd = [fb, "boot", _winpath_if_exe(fb, boot_img)]
        log(f"{'[dry-run] ' if dry_run else ''}RAM-booting (no flash writes): {' '.join(cmd)}")
        if not dry_run:
            r = runner(cmd, 120)
            if r.returncode != 0:
                raise InstallerError(f"fastboot boot failed: {(r.stderr + r.stdout).decode(errors='replace')}")
        return {"mode": mode, "device": want, "dry_run": dry_run, "boot_img": str(boot_img), "commands": [cmd]}

    if mode == "push-twrp-zip":
        if not twrp_zip or not twrp_zip.is_file():
            raise InstallerError("Missing TWRP flashable ZIP to push.")
        if not adb:
            raise InstallerError("adb is missing. Get Android platform-tools first.")
        if not dry_run:
            if not st.connected or st.mode not in ("twrp", "android"):
                raise InstallerError(f"Connect '{want}' in TWRP or Android ADB to push ZIP (current: {st.mode}).")
            if not st.matches_device:
                raise InstallerError(f"Refusing to push to mismatched device '{st.product}' (expected '{want}').")
        remote = f"/tmp/{twrp_zip.name}" if st.mode == "twrp" else f"/sdcard/Download/{twrp_zip.name}"
        cmd = [adb, "push", _winpath_if_exe(adb, twrp_zip), remote]
        log(f"{'[dry-run] ' if dry_run else ''}Pushing TWRP ZIP to {remote}...")
        if not dry_run:
            r = runner(cmd, 1800)
            if r.returncode != 0:
                raise InstallerError(f"adb push failed: {(r.stderr + r.stdout).decode(errors='replace')}")
        log(f"ZIP pushed to {remote}. In TWRP tap Install -> select {remote} -> Swipe to flash!")
        return {"mode": mode, "device": want, "dry_run": dry_run, "remote_path": remote, "commands": [cmd]}

    # mode == "flash-full"
    if not confirmed and not dry_run:
        raise InstallerError(
            f"Refusing destructive flash to '{partition_name}' + boot slot without explicit confirmation (--yes / UI confirm)."
        )
    if not boot_img or not boot_img.is_file():
        raise InstallerError("Missing boot.img for full flash.")
    payload_img = _payload_for(prof, boot_img, payload_img)

    commands_executed: list[list[str]] = []

    # Path A: Fastboot full flash when sparse_img (.simg) is available and device is in fastboot
    if sparse_img and sparse_img.is_file() and (dry_run or st.mode == "fastboot"):
        if not fb:
            raise InstallerError("fastboot is missing. Get Android platform-tools first.")
        if not dry_run:
            if not st.connected or st.mode != "fastboot":
                raise InstallerError(f"Connect '{want}' in Fastboot mode (current: {st.mode}).")
            if not st.matches_device:
                raise InstallerError(f"Refusing to flash mismatched device '{st.product}' (expected '{want}').")
            if st.unlocked is False:
                raise InstallerError(f"Bootloader on '{want}' is LOCKED.")
        slot_letter = st.slot.lstrip("_") if st.slot in ("_a", "_b") else ""
        boot_part = f"boot_{slot_letter}" if slot_letter else "boot"
        validate_write_partition(boot_part, prof)

        cmds: list[list[str]] = [[fb, "flash", partition_name, _winpath_if_exe(fb, sparse_img)]]
        if payload_img:
            payload_part = prof.payload_partition + boot_part.removeprefix("boot")
            validate_write_partition(payload_part, prof)
            cmds.append([fb, "flash", payload_part, _winpath_if_exe(fb, payload_img)])
        cmds.append([fb, "flash", boot_part, _winpath_if_exe(fb, boot_img)])
        if slot_letter:
            # KRN-22: reset slot retry tries back to full on the flashed slot
            # (clears unbootable/stale mark so a new install starts with all tries).
            cmds.append([fb, f"--set-active={slot_letter}"])
        cmds.append([fb, "reboot"])
        for c in cmds:
            commands_executed.append(c)
            log(f"{'[dry-run] ' if dry_run else ''}Running: {' '.join(c)}")
            if not dry_run:
                r = runner(c, 1800)
                if r.returncode != 0:
                    raise InstallerError(f"Command failed ({' '.join(c)}): {(r.stderr + r.stdout).decode(errors='replace')}")
        if slot_letter:
            _slot_note(prof, log)
        return {
            "mode": mode,
            "device": want,
            "method": "fastboot-sparse",
            "partition": partition_name,
            "boot_partition": boot_part,
            "payload_partition": payload_part if payload_img else boot_part,
            "slot_reset": slot_letter or None,
            "dry_run": dry_run,
            "commands": commands_executed,
        }

    # Path B: TWRP direct streaming flash (from TWRP ZIP gzip chunks OR raw APFS image)
    use_zip_stream = bool(twrp_zip and twrp_zip.is_file() and (not rootfs_img or not rootfs_img.is_file()))
    if not use_zip_stream and (not rootfs_img or not rootfs_img.is_file()):
        raise InstallerError(
            "Missing TWRP ZIP, raw APFS rootfs image, or sparse .simg for direct flash."
        )
    if not adb:
        raise InstallerError("adb is missing. Get Android platform-tools first.")
    want_sz = 0
    if use_zip_stream and twrp_zip:
        with zipfile.ZipFile(twrp_zip, "r") as zf:
            want_sz = int(json.loads(zf.read("manifest.json").decode("utf-8")).get("rootfs_bytes", 0))
    elif rootfs_img:
        want_sz = rootfs_img.stat().st_size

    if not dry_run:
        if not st.connected or st.mode != "twrp":
            raise InstallerError(
                f"Connect '{want}' in TWRP recovery for direct rootfs streaming (or in Fastboot with a .simg image). Current: {st.mode}."
            )
        if not st.matches_device:
            raise InstallerError(f"Refusing to flash mismatched device '{st.product}' (expected '{want}').")
        part_sz = st.partitions.get(partition_name, 0)
        if part_sz and want_sz and part_sz < want_sz:
            raise InstallerError(
                f"Device partition '{partition_name}' ({part_sz // (1024**2)} MiB) is smaller than rootfs ({want_sz // (1024**2)} MiB)."
            )

    slot = _effective_slot_suffix(st, prof)
    boot_part, payload_part = f"boot{slot}", f"{prof.payload_partition}{slot}"
    for part in (boot_part, payload_part):
        validate_write_partition(part, prof)

    if dry_run:
        src_name = twrp_zip.name if (use_zip_stream and twrp_zip) else (rootfs_img.name if rootfs_img else "rootfs")
        log(f"[dry-run] Would stream non-zero slices of {src_name} -> /dev/block/by-name/{partition_name} in TWRP")
        log(f"[dry-run] Would verify & flash {boot_img.name} -> /dev/block/by-name/{boot_part} in TWRP")
        if payload_img:
            log(f"[dry-run] Would verify & flash {payload_img.name} -> /dev/block/by-name/{payload_part} in TWRP")
        log("[dry-run] Would run: adb reboot")
        return {
            "mode": mode,
            "method": "twrp-zip-stream" if use_zip_stream else "twrp-stream",
            "partition": partition_name,
            "boot_partition": boot_part,
            "payload_partition": payload_part,
            "dry_run": True,
            "commands": [],
        }

    serial_args = ["-s", st.serial] if st.serial else []
    if partition_name == "userdata":
        log("Unmounting /data in TWRP before flashing userdata...")
        runner([adb, *serial_args, "shell", "umount /sdcard /data/media /data 2>/dev/null || true"], 30)

    written_slices = 0
    total_slices = 0
    if use_zip_stream and twrp_zip:
        with zipfile.ZipFile(twrp_zip, "r") as zf:
            rows = [
                ln.split("\t")
                for ln in zf.read("rootfs/chunks.tsv").decode("utf-8").splitlines()
                if ln.strip() and not ln.startswith("#")
            ]
            total_slices = len(rows)
            for idx_str, off_mib_s, raw_b_s, gz_sha, raw_sha, zero_only in rows:
                if zero_only == "1":
                    continue
                written_slices += 1
                gz_bytes = zf.read(f"rootfs/chunk-{idx_str}.gz")
                _verify_twrp_chunk(
                    gz_bytes,
                    idx_str=idx_str,
                    expected_raw_bytes=int(raw_b_s) if raw_b_s.isdigit() else None,
                    expected_gz_sha=gz_sha.strip(),
                    expected_raw_sha=raw_sha.strip(),
                )
                log(f"  streaming verified slice {idx_str}/{total_slices:03d} @ {off_mib_s} MiB ({len(gz_bytes) // (1024**2)} MiB gz)...")
                p = subprocess.run(
                    [
                        adb,
                        *serial_args,
                        "exec-in",
                        _twrp_gzip_dd_cmd(f"/dev/block/by-name/{partition_name}", off_mib_s),
                    ],
                    input=gz_bytes,
                    capture_output=True,
                    timeout=300,
                    **NO_WINDOW,
                )
                if p.returncode != 0:
                    raise InstallerError(
                        f"Failed streaming compressed slice {idx_str} to {partition_name}: {p.stderr.decode(errors='replace')}"
                    )
    else:
        assert rootfs_img is not None
        # Stream raw APFS rootfs in 128 MiB slices, skipping all-zero trailing slices
        slice_mib = 128
        slice_bytes = slice_mib * 1024 * 1024
        rootfs_sz = rootfs_img.stat().st_size
        total_slices = (rootfs_sz + slice_bytes - 1) // slice_bytes

        with open(rootfs_img, "rb") as rf:
            for idx in range(total_slices):
                off_mib = idx * slice_mib
                buf = rf.read(slice_bytes)
                if not buf:
                    break
                if not any(buf):
                    continue
                written_slices += 1
                log(f"  streaming slice {idx + 1}/{total_slices} @ {off_mib} MiB ({len(buf) // (1024**2)} MiB)...")
                p = subprocess.run(
                    [
                        adb,
                        *serial_args,
                        "exec-in",
                        f"dd of=/dev/block/by-name/{partition_name} bs=1048576 seek={off_mib} conv=notrunc 2>/dev/null",
                    ],
                    input=buf,
                    capture_output=True,
                    timeout=300,
                    **NO_WINDOW,
                )
                if p.returncode != 0:
                    raise InstallerError(f"Failed streaming slice {idx} to {partition_name}: {p.stderr.decode(errors='replace')}")

    if payload_img:                                     # first, so that a new boot shim never starts an old payload
        _write_image_in_twrp(adb, serial_args, payload_img, payload_part, prof, log, runner)
    _write_image_in_twrp(adb, serial_args, boot_img, boot_part, prof, log, runner)
    bootctl_reset = _reset_slot_in_twrp(adb, serial_args, slot, prof, log, runner)

    log("Installed. Restarting the phone...")
    runner([adb, *serial_args, "reboot"], 30)
    return {
        "mode": mode,
        "method": "twrp-stream",
        "partition": partition_name,
        "boot_partition": boot_part,
        "payload_partition": payload_part,
        "slot_reset": slot.lstrip("_") if bootctl_reset else None,
        "written_slices": written_slices,
        "total_slices": total_slices,
        "boot_sha256": hashlib.sha256(boot_img.read_bytes()).hexdigest(),
        "dry_run": False,
    }
