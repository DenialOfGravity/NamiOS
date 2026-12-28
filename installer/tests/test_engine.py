"""Tests for what replaced the Linux tools, and for the kext manager. No phone, no network, no Apple or Google file.

The disk images are made here; the ones that need e2fsprogs or mtools are skipped where those are missing.
"""

from __future__ import annotations

import base64
import hashlib
import http.client
import io
import json
import shutil
import socket
import struct
import subprocess
import threading
import time
import zipfile
from pathlib import Path

import pytest

from installer import InstallerError, REPO_ROOT, adhoc, aea, native, net, phone, platform_tools, releases
from installer import selftest as selftest_mod
from installer import bootimg
from installer.bootimg import BootImage
from installer.builder import build_boot_image
from installer.device import boot_checksum, boot_twrp_ram, flash_boot_image, flash_device, probe_device, read_boot_image, restart_to_fastboot
from installer.ext4 import Ext4Image
from installer.fat import FatImage
from installer.kexts import KextManager, _same, image_name, phone_key
from installer.phone import PhoneSystem
from installer.server import create_server
from installer.twrp import build_twrp_zip
from installer.tests.test_installer import _make_minimal_macho_kernel_with_symtab, _make_synthetic_kext

quiet = lambda *_a: None  # noqa: E731


def test_selftest(capsys):
    """APFS written and read back, the native helper, the build scripts, the page."""
    assert selftest_mod.run(), capsys.readouterr().out


# ---- Apple's archives

def test_p256_aes_and_gcm_known_answers():
    assert aea._mul(2, aea._G)[0] == 0x7CF27B188D034F7E8A52380304B51AC3C08969E277F21B35A60B48FC47669978     # 2G
    block = aea._aes256(bytes(range(32)))                                                                   # FIPS 197, C.3
    assert block(bytes.fromhex("00112233445566778899aabbccddeeff")).hex() == "8ea2b7ca516745bfeafc49904b496089"
    sealed = bytes.fromhex("cea7403d4d606b6e074ec5d3baf39d18d0d1c8a799996bf0265b98b5d48ab919")             # GCM spec, case 14
    assert aea._gcm_open(bytes(32), bytes(12), sealed) == bytes(16)
    with pytest.raises(InstallerError):
        aea._gcm_open(bytes(32), bytes(12), sealed[:-1] + b"\0")


# Made with pyca/cryptography's P-256 and AES-GCM: a throwaway receiver key (PKCS #8), and bytes(range(32)) sealed to it
RECEIVER = ("MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQggbrodrcFE8nezGCO7VSZd6ga+hwra0CArsJWM555Lg+hRANCAAQah2U5y6rMa+ox8ecc"
            "+S4qICUZbioFiSz1xCL9uS/IodEEaO6dKJMQu8+fPeAVL2BjkP6XHmVgpdqFpoAuWOEc")
ENC = "BJp4HKbQVafzDQyf+Hk2xzn2gW719ecrS5RkBLChqDsqwZ+EKUXqK/ZaoWSbKwL/eYVMjV7PzUA4YuipfqZsccE="
WRAPPED = "JAkVNe3rKnZSdsUh4hwTzfiVQ5Ugu2P70bfRAQ7FUQXx++kuE7mfhYgcPwZzOpC7"


def _aea_header(url: str) -> bytes:
    fields = {"com.apple.wkms.fcs-response": json.dumps({"enc-request": ENC, "wrapped-key": WRAPPED}), "com.apple.wkms.fcs-key-url": url}
    auth = b"".join(struct.pack("<I", len(k) + len(v) + 5) + k.encode() + b"\0" + v.encode() for k, v in fields.items())
    return b"AEA1" + bytes(4) + struct.pack("<I", len(auth)) + auth


def test_the_key_of_an_encrypted_archive(monkeypatch):
    asked = []

    def server(url, hosts, **_kw):
        asked.append((url, hosts))
        return io.BytesIO(RECEIVER.encode())
    monkeypatch.setattr(net, "open_url", server)
    head = _aea_header("https://wkms-public.apple.com/fcs-keys/x")
    assert aea.archive_key(io.BytesIO(head), "a.aea") == bytes(range(32))
    assert asked == [("https://wkms-public.apple.com/fcs-keys/x", aea.KEY_HOSTS)]
    with pytest.raises(InstallerError, match="not an Apple encrypted archive"):
        aea.archive_key(io.BytesIO(b"PK\3\4" + bytes(100)), "a.aea")


def test_nothing_is_fetched_from_other_hosts():
    for url in ("http://apple.com/x", "https://apple.com.example.org/x", "https://notapple.com/x", "file:///etc/passwd"):
        with pytest.raises(InstallerError, match="unexpected address"):
            net.open_url(url, ("apple.com",))
    redirect = net._SameHosts(("github.com",))
    with pytest.raises(InstallerError, match="unexpected address"):
        redirect.redirect_request(net.urllib.request.Request("https://github.com/a"), None, 302, "", {}, "https://evil.example/a")


# ---- the file systems in a phone's firmware

