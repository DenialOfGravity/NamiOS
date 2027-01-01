"""Every phone the installer knows, and two made-up ones: v4 boot images and a chip that is not Qualcomm's. No phone needed."""

from __future__ import annotations

import dataclasses
import hashlib
import http.client
import json
import os
import shutil
import subprocess
import threading
import zipfile
from pathlib import Path

import pytest

from installer import InstallerError, REPO_ROOT, catalog, phone, releases
from installer.bootimg import BootImage, partition_of
from installer.builder import build_boot_image, payload_image
from installer.catalog import build_input_slots, list_device_profiles, load_device_profile
from installer.cli import build_parser, main as cli_main
from installer.device import flash_boot_image, flash_device, pull_from_device, read_boot_image, validate_write_partition
from installer.extract import extract_firmware
from installer.firmware import load_firmware_rules
from installer.kexts import KextManager
from installer.oss_pack import discover_local_oss_sources, find_staged_metal
from installer.scanner import scan_inputs
from installer.server import create_server
from installer.tests.test_engine import FakePhone, _phone, _tool, release
from installer.tests.test_installer import _make_minimal_macho_kernel_with_symtab, _make_synthetic_kext
from installer.twrp import build_twrp_zip

quiet = lambda *_a: None  # noqa: E731
QCOM_PHONES = ["barbet", "bramble", "flame", "redfin", "sunfish"]
PHONES = sorted([*QCOM_PHONES, "cheetah"])
FIRMWARE = ["abl", "xbl", "xbl_config", "tz", "hyp", "aop", "modem", "bluetooth", "dsp", "persist", "modemst1", "fsg", "vbmeta", "vendor", "super",
            "dtbo", "misc", "frp", "keymaster", "bootloader", "radio"]

VEGA = """
[device]
codename = "vega"
model = "Vega One"
vendor = "Example"
status = "experimental"
soc = "mt6989"
gpu = "Immortalis"
metal_bundle = "VegaMetal.bundle"
cpus = 8
cpu_clusters = ["E", "E", "E", "E", "P", "P", "P", "P"]
vtimer_intid = 27
ipi_sgi = 1
timebase_hz = 13000000

[display]
early_fb_pa = 0xf8000000
width = 1080
height = 2400
stride = 4320
refresh_hz = 120

[ios]
profile = "d421ap"
version = "27.3"
build = "24C69"
product_main = "iPhone12,3"
device_class_main = "d421ap"

[boot]
partition_size = 67108864
init_boot_partition_size = 8388608
vendor_boot_partition_size = 67108864
header_version = "4"
ramdisk_partition = "%s"
os_version = "14.0.0"
os_patch_level = "2024-03"
header_cmdline = "console=null"
avb_salt = "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff"
minimal_cmdline = ["debug=12", "serial=1", "cpus=8", "rd=ufsroot0"]

[firmware]
gpu_boot_files = ["csf.bin"]

[soc.addrs]
gicd = 0x0c000000
gicr = 0x0c040000
"""
VEGA_FIRMWARE = """
[stock]
source = "Example"
url = "https://example.com/{codename}"
archive = "{codename}_*.zip"
vendor = "vendor.img"

[phone]
persist = "nvdata"
persist_folders = { "calibration" = "tz/calibration" }
unique = ["nvram"]

[[files]]
id = "gpu"
label = "GPU firmware"
image = "vendor"
from = "firmware"
match = ["{gpu}"]
to = ["gpufw", "fw"]

[[files]]
id = "wifi"
label = "Wi-Fi"
image = "vendor"
from = "firmware/wlan"
match = ["WIFI_RAM_*.bin"]
to = ["fw/wlan"]
"""


@pytest.fixture(params=["init_boot", "vendor_boot"])
def vega(request, tmp_path: Path, monkeypatch) -> Path:
    """A copy of the repository's device packs with the made-up phone added; its NamiOS is in init_boot or vendor_boot."""
    repo = tmp_path / "repo"
    shutil.copytree(REPO_ROOT / "devices", repo / "devices")
    mine = repo / "devices" / "vega"
    mine.mkdir()
    (mine / "device.toml").write_text(VEGA % request.param)
    (mine / "firmware.toml").write_text(VEGA_FIRMWARE)
    (mine / "kexts.toml").write_text('[pack]\ndevice = "vega"\nstatus = "experimental"\nkexts = ["panel", "touch"]\n')
    shutil.copytree(REPO_ROOT / "tools", repo / "tools", ignore=shutil.ignore_patterns("__pycache__"))
    for name in ("xnu", "profiles", "kexts", "ios"):
        if (REPO_ROOT / name).exists():
            os.symlink(REPO_ROOT / name, repo / name)
    monkeypatch.setattr(catalog, "_DEVICES_DIR", repo / "devices")
    return repo


