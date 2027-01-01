"""End-to-end rootless NamiOS build pipeline (APFS rootfs + AVB boot.img + TWRP ZIP).

Runs the repository's own scripts in this process (`tools.py`): tools/mkapfs.py, mkadt.py, mkpayload.py,
launchd-fips-noverify.py, ios27root/gen-launchd-plist.py, dsc-relink.py and agent/vendor/{mkbootimg,avb}. The iOS
system is put together in memory (`rootfs.py`) from Apple's disk images (`apfs.py`) and written straight into
the APFS image, so the same build works on Linux, macOS and Windows with nothing else installed. Everything
proprietary comes from the user and stays outside git.
"""

from __future__ import annotations

import concurrent.futures
import datetime
import gzip
import importlib
import json
import os
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from collections.abc import Collection
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import InstallerError, REPO_ROOT, __version__, adhoc, native
from .catalog import (
    ACTIVE_DEVICE,
    DEFAULT_ADT_CONFIG,
    DeviceProfile,
    build_bringup_cmdline,
    build_cmdline,
    kexts_for_others,
    load_device_profile,
    phone_kexts,
)
from .apfs import ApfsVolume, read_volume
from .extract import extract_ipsw_main, extract_ipsw_touchid_sources, extract_firmware, stock_dtb
from .oss_pack import (
    TOYBOX_LINKS,
    find_staged_kernel,
    find_staged_kext_sdk,
    find_staged_kexts,
    resolve_oss_bundle,
    sha256_file,
)
from .rootfs import HostFile, Rootfs, programs
from .scanner import scan_inputs
from .sparse import raw_to_sparse
from .tools import run_tool
from .twrp import build_twrp_zip

LogFn = Callable[[str], None]
StageFn = Callable[[str, int, str], None]  # (stage_id, overall_percent, detail)


@dataclass
class BuildConfig:
    input_dir: Path
    output_dir: Path
    work_dir: Path
    device: str = ACTIVE_DEVICE.codename
    bringup: bool = False          # True: build RAM-bootable bring-up boot.img only (zero proprietary files required)
    partition_name: str = "userdata"  # "userdata" (single-boot default) or "ios27"
    apfs_size_gb: int = 36
    enable_touchid: bool = True  # auto-downgraded to False if Touch ID IPSW/files not provided
    make_twrp_zip: bool = True
    make_sparse_img: bool = False  # optional rootfs.simg for direct fastboot flash
    keep_raw_apfs: bool = False    # keep 36+ GiB raw .apfs.img alongside TWRP ZIP
    auto_clean: bool = True        # delete work/ temporary files after a successful build
    gzip_level: int = 1
    extra_bootargs: list[str] = field(default_factory=list)
    extra_input_paths: list[Path] = field(default_factory=list)
    kexts_dir: Path | None = None
    kext_paths: list[Path] = field(default_factory=list)
    dtb_path: Path | None = None   # required for Android boot header v2 devices (e.g. flame, sunfish)
    repo_root: Path = REPO_ROOT
    pf27_dir: Path | None = None


def _load_kext_linker(repo_root: Path = REPO_ROOT):
    import importlib.util

    if "nami_kext_link" in sys.modules:
        return sys.modules["nami_kext_link"]
    link_py = repo_root / "tools" / "nami-kext-link.py"
    if not link_py.is_file():
        raise InstallerError(f"Missing required kext prelinker: {link_py}")
    spec = importlib.util.spec_from_file_location("nami_kext_link", link_py)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["nami_kext_link"] = mod
    spec.loader.exec_module(mod)
    return mod


def _is_kext_archive(path: Path) -> bool:
    lname = path.name.lower()
    return path.is_file() and (
        lname.endswith((".tar.gz", ".tgz", ".tar.xz", ".tar.bz2", ".tar", ".zip"))
    )


def _unpack_kext_archive(archive_path: Path, dest_dir: Path) -> list[Path]:
    """Safely extract `*.kext` modules from a kext pack archive (.tar.gz/.tgz/.tar/.zip), verifying manifest SHA-256 if present."""
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    dest_dir.mkdir(parents=True, exist_ok=True)
    lname = archive_path.name.lower()
    if lname.endswith(".zip"):
        if not zipfile.is_zipfile(archive_path):
            raise InstallerError(f"Not a valid kext pack zip archive: {archive_path}")
        with zipfile.ZipFile(archive_path, "r") as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                parts = Path(info.filename).parts
                if info.filename.startswith("/") or ".." in parts:
                    raise InstallerError(f"Refusing unsafe path in kext archive {archive_path.name}: {info.filename}")
                out = dest_dir / info.filename
                out.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(info, "r") as src, open(out, "wb") as dst:
                    shutil.copyfileobj(src, dst)
    else:
        try:
            with tarfile.open(archive_path, "r:*") as tf:
                for m in tf.getmembers():
                    if not m.isfile():
                        continue
                    parts = Path(m.name).parts
                    if m.name.startswith("/") or ".." in parts:
                        raise InstallerError(f"Refusing unsafe path in kext archive {archive_path.name}: {m.name}")
                    fobj = tf.extractfile(m)
                    if fobj is None:
                        continue
                    out = dest_dir / m.name
                    out.parent.mkdir(parents=True, exist_ok=True)
                    with open(out, "wb") as dst:
                        shutil.copyfileobj(fobj, dst)
        except InstallerError:
            raise
        except Exception as exc:
            raise InstallerError(f"Failed to unpack kext archive {archive_path}: {exc}") from exc

    extracted = sorted(p for p in dest_dir.rglob("*.kext") if p.is_file())
    if not extracted:
        raise InstallerError(f"No *.kext modules found inside archive: {archive_path}")

    # Verify kexts-pack-manifest.json SHA-256 digests when present
    manifests = sorted(dest_dir.rglob("kexts-pack-manifest.json"))
    if manifests:
        mf_path = manifests[0]
        try:
            mf = json.loads(mf_path.read_text(encoding="utf-8"))
        except Exception as exc:
            raise InstallerError(f"Invalid kexts-pack-manifest.json in {archive_path.name}: {exc}") from exc
        by_fname = {p.name: p for p in extracted}
        for rec in mf.get("kexts", []):
            fn = rec.get("filename")
            want_sha = rec.get("sha256")
            if not fn:
                continue
            fp = by_fname.get(fn)
            if fp is None:
                raise InstallerError(f"Kext pack {archive_path.name} missing declared kext: {fn}")
            if want_sha:
                got_sha = sha256_file(fp)
                if got_sha != want_sha:
                    raise InstallerError(
                        f"Kext pack {archive_path.name} SHA-256 mismatch for {fn}: {got_sha} != {want_sha}"
                    )
    return extracted


