"""The phones NamiOS knows (devices/<codename>/), the files a build needs for each, the programs the installer uses,
and the boot defaults.

Every proprietary file listed here is supplied by the end user; nothing proprietary is
included in this repository or in prebuilt open-source release packs.
"""

from __future__ import annotations

import os
import re
import shutil
import sys
import tempfile
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import InstallerError, default_data_dir
from .firmware import FirmwareRules, load_firmware_rules

_REPO_ROOT = Path(__file__).resolve().parent.parent
_DEVICES_DIR = _REPO_ROOT / "devices"


DEFAULT_METAL_BUNDLE = "NamiMetal.bundle"


@dataclass(frozen=True)
class DeviceProfile:
    codename: str
    model: str
    vendor: str
    soc: str
    soc_codename: str
    soc_marketing: str
    gpu: str
    gpu_chip_id: int
    ios_version: str
    ios_build: str
    ios_product_main: str
    ios_device_class_main: str
    ios_product_touchid: str
    ios_device_class_touchid: str
    boot_partition_size: int
    boot_header_version: str
    boot_os_version: str
    boot_os_patch_level: str
    boot_header_cmdline: str
    boot_avb_salt: str
    minimal_cmdline: tuple[str, ...]
    touchid_cmdline: tuple[str, ...]
    boot_defaults: dict[str, str]
    adt_config: dict[str, Any]
    gpu_boot_fw_files: tuple[str, ...]
    wlan_board_data: str
    modem_rfc: str
    factory_hint: str
    soc_addrs: dict[str, int]
    status: str = "reference"
    fdt_first: bool = False
    boot_ramdisk_partition: str = "boot"
    boot_embed_payload: bool = False
    init_boot_partition_size: int = 8 * 1024 * 1024
    vendor_boot_partition_size: int = 64 * 1024 * 1024
    ab_backend: str = "none"
    metal_bundle: str = DEFAULT_METAL_BUNDLE
    soc_vendor: str = ""
    has_hw_pac: bool = False
    boot_kernel_compression: str = "lz4"
    boot_avb_footer: bool = True
    boot_pagesize: int = 4096
    boot_base: int | None = None
    boot_kernel_offset: int | None = None
    boot_ramdisk_offset: int | None = None
    boot_tags_offset: int | None = None
    firmware: FirmwareRules = FirmwareRules()

    @property
    def payload_partition(self) -> str:
        """The partition whose image holds NamiOS: boot, or on some v4 phones init_boot or vendor_boot."""
        split = self.boot_header_version == "4" and self.boot_ramdisk_partition in ("init_boot", "vendor_boot")
        return self.boot_ramdisk_partition if split else "boot"

    @property
    def write_partitions(self) -> frozenset[str]:
        """Everything the installer may write on this phone. device.py refuses firmware partitions whatever this says."""
        return frozenset({"userdata", "ios27"} | {b + s for b in {"boot", self.payload_partition} for s in ("", "_a", "_b")})

    @property
    def base_bootargs(self) -> list[str]:
        return [*self.minimal_cmdline, *(f"{k}={v}" for k, v in self.boot_defaults.items())]


def added_devices_dir() -> Path | None:
    """The folder of device packs the user added; tools/mkadt.py looks there too."""
    path = os.environ.get("NAMI_DEVICES_DIR", "")
    return Path(path) if path else None


def _pack_dirs(devices_dir: Path | None) -> dict[str, Path]:
    """Codename -> folder. A pack that comes with the program wins over an added one."""
    out: dict[str, Path] = {}
    for root in (devices_dir or _DEVICES_DIR, added_devices_dir()):
        for p in root.iterdir() if root and root.is_dir() else ():
            if (p / "device.toml").is_file():
                out.setdefault(p.name, p)
    return out


def list_device_profiles(devices_dir: Path | None = None) -> list[str]:
    return sorted(_pack_dirs(devices_dir))


def device_dir(codename: str, devices_dir: Path | None = None) -> Path:
    root = devices_dir or _DEVICES_DIR
    return _pack_dirs(root).get(codename, root / codename)