def _tool(*cmd: object) -> None:
    subprocess.run([str(c) for c in cmd], check=True, capture_output=True)


@pytest.mark.skipif(not shutil.which("mke2fs"), reason="needs e2fsprogs")
@pytest.mark.parametrize("features", ["extent,64bit", "^extent,^64bit,^has_journal", "extent,inline_data"])
def test_ext4(tmp_path: Path, features: str):
    src = tmp_path / "src"
    (src / "firmware/sub").mkdir(parents=True)
    want = {"a.bin": b"a" * 40, "big.bin": bytes(range(256)) * 9000, "sub/empty": b"", "sub/größe.txt": b"x" * 5000}
    for name, data in want.items():
        (src / "firmware" / name).write_bytes(data)
    (src / "firmware/many").mkdir()
    for i in range(600):                                # more than one directory block, and hashed
        (src / f"firmware/many/file-with-a-long-name-{i:04}").write_bytes(b"%d" % i)
    (src / "link").symlink_to("/vendor/firmware")
    (src / "firmware/alias.bin").symlink_to("a.bin")
    img = tmp_path / "v.img"
    _tool("mke2fs", "-q", "-t", "ext4", "-O", features, "-I", "256", "-d", src, img, "24M")
    with Ext4Image(img) as ext:
        assert ext.extract("link", tmp_path / "out") == len(want) + 600 + 1
        assert ext.extract("nothing/here", tmp_path / "none") == 0
    for name, data in {**want, "alias.bin": want["a.bin"], "many/file-with-a-long-name-0599": b"599"}.items():
        assert (tmp_path / "out" / name).read_bytes() == data, name


@pytest.mark.skipif(not shutil.which("mformat") or not shutil.which("mcopy"), reason="needs mtools")
@pytest.mark.parametrize("mib,bits", [(4, 12), (32, 16), (80, 32)])
def test_fat(tmp_path: Path, mib: int, bits: int):
    img, sectors = tmp_path / "m.img", mib * 2048
    with open(img, "wb") as f:
        f.truncate(mib << 20)
    _tool("mformat", "-i", img, "-T", sectors, "-h", 16, "-s", 63, "-c", 1 if bits == 32 else 4, *(["-F"] if bits == 32 else []), "::")
    data = {"modem.b00": bytes(range(256)) * 300, "A long file name.mbn": b"long", "EMPTY": b""}
    _tool("mmd", "-i", img, "::/image")
    for name, content in data.items():
        (tmp_path / name).write_bytes(content)
        _tool("mcopy", "-i", img, tmp_path / name, "::/image/")
    with FatImage(img) as fat:
        assert fat.bits == bits
        files = fat.files("IMAGE")
        assert {n: fat.read(e) for n, e in files.items()} == data
        assert fat.files("nothing") == {}


@pytest.mark.parametrize("reader", [Ext4Image, FatImage])
def test_other_images_are_refused(tmp_path: Path, reader):
    (tmp_path / "x.img").write_bytes(bytes(8192))
    with pytest.raises(InstallerError, match="is not"):
        reader(tmp_path / "x.img")


def test_adhoc_signature():
    """A library with room for one more load command gets a signature that covers every byte before it."""
    code = bytearray(0x5000)
    seg = lambda name, off, size: struct.pack("<II16s4Q4I", 0x19, 72, name, off, size, off, size, 5, 5, 0, 0)  # noqa: E731
    cmds = seg(b"__TEXT", 0, 0x4000) + seg(b"__LINKEDIT", 0x4000, 0x1000)
    code[:32] = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 2, 6, 2, len(cmds), 0, 0)
    code[32:32 + len(cmds)] = cmds
    out = adhoc.sign(bytes(code), "libX.dylib")
    at = out.index(struct.pack(">I", 0xFADE0C02))
    hashes, ident, _nspecial, ncode, limit = struct.unpack_from(">5I", out, at + 16)
    assert (ncode, limit) == (5, 0x5000) and out[at + ident:].startswith(b"libX.dylib\0")
    for i in range(ncode):
        assert out[at + hashes + 32 * i:][:32] == hashlib.sha256(out[i * 4096:(i + 1) * 4096]).digest()
    with pytest.raises(InstallerError, match="signed already"):
        adhoc.sign(out, "libX.dylib")


def test_twrp_zip_slices(tmp_path: Path):
    """Slices are compressed side by side; order, content and the zero slices must come out as if they were not."""
    mib = 1 << 20
    slices = [bytes([i]) * mib if i % 3 else bytes(mib) for i in range(9)] + [b"end" * 1000]
    (tmp_path / "boot").write_bytes(b"ANDROID!" + bytes(4088))
    (tmp_path / "root").write_bytes(b"".join(slices))
    build_twrp_zip(tmp_path / "boot", tmp_path / "root", tmp_path / "t.zip", chunk_mib=1, log=quiet)
    with zipfile.ZipFile(tmp_path / "t.zip") as zf:
        import gzip
        got = {int(n.split("-")[1].split(".")[0]): gzip.decompress(zf.read(n)) for n in zf.namelist() if n.endswith(".gz")}
        assert list(got) == sorted(got)
    assert got == {i: s for i, s in enumerate(slices) if any(s)}


