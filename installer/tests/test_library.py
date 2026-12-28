"""The Library: kexts here and in the releases, what counts as an update; and device packs the user adds. No phone, no network."""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from installer import InstallerError, REPO_ROOT, catalog, net, releases, window
from installer.catalog import add_device_pack, list_device_profiles, load_device_profile
from installer.device import pack_from_phone, probe_device, validate_write_partition
from installer.tests.test_devices import VEGA, VEGA_FIRMWARE, _server
from installer.tests.test_engine import FakePhone, release
from installer.tests.test_installer import _make_synthetic_kext

quiet = lambda *_a: None  # noqa: E731
OLD, NEW = "2026-01-01T00:00:00Z", "2026-02-01T00:00:00Z"
COMMUNITY = {"name": "MyTouch", "version": "1.1.0", "author": "someone", "description": "Touch", "license": "MIT", "source": "https://example.com/s",
             "kpi_abi_version": 1, "devices": ["bramble"], "verification": "host-only", "replaces": "", "tested_on": [], "category": "periph/touch",
             "download": {"url": "https://example.com/k", "sha256": "f" * 64, "size_bytes": 9}}


@pytest.fixture(autouse=True)
def _own_devices(monkeypatch, tmp_path: Path):
    monkeypatch.setenv("NAMI_DEVICES_DIR", str(tmp_path / "devices"))


@pytest.fixture
def app(tmp_path: Path, monkeypatch):
    monkeypatch.setattr(releases, "community", lambda *_a: [COMMUNITY])
    monkeypatch.setattr(releases, "recent", lambda: [])
    httpd, state, call = _server(tmp_path)
    yield state, call
    httpd.shutdown()
    httpd.server_close()


def _file(state, tmp_path: Path, name: str, version: str = "1.0.0", mark: str = ""):
    """A kext in the library. `mark`: another build of the same version."""
    path = _make_synthetic_kext(tmp_path / f"{name}{version}{mark}.kext", name=name, version=version)
    if mark:
        path.write_bytes(path.read_bytes() + mark.encode())
    return state.kexts.add([path])[0]


def test_what_counts_as_an_update(app, tmp_path: Path, monkeypatch):
    state, call = app
    old, new = _file(state, tmp_path, "NamiAMFI", mark="old"), hashlib.sha256(b"new").hexdigest()       # the same version in both releases
    same, mine, less = _file(state, tmp_path, "NamiFPC"), _file(state, tmp_path, "QcomSoC", mark="mine"), _file(state, tmp_path, "NamiRT5514", "0.9.0")
    other = _file(state, tmp_path, "Homemade")
    now = {"NamiAMFI": ("1.0.0", new), "NamiFPC": ("1.0.0", same.id), "QcomSoC": ("1.0.0", "a" * 64), "NamiRT5514": ("1.0.0", "b" * 64), "QcomAdrenoA6xx": ("1.0.0", "c" * 64)}
    monkeypatch.setattr(releases, "recent", lambda: [release("v2", now, date=NEW), release("v1", {"NamiAMFI": ("1.0.0", old.id), "NamiFPC": ("1.0.0", same.id)}, date=OLD)])
    (state.inputs_dir / "NamiOS release").mkdir()
    (state.inputs_dir / "NamiOS release" / "namios-oss-v1.tar.gz").write_bytes(b"x")
    status, got = call("library")
    assert status == 200 and not got["error"] and got["kernel"]["have"] == "v1" and got["kernel"]["latest"]["tag"] == "v2" and got["folder"] == str(state.kexts.folder)
    rows = {k["name"]: k for k in got["kexts"]}
    assert {n: rows[n]["state"] for n in (*now, "Homemade", "QcomSM7150Profile", "MyTouch")} == {
        "NamiAMFI": "update", "NamiFPC": "current", "QcomSoC": "local", "NamiRT5514": "update", "QcomAdrenoA6xx": "available",
        "Homemade": "local", "QcomSM7150Profile": "unavailable", "MyTouch": "available"}
    assert [f["tag"] for f in rows["NamiAMFI"]["files"]] == ["v1"] and rows["NamiFPC"]["files"][0]["tag"] == "v2" and rows["QcomSoC"]["files"][0]["tag"] == ""
    gpu, touch = rows["QcomAdrenoA6xx"], rows["MyTouch"]
    assert gpu["depends"] == ["QcomSoC", "QcomDisplayMDSS"] and "redfin" in gpu["phones"] and gpu["tested"] == ["redfin"] and gpu["latest"]["abi"] == 1 and not gpu["any"]
    assert rows["NamiAMFI"]["any"] and touch["phones"] == ["bramble"] and touch["community"]["author"] == "someone" and touch["depends"] is None
    # What the Kexts tab offers is what is downloaded here
    assert {f["name"] for f in call("kexts")[1]["files"]} == {n for n, k in rows.items() if k["files"]}

    assert call("kexts/delete", {"id": other.id})[0] == 200 and "Homemade" not in {k["name"] for k in call("library")[1]["kexts"]}
    for bad in (other.id, "", "../x"):
        assert call("kexts/delete", {"id": bad})[0] == 400
    assert less.path.is_file() and mine.path.is_file()