def known_codename(product: str) -> str:
    """How the packs write the name a phone gives itself ("OnePlus8" is `oneplus8`), or that name."""
    return next((c for c in _pack_dirs(None) if c.lower() == product.lower()), product)


def add_device_pack(src: Path) -> str:
    """Copy a pack (device.toml, kexts.toml, maybe firmware.toml) into the user's folder, after checking that it can be used."""
    dst, src = added_devices_dir(), src.parent if src.is_file() else src
    if dst is None:
        raise InstallerError("There is no folder for added device packs.")
    if not (src / "device.toml").is_file() or not (src / "kexts.toml").is_file():
        raise InstallerError(f"{src.name} is not a device pack. It needs device.toml and kexts.toml.")
    try:
        code = str(tomllib.loads((src / "device.toml").read_text(encoding="utf-8"))["device"]["codename"])
        if not re.fullmatch(r"[a-z0-9][a-z0-9_-]{1,31}", code):
            raise InstallerError(f"The codename {code!r} is not valid. Use lower-case letters, digits, - and _.")
        if (_DEVICES_DIR / code).is_dir():
            raise InstallerError(f"{code} is already included in the installer.")
        with tempfile.TemporaryDirectory(prefix="nami-device-") as td:      # under its codename, as the tools want it
            new = Path(td) / code
            new.mkdir()
            for name in ("device.toml", "kexts.toml", "firmware.toml"):
                if (src / name).is_file():
                    shutil.copyfile(src / name, new / name)
            prof = load_device_profile(code, Path(td))
            for text in (prof.model, prof.vendor):      # they end up in the script TWRP runs
                if not re.fullmatch(r"[\w .()+,/-]{1,60}", text):
                    raise InstallerError(f"The name {text!r} is not valid.")
            if not all(re.fullmatch(r"[A-Za-z0-9.]{1,16}", t) for t in (prof.ios_version, prof.ios_build)):
                raise InstallerError("The iOS version is not valid.")
            phone_kexts(code, Path(td))
            shutil.rmtree(dst / code, ignore_errors=True)
            shutil.copytree(new, dst / code)
    except (KeyError, TypeError, ValueError, OSError) as exc:
        raise InstallerError(f"The device pack in {src.name} cannot be used: {type(exc).__name__}: {exc}") from exc
    return code


def remove_device_pack(codename: str) -> None:
    dst = added_devices_dir()
    if dst is None or codename not in list_device_profiles(dst) or (_DEVICES_DIR / codename).is_dir():
        raise InstallerError("Only added device packs can be removed.")
    shutil.rmtree(dst / codename)


