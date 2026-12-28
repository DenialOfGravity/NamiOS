"""Rootless extractors for the user's Apple IPSWs and the phone's stock firmware.

Every extracted proprietary file lives strictly inside the user's build work directory
(never inside git). Nothing needs root or another program, on any system:
  - `aea.py` and namitool decrypt the IPSW's disk images and unpack its device tree
  - `sparse.py` and `ext4.py` read the vendor image, `sparse.py` and `fat.py` the modem's; `firmware.py` says what to take from them
"""

from __future__ import annotations

import os
import plistlib
import shutil
import tarfile
import zipfile
from pathlib import Path
from typing import Callable

from . import InstallerError, aea
from .catalog import (
    ACTIVE_DEVICE,
    DeviceProfile,
    MAIN_IPSW_DEFAULTS,
    TOUCHID_IPSW_DEFAULTS,
)
from .bootimg import dtb_in
from .ext4 import Ext4Image
from .fat import FatImage
from .firmware import UNIQUE_DIR, FirmwareRules
from .sparse import extract_fbpk_entry, is_fbpk, is_sparse, sparse_to_raw

LogFn = Callable[[str], None]
DTB_NAME = "boot.dtb"                                   # in a folder of firmware copied from a phone


def _extract_zip_member(zf: zipfile.ZipFile, member: str, dst: Path, log: LogFn) -> Path:
    info = zf.getinfo(member)
    if dst.is_file() and dst.stat().st_size == info.file_size:
        log(f"  cached {dst.name} ({info.file_size // (1024 * 1024)} MiB)")
        return dst
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(dst.suffix + ".part")
    log(f"  extracting {member} ({info.file_size // (1024 * 1024)} MiB)...")
    try:
        with zf.open(info, "r") as src, open(tmp, "wb") as out:
            shutil.copyfileobj(src, out, length=4 * 1024 * 1024)
        os.replace(tmp, dst)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise
    return dst


def decrypt_aea_dmg(aea_path: Path, out_dir: Path, log: LogFn) -> Path:
    """Decrypt a `.dmg.aea` that lies by itself in a folder."""
    target = out_dir / aea_path.name.removesuffix(".aea")
    if target.is_file():
        log(f"  cached decrypted {target.name} ({target.stat().st_size // (1024 * 1024)} MiB)")
        return target
    return aea.decrypt(aea_path, target, log)


def _ipsw_image(ipsw: Path, zf: zipfile.ZipFile, member: str, out_dir: Path, log: LogFn) -> Path:
    """One disk image of an IPSW, decrypted; an encrypted one is read inside the IPSW, not copied out first."""
    name = Path(member).name
    if not name.endswith(".aea"):
        return _extract_zip_member(zf, member, out_dir / name, log)
    target = out_dir / name.removesuffix(".aea")
    if target.is_file():
        log(f"  cached decrypted {target.name} ({target.stat().st_size // (1024 * 1024)} MiB)")
        return target
    info = zf.getinfo(member)
    if info.compress_type != zipfile.ZIP_STORED:
        copy = _extract_zip_member(zf, member, out_dir / name, log)
        try:
            return aea.decrypt(copy, target, log)
        finally:
            copy.unlink(missing_ok=True)
    return aea.decrypt(ipsw, target, log, member=info)


def extract_devicetree_adt(im4p_path: Path, out_adt: Path, log: LogFn) -> Path:
    """The raw Apple device tree (.adt) inside a DeviceTree.*.im4p."""
    log(f"  extracting Apple DeviceTree from {im4p_path.name}...")
    out_adt.parent.mkdir(parents=True, exist_ok=True)
    out_adt.write_bytes(aea.im4p_payload(im4p_path.read_bytes(), im4p_path.name))
    return out_adt


