"""Which stock firmware files a phone needs, and where they are: devices/<codename>/firmware.toml, or the rules
that Qualcomm phones share in devices/firmware-qcom.toml (which also describes the format).

The scanner recognises stock archives by these rules, `extract.py` unpacks them, and `device.py` copies the same files from a
connected phone. The rules end up in commands on the phone, so only plain names and wildcards are accepted.
"""

from __future__ import annotations

import fnmatch
import re
import tomllib
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import InstallerError

STAGES = ("fw", "gpufw", "hexagon", "fpc", "tz")        # what the builder installs; gpufw goes into the boot image
UNIQUE_DIR = "fw/rmtfs"                                 # copies of the partitions that belong to one phone
_PATTERN = re.compile(r"[A-Za-z0-9*\[][A-Za-z0-9._*?+\[\]-]*")
_FOLDER = re.compile(r"[A-Za-z0-9_][A-Za-z0-9._+-]*(/[A-Za-z0-9_][A-Za-z0-9._+-]*)*")
_PARTITION = re.compile(r"[a-z][a-z0-9_]*")


@dataclass(frozen=True)
class FileRule:
    id: str
    label: str
    image: str                      # "vendor" or "modem"
    source: str                     # folder in that image
    match: tuple[str, ...]          # file names; none: the whole folder
    to: tuple[str, ...]
    only_missing: bool = False
    lower: bool = False

    def wants(self, name: str) -> bool:
        return any(fnmatch.fnmatchcase(name, p) for p in self.match)


@dataclass(frozen=True)
class FirmwareRules:
    layout: str = ""                # stock layout preset ("google-factory", "flat-images", "phone-only", or "")
    source: str = ""                # whose stock firmware it is
    url: str = ""
    archive: str = ""
    image_zip: str = ""
    vendor: str = "vendor.img"
    modem: str = ""
    modem_partition: str = ""
    persist_partition: str = ""
    persist_folders: Mapping[str, str] = field(default_factory=dict)
    unique: tuple[str, ...] = ()
    soc0: str = ""
    files: tuple[FileRule, ...] = ()

    def of(self, image: str) -> list[FileRule]:
        return [r for r in self.files if r.image == image]

    @property
    def unique_files(self) -> tuple[str, ...]:
        return tuple(f"{p}.img" for p in self.unique)

    @property
    def fw_folders(self) -> tuple[str, ...]:
        """The folders inside fw/, such as modem: a folder of firmware may also have them at its top."""
        dirs = [t.split("/")[1] for r in self.files for t in r.to if t.startswith("fw/")]
        return tuple(dict.fromkeys([*dirs, UNIQUE_DIR.split("/")[1]]))

    def loose(self) -> list[FileRule]:
        """The rules that say enough to sort files lying loose in a folder. "*.mbn" does not."""
        return [r for r in self.files if r.match and not any(p.startswith("*.") for p in r.match)]


def find_name(names: Iterable[str], pattern: str) -> str | None:
    """The first path whose file name fits, whatever the case."""
    return next((n for n in names if fnmatch.fnmatchcase(n.rsplit("/", 1)[-1].lower(), pattern.lower())), None) if pattern else None


def _gpu_patterns(files: Iterable[str]) -> list[str]:
    """The GPU's files; a signed image in parts (x.mdt, x.b02, ...) counts with all of them."""
    out = []
    for name in files:
        stem, _, ext = name.rpartition(".")
        out.append(f"{stem}.*" if ext == "mdt" or re.fullmatch(r"b\d\d", ext) else name)
    return list(dict.fromkeys(out))


_QCOM_SOC_PREFIXES = ("sm", "sdm", "msm", "apq", "qcm", "qcs", "sc")

# Named [stock].layout presets so non-Google Qualcomm packs (OnePlus, Xiaomi, Nothing, Motorola,
# or live-device-only pulls) do not inherit Google factory ZIP nested-archive defaults (SYS-68).
_STOCK_LAYOUT_PRESETS: Mapping[str, Mapping[str, str]] = {
    "google-factory": {
        "source": "Google",
        "archive": "{codename}-*-factory-*.zip",
        "image_zip": "image-{codename}-*.zip",
        "vendor": "vendor.img",
        "modem": "radio-{codename}-*.img",
    },
    "flat-images": {
        "source": "",
        "url": "",
        "archive": "{codename}-*.zip",
        "image_zip": "",
        "vendor": "vendor.img",
        "modem": "modem.img",
    },
    "phone-only": {
        "source": "",
        "url": "",
        "archive": "",
        "image_zip": "",
        "vendor": "vendor.img",
        "modem": "",
    },
}


def _merge_stock(shared_stock: Mapping[str, Any], own_stock: Mapping[str, Any], where: str) -> dict[str, Any]:
    """Merge shared + device [stock], applying an explicit [stock].layout preset when requested."""
    layout = str(own_stock.get("layout", "")).strip().lower()
    if layout:
        if layout not in _STOCK_LAYOUT_PRESETS:
            valid = ", ".join(sorted(_STOCK_LAYOUT_PRESETS))
            raise InstallerError(f"{where}: unknown [stock].layout {layout!r} (expected one of: {valid}).")
        merged = {**shared_stock, **_STOCK_LAYOUT_PRESETS[layout], **own_stock}
        merged["layout"] = layout
        return merged
    merged = {**shared_stock, **own_stock}
    merged.setdefault("layout", str(shared_stock.get("layout", "")).strip().lower())
    return merged


