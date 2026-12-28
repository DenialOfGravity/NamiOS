"""SYS-57 installer unit tests covering the 4 A-only / v0-v1 call sites in installer/device.py."""

from __future__ import annotations

import subprocess
from pathlib import Path
from unittest import mock

import pytest

from installer import device
from installer.catalog import DeviceProfile, load_device_profile
from installer.device import DeviceStatus


def _make_profile(tmp_path: Path, codename: str = "aonlyphone", ab_backend: str = "none") -> DeviceProfile:
    dev_dir = tmp_path / "devices" / codename
    dev_dir.mkdir(parents=True, exist_ok=True)
    (dev_dir / "device.toml").write_text(
        "\n".join(
            [
                "[device]",
                f'codename = "{codename}"',
                'model = "Test A-only Phone"',
                'vendor = "TestVendor"',
                'soc = "exynos9820"',
                'soc_vendor = "samsung"',
                "[ios]",
                'version = "27.3"',
                'build = "24C69"',
                'product_main = "iPhone12,3"',
                'device_class_main = "d421ap"',
                "[storage]",
                f'ab_backend = "{ab_backend}"',
                "[boot]",
                "partition_size = 67108864",
                'header_version = "1"',
                'os_version = "14.0.0"',
                'os_patch_level = "2024-01"',
                'header_cmdline = "console=null"',
                'avb_salt = "0011223344556677"',
                'minimal_cmdline = ["debug=12", "rd=namiroot0"]',
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    return load_device_profile(codename, devices_dir=tmp_path / "devices")


def test_boot_checksum_supports_a_only_empty_slot(tmp_path: Path):
    prof_aonly = _make_profile(tmp_path, "aonlyphone", ab_backend="none")
    want_sha = "a" * 64
    cmds: list[list[str]] = []

    def fake_runner(cmd, timeout=60):
        cmds.append(list(cmd))
        return subprocess.CompletedProcess(cmd, 0, f"{want_sha}  /dev/block/by-name/boot\n".encode(), b"")

    st_aonly = DeviceStatus(
        connected=True,
        mode="twrp",
        serial="AONLY1",
        product="aonlyphone",
        matches_device=True,
        slot="",
        adb_path="/usr/bin/adb",
        partitions={"boot": 64 * 1024 * 1024},
    )
    with mock.patch("installer.device.profile", return_value=prof_aonly):
        got = device.boot_checksum(st_aonly, runner=fake_runner)
    assert got == want_sha
    assert any("/dev/block/by-name/boot" in " ".join(c) and "boot_a" not in " ".join(c) for c in cmds)

    # On an A/B device with unknown empty slot (and no unsuffixed 'boot' partition), return "".
    prof_ab = _make_profile(tmp_path, "abphone", ab_backend="qcom_gpt")
    st_ab_unknown = DeviceStatus(
        connected=True,
        mode="twrp",
        serial="AB1",
        product="abphone",
        matches_device=True,
        slot="",
        adb_path="/usr/bin/adb",
        partitions={"boot_a": 64 * 1024 * 1024, "boot_b": 64 * 1024 * 1024},
    )
    with mock.patch("installer.device.profile", return_value=prof_ab):
        assert device.boot_checksum(st_ab_unknown, runner=fake_runner) == ""


@pytest.mark.parametrize("header_ver", [0, 1, 2, 3, 4])
def test_pack_from_phone_accepts_header_versions_0_to_4(tmp_path: Path, header_ver: int):
    st = DeviceStatus(
        connected=True,
        mode="twrp",
        serial="DEV1",
        product="newphone",
        matches_device=True,
        slot="",
        adb_path="/usr/bin/adb",
    )
    boot_head = bytearray(4096)
    boot_head[0:8] = b"ANDROID!"
    boot_head[40:44] = header_ver.to_bytes(4, "little")

    def fake_runner(cmd, timeout=60):
        joined = " ".join(cmd)
        if "cat /sys/firmware/fdt" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"\xd0\x0d\xfe\xed" + b"\x00" * 64, b"")
        if "dd if=/dev/block/by-name/boot " in joined:
            return subprocess.CompletedProcess(cmd, 0, bytes(boot_head), b"")
        if "blockdev --getsize64" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"67108864\n", b"")
        if "getprop ro.product.model" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"Test Phone\nTestVendor\n", b"")
        return subprocess.CompletedProcess(cmd, 0, b"", b"")

    captured_args: list[list[object]] = []

    def fake_run_tool(tool, args, **kwargs):
        captured_args.append(list(args))
        return ""

    with mock.patch("installer.device.probe_device", return_value=st), mock.patch(
        "installer.device.list_device_profiles", return_value=[]
    ), mock.patch("installer.device.run_tool", side_effect=fake_run_tool), mock.patch(
        "installer.device.add_device_pack", return_value="newphone"
    ):
        res = device.pack_from_phone(log=lambda _: None, runner=fake_runner)

    assert res == "newphone"
    assert len(captured_args) == 1
    args = captured_args[0]
    assert "--header-version" in args
    assert args[args.index("--header-version") + 1] == header_ver