def extract_ipsw_main(
    ipsw_artifacts: list[dict],
    work_dir: Path,
    log: LogFn,
    device: DeviceProfile | None = None,
) -> dict[str, Path]:
    """Resolve and unpack the iOS 27.3 (24C69, iPhone12,3 / D421AP) DMGs and DeviceTree ADT.

    Returns dict with keys: os_dmg, sysos_dmg, appos_dmg, d421ap_adt.
    """
    out_dir = work_dir / "ipsw-main"
    out_dir.mkdir(parents=True, exist_ok=True)

    ipsw_zip = next((Path(a["path"]) for a in ipsw_artifacts if a["kind"] == "ipsw"), None)
    ipsw_dir = next((Path(a["path"]) for a in ipsw_artifacts if a["kind"] == "ipsw_dir"), None)
    dt_direct = next((Path(a["path"]) for a in ipsw_artifacts if a["kind"] == "devicetree"), None)

    if ipsw_zip:
        log(f"Unpacking main iOS 27.3 IPSW: {ipsw_zip.name}")
        with zipfile.ZipFile(ipsw_zip, "r") as zf:
            bm = plistlib.loads(zf.read("BuildManifest.plist"))
            manifest = {}
            for bi in bm.get("BuildIdentities", []):
                if str(bi.get("Info", {}).get("DeviceClass", "")).lower() == (device or ACTIVE_DEVICE).ios_device_class_main:
                    manifest = bi.get("Manifest", {})
                    break
            os_member = manifest.get("OS", {}).get("Info", {}).get("Path") or MAIN_IPSW_DEFAULTS["os_aea"]
            sys_member = manifest.get("Cryptex1,SystemOS", {}).get("Info", {}).get("Path") or MAIN_IPSW_DEFAULTS["sysos_aea"]
            app_member = manifest.get("Cryptex1,AppOS", {}).get("Info", {}).get("Path") or MAIN_IPSW_DEFAULTS["appos_dmg"]
            dt_member = (
                manifest.get("DeviceTree", {}).get("Info", {}).get("Path")
                or MAIN_IPSW_DEFAULTS["devicetree_im4p"]
            )

            os_dmg = _ipsw_image(ipsw_zip, zf, os_member, out_dir, log)
            sys_dmg = _ipsw_image(ipsw_zip, zf, sys_member, out_dir, log)
            app_dmg = _ipsw_image(ipsw_zip, zf, app_member, out_dir, log)
            adt_target = out_dir / "d421ap.adt"
            if adt_target.is_file() and adt_target.stat().st_size > 16384:
                log(f"  reusing cached DeviceTree ADT {adt_target.name}")
                adt_path = adt_target
            else:
                dt_raw = _extract_zip_member(zf, dt_member, out_dir / Path(dt_member).name, log)
                adt_path = extract_devicetree_adt(dt_raw, adt_target, log)
                dt_raw.unlink(missing_ok=True)
        return {
            "os_dmg": os_dmg,
            "sysos_dmg": sys_dmg,
            "appos_dmg": app_dmg,
            "d421ap_adt": adt_path,
        }

    if ipsw_dir:
        log(f"Using unpacked iOS 27.3 directory: {ipsw_dir}")
        os_dmg = ipsw_dir / MAIN_IPSW_DEFAULTS["os_dmg"]
        if not os_dmg.is_file():
            os_dmg = decrypt_aea_dmg(ipsw_dir / MAIN_IPSW_DEFAULTS["os_aea"], out_dir, log)
        sys_dmg = ipsw_dir / MAIN_IPSW_DEFAULTS["sysos_dmg"]
        if not sys_dmg.is_file():
            sys_dmg = decrypt_aea_dmg(ipsw_dir / MAIN_IPSW_DEFAULTS["sysos_aea"], out_dir, log)
        app_dmg = ipsw_dir / MAIN_IPSW_DEFAULTS["appos_dmg"]

        dt_src = dt_direct
        if dt_src is None:
            for cand in (
                ipsw_dir / "d421ap.adt",
                ipsw_dir / "DeviceTree.d421ap.adt",
                ipsw_dir / "DeviceTree.d421ap.im4p",
                ipsw_dir / "Firmware" / "all_flash" / "DeviceTree.d421ap.im4p",
            ):
                if cand.is_file():
                    dt_src = cand
                    break
        if dt_src is None:
            raise InstallerError(f"Missing D421AP DeviceTree (.adt or .im4p) in {ipsw_dir}")
        if dt_src.suffix.lower() == ".im4p":
            adt_path = extract_devicetree_adt(dt_src, out_dir / "d421ap.adt", log)
        else:
            adt_path = dt_src
        return {
            "os_dmg": os_dmg,
            "sysos_dmg": sys_dmg,
            "appos_dmg": app_dmg,
            "d421ap_adt": adt_path,
        }

    raise InstallerError("No valid iOS 27.3 (iPhone12,3 / 24C69) IPSW or unpacked DMG directory supplied.")