def collect_dropin_kexts(
    oss_root: Path | None = None,
    slot_artifacts: list[dict[str, Any]] | None = None,
    kexts_dir: Path | None = None,
    kext_paths: list[Path] | None = None,
    work_dir: Path | None = None,
    skip: Collection[str] = (),
) -> list[Path]:
    """Collect and deduplicate drop-in `.kext` files from OSS pack, inputs slot, `--kexts`, and `--kext`.

    Accepts individual `.kext` files, folders of `*.kext` files, or release kext pack archives
    (`namios-kexts-*.tar.gz` / `.tgz` / `.tar` / `.zip`). Later explicit sources override staged
    OSS kexts with the same filename cleanly. Kexts named in `skip` are left out of release packs (those for other phones),
    but not when the user names a file.
    """
    unpack_base = (work_dir / "kexts-unpack") if work_dir is not None else None
    unpack_idx = 0

    def _expand_archive(arch: Path) -> list[Path]:
        nonlocal unpack_idx, unpack_base
        if unpack_base is None:
            unpack_base = Path(tempfile.mkdtemp(prefix="namios-kexts-unpack-"))
        unpack_idx += 1
        stem = arch.name.replace("/", "_")
        return _unpack_kext_archive(arch, unpack_base / f"{unpack_idx:02d}-{stem}")

    raw: list[Path] = []
    if oss_root is not None:
        raw.extend(k for k in find_staged_kexts(oss_root) if k.stem not in skip)
    for art in slot_artifacts or []:
        p = Path(art["path"])
        kind = art.get("kind", "")
        if kind in ("kext_pack_tar", "kext_pack_zip") or _is_kext_archive(p):
            raw.extend(k for k in _expand_archive(p) if k.stem not in skip)
        elif p.is_file() and p.suffix.lower() == ".kext":
            raw.append(p)
    if kexts_dir is not None:
        kd = Path(kexts_dir)
        if _is_kext_archive(kd):
            raw.extend(_expand_archive(kd))
        elif kd.is_dir():
            raw.extend(sorted(p for p in kd.glob("*.kext") if p.is_file()))
        else:
            raise InstallerError(f"Drop-in kexts directory or archive not found: {kd}")
    for kp in kext_paths or []:
        p = Path(kp)
        if _is_kext_archive(p):
            raw.extend(_expand_archive(p))
        elif p.is_dir():
            raw.extend(sorted(f for f in p.glob("*.kext") if f.is_file()))
        elif p.is_file():
            raw.append(p)
        else:
            raise InstallerError(f"Drop-in kext path not found: {p}")

    # Deduplicate by basename so explicit user kexts cleanly override staged OSS kexts of the same name
    by_name: dict[str, Path] = {}
    for p in raw:
        by_name[p.name] = p
    return [by_name[k] for k in sorted(by_name)]


def validate_kexts_for_kernel(
    kernel_path: Path,
    kext_paths: list[Path],
    repo_root: Path = REPO_ROOT,
    exports_dir: Path | None = None,
    log: LogFn = print,
) -> list[dict[str, Any]]:
    """Pre-validate drop-in `.kext` ABI version and KPI symbols against `kernel_path` before building."""
    if not kext_paths:
        return []
    nkl = _load_kext_linker(repo_root)
    exp = exports_dir
    if exp is None:
        cand = repo_root / "xnu" / "src" / "config"
        if cand.is_dir():
            exp = cand
    try:
        _, info = nkl.prelink_kexts(
            kernel_path=kernel_path,
            kext_paths=[str(p) for p in kext_paths],
            base_va=0xFFFFFE0008800000,
            exports_dir=exp,
        )
    except Exception as exc:
        raise InstallerError(f"Drop-in kext pre-build validation failed: {exc}") from exc
    for w in info.get("warnings", []):
        log(f"  warning: {w}")
    for k in info["kexts"]:
        log(f"  validated kext {k['name']}@{k['version']} (abi={k['kpi_abi_version']}, {k['relocs']} relocs)")
    return list(info["kexts"])


def clean_work_dir(work_dir: Path, log: LogFn | None = None) -> int:
    """Delete all temporary extracted/cached files inside work_dir. Returns bytes freed."""
    if not work_dir.is_dir():
        return 0
    freed = 0
    for item in list(work_dir.iterdir()):
        try:
            if item.is_dir() and not item.is_symlink():
                for f in item.rglob("*"):
                    if f.is_file() and not f.is_symlink():
                        freed += f.stat().st_size
                shutil.rmtree(item)
            else:
                if item.is_file() and not item.is_symlink():
                    freed += item.stat().st_size
                item.unlink(missing_ok=True)
        except OSError:
            pass
    if log:
        log(f"Cleaned work directory ({freed / (1024**3):.2f} GiB freed)")
    return freed


def dir_size_bytes(path: Path) -> int:
    """Return total apparent file bytes inside a directory (fast, symlink-safe)."""
    if not path.is_dir():
        return 0
    total = 0
    for dp, _dns, fns in os.walk(path):
        for fn in fns:
            try:
                st = os.lstat(os.path.join(dp, fn))
                if stat.S_ISREG(st.st_mode):
                    total += st.st_size
            except OSError:
                pass
    return total


DSC_DIR = "System/Library/Caches/com.apple.dyld"
_SHARED_DIR_MODES = {"private/var/local/hmetal/cache": 0o1777, "private/var/db/hakios-metal-cache": 0o1777}


def _pacstrip_programs(tree: Rootfs, out_dir: Path, log: LogFn) -> int:
    """Rewrite every arm64e program and library that is a file of its own (namitool macho-list)."""
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)
    found = [(path, node) for path, node in programs(tree.walk()) if not path.rsplit("/", 1)[-1].startswith("dyld_shared_cache")]
    log(f"  copying {len(found)} arm64e programs out of the disk images...")

    def fetch(i: int) -> Path:
        copy = out_dir / f"{i:05d}"
        with open(copy, "wb") as f:
            found[i][1].source.copy_to(f)
        return copy

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
        copies = list(ex.map(fetch, range(len(found))))
    names = out_dir / "list.txt"
    names.write_text("".join(f"{c}\n" for c in copies), encoding="utf-8", newline="\n")
    out = native.run(["macho-list", str(names)], "Rewriting the arm64e programs failed", log)
    for (_path, node), copy in zip(found, copies):
        node.source = HostFile(copy)
    log(f"  {out.strip().splitlines()[-1]}")
    return len(found)


def _stripped_dsc(files: dict[str, Any], out_dir: Path, what: str, log: LogFn) -> Path:
    """The dyld shared cache with its arm64e code rewritten, in `out_dir`; kept between builds."""
    if (out_dir / "dyld_shared_cache_arm64e").is_file():
        log(f"  reusing the rewritten {what} from {out_dir}")
        return out_dir
    if "dyld_shared_cache_arm64e" not in files:
        raise InstallerError(f"The IPSW's SystemOS image does not contain the {what}.")
    tmp = out_dir.with_name(out_dir.name + ".tmp")
    if tmp.exists():
        shutil.rmtree(tmp)
    tmp.mkdir(parents=True)
    log(f"  copying and rewriting the {what} ({len(files)} files)...")

    def fetch(name: str) -> None:
        with open(tmp / name, "wb") as f:
            files[name].copy_to(f)

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
        list(ex.map(fetch, files))
    native.run(["cache-in-place", *(str(tmp / n) for n in sorted(files))], f"Rewriting the {what} failed", log)
    if out_dir.exists():
        shutil.rmtree(out_dir)
    os.replace(tmp, out_dir)
    return out_dir


def _dsc_files(tree: Rootfs, base: str) -> dict[str, Any]:
    folder = tree.get(f"{base}/{DSC_DIR}" if base else DSC_DIR)
    names = folder.children if folder is not None else {}
    return {n: (c.hardlink_of or c).source for n, c in names.items() if n.startswith("dyld_shared_cache_arm64e")}


def _should_pacstrip(prof: DeviceProfile) -> bool:
    """Return True when arm64e binaries & DSC must be PAC-stripped (default; opt-out via [device].has_hw_pac)."""
    return not prof.has_hw_pac


def _copied_dsc(files: dict[str, Any], out_dir: Path, what: str, log: LogFn) -> Path:
    """Copy stock arm64e dyld shared cache files to `out_dir` without pacstrip (hardware-PAC devices)."""
    if (out_dir / "dyld_shared_cache_arm64e").is_file():
        log(f"  reusing native {what} from {out_dir}")
        return out_dir
    if "dyld_shared_cache_arm64e" not in files:
        raise InstallerError(f"The IPSW's SystemOS image does not contain the {what}.")
    tmp = out_dir.with_name(out_dir.name + ".tmp")
    if tmp.exists():
        shutil.rmtree(tmp)
    tmp.mkdir(parents=True)
    log(f"  copying native {what} ({len(files)} files, hardware PAC)...")

    def fetch(name: str) -> None:
        with open(tmp / name, "wb") as f:
            files[name].copy_to(f)

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
        list(ex.map(fetch, files))
    if out_dir.exists():
        shutil.rmtree(out_dir)
    os.replace(tmp, out_dir)
    return out_dir