def release(tag: str, kexts: dict, device: str = "redfin", date: str = "2026-01-01T00:00:00Z") -> dict:
    """A release as releases.recent() gives it. kexts: name -> (version, sha256)."""
    asset = lambda name: {"name": name, "browser_download_url": f"https://github.com/x/{name}", "size": 1, "digest": "sha256:0"}  # noqa: E731
    return {"tag_name": tag, "html_url": "https://github.com/x", "published_at": date, "prerelease": True, "draft": False,
            "assets": [asset(f"namios-kexts-{device}-{tag}.tar.gz"), asset(f"namios-oss-{tag}.tar.gz")],
            "manifest": {"device": device, "kpi_abi_version": 1, "git_sha": "x", "kexts": [
                {"name": n, "version": v, "size_bytes": 5, "sha256": sha, "kpi_abi_version": 1} for n, (v, sha) in kexts.items()]}}


# ---- boot images and kexts

@pytest.fixture
def system(tmp_path: Path):
    """An output folder with a boot image of two kexts, and the files of those and more."""
    kern = _make_minimal_macho_kernel_with_symtab(tmp_path / "kernel.development.nami", more=("_nami_kext_early_init",))
    shim = tmp_path / "shim-Image.lz4"
    shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
    out = tmp_path / "out"
    (out / "kexts").mkdir(parents=True)
    kext = lambda name, **kw: _make_synthetic_kext(tmp_path / f"{name}{kw.get('version', '')}.kext", name=name, **kw)  # noqa: E731
    files = {"panel": kext("panel", undef_symbol="_printf"), "touch": kext("touch")}      # by name, as the manager writes them
    img = out / "namios-redfin-boot.img"
    build_boot_image(kernel_path=kern, shim_lz4_path=shim, d421ap_adt_path=None, gpufw_dir=None, output_boot_img=img, cmdline="a=1",
                     enable_touchid=False, kext_paths=list(files.values()), repo_root=REPO_ROOT, log=quiet)
    for p in files.values():
        shutil.copy(p, out / "kexts")
    return KextManager(tmp_path / "added", out), img, kext


def test_kexts_can_be_left_out_and_put_back(system):
    manager, img, kext = system
    seen = manager.describe(img)
    assert seen["device"] == "redfin" and seen["can_change"] and seen["abi"] == 1
    ids = {k["name"]: k["file"] for k in seen["kexts"]}
    assert set(ids) == {"touch", "panel"} and all(ids.values())

    less = manager.save(img, [ids["panel"]], log=quiet)
    assert [k["name"] for k in less["kexts"]] == ["panel"] and Path(less["path"]) != img
    back = manager.save(Path(less["path"]), list(ids.values()), log=quiet, out=img.with_name("back.img"))
    assert Path(back["path"]).read_bytes() == img.read_bytes()
    none = manager.save(img, [], log=quiet, out=img.with_name("none.img"))
    assert none["kexts"] == [] and none["crc"] is None

    newer = manager.add([kext("touch", version="2.0.0")])[0]
    swapped = manager.save(img, [ids["panel"], newer.id], log=quiet, out=img.with_name("new.img"))
    assert {k["name"]: k["version"] for k in swapped["kexts"]} == {"panel": "1.2.3", "touch": "2.0.0"}


def test_an_image_whose_kext_files_are_elsewhere(system, monkeypatch):
    """An image read from a phone comes without them: its other kexts stay as they are, byte for byte."""
    manager, img, kext = system
    shutil.rmtree(img.parent / "kexts")
    assert [k["file"] for k in manager.describe(img)["kexts"]] == [None, None]
    parts = lambda path: dict(zip((k["name"] for k in BootImage.open(Path(path)).kexts), BootImage.open(Path(path)).kext_parts()))  # noqa: E731
    before, spans = parts(img), {e["name"]: e["text_rx"] for e in BootImage.open(img).manifest["entries"]}

    less = manager.save(img, [], keep=["touch"], log=quiet, out=img.with_name("less.img"))
    assert parts(less["path"]) == {"touch": before["touch"]}
    inside = BootImage.open(Path(less["path"]))
    base, _size, blob = inside.payload.segments[inside.kext_index]
    at, n = spans["panel"]
    assert inside.manifest["entries"][0]["text_rx"] == spans["touch"] and not any(blob[at - base:at - base + n])

    newer = manager.add([kext("panel", version="2.0.0", undef_symbol="_printf")])[0]
    swapped = manager.save(img, [newer.id], keep=["touch"], log=quiet, out=img.with_name("swapped.img"))
    assert [(k["name"], k["version"], bool(k["file"])) for k in swapped["kexts"]] == [("panel", "2.0.0", True), ("touch", "1.2.3", False)]
    assert parts(swapped["path"])["touch"] == before["touch"]
    again = manager.save(Path(swapped["path"]), [newer.id], keep=["touch"], log=quiet, out=img.with_name("again.img"))
    assert parts(again["path"]) == parts(swapped["path"])

    for ids, keep, why in (([newer.id], ["panel"], "twice"), ([], ["nothing"], "nothing is not in")):
        with pytest.raises(InstallerError, match=why):
            manager.save(img, ids, keep=keep, log=quiet)
    monkeypatch.setattr(bootimg, "_uses", lambda _va, _parts, others: set(others))
    with pytest.raises(InstallerError, match="touch calls panel directly"):
        manager.save(img, [], keep=["touch"], log=quiet)