def extract_ipsw_touchid_sources(
    touchid_artifacts: list[dict],
    work_dir: Path,
    log: LogFn,
) -> dict[str, Path]:
    """Unpack iPhone14,6 24C69 OS + SystemOS DMGs (or return pre-relinked libBKDM1 + mesa plist)."""
    relinked = next((Path(a["path"]) for a in touchid_artifacts if a["kind"] == "relinked_bkdm1"), None)
    mesa_plist = next((Path(a["path"]) for a in touchid_artifacts if a["kind"] == "mesa_plist"), None)
    if relinked and mesa_plist:
        log(f"Using pre-relinked Touch ID files: {relinked.name} + {mesa_plist.name}")
        return {"libbkdm1": relinked, "mesa_plist": mesa_plist}

    ipsw_zip = next((Path(a["path"]) for a in touchid_artifacts if a["kind"] == "ipsw"), None)
    if not ipsw_zip:
        return {}

    out_dir = work_dir / "ipsw-touchid"
    out_dir.mkdir(parents=True, exist_ok=True)
    log(f"Unpacking Touch ID IPSW ({ipsw_zip.name}) for libBKDM1.dylib & biometrickitd.mesa...")
    with zipfile.ZipFile(ipsw_zip, "r") as zf:
        bm = plistlib.loads(zf.read("BuildManifest.plist"))
        manifest = bm["BuildIdentities"][0]["Manifest"]
        os_member = manifest.get("OS", {}).get("Info", {}).get("Path") or TOUCHID_IPSW_DEFAULTS["os_aea"]
        sys_member = (
            manifest.get("Cryptex1,SystemOS", {}).get("Info", {}).get("Path") or TOUCHID_IPSW_DEFAULTS["sysos_aea"]
        )
        os_dmg = _ipsw_image(ipsw_zip, zf, os_member, out_dir, log)
        sys_dmg = _ipsw_image(ipsw_zip, zf, sys_member, out_dir, log)
    return {"os_dmg": os_dmg, "sysos_dmg": sys_dmg}


# ---- the phone's firmware (stock archive, vendor and modem images, or folders made from them)

def _raw(image: Path, px_work: Path, log: LogFn) -> Path:
    if not is_sparse(image):
        return image
    raw = px_work / f"{image.stem}.raw.img"
    if not raw.is_file():
        log(f"  un-sparsing {image.name}...")
        sparse_to_raw(image, raw)
    return raw


def _take(image: Ext4Image | FatImage, kind: str, rules: FirmwareRules, stage: Path, px_work: Path) -> dict[str, int]:
    """Copy what the rules want from a mounted image to the stage; how many files each rule found."""
    counts = {}
    for rule in rules.of(kind):
        n = 0
        if not rule.match:
            if not isinstance(image, Ext4Image):
                raise InstallerError(f"Firmware rule {rule.id!r}: name the files to take from the {kind} image.")
            tmp = px_work / "folder"
            n = image.extract("/" + rule.source, tmp)
            for to in rule.to if n else ():
                shutil.copytree(tmp, stage / to, dirs_exist_ok=True)
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            for name, entry in image.files("/" + rule.source).items():
                if not rule.wants(name):
                    continue
                into = [stage / to / (name.lower() if rule.lower else name) for to in rule.to]
                into = [p for p in into if not (rule.only_missing and p.is_file())]
                data = image.read(entry) if into else b""
                for p in into:
                    p.parent.mkdir(parents=True, exist_ok=True)
                    p.write_bytes(data)
                n += bool(into)
        counts[rule.id] = n
    return counts


def _extract_vendor_img(vendor_img: Path, stage: Path, px_work: Path, rules: FirmwareRules, log: LogFn) -> None:
    log(f"  reading {vendor_img.name}...")
    with Ext4Image(_raw(vendor_img, px_work, log)) as image:
        counts = _take(image, "vendor", rules, stage, px_work)
    log("  vendor image: " + ", ".join(f"{k}={n}" for k, n in counts.items()))


