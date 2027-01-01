"""The kext manager: which kexts a NamiOS boot image holds, and the same image with others.

Kexts are linked onto the kernel inside the boot image. When the `.kext` files of all of them are at hand, a change links
them all again. In an image from elsewhere, such as one read from a phone, the kexts without a file stay as they are linked and
only the others change (`BootImage.keep_and_link`). Files come from the build that made the image, a release's kext pack or the
user. Most have the same version number in every release, so a file only counts as the one in an image if its content is the
same (`_same`).
"""

from __future__ import annotations

import datetime
import hashlib
import json
import os
import re
import shutil
import tempfile
import tomllib
import zlib
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Any, Callable, Iterable

from . import InstallerError, REPO_ROOT
from .bootimg import BootImage, _linker
from .catalog import device_dir, list_device_profiles, load_device_profile
from .phone import PhoneSystem

LogFn = Callable[[str], None]
MAX_KEXT = 32 << 20
_RESERVED = re.compile(r"(con|prn|aux|nul|com\d|lpt\d)(\..*)?", re.I)      # names Windows keeps for itself


def image_name(name: str) -> str:
    """The file name for an image the user named; it must work on every system."""
    stem = re.sub(r"\.img$", "", name.strip(), flags=re.I).strip()
    if not re.fullmatch(r"[^\W_][\w .()+-]{0,99}", stem) or stem.endswith(".") or _RESERVED.fullmatch(stem):
        raise InstallerError("Invalid name. Use up to 100 letters, digits, spaces and . _ - + ( ), starting with a letter or digit.")
    return stem + ".img"


@dataclass(frozen=True)
class KextFile:
    id: str                 # its SHA-256
    path: Path
    name: str
    version: str
    abi: int
    size: int
    kext_class: str = "unstamped"
    kernel_uuid: str = ""
    build_id_kind: int | None = None
    abi_hash: str = ""
    abi_dep_type_ids: tuple[int, ...] = ()

    def to_dict(self) -> dict[str, Any]:
        return {"id": self.id, "name": self.name, "version": self.version, "abi": self.abi, "size": self.size,
                "class": self.kext_class, "build_id_kind": self.build_id_kind, "kernel_uuid": self.kernel_uuid,
                "abi_hash": self.abi_hash, "path": str(self.path)}


@lru_cache(maxsize=512)
def _read(path: Path, _mtime: int, size: int) -> KextFile:
    nkl = _linker()
    if size > MAX_KEXT:
        raise InstallerError(f"{path.name} is not a kext.")
    raw = path.read_bytes()
    try:
        meta = nkl.read_kext_meta(raw)
    except nkl.KextLinkError as exc:
        raise InstallerError(f"{path.name} is not a NamiOS kext ({str(exc).removeprefix('<memory>: ')}).") from exc
    return KextFile(
        hashlib.sha256(raw).hexdigest(), path, meta["name"], meta["version"], meta["kpi_abi_version"], len(raw),
        meta.get("class", "unstamped"), meta.get("kernel_uuid") or "",
        meta.get("build_id_kind"), meta.get("abi_hash") or "",
        tuple(meta.get("abi_dep_type_ids") or ()),
    )


def read_kext(path: Path) -> KextFile:
    st = path.stat()
    return _read(path, st.st_mtime_ns, st.st_size)


def _number(version: str) -> tuple[int, ...]:
    return tuple(int(n) for n in re.findall(r"\d+", version))


def phone_key(serial: str) -> str:
    """Tells phones apart without keeping their serial numbers."""
    return hashlib.sha256(b"nami-phone " + serial.encode()).hexdigest()[:16]


def _same(file: KextFile, linked: dict[str, bytes]) -> bool:
    """Whether the kext `linked` in an image was made from this file: all of it is the same, except where the linker put addresses."""
    nkl = _linker()
    kext = nkl.parse_kext(file.path)
    nkl._prepare_layout(kext)                           # where the linker puts each section
    for sec in kext.sections:
        if not sec.bucket or not sec.data:
            continue
        mine, there = bytearray(sec.data), bytearray(linked[sec.bucket][sec.bucket_off:][:len(sec.data)])
        for at, _sym, _pcrel, length, _ext, _type in sec.relocs:
            for part in (mine, there):
                part[at:at + (1 << length)] = bytes(len(part[at:at + (1 << length)]))
        if mine != there:
            return False
    return True