def test_names_for_images():
    assert [image_name(n) for n in (" No NFC (test) 1.2 ", "a.img", "B.IMG")] == ["No NFC (test) 1.2.img", "a.img", "B.img"]
    for bad in ("", " ", "../x", "a/b", "a\\b", "a:b", ".hidden", "-x", "dot.", "con", "NUL.img", "x" * 101, "a\nb"):
        with pytest.raises(InstallerError, match="Invalid name"):
            image_name(bad)


def test_save_under_a_name(system):
    manager, img, _kext = system
    was = img.read_bytes()
    assert Path(manager.save(img, [], keep=["touch"], log=quiet, name="No panel")["path"]) == manager.output_dir / "No panel.img"
    assert manager.save_copy(img, "The same").read_bytes() == was
    for again in (lambda: manager.save(img, [], keep=["panel"], log=quiet, name="No panel"), lambda: manager.save_copy(img, "The same")):
        with pytest.raises(InstallerError, match="already"):
            again()
    assert [k["name"] for k in manager.describe(manager.output_dir / "No panel.img")["kexts"]] == ["touch"]


def test_an_image_that_is_tried_first(system):
    """It is not among the saved ones until the user keeps it, and there is only one."""
    manager, img, _kext = system
    first = manager.try_out(img, [], ["touch"], "one", log=quiet)
    second = manager.try_out(first, [], [], "two", log=quiet)       # made from the one it replaces
    assert manager.trial() == second and not first.exists() and manager.images() == [img]
    with pytest.raises(InstallerError, match="already"):
        manager.keep_trial(img.stem)
    kept = manager.keep_trial("mine")
    assert set(manager.images()) == {img, kept} and manager.trial() is None
    with pytest.raises(InstallerError, match="no longer exists"):
        manager.keep_trial("again")
    manager.try_out(img, [], [], "three", log=quiet)
    manager.drop_trial()
    assert manager.trial() is None and set(manager.images()) == {img, kept}


def test_what_was_seen_on_a_phone(system):
    manager, img, _kext = system
    sha = hashlib.sha256(img.read_bytes()).hexdigest()
    assert manager.seen() == {}
    manager.note("SERIAL1", "redfin", "_a", sha)
    manager.note("SERIAL2", "bramble", "_b", "0" * 64)
    assert manager.seen()[phone_key("SERIAL1")]["sha256"] == sha and len(manager.seen()) == 2
    assert not any(b"SERIAL" in p.read_bytes() for p in manager.phone_dir.iterdir())
    assert manager.with_checksum(sha) == img and manager.with_checksum("0" * 64) is None and manager.with_checksum("") is None


def test_every_phone_has_what_the_warnings_need():
    """The page says which feature is missing, by the kext's or the chip's."""
    manager = KextManager(Path("none"), Path("none"))
    phones, about = manager.phones(), manager.about()
    assert {"redfin", "bramble", "flame"} <= set(phones)
    for code, p in phones.items():
        assert p["kexts"] and set(p["kexts"]) <= set(about), code
        assert all(about[n]["feature"] for n in p["kexts"]), code
        assert all(m["category"] and m["feature"] and m["chip"] for m in p["missing"]), code
    assert not phones["redfin"]["missing"]


def test_direct_calls_between_kexts_are_found():
    """Branches both ways, page addresses and pointers; not what only looks close."""
    va, others = 0xfffffe0008800000, {"up": [(0xfffffe0008810000, 0x4000), (0xfffffe0008820000, 0x4000)], "down": [(0xfffffe00087f0000, 0x4000)]}
    code = lambda *ops: struct.pack(f"<{len(ops)}I", *ops)  # noqa: E731
    uses = lambda rx=b"", ro=b"": bootimg._uses(va, {"rx": rx, "ro": ro, "rw": b""}, others)  # noqa: E731
    nop = 0xD503201F
    assert uses(code(0x94000000 | 0x10000 >> 2, nop)) == {"up"}                         # bl +0x10000
    assert uses(code(nop, 0x14000000 | (-0x10004 >> 2) & 0x3FFFFFF)) == {"down"}        # b -0x10004
    assert uses(code(0x90000000 | (0x10 >> 2) << 5, nop)) == {"up"}                     # adrp +0x10 pages
    assert uses(code(0x90000000 | ((-0x10 >> 2) & 0x7FFFF) << 5, nop)) == {"down"}
    assert uses(ro=struct.pack("<2Q", 1, 0xfffffe0008823ff8)) == {"up"}
    assert uses(code(0x94000000 | 0x20000 >> 2, nop)) == set()                          # a branch into data is no branch
    assert uses(code(0x94000000 | 0x14000 >> 2, 0x94000001), struct.pack("<Q", 0xfffffe0008814000)) == set()