def load_device_profile(codename: str = "redfin", devices_dir: Path | None = None) -> DeviceProfile:
    root = devices_dir or _DEVICES_DIR
    toml_path = device_dir(codename, root) / "device.toml"
    if not toml_path.is_file():
        raise FileNotFoundError(f"Unknown NamiOS device pack '{codename}' (missing {toml_path})")
    with toml_path.open("rb") as f:
        raw = tomllib.load(f)
    dev = raw["device"]
    ios = raw["ios"]
    boot = raw["boot"]
    adt = dict(raw.get("adt") or {})
    fw = raw.get("firmware") or {}
    metal = str(dev.get("metal_bundle", DEFAULT_METAL_BUNDLE))
    if not re.fullmatch(r"[A-Za-z0-9_-]+\.bundle", metal):
        raise ValueError(f"{toml_path}: metal_bundle {metal!r} must be a name such as {DEFAULT_METAL_BUNDLE}")
    gpu_files = tuple(str(x) for x in fw.get("gpu_boot_files", ()))
    soc_addrs = {k: int(v) for k, v in raw.get("soc", {}).get("addrs", {}).items()}
    return DeviceProfile(
        codename=str(dev["codename"]),
        model=str(dev["model"]),
        vendor=str(dev["vendor"]),
        soc=str(dev["soc"]),
        soc_codename=str(dev.get("soc_codename", "")),
        soc_marketing=str(dev.get("soc_marketing", "")),
        gpu=str(dev.get("gpu", "")),
        gpu_chip_id=int(dev.get("gpu_chip_id", 0)),
        ios_version=str(ios["version"]),
        ios_build=str(ios["build"]),
        ios_product_main=str(ios["product_main"]),
        ios_device_class_main=str(ios["device_class_main"]),
        ios_product_touchid=str(ios.get("product_touchid", ios["product_main"])),
        ios_device_class_touchid=str(ios.get("device_class_touchid", ios["device_class_main"])),
        boot_partition_size=int(boot["partition_size"]),
        boot_header_version=str(boot["header_version"]),
        boot_os_version=str(boot["os_version"]),
        boot_os_patch_level=str(boot["os_patch_level"]),
        boot_header_cmdline=str(boot["header_cmdline"]),
        boot_avb_salt=str(boot["avb_salt"]),
        minimal_cmdline=tuple(str(x) for x in boot["minimal_cmdline"]),
        touchid_cmdline=tuple(str(x) for x in boot.get("touchid_cmdline", ())),
        boot_defaults={str(k): str(v) for k, v in boot.get("defaults", {}).items()},
        adt_config=adt,
        gpu_boot_fw_files=gpu_files,
        wlan_board_data=str(fw.get("wlan_board_data", "")),
        modem_rfc=str(fw.get("modem_rfc", "")),
        factory_hint=str(fw.get("factory_hint", "")),
        soc_addrs=soc_addrs,
        status=str(dev.get("status", "reference")),
        fdt_first=bool(raw.get("soc", {}).get("fdt_first", False)),
        boot_ramdisk_partition=str(boot.get("ramdisk_partition", "boot")).strip().lower() or "boot",
        boot_embed_payload=bool(boot.get("embed_payload", False)),
        init_boot_partition_size=int(boot.get("init_boot_partition_size", 8 * 1024 * 1024)),
        vendor_boot_partition_size=int(boot.get("vendor_boot_partition_size", 64 * 1024 * 1024)),
        ab_backend=str(raw.get("storage", {}).get("ab_backend", "none")),
        metal_bundle=metal,
        soc_vendor=str(dev.get("soc_vendor", "")),
        has_hw_pac=bool(dev.get("has_hw_pac", False)),
        boot_kernel_compression=str(boot.get("kernel_compression", "lz4")).strip().lower() or "lz4",
        boot_avb_footer=bool(boot.get("avb_footer", True)),
        boot_pagesize=int(boot.get("pagesize", 4096)),
        boot_base=int(boot["base"]) if "base" in boot else None,
        boot_kernel_offset=int(boot["kernel_offset"]) if "kernel_offset" in boot else None,
        boot_ramdisk_offset=int(boot["ramdisk_offset"]) if "ramdisk_offset" in boot else None,
        boot_tags_offset=int(boot["tags_offset"]) if "tags_offset" in boot else None,
        firmware=load_firmware_rules(
            str(dev["codename"]),
            gpu_files,
            toml_path.parent,
            (root, _DEVICES_DIR),
            soc=str(dev["soc"]),
            soc_vendor=str(dev.get("soc_vendor", "")),
        ),
    )


def phone_kexts(codename: str, devices_dir: Path | None = None) -> set[str]:
    """The kexts a phone uses, by its kexts.toml."""
    path = device_dir(codename, devices_dir) / "kexts.toml"
    doc = tomllib.loads(path.read_text(encoding="utf-8")) if path.is_file() else {}
    return {str(k) for k in doc.get("pack", {}).get("kexts") or doc.get("kexts", [])}


def kexts_for_others(codename: str, devices_dir: Path | None = None) -> set[str]:
    """Kexts that only other phones use. A release has those of all its phones in one pack."""
    others = (phone_kexts(c, devices_dir) for c in list_device_profiles(devices_dir) if c != codename)
    return set().union(*others) - phone_kexts(codename, devices_dir)