def _extract_modem_img(modem_img: Path, stage: Path, px_work: Path, rules: FirmwareRules, log: LogFn) -> None:
    fat_img = _raw(modem_img, px_work, log)
    if is_fbpk(modem_img):                              # Google's radio pack
        fat_img = px_work / "modem.fat"
        if not fat_img.is_file():
            log(f"  unpacking the modem partition from {modem_img.name}...")
            extract_fbpk_entry(modem_img, fat_img, entry_name="modem")
    with FatImage(fat_img) as image:
        counts = _take(image, "modem", rules, stage, px_work)
    log("  modem image: " + ", ".join(f"{k}={n}" for k, n in counts.items()))


def _merge_fw_directory(src: Path, stage: Path, rules: FirmwareRules, log: LogFn) -> None:
    """Merge a folder of firmware files: laid out like the stage, as fw/ alone, with its files loose, or an unpacked vendor image."""
    log(f"  merging firmware folder {src}")
    for top in dict.fromkeys(t.split("/")[0] for r in rules.files for t in r.to):
        if (src / top).is_dir():
            shutil.copytree(src / top, stage / top, dirs_exist_ok=True)
    for sub in rules.fw_folders:
        if (src / sub).is_dir():
            shutil.copytree(src / sub, stage / "fw" / sub, dirs_exist_ok=True)

    def copy(rule, folder: Path) -> None:
        for f in sorted(folder.iterdir()):
            if f.is_file() and rule.wants(f.name):
                for to in rule.to:
                    dst = stage / to / (f.name.lower() if rule.lower else f.name)
                    if not (rule.only_missing and dst.is_file()):
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(f, dst)

    for rule in rules.loose():
        copy(rule, src)
    for root in (src, src / "vendor"):                  # an unpacked vendor image
        for rule in rules.of("vendor"):
            folder = root / rule.source
            if not folder.is_dir() or folder.relative_to(root).parts[0] in ("fw", "gpufw", "hexagon", "fpc", "tz"):
                continue
            if rule.match:
                copy(rule, folder)
            else:
                for to in rule.to:
                    shutil.copytree(folder, stage / to, dirs_exist_ok=True)


def stock_dtb(stock_artifacts: list[dict], out: Path, device: DeviceProfile) -> Path | None:
    """The device trees of the stock boot image. Phones with v2 boot images need them in every image."""
    data = b""
    for a in stock_artifacts:
        path, found = Path(a["path"]), a.get("details", {})
        if a["kind"] == "fw_dir" and (path / DTB_NAME).is_file():
            data = (path / DTB_NAME).read_bytes()
        elif a["kind"] in ("factory_zip", "image_zip"):
            with zipfile.ZipFile(path) as zf:
                inner = found.get("image_zip_entry")
                with zipfile.ZipFile(zf.open(inner) if inner else path) as images:
                    name = next((n for n in images.namelist() if n.rsplit("/", 1)[-1] == "boot.img"), None)
                    data = dtb_in(images.read(name)) if name else b""
        if data:
            out.mkdir(parents=True, exist_ok=True)
            (out / DTB_NAME).write_bytes(data)
            return out / DTB_NAME
    return None


def _untar(tar: Path, into: Path) -> Path:
    into.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar, "r:*") as tf:
        tf.extractall(into, members=[m for m in tf.getmembers() if not m.name.startswith("/") and ".." not in Path(m.name).parts])
    return into


def _merge_device_unique(artifacts: list[dict], stage: Path, px_work: Path, rules: FirmwareRules, log: LogFn) -> None:
    """Merge what belongs to this one phone: copies of its modem partitions, calibration data, soc0, speaker calibration."""
    if not artifacts:
        return
    log("Merging the phone's calibration and modem data...")
    (stage / UNIQUE_DIR).mkdir(parents=True, exist_ok=True)
    for art in artifacts:
        p = Path(art["path"])
        if art["kind"] == "rmtfs_img":
            shutil.copy2(p, stage / UNIQUE_DIR / p.name.lower())
        elif art["kind"] == "device_backup_tar":
            _merge_device_backup_dir(_untar(p, px_work / ("dev-" + p.stem)), stage, rules)
        elif art["kind"] == "device_backup_dir":
            _merge_device_backup_dir(p, stage, rules)