def test_pull_from_device_uses_effective_slot_suffix_for_a_only(tmp_path: Path):
    prof = _make_profile(tmp_path, "aonlyphone", ab_backend="none")
    # Inject a vendor partition rule so pull_from_device exercises the `slot` mount command in TWRP
    from installer.firmware import FileRule, FirmwareRules

    prof_with_fw = DeviceProfile(
        **{
            **prof.__dict__,
            "firmware": FirmwareRules(
                vendor="vendor.img",
                modem="",
                modem_partition="modem",
                files=(
                    FileRule(
                        id="test",
                        label="test fw",
                        image="modem",
                        source="firmware",
                        match=(),
                        to=("fw",),
                    ),
                ),
            ),
        }
    )
    st = DeviceStatus(
        connected=True,
        mode="twrp",
        serial="AONLY2",
        product="aonlyphone",
        matches_device=True,
        slot="",
        adb_path="/usr/bin/adb",
        partitions={"boot": 64 * 1024 * 1024, "vendor": 512 * 1024 * 1024},
    )
    seen_cmds: list[str] = []

    def fake_runner(cmd, timeout=60):
        seen_cmds.append(" ".join(cmd))
        return subprocess.CompletedProcess(cmd, 0, b"", b"")

    with mock.patch("installer.device.find_executable", return_value="/usr/bin/adb"), mock.patch(
        "installer.device.probe_device", return_value=st
    ), mock.patch("installer.device.profile", return_value=prof_with_fw):
        device.pull_from_device(tmp_path / "fw_out", log=lambda _: None, runner=fake_runner, expected_device=prof_with_fw)

    mount_cmds = [c for c in seen_cmds if "/dev/block/mapper/vendor" in c]
    assert mount_cmds, f"expected vendor mount command in {seen_cmds}"
    assert all("vendor_a" not in c and "modem_a" not in c for c in mount_cmds), f"A-only device wrongly appended _a: {mount_cmds}"
    assert any("/dev/block/by-name/modem " in c for c in mount_cmds), f"expected unsuffixed modem mount in {mount_cmds}"


def test_flash_device_fastboot_sparse_slot_note_gated_on_ab(tmp_path: Path):
    prof_aonly = _make_profile(tmp_path, "aonlyphone", ab_backend="none")
    boot_img = tmp_path / "boot.img"
    boot_img.write_bytes(b"ANDROID!" + b"\x00" * 4096)
    sparse_img = tmp_path / "rootfs.simg"
    sparse_img.write_bytes(b"\x3a\xff\x26\xed" + b"\x00" * 4096)

    # 1. A-only fastboot (slot == ""): _slot_note must NOT be emitted.
    st_aonly = DeviceStatus(
        connected=True,
        mode="fastboot",
        serial="FB1",
        product="aonlyphone",
        matches_device=True,
        unlocked=True,
        slot="",
        fastboot_path="/usr/bin/fastboot",
    )
    logs_aonly: list[str] = []
    with mock.patch("installer.device.probe_device", return_value=st_aonly), mock.patch(
        "installer.device.profile", return_value=prof_aonly
    ), mock.patch("installer.device.find_executable", return_value="/usr/bin/fastboot"):
        res_aonly = device.flash_device(
            mode="flash-full",
            partition_name="userdata",
            expected_device=prof_aonly,
            boot_img=boot_img,
            sparse_img=sparse_img,
            dry_run=True,
            log=logs_aonly.append,
        )
    assert res_aonly["boot_partition"] == "boot"
    assert res_aonly["slot_reset"] is None
    assert not any("cannot mark a boot slot" in m for m in logs_aonly)

    # 2. A/B fastboot (slot == "_a") with ab_backend == "none": _slot_note MUST be emitted.
    st_ab = DeviceStatus(
        connected=True,
        mode="fastboot",
        serial="FB2",
        product="aonlyphone",
        matches_device=True,
        unlocked=True,
        slot="_a",
        fastboot_path="/usr/bin/fastboot",
    )
    logs_ab: list[str] = []
    with mock.patch("installer.device.probe_device", return_value=st_ab), mock.patch(
        "installer.device.profile", return_value=prof_aonly
    ), mock.patch("installer.device.find_executable", return_value="/usr/bin/fastboot"):
        res_ab = device.flash_device(
            mode="flash-full",
            partition_name="userdata",
            expected_device=prof_aonly,
            boot_img=boot_img,
            sparse_img=sparse_img,
            dry_run=True,
            log=logs_ab.append,
        )
    assert res_ab["boot_partition"] == "boot_a"
    assert res_ab["slot_reset"] == "a"
    assert any("cannot mark a boot slot" in m for m in logs_ab)