ACTIVE_DEVICE: DeviceProfile = load_device_profile(os.environ.get("NAMI_DEVICE", "redfin"))

# Facts of the default phone (from devices/<NAMI_DEVICE>/device.toml)
IOS_BUILD = ACTIVE_DEVICE.ios_build

# Known 24C69 filenames (fallback if BuildManifest.plist is absent in unpacked folders)
MAIN_IPSW_DEFAULTS = {
    "os_dmg": "141-81209-101.dmg",
    "os_aea": "141-81209-101.dmg.aea",
    "sysos_dmg": "141-81129-109.dmg",
    "sysos_aea": "141-81129-109.dmg.aea",
    "appos_dmg": "141-82350-110.dmg",
    "devicetree_im4p": "Firmware/all_flash/DeviceTree.d421ap.im4p",
    "devicetree_adt": "d421ap.adt",
}

TOUCHID_IPSW_DEFAULTS = {
    "os_dmg": "141-82506-101.dmg",
    "os_aea": "141-82506-101.dmg.aea",
    "sysos_dmg": "141-81412-109.dmg",
    "sysos_aea": "141-81412-109.dmg.aea",
}

BOOT_PARTITION_SIZE = ACTIVE_DEVICE.boot_partition_size

# Canonical [adt] settings (from devices/<NAMI_DEVICE>/device.toml)
DEFAULT_ADT_CONFIG: dict[str, Any] = {
    k: v for k, v in ACTIVE_DEVICE.adt_config.items() if k != "mesa"
}

# Canonical XNU boot-args (full list for compatibility; minimal list when kernel board defaults are active)
MINIMAL_BOOTARGS = list(ACTIVE_DEVICE.minimal_cmdline)
BASE_BOOTARGS = ACTIVE_DEVICE.base_bootargs


def build_cmdline(
    partition_name: str = "userdata",
    enable_touchid: bool = False,
    extra_args: list[str] | None = None,
    minimal: bool = False,
    device: DeviceProfile | None = None,
) -> str:
    """Build the canonical XNU boot-args line from a NamiOS device pack.

    With minimal=True, emits only the minimal override flags (relying on the
    kernel's compiled-in [boot.defaults] from nami_board_gen.h).
    """
    prof = device or ACTIVE_DEVICE
    args = list(prof.minimal_cmdline) if minimal else prof.base_bootargs
    # Insert ufsroot immediately after rd=ufsroot0 / rd=namiroot0
    rd_idx = next((i for i, a in enumerate(args) if a.startswith("rd=")), len(args) - 1)
    args.insert(rd_idx + 1, f"ufsroot={partition_name}")
    if enable_touchid:
        args.extend(prof.touchid_cmdline)
    if not minimal:
        # INS-03: normal installer images restart into the boot slot instead of stopping in fastboot.
        # Kept out of devices/*/device.toml [boot.defaults] so pa27 RAM boots and bring-up images stay at 1.
        if not any(a.split("=", 1)[0] in ("sweetrebootfb", "namirebootfb") for a in args):
            args.append("sweetrebootfb=0")
    if extra_args:
        # Replace matching key=val args cleanly (XNU honors the first occurrence)
        extra_keys = {a.split("=", 1)[0] for a in extra_args if a.strip()}
        if "namirebootfb" in extra_keys:
            extra_keys.add("sweetrebootfb")
        elif "sweetrebootfb" in extra_keys:
            extra_keys.add("namirebootfb")
        args = [a for a in args if a.split("=", 1)[0] not in extra_keys]
        args.extend([a.strip() for a in extra_args if a.strip()])
    return " ".join(args)


def build_bringup_cmdline(
    partition_name: str = "userdata",
    extra_args: list[str] | None = None,
    device: DeviceProfile | None = None,
) -> str:
    """Build safe minimal XNU boot-args for first-boot bring-up on a new device.

    Keeps USB Ethernet (`sweetusb=2`), early serial/framebuffer logging, and `nami.nodefaults=1`
    so unverified peripheral defaults do not probe unknown hardware on an unfamiliar board.
    """
    prof = device or ACTIVE_DEVICE
    bringup_extras = ["nami.nodefaults=1", "sweetusb=2", "wdt=-1", *(extra_args or ())]
    return build_cmdline(
        partition_name=partition_name,
        enable_touchid=False,
        extra_args=bringup_extras,
        minimal=True,
        device=prof,
    )