def _merge_device_backup_dir(src: Path, stage: Path, rules: FirmwareRules) -> None:
    for folder in (src / "rmtfs", src / UNIQUE_DIR, src):
        for name in rules.unique_files:
            if (folder / name).is_file():
                shutil.copy2(folder / name, stage / UNIQUE_DIR / name)

    trees = {to: [src / to, src / "persist" / name, *([src / name] if name == "sensors" else [])]
             for name, to in rules.persist_folders.items()}
    if rules.soc0:
        trees[rules.soc0] = [src / rules.soc0, src / "sys" / "devices" / "soc0", src / "soc0"]
    for to, places in trees.items():
        if place := next((d for d in places if d.is_dir()), None):
            shutil.copytree(place, stage / to, dirs_exist_ok=True)

    # Speaker calibration, for amplifiers that have one
    if cal := next((c for c in (src / "cs35l41-audio.cal", src / "fw" / "cs35l41-audio.cal") if c.is_file()), None):
        shutil.copy2(cal, stage / "fw" / cal.name)


def extract_firmware(
    stock_artifacts: list[dict],
    unique_artifacts: list[dict],
    work_dir: Path,
    log: LogFn,
    device: DeviceProfile | None = None,
) -> Path:
    """Put a phone's firmware and calibration into work_dir/firmware-stage/.

      gpufw/        -> into the boot image (--gpufw)
      fw/, hexagon/, fpc/, tz/  -> /private/var/local/ on the phone
    """
    prof = device or ACTIVE_DEVICE
    rules = prof.firmware
    stage, px_work = work_dir / "firmware-stage", work_dir / f"firmware-{prof.codename}"
    shutil.rmtree(stage, ignore_errors=True)            # never another phone's files, nor those of inputs that are gone
    stage.mkdir(parents=True)
    px_work.mkdir(parents=True, exist_ok=True)

    # 1. The whole stock archive wins over single images
    archive = next((a for a in stock_artifacts if a["kind"] == "factory_zip"), None)
    if archive:
        zp, found = Path(archive["path"]), archive["details"]
        log(f"Unpacking {prof.model} firmware from {zp.name}")
        with zipfile.ZipFile(zp) as zf:
            modem = found.get("radio_entry")
            modem_img = _extract_zip_member(zf, modem, px_work / Path(modem).name, log) if modem else None
            if inner := found.get("image_zip_entry"):
                inner_zip = _extract_zip_member(zf, inner, px_work / Path(inner).name, log)
                with zipfile.ZipFile(inner_zip) as z2:
                    vendor_img = _extract_zip_member(z2, rules.vendor, px_work / "vendor.img", log)
            else:
                vendor_img = _extract_zip_member(zf, found["vendor_entry"], px_work / "vendor.img", log)
        _extract_vendor_img(vendor_img, stage, px_work, rules, log)
        if modem_img:
            _extract_modem_img(modem_img, stage, px_work, rules, log)
    else:
        # 2. The vendor image, alone or in its ZIP, then the modem's: the vendor's copies of files win
        for a in stock_artifacts:
            if a["kind"] == "image_zip":
                with zipfile.ZipFile(a["path"]) as z2:
                    member = a["details"].get("vendor_entry", rules.vendor)
                    _extract_vendor_img(_extract_zip_member(z2, member, px_work / "vendor.img", log), stage, px_work, rules, log)
            elif a["kind"] == "vendor_img":
                _extract_vendor_img(Path(a["path"]), stage, px_work, rules, log)
        for a in stock_artifacts:
            if a["kind"] == "radio_img":
                _extract_modem_img(Path(a["path"]), stage, px_work, rules, log)

    # 3. Folders and archives of firmware files, on top
    for a in stock_artifacts:
        if a["kind"] == "fw_tar":
            _merge_fw_directory(_untar(Path(a["path"]), px_work / ("fw-" + Path(a["path"]).stem)), stage, rules, log)
        elif a["kind"] == "fw_dir":
            _merge_fw_directory(Path(a["path"]), stage, rules, log)

    # 4. What belongs to this one phone
    _merge_device_unique(unique_artifacts, stage, px_work, rules, log)

    missing = [f for f in prof.gpu_boot_fw_files if not (stage / "gpufw" / f).is_file()]
    if missing:
        raise InstallerError(f"The firmware has no {', '.join(missing)}, which the {prof.gpu} of the {prof.model} needs. "
                             f"Add the {prof.model}'s stock firmware, or copy the firmware from your phone.")
    shutil.rmtree(px_work, ignore_errors=True)          # several GiB
    return stage
