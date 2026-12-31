"""SYS-68 installer portability unit tests: [device].has_hw_pac pacstrip opt-out and firmware-qcom.toml layouts."""

from __future__ import annotations

from pathlib import Path
from unittest import mock

import pytest

from installer import InstallerError, builder
from installer.catalog import DeviceProfile, list_device_profiles, load_device_profile
from installer.firmware import load_firmware_rules

REPO_ROOT = Path(__file__).resolve().parents[2]
DEVICES_DIR = REPO_ROOT / "devices"


def _make_profile(tmp_path: Path, *, has_hw_pac: bool | None = None) -> DeviceProfile:
    dev_dir = tmp_path / "devices" / "pacphone"
    dev_dir.mkdir(parents=True, exist_ok=True)
    dev_lines = [
        "[device]",
        'codename = "pacphone"',
        'model = "PAC Test Phone"',
        'vendor = "Test"',
        'soc = "gs201"',
        'soc_vendor = "google"',
    ]
    if has_hw_pac is not None:
        dev_lines.append(f'has_hw_pac = {"true" if has_hw_pac else "false"}')
    (dev_dir / "device.toml").write_text(
        "\n".join(
            [
                *dev_lines,
                "[ios]",
                'version = "27.3"',
                'build = "24C69"',
                'product_main = "iPhone12,3"',
                'device_class_main = "d421ap"',
                "[boot]",
                "partition_size = 67108864",
                'header_version = "4"',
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
    return load_device_profile("pacphone", devices_dir=tmp_path / "devices")


def test_existing_device_packs_default_has_hw_pac_false():
    for code in list_device_profiles(DEVICES_DIR):
        prof = load_device_profile(code, devices_dir=DEVICES_DIR)
        assert prof.has_hw_pac is False, code
        assert builder._should_pacstrip(prof) is True, code


def test_has_hw_pac_catalog_parsing(tmp_path: Path):
    prof_default = _make_profile(tmp_path, has_hw_pac=None)
    assert prof_default.has_hw_pac is False
    assert builder._should_pacstrip(prof_default) is True

    prof_pac = _make_profile(tmp_path, has_hw_pac=True)
    assert prof_pac.has_hw_pac is True
    assert builder._should_pacstrip(prof_pac) is False


def test_apply_pacstrip_stage_skips_when_has_hw_pac_true(tmp_path: Path):
    prof_pac = _make_profile(tmp_path, has_hw_pac=True)
    stages: list[tuple[str, int, str]] = []
    logs: list[str] = []

    with mock.patch("installer.builder._stripped_dsc") as m_strip_dsc, mock.patch(
        "installer.builder._pacstrip_programs"
    ) as m_strip_prog, mock.patch("installer.builder._copied_dsc", return_value=tmp_path / "native-dsc") as m_copy_dsc:
        res = builder._apply_pacstrip_stage(
            mock.MagicMock(),
            "private/preboot/Cryptexes/OS",
            tmp_path,
            prof_pac,
            use_touchid=False,
            stage=lambda k, p, msg: stages.append((k, p, msg)),
            log=logs.append,
        )
        assert res is None
        m_strip_dsc.assert_not_called()
        m_strip_prog.assert_not_called()
        m_copy_dsc.assert_not_called()
        assert any("Skipping pacstrip" in msg for _, _, msg in stages)

        # With Touch ID on a hardware-PAC device, copy native DSC without pacstripping.
        res_tid = builder._apply_pacstrip_stage(
            mock.MagicMock(),
            "private/preboot/Cryptexes/OS",
            tmp_path,
            prof_pac,
            use_touchid=True,
            stage=lambda k, p, msg: stages.append((k, p, msg)),
            log=logs.append,
        )
        assert res_tid == tmp_path / "native-dsc"
        m_strip_dsc.assert_not_called()
        m_strip_prog.assert_not_called()
        m_copy_dsc.assert_called_once()


def test_apply_pacstrip_stage_runs_when_has_hw_pac_false(tmp_path: Path):
    prof_nopac = _make_profile(tmp_path, has_hw_pac=False)
    fake_node = mock.MagicMock(hardlink_of=None)
    fake_tree = mock.MagicMock()
    fake_tree.get.return_value = fake_node
    out_dsc = tmp_path / "dsc-d421-stripped"
    out_dsc.mkdir()
    (out_dsc / "dyld_shared_cache_arm64e").write_bytes(b"dyld_v1")

    with mock.patch("installer.builder._dsc_files", return_value={"dyld_shared_cache_arm64e": mock.MagicMock()}), mock.patch(
        "installer.builder._stripped_dsc", return_value=out_dsc
    ) as m_strip_dsc, mock.patch("installer.builder._pacstrip_programs", return_value=42) as m_strip_prog:
        res = builder._apply_pacstrip_stage(
            fake_tree,
            "private/preboot/Cryptexes/OS",
            tmp_path,
            prof_nopac,
            use_touchid=False,
            stage=lambda _k, _p, _m: None,
            log=lambda _m: None,
        )
        assert res == tmp_path / "dsc-d421-stripped"
        m_strip_dsc.assert_called_once()
        m_strip_prog.assert_called_once()


def test_firmware_qcom_stock_layout_presets(tmp_path: Path):
    # Default Pixel 5 uses google-factory layout
    redfin_rules = load_firmware_rules("redfin", ("a620_zap.mdt",), DEVICES_DIR / "redfin", (DEVICES_DIR,), soc="sm7250")
    assert redfin_rules.layout == "google-factory"
    assert redfin_rules.image_zip == "image-redfin-*.zip"
    assert redfin_rules.modem == "radio-redfin-*.img"

    # Flat-images OEM pack inheriting base = "qcom"
    dev_dir = tmp_path / "oneplus8"
    dev_dir.mkdir()
    (dev_dir / "firmware.toml").write_text(
        'base = "qcom"\n'
        "[stock]\n"
        'layout = "flat-images"\n'
        'source = "OnePlus"\n'
        'modem = "NON-HLOS.bin"\n',
        encoding="utf-8",
    )
    flat_rules = load_firmware_rules("oneplus8", ("a650_zap.mdt",), dev_dir, (DEVICES_DIR,), soc="sm8250")
    assert flat_rules.layout == "flat-images"
    assert flat_rules.source == "OnePlus"
    assert flat_rules.image_zip == ""
    assert flat_rules.vendor == "vendor.img"
    assert flat_rules.modem == "NON-HLOS.bin"
    assert any(r.id == "gpu" for r in flat_rules.files)

    # Phone-only pull layout
    (dev_dir / "firmware.toml").write_text(
        'base = "qcom"\n[stock]\nlayout = "phone-only"\n',
        encoding="utf-8",
    )
    phone_rules = load_firmware_rules("oneplus8", (), dev_dir, (DEVICES_DIR,), soc="sm8250")
    assert phone_rules.layout == "phone-only"
    assert phone_rules.archive == "" and phone_rules.image_zip == "" and phone_rules.modem == ""

    # Unknown layout raises InstallerError
    (dev_dir / "firmware.toml").write_text(
        'base = "qcom"\n[stock]\nlayout = "bogus-layout"\n',
        encoding="utf-8",
    )
    with pytest.raises(InstallerError, match="unknown \\[stock\\]\\.layout"):
        load_firmware_rules("oneplus8", (), dev_dir, (DEVICES_DIR,), soc="sm8250")