class KextManager:
    def __init__(self, folder: Path, output_dir: Path, repo_root: Path = REPO_ROOT) -> None:
        self.folder = folder                            # files the user added or downloaded
        self.output_dir = output_dir
        self.repo_root = repo_root
        self.phone_dir = output_dir / "from the phone"  # copies of what was on it
        self.trial_dir = output_dir / "not saved"       # an image that was started from memory and not kept yet
        self._opened: dict[tuple[str, int, int], BootImage] = {}
        self._facts: dict[tuple[str, int, int], dict[str, Any] | None] = {}

    # ---- kext files

    def about(self) -> dict[str, dict[str, Any]]:
        """What each NamiOS kext is, from kexts/**/kext.toml."""
        out = {}
        for path in sorted((self.repo_root / "kexts").rglob("kext.toml")):
            k = tomllib.loads(path.read_text(encoding="utf-8"))["kext"]
            out[k["name"]] = {"description": k["description"], "kind": k["category"].split("/")[0],
                              "category": k["category"], "feature": k.get("feature", ""), "depends": k.get("depends", []),
                              "any": bool(k.get("generic")), "tested": k.get("verified_on", [])}
        return out

    def phones(self) -> dict[str, dict[str, Any]]:
        """For each phone NamiOS knows: the kexts it uses, and its chips that no kext drives yet."""
        out = {}
        packs = self.repo_root / "devices"
        for code in list_device_profiles(packs):
            path = device_dir(code, packs) / "kexts.toml"
            doc = tomllib.loads(path.read_text(encoding="utf-8")) if path.is_file() else {}
            pack, prof = doc.get("pack", {}), load_device_profile(code, packs)
            out[code] = {"model": prof.model, "chip": prof.soc_marketing or prof.soc, "status": pack.get("status", ""),
                         "kexts": pack.get("kexts") or doc.get("kexts", []), "missing": doc.get("missing", [])}
        return out

    def files(self) -> list[KextFile]:
        """Every kext file at hand, newest first, each content once."""
        found: dict[str, KextFile] = {}
        paths = [p for d in (self.folder, self.output_dir / "kexts") if d.is_dir() for p in d.rglob("*.kext") if p.is_file()]
        for p in sorted(paths, key=lambda p: p.stat().st_mtime, reverse=True):
            try:
                k = read_kext(p)
            except (InstallerError, OSError):
                continue
            found.setdefault(k.id, k)
        return list(found.values())

    def add(self, paths: Iterable[Path], only: Iterable[str] | None = None) -> list[KextFile]:
        """Copy kexts into the installer's folder: `.kext` files, folders of them, or packs from a release; with `only`, just those."""
        from .builder import _is_kext_archive, _unpack_kext_archive

        out = []
        with tempfile.TemporaryDirectory(prefix="nami-kexts-") as td:
            for n, p in enumerate(paths):
                if not p.exists():
                    raise InstallerError(f"{p} does not exist.")
                if _is_kext_archive(p):
                    files = _unpack_kext_archive(p, Path(td) / str(n))
                else:
                    files = sorted(p.rglob("*.kext")) if p.is_dir() else [p]
                if not files:
                    raise InstallerError(f"There are no kexts in {p.name}.")
                out += [self._keep(k) for k in map(read_kext, files) if only is None or k.name in only]
        return out

    def _keep(self, k: KextFile) -> KextFile:
        self.folder.mkdir(parents=True, exist_ok=True)
        dst = self.folder / f"{re.sub(r'[^A-Za-z0-9._-]', '_', k.name)}-{k.id[:12]}.kext"
        if not dst.is_file():
            shutil.copyfile(k.path, dst)
        else:
            os.utime(dst)                               # the newest again
        return read_kext(dst)

    def delete(self, ident: str) -> None:
        """Remove a kext file from the library. Images that use it stay as they are."""
        mine = [p for p in self.folder.rglob("*.kext") if p.is_file() and hashlib.sha256(p.read_bytes()).hexdigest() == ident] if self.folder.is_dir() else []
        if not mine:
            raise InstallerError("This kext is not in the library folder.")
        for p in mine:
            p.unlink()

    def library(self, latest: dict[str, dict[str, Any]], builds: dict[str, dict[str, Any]], community: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """Every kext on this computer, in the newest release, known to NamiOS or on the community list.

        `latest`: name -> the newest release's kext; `builds`: which release a file is from (releases.kext_builds). Kexts of
        two releases may have the same version, so a file is told by its content.
        """
        about, phones, files = self.about(), self.phones(), self.files()
        by_others = {k["name"]: k for k in community}
        out = []
        for name in sorted({*about, *latest, *by_others, *(f.name for f in files)}, key=str.lower):
            a, c, new = about.get(name, {}), by_others.get(name), latest.get(name)
            if c:
                new = {"version": c["version"], "abi": c["kpi_abi_version"], "size": c["download"]["size_bytes"], "sha256": c["download"]["sha256"]}
            mine = [f for f in files if f.name == name]
            if not mine:
                state = "available" if new else "unavailable"
            elif not new:
                state = "local"
            elif any(f.id == new["sha256"] for f in mine):
                state = "current"
            elif any(f.id in builds or _number(f.version) < _number(new["version"]) for f in mine):
                state = "update"
            else:
                state = "local"                         # built here, or from somewhere else
            wants = c["devices"] if c else [code for code, p in phones.items() if name in p["kexts"]]
            out.append({
                "name": name, "state": state, "latest": new, "description": c["description"] if c else a.get("description", ""),
                "kind": (c or a).get("category", "").split("/")[0], "any": bool(a.get("any")) or "any" in wants, "phones": [w for w in wants if w != "any"],
                "tested": c["tested_on"] if c else a.get("tested", []), "depends": a.get("depends"),
                "community": c and {k: c[k] for k in ("author", "license", "source", "verification", "replaces")},
                "files": [{**f.to_dict(), "tag": builds.get(f.id, {}).get("tag", ""), "removable": self.folder in f.path.parents} for f in mine],
            })
        return out

    # ---- boot images

    def images(self, folder: Path | None = None) -> list[Path]:
        """NamiOS boot images in the output folder (the saved ones) or another, newest first."""
        found = [p for p in (folder or self.output_dir).glob("*.img") if p.is_file() and p.stat().st_size <= 512 << 20]
        return [p for p in sorted(found, key=lambda p: p.stat().st_mtime, reverse=True) if self.facts(p)]

    def facts(self, path: Path) -> dict[str, Any] | None:
        """What the list of images shows and compares; None if it is no NamiOS image. Read once per file."""
        st = path.stat()
        key = (str(path), st.st_mtime_ns, st.st_size)
        if key not in self._facts:
            try:
                img = self.open(path)
                self._facts[key] = {
                    "path": str(path), "name": path.name, "date": int(st.st_mtime), "device": img.device, "partition": img.partition, "sha256": hashlib.sha256(img.raw).hexdigest(),
                    "kexts": len(img.kexts), "names": [k["name"] for k in img.kexts], "uuid": img.kernel_uuid, "crc": img.manifest.get("manifest_crc32"),
                    "codes": {k["name"]: zlib.crc32(b"".join(p.values())) for k, p in zip(img.kexts, img.kext_parts())},
                }
            except InstallerError:
                self._facts[key] = None
        return self._facts[key]

    def listed(self, folder: Path | None = None) -> list[dict[str, Any]]:
        return [{k: v for k, v in (self.facts(p) or {}).items() if k in ("path", "name", "date", "device", "partition", "sha256", "kexts", "names")} for p in self.images(folder)]

    def with_checksum(self, sha256: str) -> Path | None:
        """The image with this content, a saved one first."""
        return next((p for d in (None, self.phone_dir) for p in self.images(d) if (self.facts(p) or {})["sha256"] == sha256), None) if sha256 else None

    # ---- what is on the phone, as far as the installer has seen

    @property
    def _seen_file(self) -> Path:
        return self.phone_dir / "seen.json"

    def seen(self) -> dict[str, dict[str, Any]]:
        """Phone (a hash of its serial number) -> {device, slot, sha256, at}: the boot image last read on it or written to it."""
        try:
            got = json.loads(self._seen_file.read_text(encoding="utf-8"))
            return got if isinstance(got, dict) else {}
        except (OSError, ValueError):
            return {}

    def note(self, serial: str, device: str, slot: str, sha256: str) -> None:
        self.phone_dir.mkdir(parents=True, exist_ok=True)
        now = int(datetime.datetime.now().timestamp())
        self._seen_file.write_text(json.dumps({**self.seen(), phone_key(serial): {"device": device, "slot": slot, "sha256": sha256, "at": now}},
                                              indent=1), encoding="utf-8")

    def open(self, path: Path) -> BootImage:
        path = path.expanduser().resolve()
        if not path.is_file():
            raise InstallerError(f"{path} does not exist.")
        st = path.stat()
        key = (str(path), st.st_mtime_ns, st.st_size)
        if key not in self._opened:
            while len(self._opened) >= 4:               # each holds a whole image
                self._opened.pop(next(iter(self._opened)))
            self._opened[key] = BootImage.open(path)
        return self._opened[key]

    def _files_in(self, img: BootImage) -> dict[str, str | None]:
        """The file each kext in an image was linked from, where it is at hand."""
        files, out = self.files(), {}
        for k, parts in zip(img.kexts, img.kext_parts()):
            mine = next((f for f in files if f.name == k["name"] and f.version == k["version"] and _same(f, parts)), None)
            out[str(k["name"])] = mine.id if mine else None
        return out

    def describe(self, path: Path) -> dict[str, Any]:
        """What the kext manager shows about an image."""
        img = self.open(path)
        built_in = img.drivers_built_in
        files = self._files_in(img)
        kexts = [{**k, "file": files[str(k["name"])]} for k in img.kexts]
        why = ""
        if built_in:
            why = ("The drivers in this image are built into the kernel. Build a new system to use kexts.")
        return {
            "path": str(img.path), "name": img.path.name, "sha256": (self.facts(img.path) or {})["sha256"], "device": img.device,
            "partition": img.partition, "kernel_uuid": img.kernel_uuid,
            "abi": img.abi, "crc": img.manifest.get("manifest_crc32"), "can_change": not built_in, "why_not": why, "kexts": kexts,
        }

    def find(self, there: PhoneSystem) -> Path | None:
        """The image on this computer that a phone runs."""
        for p in [*self.images(), *self.images(self.phone_dir), *self.images(self.trial_dir)]:
            f = self.facts(p) or {}
            if f["uuid"] != there.kernel.get("uuid", "").upper() or f["crc"] != there.crc:
                continue
            # The manifest's checksum covers names and addresses; two builds of a kext differ only in their content
            if all(f["codes"].get(name) == code for name, code in there.codes.items()):
                return p
        return None

    def save(self, path: Path, ids: list[str], log: LogFn = print, out: Path | None = None, keep: Iterable[str] = (),
             name: str = "") -> dict[str, Any]:
        """Write the image again with exactly these kext files, and the kexts named in `keep` as they are in it; the original stays."""
        img = self.open(path)
        if name:
            out = self._free(name)
        keep = set(keep)
        if strange := keep - {str(k["name"]) for k in img.kexts}:
            raise InstallerError(f"{min(strange)} is not in {img.path.name}.")
        if keep:                                        # then those whose file is the one in the image can stay as well
            inside = {i: name for name, i in self._files_in(img).items() if i and name not in keep}
            keep |= {inside[i] for i in ids if i in inside}
            ids = [i for i in ids if i not in inside]
        by_id = {f.id: f for f in self.files()}
        missing = [i for i in ids if i not in by_id]
        if missing:
            raise InstallerError("A selected kext file is missing from the installer's folder. Add it again.")
        chosen = sorted((by_id[i] for i in ids), key=lambda k: k.name)
        names = [*keep, *(k.name for k in chosen)]
        twice = sorted({n for n in names if names.count(n) > 1})
        if twice:
            raise InstallerError(f"{twice[0]} is selected twice.")
        for k in chosen:
            if img.abi is not None and k.abi != img.abi:
                raise InstallerError(f"{k.name} {k.version} is for kernel interface {k.abi}, and this image's kernel has {img.abi}. "
                                     "Build a new system from the release it belongs to.")
            if k.kext_class == "build-bound":
                if k.build_id_kind == 2:
                    nkl = _linker()
                    nah = nkl._load_abi_hash()
                    ok, reason = (
                        nah.verify_kext_abi_hash(bytes.fromhex(k.abi_hash), list(k.abi_dep_type_ids), img.kernel_abi_table)
                        if nah is not None and k.abi_hash
                        else (False, "ABI_HASH verifier unavailable")
                    )
                    if not ok:
                        raise InstallerError(
                            f"{k.name} {k.version} failed kernel ABI layout check ({reason}) against {img.path.name}. "
                            "Download the matching kext pack for this kernel release."
                        )
                elif img.kernel_uuid and k.kernel_uuid.upper() != img.kernel_uuid.upper():
                    raise InstallerError(
                        f"{k.name} {k.version} is tied to kernel build {k.kernel_uuid}, "
                        f"but {img.path.name} has kernel build {img.kernel_uuid}. "
                        "Download the matching kext pack for this kernel release."
                    )
            if k.kext_class == "unstamped" and img.build_policy >= 1:
                raise InstallerError(
                    f"{k.name} {k.version} was built before SYS-61 (no class/build stamp) and cannot be linked onto "
                    f"{img.path.name}. Download the matching kext pack for this kernel release."
                )
        if out is None:
            stem = re.sub(r"-kexts-\d{8}-\d{6}$", "", img.path.stem)
            out = self.output_dir / f"{stem}-kexts-{datetime.datetime.now():%Y%m%d-%H%M%S}.img"
        log(f"Linking {len(chosen)} kexts to the kernel in {img.path.name}" + (f"; {len(keep)} unchanged..." if keep else "..."))
        img.with_kexts([k.path for k in chosen], out, keep=keep)
        for k in chosen:                                # so that the new image can be changed again later
            if self.folder not in k.path.parents:
                self._keep(k)
        log(f"Saved {out}")
        return self.describe(out)

    def _free(self, name: str) -> Path:
        out = self.output_dir / image_name(name)
        if out.exists():
            raise InstallerError(f"An image named {out.stem} already exists. Choose another name.")
        return out

    def save_copy(self, path: Path, name: str) -> Path:
        """Keep an image of the phone's among the saved ones."""
        self.open(path)
        out = self._free(name)
        shutil.copyfile(path, out)
        return out

    # ---- an image started from memory before it is saved

    def try_out(self, path: Path, ids: list[str], keep: list[str], name: str, log: LogFn = print) -> Path:
        """Make the changed image, for one start from memory. `keep_trial` saves it, `drop_trial` or the next one removes it."""
        out = self.trial_dir / image_name(name)
        self.trial_dir.mkdir(parents=True, exist_ok=True)
        self.save(path, ids, log=log, out=out, keep=keep)       # `path` may be the last trial, so that goes only now
        self.drop_trial(but=out)
        return out

    def trial(self) -> Path | None:
        return next(iter(self.images(self.trial_dir)), None)

    def keep_trial(self, name: str) -> Path:
        was = self.trial()
        if was is None:
            raise InstallerError("This image no longer exists. Create it again.")
        out = self._free(name)
        os.replace(was, out)
        return out

    def drop_trial(self, but: Path | None = None) -> None:
        for p in self.trial_dir.glob("*.img"):
            if p != but:
                p.unlink()

    def problems(self, names: Iterable[str]) -> list[str]:
        """What will not work with only these kexts; for the user to weigh, not to refuse."""
        have, about = set(names), self.about()
        out = []
        for name in sorted(have):
            for need in about.get(name, {}).get("depends", []):
                if need not in have:
                    out.append(f"{name} needs {need}.")
        return out

    def model(self, codename: str) -> str:
        try:
            return load_device_profile(codename, devices_dir=self.repo_root / "devices").model
        except FileNotFoundError:
            return codename