def test_two_builds_of_a_kext_are_told_apart(system):
    """Name and version are the same in every release, and a data kext has no code of its own that could differ."""
    manager, img, _kext = system
    parts = dict(zip((k["name"] for k in BootImage.open(img).kexts), BootImage.open(img).kext_parts()))["panel"]
    mine = next(f for f in manager.files() if f.name == "panel")
    assert _same(mine, parts)                           # although the linker filled in the address of _printf
    for where, at in (("rx", 4), ("ro", 90)):
        other = bytearray(parts[where])
        other[at] ^= 1
        assert not _same(mine, {**parts, where: bytes(other)}), where


def test_kexts_that_cannot_work_are_refused(system):
    manager, img, kext = system
    ids = [k["file"] for k in manager.describe(img)["kexts"]]
    before = hashlib.sha256(img.read_bytes()).digest()
    other_abi, private, again = (manager.add([k])[0] for k in (
        kext("newabi", kpi_abi=9), kext("private", undef_symbol="_nobody_has_this"), kext("touch", version="3.0.0")))
    for chosen, why in (([*ids, other_abi.id], "kernel interface 9"), ([private.id], "_nobody_has_this"), ([*ids, again.id], "twice"),
                        (["0" * 64], "missing from")):
        with pytest.raises(InstallerError, match=why):
            manager.save(img, chosen, log=quiet)
    assert hashlib.sha256(img.read_bytes()).digest() == before
    (img.parent / "junk.kext").write_bytes(b"no kext")
    with pytest.raises(InstallerError, match="not a NamiOS kext"):
        manager.add([img.parent / "junk.kext"])


def test_a_kernel_with_built_in_drivers_cannot_be_changed(tmp_path: Path, system):
    manager, img, _kext = system
    kern = _make_minimal_macho_kernel_with_symtab(tmp_path / "old-kernel")
    old = img.with_name("old-boot.img")
    build_boot_image(kernel_path=kern, shim_lz4_path=tmp_path / "shim-Image.lz4", d421ap_adt_path=None, gpufw_dir=None, output_boot_img=old,
                     cmdline="", enable_touchid=False, repo_root=REPO_ROOT, log=quiet)
    assert not manager.describe(old)["can_change"]
    with pytest.raises(InstallerError, match="built in"):
        manager.save(old, [], log=quiet)


# ---- a phone that runs NamiOS