@pytest.fixture
def built(vega: Path, tmp_path: Path):
    """boot.img and the image with NamiOS in it, with two kexts."""
    prof, out = load_device_profile("vega"), tmp_path / "out"
    kern = _make_minimal_macho_kernel_with_symtab(tmp_path / "kernel.development.nami", more=("_nami_kext_early_init",))
    shim = tmp_path / "shim-Image.lz4"
    shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
    (out / "kexts").mkdir(parents=True)
    kexts = [_make_synthetic_kext(out / "kexts" / f"{n}.kext", name=n) for n in ("panel", "touch")]
    info = build_boot_image(kernel_path=kern, shim_lz4_path=shim, d421ap_adt_path=None, gpufw_dir=None, output_boot_img=out / "namios-vega-boot.img",
                            cmdline="a=1", kext_paths=kexts, repo_root=vega, log=quiet, device=prof)
    return prof, Path(info["path"]), payload_image(info), KextManager(tmp_path / "added", out, vega)


# ---- what may be written

@pytest.mark.parametrize("codename", PHONES)
def test_only_the_partitions_of_namios_can_be_written(codename: str):
    for part in ("userdata", "ios27", "boot", "boot_a", "boot_b"):
        validate_write_partition(part, codename)
    for part in [*FIRMWARE, *(f"{p}_a" for p in FIRMWARE), "init_boot", "init_boot_a", "vendor_boot_b", "recovery", "boot_c", "BOOT", "", "boot_a; reboot"]:
        with pytest.raises(InstallerError, match="SAFETY REFUSAL"):
            validate_write_partition(part, codename)


def test_v4_phones_add_only_the_partition_they_name(vega: Path):
    prof = load_device_profile("vega")
    other = {"init_boot": "vendor_boot", "vendor_boot": "init_boot"}[prof.payload_partition]
    validate_write_partition(prof.payload_partition + "_a", prof)
    for part in (other + "_a", *FIRMWARE):
        with pytest.raises(InstallerError, match="SAFETY REFUSAL"):
            validate_write_partition(part, prof)
    for version, name in (("3", prof.payload_partition), ("4", "vbmeta"), ("4", "abl")):      # nothing a pack says opens another partition
        odd = dataclasses.replace(prof, boot_header_version=version, boot_ramdisk_partition=name)
        assert odd.payload_partition == "boot" and odd.write_partitions == load_device_profile("redfin").write_partitions


def test_firmware_partitions_stay_closed_even_if_a_profile_lists_them():
    @dataclasses.dataclass(frozen=True)
    class Bad(catalog.DeviceProfile):
        write_partitions = frozenset(FIRMWARE) | {f"{p}_a" for p in FIRMWARE}

    base = load_device_profile("redfin")
    bad = Bad(**{f.name: getattr(base, f.name) for f in dataclasses.fields(base)})
    for part in ("abl_a", "xbl", "tz_a", "modem", "persist", "vbmeta_a"):
        with pytest.raises(InstallerError, match="SAFETY REFUSAL"):
            validate_write_partition(part, bad)


# ---- v4 images

def test_v4_images_and_their_kexts(built):
    prof, boot, payload, manager = built
    assert partition_of(boot) == ("boot", False) and partition_of(payload) == (prof.payload_partition, True)
    image = BootImage.open(payload)
    assert image.device == "vega" and image.partition == prof.payload_partition
    with pytest.raises(InstallerError, match="does not contain NamiOS"):
        BootImage.open(boot)

    assert [i["path"] for i in manager.listed()] == [str(payload)] and manager.listed()[0]["partition"] == prof.payload_partition
    seen = manager.describe(payload)
    ids = {k["name"]: k["file"] for k in seen["kexts"]}
    assert set(ids) == {"panel", "touch"}
    less = manager.save(payload, [ids["touch"]], log=quiet, out=payload.with_name("less.img"))
    assert [k["name"] for k in less["kexts"]] == ["touch"] and partition_of(Path(less["path"])) == (prof.payload_partition, True)
    assert Path(less["path"]).stat().st_size == payload.stat().st_size
    back = manager.save(Path(less["path"]), list(ids.values()), log=quiet, out=payload.with_name("back.img"))
    assert Path(back["path"]).read_bytes() == payload.read_bytes()