# Required GPU firmware files embedded into boot ADT by tools/mkpayload.py --gpufw
GPU_BOOT_FW_FILES = ACTIVE_DEVICE.gpu_boot_fw_files


@dataclass(frozen=True)
class InputSlotSpec:
    id: str
    title: str
    required: bool
    category: str  # "apple", "google_qualcomm", "device_unique", "oss", "optional"
    summary: str
    where_to_get: str
    accepted_formats: tuple[str, ...]
    enables: str


_IPHONES = {"iPhone12,3": "iPhone 11 Pro", "iPhone14,6": "iPhone SE (3rd generation)"}


def build_input_slots(device: DeviceProfile | None = None, *, bringup: bool = False) -> tuple[InputSlotSpec, ...]:
    """Return input slot specifications tailored to `device` (and optional `bringup` mode).

    In `bringup=True`, only the open-source NamiOS build pack (`oss_bundle`) is required:
    a porter can pack a RAM-bootable bring-up `boot.img` with zero proprietary Apple/Android files.
    """
    d = device or ACTIVE_DEVICE
    code = d.codename
    main, touch = (_IPHONES.get(p, p) for p in (d.ios_product_main, d.ios_product_touchid))
    hint = f" ({d.factory_hint})" if d.factory_hint else ""
    fw = d.firmware
    formats = [
        fw.archive,
        " or ".join(p for p in (fw.image_zip, fw.vendor) if p) + (f", with {fw.modem}" if fw.modem else ""),
        "a folder made by 'Copy from the phone'",
    ]
    return (
        InputSlotSpec(
            id="oss_bundle",
            title="NamiOS release",
            required=True,
            category="oss",
            summary="Kernel, boot shim, Metal driver and phone tools.",
            where_to_get="Download the latest release here, or build from source.",
            accepted_formats=("namios-oss-*.tar.gz from the project's releases", "a NamiOS checkout with its builds"),
            enables="All NamiOS components",
        ),
        InputSlotSpec(
            id="ipsw_main",
            title=f"iOS {d.ios_version} for the {main} (IPSW)",
            required=not bringup,
            category="apple",
            summary=f"iOS {d.ios_version} ({d.ios_build}) from Apple, about 11 GB.",
            where_to_get=f"https://ipsw.me/download/{d.ios_product_main}/{d.ios_build}/",
            accepted_formats=(
                f"{d.ios_product_main}*_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "a folder with its decrypted disk images and device tree",
            ),
            enables="iOS",
        ),
        InputSlotSpec(
            id="pixel_factory",
            title=f"{d.model} ({code}) stock firmware",
            required=not bringup,
            category="google_qualcomm",
            summary=(f"Factory image from {fw.source}{hint}." if fw.source else f"The phone's own firmware{hint}."),
            where_to_get=fw.url or "Connect the phone and select 'Copy from the phone'.",
            accepted_formats=tuple(f for f in formats if f),
            enables="Graphics, Wi-Fi, Bluetooth, sound, cellular, video and sensors",
        ),
        InputSlotSpec(
            id="pixel_device_unique",
            title="Phone calibration data",
            required=False,
            category="device_unique",
            summary="Modem data and sensor calibration, unique to your phone.",
            where_to_get="Connect the phone in TWRP and select 'Copy from the phone'.",
            accepted_formats=("the folder that the copy made, or a .tar.gz of it",),
            enables="Calls, mobile data and calibrated sensors",
        ),
        InputSlotSpec(
            id="ipsw_touchid",
            title=f"iOS {d.ios_version} for the {touch} (IPSW)",
            required=False,
            category="apple",
            summary="IPSW of an iPhone with Touch ID. Only two files from it are used.",
            where_to_get=f"https://ipsw.me/download/{d.ios_product_touchid}/{d.ios_build}/",
            accepted_formats=(
                f"{d.ios_product_touchid}_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "libBKDM1.dylib and com.apple.biometrickitd.mesa.plist from an earlier build",
            ),
            enables="Touch ID with the phone's fingerprint sensor",
        ),
        InputSlotSpec(
            id="twrp_img",
            title=f"TWRP for {code}",
            required=False,
            category="optional",
            summary="Recovery system, booted from RAM.",
            where_to_get="https://twrp.me/Devices/",
            accepted_formats=(f"twrp-*-{code}.img",),
            enables="Copying files from the phone, reading logs and installing over USB",
        ),
        InputSlotSpec(
            id="kexts",
            title="Extra kexts",
            required=False,
            category="optional",
            summary="Drivers that replace or extend those in the release.",
            where_to_get="A release's kext pack, a community kext, or your own (docs/building-and-releasing-kexts.md).",
            accepted_formats=(f"namios-kexts-{code}-*.tar.gz or .zip", "*.kext, or a folder of them"),
            enables="Custom drivers",
        ),
        InputSlotSpec(
            id="ssh_pubkey",
            title="SSH public key",
            required=False,
            category="optional",
            summary="For a root shell on the phone over USB (192.168.7.2).",
            where_to_get="Your .pub file. Keys in your .ssh folder are detected automatically.",
            accepted_formats=("*.pub",),
            enables="SSH access",
        ),
    )


