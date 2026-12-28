"""SYS-55 installer portability unit tests: kernel_compression, avb_footer, v0/v1/v2 offsets, A-only TWRP/device, non-Qcom firmware, android_misc slot note."""

from __future__ import annotations

import gzip
import subprocess
from pathlib import Path
from unittest import mock

import pytest

from installer import builder, device, twrp
from installer.catalog import DeviceProfile, load_device_profile
from installer.device import DeviceStatus, _slot_note
from installer.firmware import load_firmware_rules


def _make_nonq_profile(tmp_path: Path, **boot_overrides) -> DeviceProfile:
    dev_dir = tmp_path / "devices" / "testphone"
    dev_dir.mkdir(parents=True, exist_ok=True)
    boot_lines = [
        'partition_size = 67108864',
        f'header_version = "{boot_overrides.get("header_version", "1")}"',
        'os_version = "14.0.0"',
        'os_patch_level = "2024-01"',
        'header_cmdline = "console=null"',
        'avb_salt = "0011223344556677"',
        'minimal_cmdline = ["debug=12", "rd=namiroot0"]',
    ]
    for k, v in boot_overrides.items():
        if k == "header_version":
            continue
        if isinstance(v, bool):
            boot_lines.append(f'{k} = {"true" if v else "false"}')
        elif isinstance(v, str):
            boot_lines.append(f'{k} = "{v}"')
        else:
            boot_lines.append(f"{k} = {v}")
    (dev_dir / "device.toml").write_text(
        "\n".join(
            [
                "[device]",
                'codename = "testphone"',
                'model = "Test Exynos Phone"',
                'vendor = "Samsung"',
                'soc = "exynos2200"',
                'soc_vendor = "samsung"',
                "[ios]",
                'version = "27.3"',
                'build = "24C69"',
                'product_main = "iPhone12,3"',
                'device_class_main = "d421ap"',
                "[storage]",
                f'ab_backend = "{boot_overrides.get("_ab_backend", "none")}"',
                "[boot]",
                *[ln for ln in boot_lines if not ln.startswith("_ab_backend")],
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    return load_device_profile("testphone", devices_dir=tmp_path / "devices")


def test_firmware_rules_non_qcom_defaults_empty(tmp_path: Path):
    """Non-Qualcomm SoCs without firmware.toml must NOT default to firmware-qcom.toml."""
    rules = load_firmware_rules("oriole", (), tmp_path, (), soc="gs101", soc_vendor="google")
    assert rules.files == ()
    assert rules.vendor == "" and rules.modem == ""

    rules2 = load_firmware_rules("s22", (), tmp_path, (), soc="exynos2200", soc_vendor="samsung")
    assert rules2.files == ()


def test_slot_note_accepts_qcom_gpt_and_android_misc(tmp_path: Path):
    msgs: list[str] = []
    prof_misc = _make_nonq_profile(tmp_path, _ab_backend="android_misc")
    _slot_note(prof_misc, msgs.append)
    assert msgs == []

    prof_none = _make_nonq_profile(tmp_path, _ab_backend="none")
    _slot_note(prof_none, msgs.append)
    assert len(msgs) == 1 and "cannot mark" in msgs[0]


def test_twrp_script_supports_a_only_boot_partition():
    script = twrp.UPDATE_BINARY_TEMPLATE
    assert '/dev/block/by-name/boot" ] && [ ! -e "/dev/block/by-name/boot_a"' in script
    assert 'SLOT=""' in script
    assert 'if [ -n "$SLOT" ]; then' in script


def test_a_only_device_dry_run_uses_unsuffixed_boot(tmp_path: Path):
    prof = _make_nonq_profile(tmp_path, _ab_backend="none")
    boot_img = tmp_path / "boot.img"
    boot_img.write_bytes(b"ANDROID!" + b"\x00" * 4096)
    rootfs_img = tmp_path / "rootfs.img"
    rootfs_img.write_bytes(b"\x00" * 4096)
    st = DeviceStatus(
        connected=True,
        mode="twrp",
        serial="EXY01",
        product="testphone",
        matches_device=True,
        slot="",
        adb_path="/usr/bin/adb",
        partitions={"boot": 64 * 1024 * 1024, "userdata": 8 * 1024**3},
    )
    with mock.patch("installer.device.probe_device", return_value=st), mock.patch(
        "installer.device.profile", return_value=prof
    ), mock.patch("installer.device.find_executable", return_value="/usr/bin/adb"):
        res = device.flash_device(
            mode="flash-full",
            partition_name="userdata",
            expected_device=prof,
            boot_img=boot_img,
            rootfs_img=rootfs_img,
            dry_run=True,
            log=lambda _: None,
        )
    assert res["boot_partition"] == "boot"
    assert res["payload_partition"] == "boot"


def test_builder_honors_compression_avb_footer_and_v1_offsets(tmp_path: Path):
    """Verify builder.py honors kernel_compression=gzip, avb_footer=false, v1 load offsets, and omits --dtb for v<2."""
    prof = _make_nonq_profile(
        tmp_path,
        header_version="1",
        kernel_compression="gzip",
        avb_footer=False,
        pagesize=2048,
        base=0x80000000,
        kernel_offset=0x80000,
        ramdisk_offset=0x01000000,
        tags_offset=0x00000100,
    )
    assert prof.boot_kernel_compression == "gzip"
    assert prof.boot_avb_footer is False
    assert prof.boot_pagesize == 2048
    assert prof.boot_base == 0x80000000
    assert prof.boot_kernel_offset == 0x80000

    # Prepare fake inputs
    raw_shim = tmp_path / "Image"
    raw_shim.write_bytes(b"NAMI_SHIM_RAW" * 100)
    shim_lz4 = tmp_path / "Image.lz4"
    shim_lz4.write_bytes(b"FAKE_LZ4")
    kernel = tmp_path / "kernel"
    kernel.write_bytes(b"FAKE_KERNEL")
    dtb = tmp_path / "fake.dtb"
    dtb.write_bytes(b"FAKE_DTB")
    out_boot = tmp_path / "out" / "boot.img"

    tool_calls: list[tuple[str, list[str]]] = []

    def fake_run_tool(tool, args, repo_root, **kwargs):
        tool_name = Path(str(tool)).name
        tool_calls.append((tool_name, list(args)))
        if tool_name == "mkadt.py":
            Path(args[0]).write_bytes(b"ADT_DATA")
        elif tool_name == "mkpayload.py":
            Path(args[2]).write_bytes(b"FAKE_PAYLOAD")
        elif "mkbootimg" in tool_name:
            k_idx = args.index("--kernel") + 1
            k_bytes = Path(args[k_idx]).read_bytes()
            # Must be gzip-compressed raw Image
            assert k_bytes[:2] == b"\x1f\x8b"
            assert gzip.decompress(k_bytes) == raw_shim.read_bytes()
            o_idx = args.index("--output") + 1
            Path(args[o_idx]).write_bytes(b"ANDROID!" + b"\x00" * 4096)
        return ""

    class _FakeNode:
        def __init__(self, name):
            self.name = name
            self.props = []
            self.children = []

    fake_root = _FakeNode("device-tree")
    fake_root.children.append(_FakeNode("chosen"))

    class _FakeAdtMod:
        @staticmethod
        def parse(_):
            return fake_root, 0

        @staticmethod
        def serialize(_):
            return b"ADT_DATA"

    class _FakeMkAdt:
        @staticmethod
        def load_device_toml(**_):
            return {}

        @staticmethod
        def apply_nami_board(*_, **__):
            pass

        @staticmethod
        def load_required_board_keys(**_):
            return ()

        @staticmethod
        def validate_nami_board_node(*_, **__):
            pass

        @staticmethod
        def apply_touchid_label(*_):
            pass

    class _FakeIosProf:
        @staticmethod
        def apply_nami_ios(*_, **__):
            return ""

    def fake_import(name):
        return {"adt": _FakeAdtMod, "mkadt": _FakeMkAdt, "ios_profile": _FakeIosProf}[name]

    base_adt = tmp_path / "base.adt"
    base_adt.write_bytes(b"BASE_ADT")

    with mock.patch("installer.builder.run_tool", side_effect=fake_run_tool), mock.patch(
        "installer.builder.importlib.import_module", side_effect=fake_import
    ):
        builder.build_boot_image(
            kernel_path=kernel,
            shim_lz4_path=shim_lz4,
            d421ap_adt_path=base_adt,
            gpufw_dir=None,
            output_boot_img=out_boot,
            cmdline="debug=0x8",
            repo_root=tmp_path,
            device=prof,
            dtb_path=dtb,
            log=lambda _: None,
        )

    mkb_calls = [args for name, args in tool_calls if "mkbootimg" in name]
    avb_calls = [args for name, args in tool_calls if "avbtool" in name]
    assert len(mkb_calls) == 1
    assert avb_calls == []  # avb_footer=false skipped avbtool
    mkb_args = mkb_calls[0]
    assert "--header_version" in mkb_args and mkb_args[mkb_args.index("--header_version") + 1] == "1"
    assert "--pagesize" in mkb_args and mkb_args[mkb_args.index("--pagesize") + 1] == "2048"
    assert "--base" in mkb_args and mkb_args[mkb_args.index("--base") + 1] == "0x80000000"
    assert "--kernel_offset" in mkb_args and mkb_args[mkb_args.index("--kernel_offset") + 1] == "0x80000"
    assert "--ramdisk_offset" in mkb_args and mkb_args[mkb_args.index("--ramdisk_offset") + 1] == "0x1000000"
    assert "--tags_offset" in mkb_args and mkb_args[mkb_args.index("--tags_offset") + 1] == "0x100"
    assert "--dtb" not in mkb_args  # must NOT pass --dtb when header_version < 2