def test_v4_flashing(built, tmp_path: Path, monkeypatch):
    prof, boot, payload, _manager = built
    part = prof.payload_partition
    fake = FakePhone(monkeypatch, "fastboot", product="vega")
    with pytest.raises(InstallerError, match="cannot boot from RAM"):
        flash_device("ram-boot", boot_img=payload, runner=fake, expected_device="vega", log=quiet)
    with pytest.raises(InstallerError, match="cannot boot from RAM"):
        flash_device("ram-boot", boot_img=boot, runner=fake, expected_device="vega", log=quiet)
    with pytest.raises(InstallerError, match=f"starts NamiOS from {part}"):
        flash_boot_image(boot, "vega", True, tmp_path, log=quiet, runner=fake)
    with pytest.raises(InstallerError, match="starts NamiOS from boot"):
        flash_boot_image(payload, "redfin", True, tmp_path, log=quiet, runner=FakePhone(monkeypatch, "fastboot"))
    assert not fake.writes and not fake.log
    flash_boot_image(payload, "vega", True, tmp_path, log=quiet, runner=fake)
    assert fake.writes == [f"fastboot -s S1 flash {part}_b {payload}"]

    sparse = tmp_path / "root.simg"
    sparse.write_bytes(b"\x3a\xff\x26\xed" + bytes(64))
    with pytest.raises(InstallerError, match=f"also needs the {part} image"):
        flash_device("flash-full", boot_img=boot, sparse_img=sparse, confirmed=True, runner=fake, expected_device="vega", log=quiet)
    got = flash_device("flash-full", boot_img=boot, payload_img=payload, sparse_img=sparse, confirmed=True, runner=fake, expected_device="vega", log=quiet)
    assert [c[1:3] for c in got["commands"][:3]] == [["flash", "userdata"], ["flash", f"{part}_b"], ["flash", "boot_b"]]


def test_v4_zip_for_twrp(built, tmp_path: Path):
    prof, boot, payload, _manager = built
    root = tmp_path / "root.img"
    root.write_bytes(b"\1" * (1 << 20))
    build_twrp_zip(boot, root, tmp_path / "a.zip", partition_name="userdata", chunk_mib=1, log=quiet, device=prof, payload_img=payload)
    with zipfile.ZipFile(tmp_path / "a.zip") as zf:
        script, manifest = zf.read("META-INF/com/google/android/update-binary").decode(), json.loads(zf.read("manifest.json"))
        assert hashlib.sha256(payload.read_bytes()).hexdigest() == manifest["payload_sha256"]
    assert manifest["payload_partition"] == prof.payload_partition and prof.payload_partition in script and "vega" in script and "redfin" not in script
    (tmp_path / "update-binary").write_text(script)
    subprocess.run(["sh", "-n", tmp_path / "update-binary"], check=True)
    with pytest.raises(InstallerError):
        build_twrp_zip(boot, root, tmp_path / "b.zip", partition_name="userdata", chunk_mib=1, log=quiet, device=prof)


# ---- firmware rules

@pytest.mark.parametrize("codename", QCOM_PHONES)
def test_firmware_rules_of_the_phones_here(codename: str):
    prof = load_device_profile(codename)
    names = [n for r in prof.firmware.files for n in r.match]
    assert f"bdwlan*{codename}.bin" in names and prof.firmware.unique_files == ("modemst1.img", "modemst2.img", "fsg.img", "fsc.img")
    assert all(any(r.wants(f) for r in prof.firmware.of("vendor")) for f in prof.gpu_boot_fw_files)
    assert not any(p in n for p in QCOM_PHONES if p != codename for n in names)
    slots = {s.id: s for s in build_input_slots(prof)}
    assert codename in slots["pixel_factory"].where_to_get + " ".join(slots["pixel_factory"].accepted_formats)


def test_firmware_rules_of_cheetah():
    prof = load_device_profile("cheetah")
    assert prof.soc == "gs201" and prof.soc_vendor == "google"
    assert prof.boot_header_version == "4" and prof.boot_partition_size == 67108864
    assert prof.init_boot_partition_size == 8388608 and prof.vendor_boot_partition_size == 67108864
    assert prof.firmware.unique_files == ("efs.img", "efs_backup.img", "modem_userdata.img")
    assert prof.firmware.modem == ""
    assert all(any(r.wants(f) for r in prof.firmware.of("vendor")) for f in prof.gpu_boot_fw_files)
    slots = {s.id: s for s in build_input_slots(prof)}
    assert "cheetah" in slots["pixel_factory"].where_to_get + " ".join(slots["pixel_factory"].accepted_formats)