def _is_qcom_soc(soc: str, soc_vendor: str = "") -> bool:
    v = soc_vendor.strip().lower()
    if v:
        return v in ("qcom", "qualcomm")
    s = soc.strip().lower()
    if not s:
        return True
    return s.startswith(_QCOM_SOC_PREFIXES) or "qcom" in s or "qualcomm" in s or "snapdragon" in s


def load_firmware_rules(
    codename: str,
    gpu_files: Iterable[str],
    device_dir: Path,
    shared_dirs: Iterable[Path],
    *,
    soc: str = "",
    soc_vendor: str = "",
) -> FirmwareRules:
    """The rules for one phone. `shared_dirs` is where firmware-<base>.toml may be."""
    own = device_dir / "firmware.toml"
    if own.is_file():
        doc: dict[str, Any] = tomllib.loads(own.read_text(encoding="utf-8"))
        where = str(own)
    elif _is_qcom_soc(soc, soc_vendor):
        doc = {"base": "qcom"}
        where = "firmware-qcom.toml"
    else:
        doc = {}
        where = f"{codename} (no firmware.toml)"
    if base := doc.get("base"):
        path = next((d / f"firmware-{base}.toml" for d in shared_dirs if (d / f"firmware-{base}.toml").is_file()), None)
        if path is None:
            raise InstallerError(f"{where}: there is no firmware-{base}.toml.")
        shared = tomllib.loads(path.read_text(encoding="utf-8"))
        drop, mine = set(doc.get("leave_out", ())), {f.get("id"): f for f in doc.get("files", ())}
        if unknown := drop - {f["id"] for f in shared["files"]}:
            raise InstallerError(f"{where}: leave_out names {min(unknown)!r}, which firmware-{base}.toml does not have.")
        kept = [mine.pop(f["id"], f) for f in shared["files"] if f["id"] not in drop]
        doc = {
            "stock": _merge_stock(shared.get("stock", {}), doc.get("stock", {}), where),
            "phone": {**shared["phone"], **doc.get("phone", {})},
            "files": [*kept, *mine.values()],
        }
    elif "stock" in doc:
        doc = {**doc, "stock": _merge_stock({}, doc["stock"], where)}

    def fill(text: Any) -> str:
        return str(text).replace("{codename}", codename)

    def check(text: str, kind: re.Pattern[str], what: str) -> str:
        if not kind.fullmatch(text):
            raise InstallerError(f"{where}: {what} {text!r} is not a plain name.")
        return text

    def stage(text: Any) -> str:
        path = check(fill(text), _FOLDER, "the folder")
        if path.split("/")[0] not in STAGES:
            raise InstallerError(f"{where}: {path!r} must start with one of {', '.join(STAGES)}.")
        return path

    rules = []
    for f in doc.get("files", ()):
        if not f.get("id") or f.get("image") not in ("vendor", "modem") or not f.get("from") or not f.get("to"):
            raise InstallerError(f"{where}: each [[files]] needs id, image (vendor or modem), from and to.")
        match: list[str] = []
        for p in f.get("match", ()):
            match += _gpu_patterns(gpu_files) if p == "{gpu}" else [fill(p)]
        if f.get("match") and not match:                # {gpu}, and this phone's GPU loads no files
            continue
        rules.append(FileRule(
            id=str(f["id"]), label=str(f.get("label", f["id"])), image=f["image"], source=check(fill(f["from"]), _FOLDER, "the folder"),
            match=tuple(check(p, _PATTERN, "the file name") for p in match), to=tuple(stage(t) for t in f["to"]),
            only_missing=bool(f.get("only_missing")), lower=bool(f.get("lower")),
        ))
    stock, on_phone = doc.get("stock", {}), doc.get("phone", {})

    def partition(name: Any) -> str:
        return check(str(name), _PARTITION, "the partition") if name else ""

    return FirmwareRules(
        layout=str(stock.get("layout", "")),
        source=str(stock.get("source", "")), url=fill(stock.get("url", "")), archive=fill(stock.get("archive", "")),
        image_zip=fill(stock.get("image_zip", "")), vendor=fill(stock.get("vendor", "vendor.img" if doc else "")), modem=fill(stock.get("modem", "")),
        modem_partition=partition(on_phone.get("modem")), persist_partition=partition(on_phone.get("persist")),
        persist_folders={check(k, _FOLDER, "the folder"): stage(v) for k, v in on_phone.get("persist_folders", {}).items()},
        unique=tuple(partition(p) for p in on_phone.get("unique", ())),
        soc0=stage(on_phone["soc0"]) if on_phone.get("soc0") else "", files=tuple(rules),
    )