def _phone(answers):
    """A UDP server on this computer; answers(question, how many so far) -> datagrams."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    s.settimeout(3)
    asked: list[str] = []

    def serve() -> None:
        while True:
            try:
                q, who = s.recvfrom(2000)
            except OSError:
                return
            asked.append(q.decode())
            for a in answers(q.decode().split()[3], len(asked)):
                s.sendto(a.encode(), who)
    threading.Thread(target=serve, daemon=True).start()
    return s, asked


def test_phone_tells_its_kexts():
    kext = "kext name={} version=1.0.0 abi=1 flags=0x0 state=loaded code=0x{:08x}\n"

    def answers(nonce, count):
        if count == 1:                                  # the first answer got lost
            return []
        return ["NAMI/1 kexts 00000000 1/1\nkernel uuid=WRONG\n", f"NAMI/1 kexts {nonce} 2/2\n" + kext.format("B", 2),
                f"NAMI/1 kexts {nonce} 1/2\nkernel uuid=AA-BB version=27.3 abi=1 crc=0x1f device=redfin\nfuture thing=1\n" + kext.format("A", 1)]
    s, asked = _phone(answers)
    got = phone.ask("127.0.0.1", s.getsockname()[1], timeout=1.5, network="127.")
    s.close()
    assert (got.state, got.kernel["uuid"], got.crc, got.codes) == ("ok", "AA-BB", 0x1F, {"A": 1, "B": 2})
    assert len(asked) == 2


def test_phones_that_cannot_tell():
    s, asked = _phone(lambda _n, _c: ["hello"])
    port = s.getsockname()[1]
    assert phone.ask("127.0.0.1", port, timeout=0.3, network="127.").state == "silent"
    asked.clear()
    assert phone.ask("127.0.0.1", port, timeout=0.3).state == "none" and not asked     # not the phone's network: nothing is sent
    s.close()


def test_find_the_image_the_phone_runs(system):
    import zlib
    manager, img, _kext = system
    b = BootImage.open(img)
    codes = {k["name"]: zlib.crc32(b"".join(p.values())) for k, p in zip(b.kexts, b.kext_parts())}
    there = PhoneSystem("ok", {"uuid": b.kernel_uuid, "crc": hex(b.manifest["manifest_crc32"])},
                        [{"name": n, "code": f"0x{c:08x}"} for n, c in codes.items()])
    assert manager.find(there) == img
    there.kexts[0]["code"] = "0x00000001"               # another build of the same kext
    assert manager.find(there) is None


# ---- writing to a phone (all of it pretended)

class FakePhone:
    def __init__(self, monkeypatch, mode: str, product: str = "redfin", slot: str = "b", unlocked: str = "yes") -> None:
        monkeypatch.setattr("installer.device.find_executable", lambda names: names[0] if not names[0].endswith(".exe") else None)
        self.mode, self.product, self.slot, self.unlocked = mode, product, slot, unlocked
        self.boot, self.pushed, self.writes = b"old boot image", b"", []
        self.log, self.away, self.returns = [], 0, True     # how often it is asked in vain while it restarts; whether it comes back

    def __call__(self, cmd, timeout=30):
        text = " ".join(cmd)
        out, err = b"", b""
        if text == "adb devices -l":
            out = {"twrp": b"List\nS1 recovery\n", "android": b"List\nS1 device\n"}.get(self.mode, b"List\n")
        elif text.endswith("reboot bootloader"):
            self.log.append(text)
            self.mode, self.away = "fastboot" if self.returns else "gone", 2
        elif text.startswith("fastboot boot "):
            self.log.append(text)
        elif text == "fastboot devices" and self.away:
            self.away -= 1
        elif text == "fastboot devices":
            out = b"S1 fastboot\n" if self.mode == "fastboot" else b""
        elif "getprop ro.product.device" in text:
            out = f"{self.product}\n{self.product}\n_{self.slot}\n".encode()
        elif "getvar" in text:
            err = f"{cmd[-1]}: { {'product': self.product, 'unlocked': self.unlocked, 'current-slot': self.slot}[cmd[-1]]}\n".encode()
        elif "cat /dev/block/by-name/boot" in text:
            out = self.boot
        elif "sha256sum /dev/block" in text:
            out = hashlib.sha256(self.boot).hexdigest().encode() + b"  /dev/block/x\n"
        elif " push " in text:
            self.pushed = Path(cmd[-2]).read_bytes()
        elif "sha256sum /tmp" in text:
            out = hashlib.sha256(self.pushed).hexdigest().encode()
        elif "dd if=" in text or " flash " in text:
            self.writes.append(text)
        return subprocess.CompletedProcess(cmd, 0, out, err)


def test_write_a_boot_image_in_twrp_saves_the_old_one(tmp_path: Path, monkeypatch):
    fake = FakePhone(monkeypatch, "twrp")
    (tmp_path / "new.img").write_bytes(b"ANDROID! new")
    got = flash_boot_image(tmp_path / "new.img", "redfin", True, tmp_path / "saved", log=quiet, runner=fake)
    assert got["boot_partition"] == "boot_b" and Path(got["backup"]).read_bytes() == b"old boot image"
    assert len(fake.writes) == 1 and "of=/dev/block/by-name/boot_b " in fake.writes[0] and fake.pushed == b"ANDROID! new"


def test_write_a_boot_image_in_fastboot(tmp_path: Path, monkeypatch):
    fake = FakePhone(monkeypatch, "fastboot", slot="a")
    (tmp_path / "new.img").write_bytes(b"ANDROID! new")
    flash_boot_image(tmp_path / "new.img", "redfin", True, tmp_path, log=quiet, runner=fake)
    assert fake.writes == [f"fastboot -s S1 flash boot_a {tmp_path / 'new.img'}"]


@pytest.mark.parametrize("phone_is,confirmed,why", [
    ({"mode": "twrp"}, False, "confirmation"), ({"mode": "twrp", "product": "bramble"}, True, "bramble"),
    ({"mode": "fastboot", "unlocked": "no"}, True, "locked"), ({"mode": "none"}, True, "Connect the phone"),
    ({"mode": "twrp", "slot": ""}, True, "slot"),
])
def test_no_write_when_something_is_wrong(tmp_path: Path, monkeypatch, phone_is, confirmed, why):
    fake = FakePhone(monkeypatch, **phone_is)
    (tmp_path / "new.img").write_bytes(b"ANDROID! new")
    with pytest.raises(InstallerError, match=why):
        flash_boot_image(tmp_path / "new.img", "redfin", confirmed, tmp_path, log=quiet, runner=fake)
    assert not fake.writes


@pytest.mark.parametrize("mode", ["fastboot", "twrp", "android"])
def test_start_from_memory(tmp_path: Path, monkeypatch, mode):
    """Only fastboot mode can do it; the installer gets the phone there. TWRP itself starts the same way."""
    monkeypatch.setattr("installer.device.time.sleep", lambda _s: None)
    img = tmp_path / "new.img"
    img.write_bytes(b"ANDROID! new")
    for go in (lambda f: flash_device("ram-boot", boot_img=img, log=quiet, runner=f), lambda f: boot_twrp_ram(img, log=quiet, runner=f)):
        fake = FakePhone(monkeypatch, mode)
        go(fake)
        assert fake.log == [*([] if mode == "fastboot" else ["adb -s S1 reboot bootloader"]), f"fastboot boot {img}"] and not fake.writes


@pytest.mark.parametrize("phone_is,returns,why,restarts", [
    ({"mode": "twrp", "product": "bramble"}, True, "bramble", 0), ({"mode": "none"}, True, "Connect", 0),
    ({"mode": "twrp", "unlocked": "no"}, True, "locked", 1), ({"mode": "twrp"}, False, "did not appear", 1),
])
def test_no_start_from_memory_when_something_is_wrong(tmp_path: Path, monkeypatch, phone_is, returns, why, restarts):
    clock = iter(range(0, 10000, 10))
    monkeypatch.setattr("installer.device.time.sleep", lambda _s: None)
    monkeypatch.setattr("installer.device.time.monotonic", lambda: next(clock))
    fake = FakePhone(monkeypatch, **phone_is)
    fake.returns = returns
    (tmp_path / "new.img").write_bytes(b"ANDROID! new")
    with pytest.raises(InstallerError, match=why):
        flash_device("ram-boot", boot_img=tmp_path / "new.img", log=quiet, runner=fake)
    assert len(fake.log) == restarts


def test_restart_to_fastboot(monkeypatch):
    monkeypatch.setattr("installer.device.time.sleep", lambda _s: None)
    monkeypatch.setattr(phone, "restart", lambda: pytest.fail("a pretended phone must never restart a real one"))
    for mode, restarts in (("fastboot", 0), ("twrp", 1), ("android", 1)):
        fake = FakePhone(monkeypatch, mode)
        assert restart_to_fastboot("redfin", quiet, fake).mode == "fastboot" and len(fake.log) == restarts
    for wrong, why in (({"mode": "none"}, "Connect"), ({"mode": "twrp", "product": "bramble"}, "connected phone is 'bramble'")):
        fake = FakePhone(monkeypatch, **wrong)
        with pytest.raises(InstallerError, match=why):
            restart_to_fastboot("redfin", quiet, fake)
        assert not fake.log


def test_checksum_of_the_boot_slot(monkeypatch):
    for mode, slot, want in (("twrp", "b", hashlib.sha256(b"old boot image").hexdigest()), ("twrp", "", ""), ("fastboot", "b", "")):
        fake = FakePhone(monkeypatch, mode, slot=slot)
        assert boot_checksum(probe_device(runner=fake), fake) == want


def test_a_running_phone_is_told_to_restart():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    s.settimeout(0.3)
    assert not phone.restart("127.0.0.1", s.getsockname()[1])       # not the phone's network: nothing is sent
    with pytest.raises(TimeoutError):
        s.recv(100)
    assert phone.restart("127.0.0.1", s.getsockname()[1], network="127.") and s.recv(100) == b"reboot"
    s.close()


def test_a_cut_off_copy_of_the_boot_image_is_refused(tmp_path: Path, monkeypatch):
    fake = FakePhone(monkeypatch, "twrp")

    def cut(cmd, timeout=30):
        r = fake(cmd, timeout)
        return subprocess.CompletedProcess(cmd, 0, r.stdout[:-3], b"") if "cat /dev" in " ".join(cmd) else r
    with pytest.raises(InstallerError, match="not complete"):
        read_boot_image(tmp_path, "redfin", log=quiet, runner=cut)
    assert not list(tmp_path.iterdir())


# ---- downloads and the page

def test_a_damaged_download_is_not_kept(tmp_path: Path, monkeypatch):
    def download(_url, dst, _hosts, _progress=None):
        dst.write_bytes(b"content")
        return dst
    monkeypatch.setattr(net, "download", download)
    good = {"name": "a.tar.gz", "url": "https://github.com/x", "sha256": hashlib.sha256(b"content").hexdigest()}
    assert releases.fetch(good, tmp_path, log=quiet).read_bytes() == b"content"
    for bad, why in (({"sha256": "0" * 64, "name": "b.tar.gz"}, "damaged"), ({"sha256": ""}, "no checksum"), ({"name": "../../.."}, "file name")):
        with pytest.raises(InstallerError, match=why):
            releases.fetch({**good, **bad}, tmp_path, log=quiet)
    assert [p.name for p in tmp_path.iterdir()] == ["a.tar.gz"]


def test_platform_tools_only_after_agreeing(tmp_path: Path, monkeypatch):
    monkeypatch.setattr(platform_tools, "default_data_dir", lambda: tmp_path)
    monkeypatch.setattr(platform_tools.sys, "platform", "linux")
    fetched = []

    def download(url, dst, _hosts, _progress=None):
        fetched.append(url)
        with zipfile.ZipFile(dst, "w") as zf:
            for n in ("platform-tools/adb", "platform-tools/fastboot", "platform-tools/../../evil", "other/file"):
                zf.writestr(n, b"x")
        return dst
    monkeypatch.setattr(net, "download", download)
    with pytest.raises(InstallerError, match="terms"):
        platform_tools.install(False, log=quiet)
    assert not fetched
    folder = platform_tools.install(True, log=quiet)
    assert sorted(p.name for p in folder.iterdir()) == ["adb", "fastboot"]
    assert sorted(p.name for p in tmp_path.iterdir()) == ["platform-tools"] and not (tmp_path.parent / "evil").exists()


def test_the_page_answers_only_to_its_own_address(tmp_path: Path):
    httpd, _state = create_server("127.0.0.1", 0, tmp_path / "in", tmp_path / "out", tmp_path / "work", pf27_dir=tmp_path / "none")
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        port = httpd.server_address[1]
        for host, status in ((f"127.0.0.1:{port}", 200), (f"localhost:{port}", 200), (f"evil.example:{port}", 403)):
            for method, path in (("GET", "/"), ("GET", "/api/ping")):
                con = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                con.request(method, path, headers={"Host": host})
                r = con.getresponse()
                body = r.read()
                assert r.status == status, (host, path)
                assert status == 200 or b"token" not in body.lower()
                con.close()
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_the_kext_page_and_what_it_refuses(tmp_path: Path, system, monkeypatch):
    manager, img, _kext = system
    monkeypatch.setattr("installer.server.probe_device", lambda: pytest.fail("no phone is needed for this"))
    httpd, state = create_server("127.0.0.1", 0, tmp_path / "in", manager.output_dir, tmp_path / "work", pf27_dir=tmp_path / "none")
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    def post(path, **body):
        con = http.client.HTTPConnection(*httpd.server_address[:2], timeout=10)
        con.request("POST", path, json.dumps(body), {"Content-Type": "application/json", "X-Installer-Token": state.token})
        r = con.getresponse()
        return r.status, json.loads(r.read())
    try:
        trial = state.kexts.try_out(img, [], ["touch"], "try", log=quiet)
        status, answer = post("/api/kexts/start", image=str(trial), write=True, confirmed=True)
        assert status >= 400 and "Save the image first" in answer["error"] and not state.jobs.snapshot()["running"]
        now = state.kext_state(running=str(trial))
        assert now["trial"]["name"] == "try" and now["phone_image"]["path"] == str(trial) and [i["path"] for i in now["images"]] == [str(img)]
        assert post("/api/kexts/trial", keep=False)[0] == 200 and not trial.exists()
        assert state.kext_state(running=str(trial))["phone_image"] is None      # the phone still runs it
        state.kexts.note("S1", "redfin", "_a", hashlib.sha256(img.read_bytes()).hexdigest())
        assert state.kext_state()["phone_image"]["path"] == str(img) and state.kext_state(running="-")["phone_image"] is None
        assert state.kext_state(key="another phone")["phone_image"] is None
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_kexts_for_a_phone_without_a_pack_of_its_own(tmp_path: Path, system, monkeypatch):
    """Kexts are built per chip, so another phone's pack serves; what it lacks is named."""
    manager, _img, kext = system
    httpd, state = create_server("127.0.0.1", 0, tmp_path / "in", manager.output_dir, tmp_path / "work", pf27_dir=tmp_path / "none")
    httpd.server_close()
    pack = tmp_path / "pack"
    pack.mkdir()
    for p in (kext("panel"), kext("touch")):
        shutil.copy(p, pack)
    monkeypatch.setattr(state.kexts, "phones", lambda: {"flame": {"model": "Pixel 4", "kexts": ["touch", "nfc"]}, "redfin": {"model": "Pixel 5", "kexts": []}})
    monkeypatch.setattr(releases, "recent", lambda: [release("v1", {})])
    monkeypatch.setattr(releases, "fetch", lambda *_a, **_k: pack)
    got = state.get_kexts_for("flame", quiet, quiet)
    assert ([k["name"] for k in got["added"]], got["not_there"], got["device"], got["tag"]) == (["touch"], ["nfc"], "flame", "v1")
    with pytest.raises(InstallerError, match="not supported"):
        state.get_kexts_for("walleye", quiet, quiet)


def test_a_closed_window_is_noticed(tmp_path: Path):
    """The packaged program ends when its last window has been closed for a while, unless a job runs."""
    httpd, state = create_server("127.0.0.1", 0, tmp_path / "in", tmp_path / "out", tmp_path / "work", pf27_dir=tmp_path / "none")
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        assert not state.jobs.abandoned(0)              # no window yet
        s = socket.create_connection(httpd.server_address[:2])
        s.sendall(b"GET /api/events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
        assert b"snapshot" in s.recv(65536) + s.recv(65536)
        assert not state.jobs.abandoned(0)
        s.close()
        end = time.monotonic() + 8
        while not state.jobs.abandoned(0) and time.monotonic() < end:
            time.sleep(0.1)
        assert state.jobs.abandoned(0) and not state.jobs.abandoned(60)
        state.jobs.running = True
        assert not state.jobs.abandoned(0)
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_native_decoder_refuses_damaged_data():
    with native.Decoder() as decode, pytest.raises(InstallerError, match="damaged"):
        decode("lzfse", base64.b64decode("YnZ4MgAAAAAA"), 100)