@pytest.mark.parametrize("rule,why", [
    ('from = "../etc"\nto = ["fw"]', "plain name"), ('from = "a b"\nto = ["fw"]', "plain name"), ('from = "firmware"\nto = ["../fw"]', "plain name"),
    ('from = "firmware"\nto = ["bin"]', "must start with"), ('from = "firmware"\nmatch = ["$(reboot)"]\nto = ["fw"]', "plain name"),
    ('from = "firmware"', "needs id"),
])
def test_firmware_rules_that_are_refused(tmp_path: Path, rule: str, why: str):
    (tmp_path / "firmware.toml").write_text(f'[[files]]\nid = "x"\nimage = "vendor"\n{rule}\n')
    with pytest.raises(InstallerError, match=why):
        load_firmware_rules("vega", (), tmp_path, ())


def test_firmware_rules_can_start_from_the_shared_ones(tmp_path: Path):
    text = 'base = "qcom"\nleave_out = ["camera"]\n[stock]\nmodem = "NON-HLOS.bin"\n[[files]]\nid = "ipa"\nimage = "vendor"\nfrom = "fw2"\nto = ["fw/ipa"]\n'
    (tmp_path / "firmware.toml").write_text(text)
    rules = load_firmware_rules("vega", ("a1_zap.mdt", "a1_zap.b02"), tmp_path, (REPO_ROOT / "devices",))
    by_id = {r.id: r for r in rules.files}
    assert rules.modem == "NON-HLOS.bin" and rules.vendor == "vendor.img" and "camera" not in by_id
    assert by_id["ipa"].source == "fw2" and by_id["gpu"].match == ("a1_zap.*",)
    (tmp_path / "firmware.toml").write_text(text.replace("camera", "nothing"))
    with pytest.raises(InstallerError, match="nothing"):
        load_firmware_rules("vega", (), tmp_path, (REPO_ROOT / "devices",))


@pytest.mark.skipif(not shutil.which("mke2fs"), reason="needs e2fsprogs")
def test_stock_firmware_of_a_phone_with_rules_of_its_own(vega: Path, tmp_path: Path):
    """An archive with the vendor image at its top, no modem image, and names of its own."""
    prof, src, inputs = load_device_profile("vega"), tmp_path / "src", tmp_path / "in"
    (src / "firmware/wlan").mkdir(parents=True)
    inputs.mkdir()
    for name, data in {"csf.bin": b"gpu", "adsp.mdt": b"no", "wlan/WIFI_RAM_1.bin": b"wifi", "wlan/notes.txt": b"no"}.items():
        (src / "firmware" / name).write_bytes(data)
    _tool("mke2fs", "-q", "-t", "ext4", "-d", src, tmp_path / "vendor.img", "8M")
    with zipfile.ZipFile(inputs / "vega_1.0.zip", "w") as zf:
        zf.write(tmp_path / "vendor.img", "vega_1.0/vendor.img")
    (inputs / "nvram.img").write_bytes(b"mine")

    scan = scan_inputs(input_dir=inputs, repo_root=vega, pf27_dir=tmp_path / "none", device=prof)
    slots = {s["id"]: s for s in scan["slots"]}
    assert slots["pixel_factory"]["status"] == "ready" and slots["pixel_factory"]["alias"] == "stock_firmware", scan["unrecognized"]
    stage = extract_firmware(slots["pixel_factory"]["artifacts"], slots["pixel_device_unique"]["artifacts"], tmp_path / "work", quiet, prof)
    assert {str(p.relative_to(stage)) for p in stage.rglob("*") if p.is_file()} == {"gpufw/csf.bin", "fw/csf.bin", "fw/wlan/WIFI_RAM_1.bin", "fw/rmtfs/nvram.img"}