def test_the_library_without_internet_and_checking_again(app, tmp_path: Path, monkeypatch):
    state, call = app
    _file(state, tmp_path, "NamiAMFI")

    def offline():
        raise InstallerError("No internet.")
    monkeypatch.setattr(releases, "recent", offline)
    got = call("library")[1]
    assert got["error"] == "No internet." and got["checked"] == 0 and next(k for k in got["kexts"] if k["name"] == "NamiAMFI")["files"]
    asked = []
    monkeypatch.setattr(releases, "recent", lambda: asked.append(1) or [release("v1", {})])
    for path, count in (("library", 1), ("library", 1), ("library?check=1", 2), ("library", 2)):
        assert not call(path)[1]["error"] and len(asked) == count
    monkeypatch.setattr(releases, "recent", offline)
    assert call("library?check=1")[1]["error"] == "No internet."


def test_releases_are_read_with_their_manifests(monkeypatch):
    first, second = release("v1", {"A": ("1.0.0", "1" * 64)}, date=OLD), release("v2", {"A": ("1.0.0", "2" * 64)}, "bramble", NEW)
    sent = {}
    for rel in (first, second):
        raw = json.dumps(rel.pop("manifest")).encode()
        url = f"https://github.com/x/{rel['tag_name']}/release-manifest.json"
        rel["assets"].append({"name": "release-manifest.json", "browser_download_url": url, "size": len(raw), "digest": "sha256:" + hashlib.sha256(raw).hexdigest()})
        sent[url] = raw
    sent["https://api.github.com/repos/DenialOfGravity/NamiOS/releases?per_page=30"] = json.dumps([first, {**second, "draft": True, "tag_name": "v3"}, second]).encode()

    import io
    monkeypatch.setattr(net, "open_url", lambda url, *_a, **_k: io.BytesIO(sent[url]))
    releases._manifest.cache_clear()
    rels = releases.recent()
    assert [r["tag_name"] for r in rels] == ["v2", "v1"]
    assert releases.pick_for(rels, "redfin", ["bramble"])["tag"] == "v1" and releases.pick_for(rels, "flame", ["bramble", "redfin"])["kexts"][0]["abi"] == 1
    assert releases.kext_builds(rels) == {"2" * 64: {"tag": "v2", "at": 0}, "1" * 64: {"tag": "v1", "at": 1}}
    first["assets"][-1]["digest"] = "sha256:" + "0" * 64
    sent["https://api.github.com/repos/DenialOfGravity/NamiOS/releases?per_page=30"] = json.dumps([first]).encode()
    with pytest.raises(InstallerError, match="checksum"):
        releases.recent()


# ---- phones that are not in the list

def _pack(folder: Path, **change: str) -> Path:
    folder.mkdir(parents=True)
    text = VEGA % "init_boot"
    for old, new in change.items():
        assert old in text
        text = text.replace({"codename": 'codename = "vega"'}.get(old, old), new)
    (folder / "device.toml").write_text(text)
    (folder / "firmware.toml").write_text(VEGA_FIRMWARE)
    (folder / "kexts.toml").write_text('[pack]\ndevice = "vega"\nstatus = "experimental"\nkexts = ["NamiAMFI"]\n')
    return folder


def test_adding_a_phone(app, tmp_path: Path):
    state, call = app
    src = _pack(tmp_path / "my phone")
    status, got = call("devices/add", {"path": str(src)})
    assert status == 200 and got["added"] and got["scan"]["device"] == "vega" and state.profile.payload_partition == "init_boot"
    row = next(d for d in call("devices")[1]["devices"] if d["codename"] == "vega")
    assert row["added"] and row["selected"] and not any(d["added"] for d in call("devices")[1]["devices"] if d["codename"] != "vega")
    assert "vega" in next(k for k in call("library")[1]["kexts"] if k["name"] == "NamiAMFI")["phones"]
    from installer.tools import run_tool
    run_tool("tools/mkadt.py", [tmp_path / "adt", "--device", "vega", "--highmem"])
    assert (tmp_path / "adt").stat().st_size
    for part in ("abl_a", "xbl", "modem", "persist", "vendor_boot_a", "vbmeta"):        # a pack opens no other partition
        with pytest.raises(InstallerError, match="SAFETY REFUSAL"):
            validate_write_partition(part, "vega")
    assert call("devices/remove", {"codename": "redfin"})[0] == 400 and call("devices/remove", {"codename": "../devices"})[0] == 400
    status, got = call("devices/remove", {"codename": "vega"})
    assert status == 200 and got["scan"]["device"] == "redfin" and "vega" not in list_device_profiles() and src.is_dir()