def _apply_pacstrip_stage(
    tree: Rootfs,
    cryptex: str,
    work_dir: Path,
    prof: DeviceProfile,
    use_touchid: bool,
    stage: Callable[[str, int, str], None],
    log: LogFn,
) -> Path | None:
    """Rewrite DSC + arm64e programs with pacstrip, or skip cleanly on hardware-PAC devices (SYS-68)."""
    if _should_pacstrip(prof):
        stage("stage_rootfs", 40, "Copying and rewriting the dyld shared cache...")
        dsc_cache_dir = _stripped_dsc(
            _dsc_files(tree, cryptex), work_dir / "dsc-d421-stripped", "dyld shared cache", log
        )
        for name in _dsc_files(tree, cryptex):
            node = tree.get(f"{cryptex}/{DSC_DIR}/{name}")
            assert node is not None
            (node.hardlink_of or node).source = HostFile(dsc_cache_dir / name)

        stage("pacstrip", 50, "Rewriting the arm64e programs...")
        _pacstrip_programs(tree, work_dir / "programs", log)
        return dsc_cache_dir

    stage("stage_rootfs", 40, "Keeping native arm64e dyld shared cache (hardware PAC)...")
    log("  keeping native arm64e dyld shared cache ([device].has_hw_pac = true)")
    stage("pacstrip", 50, "Skipping pacstrip (device has hardware PAC)...")
    log("  skipping arm64e program pacstrip ([device].has_hw_pac = true)")
    if use_touchid:
        return _copied_dsc(_dsc_files(tree, cryptex), work_dir / "dsc-d421-native", "dyld shared cache", log)
    return None


def _prepare_touchid_files(
    touchid_sources: dict[str, Path],
    main_dsc_dir: Path,
    deployed_launchd_plist: Path,
    work_dir: Path,
    repo_root: Path,
    log: LogFn,
    *,
    pacstrip: bool = True,
) -> tuple[Path, Path]:
    """Produce (libBKDM1.dylib, alt_launchd.plist) for Touch ID (FS-07: sweetdsc=6)."""
    out_dir = work_dir / "touchid-stage"
    out_dir.mkdir(parents=True, exist_ok=True)
    out_dylib = out_dir / "libBKDM1.dylib"
    out_plist = out_dir / "launchd.plist"

    if "libbkdm1" in touchid_sources and "mesa_plist" in touchid_sources:
        shutil.copy2(touchid_sources["libbkdm1"], out_dylib)
        run_tool(
            "tools/ios27root/gen-launchd-plist.py",
            ["--add-mesa", deployed_launchd_plist, touchid_sources["mesa_plist"], out_plist],
            repo_root,
        )
        return out_dylib, out_plist

    # The whole iPhone14,6 24C69 IPSW: prepare its cache, take libBKDM1 out of it, sign it, copy the mesa job
    se_dsc = work_dir / ("dsc-touchid-stripped" if pacstrip else "dsc-touchid-native")
    with native.Decoder() as decoder:
        if not (se_dsc / "dyld_shared_cache_arm64e").is_file():
            se_sys = Rootfs(read_volume(touchid_sources["sysos_dmg"], decoder))
            if pacstrip:
                _stripped_dsc(_dsc_files(se_sys, ""), se_dsc, "Touch ID IPSW's dyld shared cache", log)
            else:
                _copied_dsc(_dsc_files(se_sys, ""), se_dsc, "Touch ID IPSW's dyld shared cache", log)
        launchd = plistlib.loads(ApfsVolume(touchid_sources["os_dmg"], decoder=decoder).file("System/Library/xpc/launchd.plist").read())
    mesa_job = launchd.get("LaunchDaemons", {}).get("/System/Library/LaunchDaemons/com.apple.biometrickitd.mesa.plist")
    if not isinstance(mesa_job, dict):
        raise InstallerError("Touch ID IPSW launchd.plist does not contain com.apple.biometrickitd.mesa")
    mesa_job_path = out_dir / "com.apple.biometrickitd.mesa.plist"
    mesa_job_path.write_bytes(plistlib.dumps(mesa_job, fmt=plistlib.FMT_BINARY))

    log("  relinking standalone /usr/lib/libBKDM1.dylib against main D421AP cache via tools/dsc-relink.py...")
    run_tool(
        "tools/dsc-relink.py",
        [se_dsc / "dyld_shared_cache_arm64e", "/usr/lib/libBKDM1.dylib", out_dylib,
         "--target", main_dsc_dir / "dyld_shared_cache_arm64e"],
        repo_root,
    )
    out_dylib.write_bytes(adhoc.sign(out_dylib.read_bytes(), "libBKDM1.dylib"))
    run_tool("tools/ios27root/gen-launchd-plist.py", ["--add-mesa", deployed_launchd_plist, mesa_job_path, out_plist], repo_root)
    return out_dylib, out_plist