def test_v2_phones_get_their_device_tree_from_the_stock_image(tmp_path: Path):
    from installer.bootimg import dtb_in
    from installer.extract import stock_dtb
    from installer.tools import run_tool
    for name, data in (("k", b"kernel"), ("r", b"ramdisk"), ("d", b"\xd0\x0d\xfe\xed" + bytes(60))):
        (tmp_path / name).write_bytes(data)
    run_tool("tools/agent/vendor/mkbootimg/mkbootimg.py", ["--header_version", "2", "--kernel", tmp_path / "k", "--ramdisk", tmp_path / "r",
                                                          "--dtb", tmp_path / "d", "--pagesize", "4096", "--output", tmp_path / "boot.img"])
    want = (tmp_path / "d").read_bytes()
    assert dtb_in((tmp_path / "boot.img").read_bytes()) == want
    with zipfile.ZipFile(tmp_path / "image-flame-1.zip", "w") as zf:
        zf.write(tmp_path / "boot.img", "boot.img")
    got = stock_dtb([{"kind": "image_zip", "path": str(tmp_path / "image-flame-1.zip"), "details": {}}], tmp_path / "out", load_device_profile("flame"))
    assert got.read_bytes() == want
    assert stock_dtb([], tmp_path / "out", load_device_profile("flame")) is None


def test_another_phones_stock_firmware_is_refused(tmp_path: Path):
    with zipfile.ZipFile(tmp_path / "bramble-up1a-factory-1.zip", "w") as zf:
        zf.writestr("bramble-up1a/radio-bramble-1.img", b"x")
        zf.writestr("bramble-up1a/image-bramble-up1a.zip", b"x")
    (tmp_path / "twrp-3.7.0-bramble.img").write_bytes(b"ANDROID!" + bytes(4096))
    for codename, count in (("redfin", 0), ("bramble", 1)):
        scan = scan_inputs(input_dir=tmp_path, repo_root=REPO_ROOT, pf27_dir=tmp_path / "none", device=load_device_profile(codename))
        slots = {s["id"]: s for s in scan["slots"]}
        assert len(slots["pixel_factory"]["artifacts"]) == len(slots["twrp_img"]["artifacts"]) == count
        assert len(scan["unrecognized"]) == 2 - 2 * count and all("Pixel 4a (5G)" in u["details"]["reason"] for u in scan["unrecognized"])


def test_the_metal_driver_of_a_phone(vega: Path, tmp_path: Path):
    for run, name in (("m1", "NamiMetal.bundle"), ("m2", "VegaMetal.bundle")):
        for d in (tmp_path / "builds" / "hmetal-mesa" / run / "bench" / name, tmp_path / "rootfs/System/Library/Extensions" / name):
            d.mkdir(parents=True)
            (d / name.split(".")[0]).write_bytes(b"x")
    assert load_device_profile("redfin").metal_bundle == "NamiMetal.bundle"
    for codename, name in (("vega", "VegaMetal"), ("flame", "NamiMetal")):
        bundle = load_device_profile(codename).metal_bundle
        assert find_staged_metal(tmp_path, bundle).parts[-2:] == (f"{name}.bundle", name)
        found = discover_local_oss_sources(vega, tmp_path, metal_bundle=bundle)
        assert f"{name}.bundle" in str(found["nami_metal"]), found


# ---- phones over USB

def test_wrong_phones_are_refused(tmp_path: Path, monkeypatch):
    boot = tmp_path / "b.img"
    boot.write_bytes(b"ANDROID!" + bytes(4096))
    for want, there in (("redfin", "bramble"), ("bramble", "redfin"), ("sunfish", "flame")):
        for mode in ("fastboot", "twrp"):
            fake = FakePhone(monkeypatch, mode, product=there)
            for call in (lambda: flash_device("ram-boot", boot_img=boot, runner=fake, expected_device=want, log=quiet),
                         lambda: flash_boot_image(boot, want, True, tmp_path, log=quiet, runner=fake),
                         lambda: read_boot_image(tmp_path, want, log=quiet, runner=fake),
                         lambda: pull_from_device(tmp_path / "p", log=quiet, runner=fake, expected_device=want)):
                with pytest.raises(InstallerError):
                    call()
            assert not fake.writes and not fake.log, (want, there, mode)
    with pytest.raises(InstallerError, match="does not support the phone 'walleye'"):
        flash_device("ram-boot", boot_img=boot, runner=FakePhone(monkeypatch, "fastboot", product="walleye"), expected_device="walleye", log=quiet)