INPUT_SLOTS: tuple[InputSlotSpec, ...] = build_input_slots(ACTIVE_DEVICE)

# Names for two slots that fit every phone. The IDs are older than support for other phones; saved reports and scripts use them.
SLOT_ALIASES = {"stock_firmware": "pixel_factory", "device_unique_fw": "pixel_device_unique"}


INPUT_SLOT_MAP: dict[str, InputSlotSpec] = {s.id: s for s in INPUT_SLOTS}
INPUT_SLOT_MAP |= {alias: INPUT_SLOT_MAP[sid] for alias, sid in SLOT_ALIASES.items()}


@dataclass
class ToolCheck:
    name: str
    path: str | None
    required_for: str
    install_hint: str
    available: bool = field(init=False)

    def __post_init__(self) -> None:
        self.available = self.path is not None

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "path": self.path,
            "available": self.available,
            "required_for": self.required_for,
            "install_hint": self.install_hint,
        }


def find_executable(names: tuple[str, ...]) -> str | None:
    """A program on this computer: in the installer's own platform-tools folder, on PATH, or where Google's tools usually are."""
    home = Path.home()
    exe = ".exe" if sys.platform == "win32" else ""
    own = default_data_dir() / "platform-tools"
    for name in names:
        if (own / f"{name}{exe}").is_file():
            return str(own / f"{name}{exe}")
    extra_dirs = [
        home / "bin", "/usr/sbin", "/sbin", "/usr/local/bin", "/opt/homebrew/bin",
        home / "Library" / "Android" / "sdk" / "platform-tools",
        home / "Android" / "Sdk" / "platform-tools",
        home / "AppData" / "Local" / "Android" / "Sdk" / "platform-tools",
    ]
    search_path = os.pathsep.join([os.environ.get("PATH", ""), *map(str, extra_dirs)])
    for name in names:
        if hit := shutil.which(name, path=search_path):
            return hit
    return None


def check_host_tools() -> list[ToolCheck]:
    """The programs the installer does not bring along: only what talks to the phone."""
    hint = "Get Android platform-tools in the installer, or from " + "https://developer.android.com/studio/releases/platform-tools"
    return [
        ToolCheck("adb", find_executable(("adb", "adb.exe")), "Reading files from the phone, and installing from TWRP", hint),
        ToolCheck("fastboot", find_executable(("fastboot", "fastboot.exe")), "Starting an image from memory, and installing", hint),
    ]