def build_boot_image(
    kernel_path: Path,
    shim_lz4_path: Path,
    d421ap_adt_path: Path | None,
    gpufw_dir: Path | None,
    output_boot_img: Path,
    cmdline: str,
    enable_touchid: bool = False,
    kext_paths: list[Path] | None = None,
    exports_dir: Path | None = None,
    repo_root: Path = REPO_ROOT,
    log: LogFn = print,
    device: DeviceProfile | None = None,
    dtb_path: Path | None = None,
    output_init_boot_img: Path | None = None,
    output_vendor_boot_img: Path | None = None,
    ramdisk_placement: str | None = None,
) -> dict[str, Any]:
    """Build a complete AVB-signed Android boot.img for `device` from scratch (no base image required).

    When `d421ap_adt_path` and `gpufw_dir` are None (e.g. `--bringup` mode), builds a minimal
    RAM-bootable bring-up boot image using only open-source inputs and `devices/<codename>/device.toml`.
    """
    prof = device or ACTIVE_DEVICE
    tools_dir = repo_root / "tools"
    mkbootimg, avbtool = "tools/agent/vendor/mkbootimg/mkbootimg.py", "tools/agent/vendor/avb/avbtool.py"

    if len(cmdline.encode("utf-8")) >= 608 - 16:
        raise InstallerError(f"Boot cmdline is too long ({len(cmdline)} bytes; max 591)")

    output_boot_img.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ios27-boot-") as td:
        t = Path(td)
        adt_bin = t / f"{prof.codename}.adt"

        # 1. Build base ADT with tools/mkadt.py for the target device pack
        adt_cmd = [
            str(adt_bin),
            "--device",
            prof.codename,
            "--highmem",
            "--flash",
            "--backlight",
        ]
        if d421ap_adt_path is not None and d421ap_adt_path.is_file():
            adt_cmd += ["--adt", str(d421ap_adt_path)]
        if prof.adt_config.get("buttons"):
            adt_cmd += ["--pixel5-buttons", str(prof.adt_config["buttons"])]
        if enable_touchid:
            adt_cmd.append("--mesa")
        log(f"  building {prof.model} ({prof.codename}) Apple DeviceTree (mkadt.py)...")
        run_tool("tools/mkadt.py", adt_cmd, repo_root)

        # 2. Enforce canonical [adt] properties (osenvironment, Touch ID label, nami-board, nami-ios)
        if str(tools_dir) not in sys.path:
            sys.path.insert(0, str(tools_dir))
        adt_mod = importlib.import_module("adt")
        mkadt_mod = importlib.import_module("mkadt")
        adt_bytes = adt_bin.read_bytes()
        if enable_touchid:
            adt_mesa = importlib.import_module("adt-mesa")
            adt_bytes, _ = adt_mesa.edit(adt_bytes)
        root, _ = adt_mod.parse(adt_bytes)
        chosen = next((c for c in root.children if c.name == "chosen"), None)
        osenvironment_len = int(prof.adt_config.get("osenvironment", DEFAULT_ADT_CONFIG.get("osenvironment", 32)))
        if chosen is not None:
            chosen.props = [p for p in chosen.props if p[0] != "osenvironment"] + [
                ("osenvironment", 0, bytes(osenvironment_len))
            ]
        dev_data = mkadt_mod.load_device_toml(repo_dir=repo_root, codename=prof.codename)
        board_only = (dev_data.get("soc") or {}).get("board_only_addrs") or ()
        mkadt_mod.apply_nami_board(
            root, repo_dir=repo_root, codename=prof.codename, device_data=dev_data, fdt_only=prof.fdt_first
        )
        try:
            mkadt_mod.validate_nami_board_node(
                root,
                mkadt_mod.load_required_board_keys(repo_dir=repo_root),
                fdt_only=prof.fdt_first,
                board_only_addrs=board_only,
                device_data=dev_data,
            )
        except (FileNotFoundError, ValueError) as exc:
            raise InstallerError(f"Boot image ADT board validation failed: {exc}") from exc
        # SYS-35: where the kernel's in-memory patches of iOS userland go in this iOS build
        ios_profile_mod = importlib.import_module("ios_profile")
        try:
            ios_note = ios_profile_mod.apply_nami_ios(root, dev_data, repo_dir=repo_root)
        except ValueError as exc:
            raise InstallerError(f"iOS build profile is not usable: {exc}") from exc
        if ios_note:
            log(f"  {ios_note}")
        if enable_touchid:
            mkadt_mod.apply_touchid_label(root)
        adt_bin.write_bytes(adt_mod.serialize(root))

        # 3. Build SWEETXNU payload with optional GPU firmware embedded
        # (mkpayload.py reads ramlog VAs directly from Mach-O LC_SYMTAB; no external nm needed)
        payload_bin = t / "sweet.payload"
        validated_kexts: list[dict[str, Any]] = []
        mp_cmd = [
            str(kernel_path),
            str(adt_bin),
            str(payload_bin),
            "--cmdline",
            cmdline,
        ]
        has_gpufw = bool(gpufw_dir is not None and gpufw_dir.is_dir() and any(gpufw_dir.iterdir()))
        if has_gpufw and gpufw_dir is not None:
            mp_cmd += ["--gpufw", str(gpufw_dir)]
        if kext_paths:
            validated_kexts = validate_kexts_for_kernel(
                kernel_path=kernel_path,
                kext_paths=list(kext_paths),
                repo_root=repo_root,
                exports_dir=exports_dir,
                log=log,
            )
            for kp in kext_paths:
                mp_cmd += ["--kext", str(kp)]
            if exports_dir is not None:
                mp_cmd += ["--exports-dir", str(exports_dir)]
            log(
                f"  packing XNU + {len(kext_paths)} drop-in kext(s) + ADT"
                + (f" + {prof.gpu} firmware" if has_gpufw else " (bring-up, no GPU fw)")
                + " (mkpayload.py)..."
            )
        else:
            log(
                "  packing XNU + ADT"
                + (f" + {prof.gpu} firmware" if has_gpufw else " (bring-up, no GPU fw)")
                + " (mkpayload.py)..."
            )
        mp_out = run_tool("tools/mkpayload.py", mp_cmd, repo_root)

        # 4. Wrap shim + payload in Android boot image (supports v0, v1, v2, v3, and v4 with boot/init_boot/vendor_boot)
        tmp_img = t / "boot.img"
        hdr_ver = str(prof.boot_header_version)
        placement = (ramdisk_placement or prof.boot_ramdisk_partition or "boot").strip().lower()
        if placement not in ("boot", "init_boot", "vendor_boot"):
            raise InstallerError(f"Unsupported [boot].ramdisk_partition={placement!r} (expected boot, init_boot, or vendor_boot)")
        if placement != "boot" and hdr_ver != "4":
            raise InstallerError(f"ramdisk_partition={placement!r} requires Android boot header v4 (got v{hdr_ver})")

        # Honor [boot].embed_payload (Boot v4 RAM-boot where ABL ignores boot.img's ramdisk)
        embed_payload = bool(prof.boot_embed_payload and placement == "boot")
        comp = (prof.boot_kernel_compression or "lz4").strip().lower()
        if comp not in ("lz4", "gzip", "none", "raw"):
            raise InstallerError(f"Unsupported [boot].kernel_compression={comp!r} (expected lz4, gzip, or none)")
        kernel_img_path = shim_lz4_path
        if embed_payload or comp in ("none", "raw", "gzip"):
            raw_cand = shim_lz4_path.with_name("Image") if shim_lz4_path.name == "Image.lz4" else None
            raw_path: Path | None = raw_cand if (raw_cand is not None and raw_cand.is_file()) else None
            if raw_path is None:
                if shim_lz4_path.suffix == ".lz4":
                    lz4_bin = shutil.which("lz4")
                    if lz4_bin is None:
                        raise InstallerError(
                            f"Device '{prof.codename}' requires raw shim Image (embed_payload={embed_payload}, kernel_compression={comp!r}), "
                            f"but raw shim Image is missing and 'lz4' is not installed to decompress {shim_lz4_path.name}."
                        )
                    raw_path = t / "Image"
                    dr = subprocess.run([lz4_bin, "-d", "-f", str(shim_lz4_path), str(raw_path)], capture_output=True, text=True)
                    if dr.returncode != 0 or not raw_path.is_file():
                        raise InstallerError(f"Failed decompressing {shim_lz4_path.name}: {dr.stderr.strip()}")
                else:
                    raw_path = shim_lz4_path

            if embed_payload:
                emb_path = t / "Image.embedded"
                img_bytes = raw_path.read_bytes()
                pad = (-len(img_bytes)) & 15
                pay_bytes = payload_bin.read_bytes()
                total_len = len(img_bytes) + pad + len(pay_bytes)
                if total_len > (96 << 20):
                    raise InstallerError(
                        f"Embedded shim+payload image is {total_len >> 20} MiB (exceeds 96 MiB Boot v4 kernel window)."
                    )
                buf = bytearray(img_bytes)
                if pad:
                    buf.extend(b"\x00" * pad)
                buf.extend(pay_bytes)
                struct.pack_into("<Q", buf, 16, total_len)
                emb_path.write_bytes(buf)
                raw_path = emb_path

            if comp == "gzip":
                gz_path = t / "Image.gz"
                with raw_path.open("rb") as fin, gzip.open(gz_path, "wb", compresslevel=9) as fout:
                    shutil.copyfileobj(fin, fout)
                kernel_img_path = gz_path
            elif comp == "lz4":
                lz4_bin = shutil.which("lz4")
                if lz4_bin is None:
                    raise InstallerError(
                        f"Device '{prof.codename}' requires lz4 compression for embedded payload, but 'lz4' is not installed."
                    )
                lz4_out = t / "Image.embedded.lz4"
                cr = subprocess.run([lz4_bin, "-q", "-9", "-B7", "-f", str(raw_path), str(lz4_out)], capture_output=True, text=True)
                if cr.returncode != 0 or not lz4_out.is_file():
                    raise InstallerError(f"Failed compressing embedded shim Image with lz4: {cr.stderr.strip()}")
                kernel_img_path = lz4_out
            else:
                kernel_img_path = raw_path

        log(
            f"  assembling Android v{hdr_ver} boot image "
            f"(ramdisk={'embedded' if embed_payload else placement}, kernel={comp}, mkbootimg.py)..."
        )
        mkb_cmd = [
            "--header_version",
            hdr_ver,
            "--kernel",
            str(kernel_img_path),
            "--os_version",
            prof.boot_os_version,
            "--os_patch_level",
            prof.boot_os_patch_level,
            "--cmdline",
            prof.boot_header_cmdline,
            "--output",
            str(tmp_img),
        ]
        if placement == "boot" and not embed_payload:
            mkb_cmd += ["--ramdisk", str(payload_bin)]
        hdr_num = int(hdr_ver) if hdr_ver.isdigit() else 3
        if hdr_num < 3:
            mkb_cmd += ["--pagesize", str(prof.boot_pagesize)]
            if prof.boot_base is not None:
                mkb_cmd += ["--base", hex(prof.boot_base)]
            if prof.boot_kernel_offset is not None:
                mkb_cmd += ["--kernel_offset", hex(prof.boot_kernel_offset)]
            if prof.boot_ramdisk_offset is not None:
                mkb_cmd += ["--ramdisk_offset", hex(prof.boot_ramdisk_offset)]
            if prof.boot_tags_offset is not None:
                mkb_cmd += ["--tags_offset", hex(prof.boot_tags_offset)]
        if hdr_ver == "2":
            if dtb_path is None or not dtb_path.is_file():
                raise InstallerError(
                    f"Device '{prof.codename}' uses Android boot header v2, which requires a Linux DTB. "
                    f"Add the phone's factory image, which has it, or pass --dtb <path-to-fdt.dtb> (from /sys/firmware/fdt or the stock boot.img)."
                )
            mkb_cmd += ["--dtb", str(dtb_path)]
        elif hdr_num >= 3 and dtb_path is not None and dtb_path.is_file() and placement != "vendor_boot":
            mkb_cmd += ["--dtb", str(dtb_path)]
        run_tool(mkbootimg, mkb_cmd, repo_root)

        def _avb_sign(img_path: Path, part_name: str, part_size: int) -> None:
            if not prof.boot_avb_footer:
                return
            min_size = ((img_path.stat().st_size + 65536 + 0x100000 - 1) // 0x100000) * 0x100000
            if min_size > part_size:
                what = f"The {part_name} image needs {min_size >> 20} MiB, and the {prof.model}'s partition has {part_size >> 20} MiB."
                if part_name != "boot":                 # a boot image can still be started from RAM
                    raise InstallerError(what)
                log(f"  warning: {what} It cannot be flashed.")
            eff_size = max(part_size, min_size)
            run_tool(
                avbtool,
                [
                    "add_hash_footer",
                    "--image",
                    str(img_path),
                    "--partition_size",
                    str(eff_size),
                    "--partition_name",
                    part_name,
                    "--salt",
                    prof.boot_avb_salt,
                    "--hash_algorithm",
                    "sha256",
                ],
                repo_root,
            )

        # 5. Add AVB hash footer (algorithm NONE, deterministic salt from device.toml) when enabled
        if prof.boot_avb_footer:
            part_mib = prof.boot_partition_size // (1024 * 1024)
            log(f"  signing AVB hash footer ({part_mib} MiB boot partition)...")
            _avb_sign(tmp_img, "boot", prof.boot_partition_size)
        else:
            log("  skipping AVB hash footer ([boot].avb_footer = false)...")

        extra_outputs: dict[str, Any] = {}
        if hdr_ver == "4" and placement == "init_boot":
            tmp_init_boot = t / "init_boot.img"
            ib_target = output_init_boot_img or (
                output_boot_img.with_name("init_boot.img")
                if output_boot_img.name == "boot.img"
                else output_boot_img.with_name(f"{output_boot_img.stem}-init_boot.img")
            )
            log(f"  assembling Android v4 init_boot image ({ib_target.name})...")
            run_tool(
                mkbootimg,
                [
                    "--header_version",
                    "4",
                    "--ramdisk",
                    str(payload_bin),
                    "--os_version",
                    prof.boot_os_version,
                    "--os_patch_level",
                    prof.boot_os_patch_level,
                    "--output",
                    str(tmp_init_boot),
                ],
                repo_root,
            )
            _avb_sign(tmp_init_boot, "init_boot", prof.init_boot_partition_size)
            ib_target.parent.mkdir(parents=True, exist_ok=True)
            ib_part = ib_target.with_suffix(".img.part")
            shutil.copy2(tmp_init_boot, ib_part)
            os.replace(ib_part, ib_target)
            extra_outputs["init_boot_path"] = str(ib_target)
            extra_outputs["init_boot_sha256"] = sha256_file(ib_target)
            extra_outputs["init_boot_size_bytes"] = ib_target.stat().st_size
        elif hdr_ver == "4" and placement == "vendor_boot":
            tmp_vendor_boot = t / "vendor_boot.img"
            vb_target = output_vendor_boot_img or (
                output_boot_img.with_name("vendor_boot.img")
                if output_boot_img.name == "boot.img"
                else output_boot_img.with_name(f"{output_boot_img.stem}-vendor_boot.img")
            )
            log(f"  assembling Android v4 vendor_boot image ({vb_target.name})...")
            vb_cmd = [
                "--header_version",
                "4",
                "--pagesize",
                "4096",
                "--vendor_cmdline",
                prof.boot_header_cmdline,
                "--ramdisk_type",
                "platform",
                "--ramdisk_name",
                "namios",
                "--vendor_ramdisk_fragment",
                str(payload_bin),
                "--vendor_boot",
                str(tmp_vendor_boot),
            ]
            if dtb_path is not None and dtb_path.is_file():
                vb_cmd += ["--dtb", str(dtb_path)]
            run_tool(mkbootimg, vb_cmd, repo_root)
            _avb_sign(tmp_vendor_boot, "vendor_boot", prof.vendor_boot_partition_size)
            vb_target.parent.mkdir(parents=True, exist_ok=True)
            vb_part = vb_target.with_suffix(".img.part")
            shutil.copy2(tmp_vendor_boot, vb_part)
            os.replace(vb_part, vb_target)
            extra_outputs["vendor_boot_path"] = str(vb_target)
            extra_outputs["vendor_boot_sha256"] = sha256_file(vb_target)
            extra_outputs["vendor_boot_size_bytes"] = vb_target.stat().st_size

        part_out = output_boot_img.with_suffix(".img.part")
        shutil.copy2(tmp_img, part_out)
        os.replace(part_out, output_boot_img)

    bsha = sha256_file(output_boot_img)
    log(f"  boot.img ready: {output_boot_img.name} ({output_boot_img.stat().st_size // (1024 * 1024)} MiB, sha256 {bsha[:16]}...)")
    return {
        "path": str(output_boot_img),
        "device": prof.codename,
        "header_version": hdr_ver,
        "ramdisk_partition": placement,
        "size_bytes": output_boot_img.stat().st_size,
        "sha256": bsha,
        "cmdline": cmdline,
        "kexts": validated_kexts,
        "mkpayload_log": mp_out.strip(),
        **extra_outputs,
    }


def payload_image(boot_info: dict[str, Any]) -> Path | None:
    """The second image to flash, on phones whose boot.img holds only the boot shim (`boot_img` in a build summary)."""
    part = boot_info.get("ramdisk_partition", "boot")
    return Path(boot_info[f"{part}_path"]) if part != "boot" else None


def _inst_dir(tree: Rootfs, uid: int, gid: int, mode: int, *rels: str) -> None:
    for rel in rels:
        tree.mkdir(rel, mode, uid, gid)


def _inst_file_bytes(tree: Rootfs, uid: int, gid: int, mode: int, rel: str, data: bytes) -> None:
    tree.put(rel, data, mode, uid, gid)


def _seed_ios27_var_and_prefs(tree: Rootfs, repo_root: Path, ssh_pubkey: Path | None, log: LogFn, build: str = ACTIVE_DEVICE.ios_build) -> None:
    """Seed required iOS 27.3 /private/var directories, keybags, prefs, and SSH authorized_keys."""
    # Container skeleton
    for sub, uid in (("Bundle", 33), ("Data/System", 0), ("Shared/SystemGroup", 0), ("Temp", 0)):
        _inst_dir(tree, uid, uid, 0o755, f"private/var/containers/{sub}")

    # logd stores
    _inst_dir(tree, 272, 272, 0o751, "private/var/db/diagnostics")
    _inst_dir(tree, 272, 272, 0o755, "private/var/db/uuidtext", "private/var/db/diagnostics/timesync")
    for d in ("diagnostics", "uuidtext", "diagnostics/timesync"):
        _inst_file_bytes(tree, 272, 272, 0o644, f"private/var/db/{d}/.migrated", b"")

    # /private/var skeleton + NamiMetal cache dirs
    _inst_dir(
        tree,
        501,
        501,
        0o755,
        "private/var/mobile/Library/CoreDuet",
        "private/var/mobile/Library/CoreDuet/Knowledge",
        "private/var/mobile/Library/Preferences",
        "private/var/mobile/Library/Preferences/ByHost",
    )
    _inst_dir(
        tree,
        25,
        25,
        0o755,
        "private/var/wireless",
        "private/var/wireless/Library",
        "private/var/wireless/Library/Preferences",
    )
    _inst_dir(tree, 501, 501, 0o700, "private/var/mobile/tmp")
    _inst_dir(
        tree,
        0,
        0,
        0o755,
        "private/var/root/Library/Preferences/ByHost",
        "private/var/preferences/FeatureFlags/Domain",
        "private/var/preferences/SystemConfiguration",
        "private/var/db/timezone",
        "private/var/local",
        "private/var/local/bin",
        "private/var/local/lib",
        "private/var/local/etc/dropbear",
        "private/etc/dropbear",
        "private/var/local/hmetal",
        "private/var/local/hmetal/cache-seed",
        "private/var/local/fw/rw",
        "private/var/local/tz/gk",
        "private/var/local/fpc",
        "private/var/local/keystore",
    )
    _inst_dir(tree, 0, 0, 0o1777, "private/var/db/hakios-metal-cache", "private/var/local/hmetal/cache")
    tree.symlink("/usr/share/zoneinfo.default", "private/var/db/timezone/zoneinfo")
    tree.symlink("zoneinfo/UTC", "private/var/db/timezone/localtime")

    # Keybags (systembag.kb + persona.kb)
    _inst_dir(tree, 0, 0, 0o700, "private/var/keybags")
    sysbag = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        "<plist version=\"1.0\"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>\n"
    ).encode("utf-8")
    _inst_file_bytes(tree, 0, 0, 0o600, "private/var/keybags/systembag.kb", sysbag)
    persona = plistlib.dumps(
        {"UsePersonaManifestVersion": 1, "UsePersonaGenerationID": 1, "UserPersonaDictionary": {}},
        fmt=plistlib.FMT_BINARY,
    )
    _inst_file_bytes(tree, 0, 0, 0o600, "private/var/keybags/persona.kb", persona)

    # Stock repo preference templates (tools/ios27root/)
    tpl_dir = repo_root / "tools" / "ios27root"
    for fn in (
        "com.apple.purplebuddy.plist",
        "com.apple.purplebuddy.notbackedup.plist",
        "com.apple.backboardd.plist",
        ".GlobalPreferences.plist",
    ):
        src = tpl_dir / fn
        if src.is_file():
            _inst_file_bytes(tree, 501, 501, 0o600, f"private/var/mobile/Library/Preferences/{fn}", src.read_bytes())
    sc_src = tpl_dir / "preferences.plist"
    if sc_src.is_file():
        _inst_file_bytes(
            tree,
            0,
            0,
            0o644,
            "private/var/preferences/SystemConfiguration/preferences.plist",
            sc_src.read_bytes(),
        )

    # 24C69 build-stamped prefs (DataMigrator, Messages, MobileTimer, PurpleBuddy, Watchdog relaxation)
    try:
        build = plistlib.loads(tree.read("System/Library/CoreServices/SystemVersion.plist")).get("ProductBuildVersion", build)
    except (InstallerError, plistlib.InvalidFileException):
        pass

    def _merge_pref(rel: str, updates: dict[str, Any], uid: int, gid: int, mode: int, fmt=plistlib.FMT_BINARY) -> None:
        cur: dict[str, Any] = {}
        if tree.get(rel) is not None:
            try:
                cur = plistlib.loads(tree.read(rel))
            except Exception:
                cur = {}
        cur.update(updates)
        _inst_file_bytes(tree, uid, gid, mode, rel, plistlib.dumps(cur, fmt=fmt))

    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.migration.plist",
        {"LastSystemVersion": build, "DMLastMigrationResults": {"success": True, "buildVersion": build}},
        501,
        501,
        0o600,
    )
    for rel in (
        "private/var/mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist",
        "private/var/mobile/Library/Preferences/ByHost/com.apple.imdsmsrecordstore..plist",
    ):
        _merge_pref(rel, {"kIMDPersistenceLastBuild": build}, 501, 501, 0o600)

    _merge_pref(
        "private/var/preferences/FeatureFlags/Domain/MobileTimerFlags.plist",
        {"core_data": {"Enabled": True}},
        0,
        0,
        0o644,
        fmt=plistlib.FMT_XML,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
        {"SetupState": "SetupUsingAssistant", "SetupLastExit": datetime.datetime(2026, 10, 1)},
        501,
        501,
        0o600,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.frontboard.plist",
        {"FBDisableWatchdog": True, "BKNoWatchdogs": True},
        501,
        501,
        0o644,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.backboardd.plist",
        {"BKNoWatchdogs": True, "FBDisableWatchdog": True},
        501,
        501,
        0o644,
    )
    # SYS-03 / audio L2: narrow built-in mic route to primary 'imic' sub-port for Codec_Aspen 2-ch limit
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist",
        {"BuiltInMicSelection": 1},
        501,
        501,
        0o600,
        fmt=plistlib.FMT_XML,
    )
    # TEL-03 / cellular L9: enable CommCenter DataConnection context assignment (clears ctxId=-2)
    _merge_pref(
        "private/var/wireless/Library/Preferences/com.apple.commcenter.device_specific_nobackup.plist",
        {"kPostponementTicket": {}},
        25,
        25,
        0o644,
    )

    # SSH authorized_keys if supplied
    if ssh_pubkey and ssh_pubkey.is_file():
        key_bytes = ssh_pubkey.read_bytes()
        for who, uid, gid in (("root", 0, 0), ("mobile", 501, 501)):
            _inst_dir(tree, uid, gid, 0o755, f"private/var/{who}")
            _inst_dir(tree, uid, gid, 0o700, f"private/var/{who}/.ssh")
            _inst_file_bytes(tree, uid, gid, 0o600, f"private/var/{who}/.ssh/authorized_keys", key_bytes)
        log(f"  installed SSH authorized_keys from {ssh_pubkey.name}")