@pytest.mark.parametrize("codename", ["bramble", "flame", "vega9"])
def test_a_running_phone_of_any_model(codename: str):
    s, _asked = _phone(lambda nonce, _n: [f"NAMI/1 kexts {nonce} 1/1\nkernel uuid=AA-BB version=27.3 abi=1 crc=0x1f device={codename}\n"])
    got = phone.ask("127.0.0.1", s.getsockname()[1], timeout=1.5, network="127.")
    s.close()
    assert got.state == "ok" and got.kernel["device"] == codename


# ---- the page and the command line

def _server(tmp_path: Path, **kw):
    httpd, state = create_server("127.0.0.1", 0, tmp_path / "in", tmp_path / "out", tmp_path / "work", pf27_dir=tmp_path / "none", **kw)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    def call(path, body=None):
        con = http.client.HTTPConnection(*httpd.server_address[:2], timeout=20)
        con.request("GET" if body is None else "POST", "/api/" + path, body and json.dumps(body),
                    {"Content-Type": "application/json", "X-Installer-Token": state.token})
        r = con.getresponse()
        return r.status, json.loads(r.read())
    return httpd, state, call


def test_choosing_the_phone(tmp_path: Path, monkeypatch):
    asked = []
    monkeypatch.setattr(releases, "recent", lambda: asked.append(1) or [release("v1", {}, "bramble"), release("v0", {}, "sunfish")])
    httpd, state, call = _server(tmp_path)
    try:
        got = call("devices")[1]
        assert got["selected"] == "redfin" and [d["codename"] for d in got["devices"]][0] == "redfin"
        assert sorted(d["codename"] for d in got["devices"]) == PHONES == list_device_profiles()
        (tmp_path / "out" / "build-summary.json").write_text(json.dumps({"device": "redfin", "outputs": {}}))
        assert call("status")[1]["last_build"] and call("status")[1]["device"] == "redfin"

        status, got = call("device/select", {"codename": "sunfish"})
        assert status == 200 and got["scan"]["device"] == "sunfish" and [d["codename"] for d in got["scan"]["devices"] if d["selected"]] == ["sunfish"]
        assert got["scan"]["last_build"] is None and not got["scan"]["unrecognized"]        # that build is for another phone
        assert any("sunfish" in f for s in got["scan"]["slots"] for f in s["accepted_formats"])
        assert call("flash", {"mode": "flash-full", "confirmed": True})[0] == 400
        assert call("release")[1]["release"]["tag"] == "v0"                                 # its own pack first, then the others'

        for bad in ("walleye", "", "../devices/redfin", None):
            assert call("device/select", {"codename": bad})[0] == 400
        assert state.profile.codename == "sunfish"
    finally:
        httpd.shutdown()
        httpd.server_close()

    for kw, want in (({}, "sunfish"), ({"device": "flame"}, "flame")):                      # kept for the next start
        httpd, state = create_server("127.0.0.1", 0, tmp_path / "in", tmp_path / "out", tmp_path / "work", pf27_dir=tmp_path / "none", **kw)
        httpd.server_close()
        assert state.profile.codename == want
    with pytest.raises(InstallerError, match="walleye"):
        create_server("127.0.0.1", 0, tmp_path / "in", tmp_path / "out", tmp_path / "work", pf27_dir=tmp_path / "none", device="walleye")


def test_no_change_of_phone_during_a_task(tmp_path: Path):
    httpd, state, call = _server(tmp_path)
    go = threading.Event()
    try:
        state.jobs.start("test", lambda _log, _stage: go.wait(20))
        status, got = call("device/select", {"codename": "flame"})
        assert status == 400 and "current task" in got["error"] and state.profile.codename == "redfin"
    finally:
        go.set()
        httpd.shutdown()
        httpd.server_close()


def test_the_command_line_takes_a_phone_everywhere(tmp_path: Path, monkeypatch, capsys):
    for words in (["probe"], ["pull"], ["pull-device"], ["build"], ["flash"], ["report"], ["check"], ["guide"], ["ui"], ["pack-oss"]):
        before, after = build_parser().parse_args(["--device", "flame", *words]), build_parser().parse_args([*words, "--device", "flame"])
        assert before.device == "flame" and "flame" in (getattr(after, "sub_device", None), after.device), words

    (tmp_path / "build-summary.json").write_text(json.dumps({"device": "redfin", "outputs": {}}))
    assert cli_main(["--device", "flame", "flash", "--mode", "flash-full", "--output", str(tmp_path), "--yes"]) != 0
    text = capsys.readouterr()
    assert "'redfin', not for 'flame'" in text.err + text.out