@pytest.mark.parametrize("change,why", [
    ({"codename": 'codename = "../x"'}, "not valid"), ({"codename": 'codename = "a b"'}, "not valid"), ({"codename": 'codename = "redfin"'}, "already included"),
    ({"Vega One": "V$(reboot)"}, "not valid"), ({"Vega One": "V`x`"}, "not valid"), ({'"24C69"': '"24;x"'}, "not valid"), ({"[boot]": "[boots]"}, "cannot be used"),
])
def test_packs_that_are_refused(tmp_path: Path, change, why):
    with pytest.raises(InstallerError, match=why):
        add_device_pack(_pack(tmp_path / "p", **change))
    assert not (tmp_path / "devices").exists()
    (tmp_path / "empty").mkdir()
    with pytest.raises(InstallerError, match="not a device pack"):
        add_device_pack(tmp_path / "empty")


@pytest.mark.skipif(not shutil.which("dtc"), reason="needs dtc")
def test_a_pack_from_the_connected_phone(tmp_path: Path, monkeypatch):
    sys.path.insert(0, str(REPO_ROOT / "tools" / "tests"))
    from test_fdt_to_device import SM8250_DTS
    (tmp_path / "a.dts").write_text(SM8250_DTS)
    subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(tmp_path / "a.dtb"), str(tmp_path / "a.dts")], check=True, capture_output=True)
    fake = FakePhone(monkeypatch, "twrp", product="OnePlus8")
    head = bytearray(4096)
    head[:8], head[40] = b"ANDROID!", 2

    def runner(cmd, timeout=30):
        text = " ".join(cmd)
        out = (tmp_path / "a.dtb").read_bytes() if "cat /sys/firmware/fdt" in text else bytes(head) if "dd if=" in text else \
            b"100663296\n" if "getsize64 /dev/block/by-name/boot_b" in text else b"IN2013$(x)\nOnePlus\n" if "ro.product.model" in text else None
        return subprocess.CompletedProcess(cmd, 0, out, b"") if out is not None else fake(cmd, timeout)
    assert pack_from_phone(quiet, runner) == "oneplus8"
    prof = load_device_profile("oneplus8")
    assert (prof.model, prof.vendor, prof.boot_header_version, prof.boot_partition_size, prof.status) == ("IN2013(x)", "OnePlus", "2", 100663296, "experimental")
    assert probe_device(runner=runner, expected_device="oneplus8").matches_device          # it calls itself OnePlus8
    assert not (tmp_path / "devices" / "oneplus8" / "fdt").exists() and not fake.writes
    with pytest.raises(InstallerError, match="already a device pack"):
        pack_from_phone(quiet, runner)
    with pytest.raises(InstallerError, match="could not be read"):
        pack_from_phone(quiet, FakePhone(monkeypatch, "twrp", product="other"))
    with pytest.raises(InstallerError, match="Connect the phone in TWRP"):
        pack_from_phone(quiet, FakePhone(monkeypatch, "fastboot", product="other"))


def test_showing_folders(tmp_path: Path, monkeypatch, app):
    state, call = app
    shown = []
    monkeypatch.setattr(window, "show_folder", shown.append)
    for which in ("inputs", "output", "kexts"):
        assert call("show-folder", {"which": which})[0] == 200
    assert shown == [state.inputs_dir, state.output_dir, state.kexts.folder]


@pytest.mark.skipif(sys.platform != "linux", reason="the Linux way")
def test_showing_a_folder_in_the_file_manager(tmp_path: Path, monkeypatch):
    ran = []
    monkeypatch.setattr(window.subprocess, "Popen", lambda cmd, env, **_k: ran.append((cmd, env.get("LD_LIBRARY_PATH"))))
    monkeypatch.delenv("WSL_DISTRO_NAME", raising=False)
    monkeypatch.setenv("LD_LIBRARY_PATH", "/tmp/_MEI1")
    monkeypatch.setenv("LD_LIBRARY_PATH_ORIG", "/usr/lib/x")
    window.show_folder(tmp_path / "new")
    assert ran == [(["xdg-open", str(tmp_path / "new")], "/usr/lib/x")] and (tmp_path / "new").is_dir()

    def missing(*_a, **_k):
        raise FileNotFoundError("xdg-open")
    monkeypatch.setattr(window.subprocess, "Popen", missing)
    with pytest.raises(InstallerError, match="No file manager"):
        window.show_folder(tmp_path)


def test_added_packs_never_replace_the_ones_here(tmp_path: Path):
    shutil.copytree(REPO_ROOT / "devices" / "flame", tmp_path / "devices" / "redfin")
    assert load_device_profile("redfin").codename == "redfin" and catalog.device_dir("redfin") == REPO_ROOT / "devices" / "redfin"