def _keep_kexts(kexts: list[Path], output_dir: Path) -> None:
    """Keep the kext files next to the boot image: changing one kext later needs them all (kexts.py)."""
    folder = output_dir / "kexts"
    shutil.rmtree(folder, ignore_errors=True)
    if kexts:
        folder.mkdir(parents=True)
        for k in kexts:
            shutil.copyfile(k, folder / k.name)


def run_build(
    cfg: BuildConfig,
    log: LogFn = print,
    on_stage: StageFn | None = None,
) -> dict[str, Any]:
    """Execute the end-to-end NamiOS build pipeline (or minimal RAM-boot bring-up build)."""
    t0 = time.time()
    try:
        prof = load_device_profile(cfg.device, devices_dir=cfg.repo_root / "devices")
    except FileNotFoundError as exc:
        raise InstallerError(str(exc)) from exc

    def stage(sid: str, pct: int, msg: str) -> None:
        log(f"[{pct:3d}%] {msg}")
        if on_stage:
            on_stage(sid, pct, msg)

    cfg.work_dir.mkdir(parents=True, exist_ok=True)
    cfg.output_dir.mkdir(parents=True, exist_ok=True)

    # ---- Stage 1: Validate inputs & resolve OSS pack ----
    stage(
        "validate",
        2,
        f"Scanning supplied inputs for {prof.model} ({prof.codename})"
        + (" [bring-up mode]" if cfg.bringup else "")
        + "...",
    )
    report = scan_inputs(
        input_dir=cfg.input_dir,
        extra_paths=cfg.extra_input_paths,
        repo_root=cfg.repo_root,
        pf27_dir=cfg.pf27_dir,
        work_dir=cfg.work_dir,
        device=prof,
        bringup=cfg.bringup,
    )
    if not report["can_build"]:
        raise InstallerError(
            "Missing required inputs: " + ", ".join(report["required_missing"]) + ". Run 'ios27-installer guide' for details."
        )
    slots = {s["id"]: s for s in report["slots"]}
    use_touchid = (not cfg.bringup) and cfg.enable_touchid and slots["ipsw_touchid"]["status"] == "ready"
    if not cfg.bringup and cfg.enable_touchid and not use_touchid:
        log("  note: Touch ID IPSW not provided -> building without Touch ID (passcode still works).")

    oss_root = resolve_oss_bundle(
        slots["oss_bundle"]["artifacts"],
        work_dir=cfg.work_dir,
        repo_root=cfg.repo_root,
        pf27_dir=cfg.pf27_dir,
        log=log,
        metal_bundle=prof.metal_bundle,
    )
    kernel_path = find_staged_kernel(oss_root)
    if kernel_path is None:
        raise InstallerError(f"Missing kernel binary under {oss_root / 'kernel'}")

    # Collect and pre-validate any drop-in .kext modules BEFORE unpacking large IPSWs
    kext_sdk = find_staged_kext_sdk(oss_root)
    kext_exports_dir = (kext_sdk / "kpi-exports.txt") if (kext_sdk and (kext_sdk / "kpi-exports.txt").is_file()) else None
    all_kexts = collect_dropin_kexts(
        oss_root=oss_root,
        slot_artifacts=slots.get("kexts", {}).get("artifacts", []),
        kexts_dir=cfg.kexts_dir,
        kext_paths=cfg.kext_paths,
        work_dir=cfg.work_dir,
        skip=kexts_for_others(prof.codename, cfg.repo_root / "devices"),
    )
    if absent := sorted(phone_kexts(prof.codename, cfg.repo_root / "devices") - {k.stem for k in all_kexts}) if all_kexts else []:
        log(f"  warning: no kext file for {', '.join(absent)}, which the {prof.model} uses")
    validated_kexts: list[dict[str, Any]] = []
    if all_kexts:
        log(f"  validating {len(all_kexts)} drop-in kext(s) against staged kernel KPI ABI...")
        validated_kexts = validate_kexts_for_kernel(
            kernel_path=kernel_path,
            kext_paths=all_kexts,
            repo_root=cfg.repo_root,
            exports_dir=kext_exports_dir,
            log=log,
        )

    dtb_path = cfg.dtb_path
    if dtb_path is None and prof.boot_header_version == "2":
        dtb_path = stock_dtb(slots["pixel_factory"]["artifacts"], cfg.work_dir / "dtb", prof)

    # Fast minimal bring-up mode: builds a RAM-bootable boot.img with zero proprietary vendor/Apple files
    if cfg.bringup:
        stage("build_boot", 50, f"Building minimal bring-up boot.img for {prof.model} ({prof.codename})...")
        cmdline = build_bringup_cmdline(
            partition_name=cfg.partition_name,
            extra_args=cfg.extra_bootargs,
            device=prof,
        )
        boot_img = cfg.output_dir / f"namios-{prof.codename}-bringup-boot.img"
        boot_info = build_boot_image(
            kernel_path=kernel_path,
            shim_lz4_path=oss_root / "shim" / "shim-Image.lz4",
            d421ap_adt_path=None,
            gpufw_dir=None,
            output_boot_img=boot_img,
            cmdline=cmdline,
            enable_touchid=False,
            kext_paths=all_kexts or None,
            exports_dir=kext_exports_dir,
            repo_root=cfg.repo_root,
            log=log,
            device=prof,
            dtb_path=dtb_path,
        )
        _keep_kexts(all_kexts, cfg.output_dir)
        (cfg.output_dir / f"namios-{prof.codename}-bringup.cmdline").write_text(cmdline + "\n", encoding="utf-8")
        (cfg.output_dir / f"namios-{prof.codename}-bringup-boot.sha256").write_text(
            f"{boot_info['sha256']}  {boot_img.name}\n", encoding="utf-8"
        )
        if cfg.auto_clean:
            stage("cleanup", 95, "Cleaning up temporary work files...")
            clean_work_dir(cfg.work_dir, log=log)
        elapsed = round(time.time() - t0, 1)
        summary = {
            "installer_version": __version__,
            "device": prof.codename,
            "device_model": prof.model,
            "bringup": True,
            "ios_version": prof.ios_version,
            "ios_build": prof.ios_build,
            "partition": cfg.partition_name,
            "touchid_enabled": False,
            "kexts": validated_kexts,
            "cmdline": cmdline,
            "elapsed_seconds": elapsed,
            "completed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "outputs": {"boot_img": boot_info},
        }
        (cfg.output_dir / "build-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        stage(
            "done",
            100,
            f"Bring-up boot.img ready in {elapsed}s! Test safely from RAM with: "
            f"ios27-installer --device {prof.codename} flash --mode ram-boot --output {cfg.output_dir}",
        )
        return summary

    native.namitool(log)

    # ---- Stage 2: Extract Apple IPSWs ----
    stage("extract_ipsw", 10, "Decrypting iOS's disk images...")
    ipsw_main = extract_ipsw_main(slots["ipsw_main"]["artifacts"], cfg.work_dir, log, prof)
    touchid_sources = (
        extract_ipsw_touchid_sources(slots["ipsw_touchid"]["artifacts"], cfg.work_dir, log) if use_touchid else {}
    )

    # ---- Stage 3: Unpack the phone's firmware & calibration ----
    stage("extract_firmware", 24, "Unpacking the phone's firmware...")
    fw_stage = extract_firmware(
        slots["pixel_factory"]["artifacts"], slots["pixel_device_unique"]["artifacts"], cfg.work_dir, log, prof)

    # ---- Stage 4: Put the system together in memory; contents stay in Apple's images until Stage 5 ----
    stage("stage_rootfs", 32, "Reading Apple's disk images...")
    with native.Decoder() as decoder:
        tree = Rootfs(read_volume(ipsw_main["os_dmg"], decoder))
        tree.root.children.pop(".fseventsd", None)
        tree.graft("private/preboot/Cryptexes/OS", read_volume(ipsw_main["sysos_dmg"], decoder))
        tree.graft("private/preboot/Cryptexes/App", read_volume(ipsw_main["appos_dmg"], decoder))

        cryptex = "private/preboot/Cryptexes/OS"
        dsc_cache_dir = _apply_pacstrip_stage(tree, cryptex, cfg.work_dir, prof, use_touchid, stage, log)

        # The shared cache and what only the Cryptexes have, at their usual paths too
        tree.mkdir(DSC_DIR)
        for name in list(tree.mkdir(f"{cryptex}/{DSC_DIR}").children):
            tree.link(f"{cryptex}/{DSC_DIR}/{name}", f"{DSC_DIR}/{name}")
        for cname in ("OS", "App"):
            tree.add_missing(f"private/preboot/Cryptexes/{cname}", skip=lambda rel: rel.startswith(DSC_DIR + "/"))

        # /private/var/staged_system_apps/*.app -> /Applications/
        staged, apps = tree.get("private/var/staged_system_apps"), tree.mkdir("Applications")
        moved = [n for n in sorted(staged.children) if n.endswith(".app") and n not in apps.children] if staged else []
        for name in moved:
            apps.children[name] = staged.children.pop(name)
        if moved:
            log(f"  moved {len(moved)} staged system apps into /Applications/")

        # Patch /sbin/launchd & /System/Library/xpc/launchd.plist
        stage("patch_system", 58, "Installing NamiOS files...")
        launchd_in, launchd_out = cfg.work_dir / "launchd.stock", cfg.work_dir / "launchd.patched"
        launchd_in.write_bytes(tree.read("sbin/launchd"))
        run_tool("tools/launchd-fips-noverify.py", [launchd_in, launchd_out, "--no-reboot-task", "sysstatuscheck"], cfg.repo_root)
        tree.replace("sbin/launchd", launchd_out.read_bytes())
        stock_lp, patched_lp = cfg.work_dir / "launchd.plist.stock", cfg.work_dir / "launchd.plist.patched"
        stock_lp.write_bytes(tree.read("System/Library/xpc/launchd.plist"))
        run_tool("tools/ios27root/gen-launchd-plist.py", [stock_lp, patched_lp], cfg.repo_root)
        tree.replace("System/Library/xpc/launchd.plist", patched_lp.read_bytes())

        # Optional Touch ID: relink libBKDM1.dylib + mesa launchd.plist into /private/var/local/dsc-alt/
        if use_touchid:
            assert dsc_cache_dir is not None
            log("  preparing Touch ID support (libBKDM1.dylib + biometrickitd.mesa)...")
            bkdm1, alt_lp = _prepare_touchid_files(
                touchid_sources,
                dsc_cache_dir,
                patched_lp,
                cfg.work_dir,
                cfg.repo_root,
                log,
                pacstrip=_should_pacstrip(prof),
            )
            tree.mkdir("private/var/local/dsc-alt", 0o755)
            tree.put("private/var/local/dsc-alt/libBKDM1.dylib", bkdm1.read_bytes(), 0o755)
            tree.put("private/var/local/dsc-alt/launchd.plist", alt_lp.read_bytes(), 0o644)

        # Seed /private/var skeleton, keybags, prefs, and SSH key
        ssh_art = next(iter(slots["ssh_pubkey"]["artifacts"]), None)
        _seed_ios27_var_and_prefs(tree, cfg.repo_root, Path(ssh_art["path"]) if ssh_art else None, log, prof.ios_build)

        # Overlay open-source NamiOS components (NamiMetal, RedwoodAudio, shims, tools)
        oss_rootfs = oss_root / "rootfs"
        if oss_rootfs.is_dir():
            log("  overlaying open-source NamiOS drivers, shims, and tools...")
            tree.copy_in(oss_rootfs, mode=lambda path, mode: 0o4755 if path.endswith("/namictl") else mode)
            for rel, dir_mode in _SHARED_DIR_MODES.items():
                tree.mkdir(rel, dir_mode)

        # Dropbear, /bin/sh, and toybox-full symlinks
        local_bin = "private/var/local/bin"
        if tree.get(f"{local_bin}/dropbearmulti"):
            for link_name in ("dropbear", "dropbearkey", "scp"):
                tree.symlink("dropbearmulti", f"{local_bin}/{link_name}")
        if tree.get(f"{local_bin}/dash"):
            tree.symlink("/var/local/bin/dash", "bin/sh")
        if tree.get(f"{local_bin}/toybox-full"):
            for applet in TOYBOX_LINKS:
                tree.symlink("/var/local/bin/toybox-full", f"{local_bin}/{applet}")

        # Install the phone's firmware, Hexagon sensor/audio trees, FPC TA, TZ persist
        log("  installing the phone's firmware, Hexagon sensor/ACDB trees, and per-device files...")
        for sub in ("fw", "hexagon", "fpc", "tz"):
            if (fw_stage / sub).is_dir():
                tree.copy_in(fw_stage / sub, f"private/var/local/{sub}", mode=lambda _path, _mode: 0o644)

        # ---- Stage 5: Pack native APFS rootfs image ----
        stage("pack_apfs", 62, "Packing the iOS system...")
        rootfs_img = cfg.output_dir / f"namios-{prof.codename}-{prof.ios_build}-{cfg.partition_name}.apfs.img"
        shown = [0]

        def packed(done: int, total: int) -> None:
            tenth = done * 10 // max(1, total)
            if tenth > shown[0]:
                shown[0] = tenth
                stage("pack_apfs", 62 + tenth * 18 // 10, f"Packing the iOS system: {done / (1 << 30):.1f} of {total / (1 << 30):.1f} GiB")

        log(f"  {tree.write_apfs(rootfs_img, 'iOSRoot27', cfg.apfs_size_gb, progress=packed)}")
    # Everything is in the image now
    if cfg.auto_clean:
        for dmg in (cfg.work_dir / "ipsw-main").glob("*.dmg"):
            dmg.unlink()
        log("  removed the decrypted Apple disk images from the work folder")

    # ---- Stage 6: Build AVB-signed boot.img ----
    stage("build_boot", 80, "Building the boot image...")
    cmdline = build_cmdline(
        partition_name=cfg.partition_name,
        enable_touchid=use_touchid,
        extra_args=cfg.extra_bootargs,
        device=prof,
    )
    boot_img = cfg.output_dir / f"namios-{prof.codename}-{prof.ios_build}-{cfg.partition_name}-boot.img"
    boot_info = build_boot_image(
        kernel_path=kernel_path,
        shim_lz4_path=oss_root / "shim" / "shim-Image.lz4",
        d421ap_adt_path=ipsw_main["d421ap_adt"],
        gpufw_dir=fw_stage / "gpufw",
        output_boot_img=boot_img,
        cmdline=cmdline,
        enable_touchid=use_touchid,
        kext_paths=all_kexts or None,
        exports_dir=kext_exports_dir,
        repo_root=cfg.repo_root,
        log=log,
        device=prof,
        dtb_path=dtb_path,
    )
    _keep_kexts(all_kexts, cfg.output_dir)
    (cfg.output_dir / f"namios-{prof.codename}-{prof.ios_build}-{cfg.partition_name}.cmdline").write_text(cmdline + "\n", encoding="utf-8")

    # ---- Stage 7: Package TWRP ZIP & optional Android sparse image ----
    outputs: dict[str, Any] = {
        "boot_img": boot_info,
        "rootfs_img": {"path": str(rootfs_img), "size_bytes": rootfs_img.stat().st_size},
    }

    if cfg.make_twrp_zip:
        stage("package_twrp", 86, "Packing the ZIP for TWRP...")
        twrp_zip = cfg.output_dir / f"namios-{prof.codename}-{prof.ios_build}-{cfg.partition_name}-twrp.zip"
        outputs["twrp_zip"] = build_twrp_zip(
            boot_img=boot_img,
            rootfs_img=rootfs_img,
            output_zip=twrp_zip,
            partition_name=cfg.partition_name,
            enable_touchid=use_touchid,
            cmdline=cmdline,
            gzip_level=cfg.gzip_level,
            log=log,
            progress=lambda n, total: on_stage and on_stage("package_twrp", 86 + 9 * n // total, "Packing the ZIP for TWRP..."),
            device=prof,
            payload_img=payload_image(boot_info),
        )

    if cfg.make_sparse_img:
        stage("package_sparse", 95, "Encoding Android sparse rootfs image (.simg) for direct fastboot...")
        simg_path = cfg.output_dir / f"namios-{prof.codename}-{prof.ios_build}-{cfg.partition_name}.simg"
        stats = raw_to_sparse(rootfs_img, simg_path)
        outputs["sparse_img"] = {"path": str(simg_path), **stats}

    # Drop the huge 36+ GiB raw APFS image once packaged into TWRP ZIP (unless user opted to keep it)
    if cfg.make_twrp_zip and not cfg.keep_raw_apfs and rootfs_img.is_file():
        raw_gb = rootfs_img.stat().st_size / (1024**3)
        rootfs_img.unlink(missing_ok=True)
        outputs.pop("rootfs_img", None)
        log(f"  removed temporary raw APFS image ({raw_gb:.1f} GiB freed; TWRP ZIP supports both TWRP & direct USB flash)")

    if cfg.auto_clean:
        stage("cleanup", 98, "Cleaning up temporary work files...")
        clean_work_dir(cfg.work_dir, log=log)

    elapsed = round(time.time() - t0, 1)
    summary = {
        "installer_version": __version__,
        "device": prof.codename,
        "device_model": prof.model,
        "bringup": False,
        "ios_version": prof.ios_version,
        "ios_build": prof.ios_build,
        "partition": cfg.partition_name,
        "apfs_size_gb": cfg.apfs_size_gb,
        "has_hw_pac": prof.has_hw_pac,
        "touchid_enabled": use_touchid,
        "kexts": validated_kexts,
        "cmdline": cmdline,
        "elapsed_seconds": elapsed,
        "completed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "outputs": outputs,
    }
    (cfg.output_dir / "build-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    stage("done", 100, f"Built in {elapsed / 60:.0f} minutes.")
    return summary
