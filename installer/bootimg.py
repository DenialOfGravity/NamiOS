"""Read an Android boot image that holds NamiOS, and write it back with other kexts.

    boot.img  = boot shim ("kernel") + payload ("ramdisk") + AVB hash footer
    payload   = kernel segments + linked kexts (NAMIKEXT) + device tree (tools/mkpayload.py)

On some phones with v4 images the payload is in init_boot.img (a boot image without a kernel) or vendor_boot.img (one of its
ramdisks), and boot.img holds only the shim. Then that second image is the one to read and change here.

The device tree in there was made from the user's own iPhone firmware and holds the phone's GPU firmware, so it
can only come from this image, not from a download. Changing kexts keeps it, the kernel and the boot
arguments as they are: only the linked kexts, their address in the device tree and the sizes change.
"""

from __future__ import annotations

import hashlib
import importlib
import os
import struct
import sys
import tempfile
import uuid
from collections.abc import Collection
from dataclasses import dataclass, field
from pathlib import Path

from . import InstallerError, REPO_ROOT
from .tools import run_tool

if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import mkpayload  # noqa: E402

AVBTOOL = "tools/agent/vendor/avb/avbtool.py"
PAGE = mkpayload.PAGE
DRIVER_SENTINELS = (
    "_sweet_gpu_startup", "_sweet_wlan_startup", "_redwood_adsp_startup",
    "_sweet_usb_startup", "_sweet_bt_autostart", "_sweet_nfc_startup",
)
KEXT_LOADER = "_nami_kext_early_init"
VENDOR_MAGIC = b"VNDRBOOT"
VENDOR_HEADER = 2128                                    # v4: up to and with bootconfig_size
RAMDISK_ENTRY = struct.Struct("<III32s64s")             # size, offset, type, name, board id


def partition_of(image: Path) -> tuple[str, bool]:
    """The partition an Android boot image is for, by its header, and whether anything can be in its ramdisk."""
    with open(image, "rb") as f:
        head = f.read(44).ljust(44, b"\0")
    if head[:8] == VENDOR_MAGIC:
        return "vendor_boot", True
    if head[:8] != b"ANDROID!":
        raise InstallerError(f"{image.name} is not an Android boot image.")
    version, = struct.unpack_from("<I", head, 40)
    kernel, second = struct.unpack_from("<II", head, 8)
    if version < 3:
        return "boot", True
    return ("boot" if kernel or not second else "init_boot"), bool(second)


def dtb_in(raw: bytes) -> bytes:
    """The Linux device trees in a v2 boot image, as the bootloader wants them; b"" if it has none."""
    if raw[:8] != b"ANDROID!" or struct.unpack_from("<I", raw, 40)[0] != 2:
        return b""
    kernel, ramdisk, second, page = (struct.unpack_from("<I", raw, o)[0] for o in (8, 16, 24, 36))
    recovery, dtb = (struct.unpack_from("<I", raw, o)[0] for o in (1632, 1648))
    if page not in (2048, 4096, 8192, 16384):
        return b""
    at = page + sum(_pages(n, page) for n in (kernel, ramdisk, second, recovery))
    out = raw[at:at + dtb]
    return out if len(out) == dtb and out[:4] in (b"\xd0\x0d\xfe\xed", b"\xd7\xb7\xab\x1e") else b""


@dataclass
class Payload:
    magic: bytes
    end_magic: bytes
    head: bytes                                         # everything before the segment table
    segments: list[tuple[int, int, bytes]]              # (address, size in memory, data)
    adt: bytes

    @classmethod
    def parse(cls, raw: bytes) -> "Payload":
        """The payload, or None's worth of InstallerError if these bytes hold none."""
        pairs = dict(mkpayload.PAYLOAD_MAGICS.values())
        magic = raw[:8]
        if magic not in pairs:
            raise InstallerError("This boot image does not contain NamiOS.")
        version, count = struct.unpack_from("<II", raw, 8)
        adt_off, adt_size = struct.unpack_from("<QQ", raw, 0x20)
        if version != 1 or not 0 < count < 64 or adt_off + adt_size > len(raw):
            raise InstallerError("The NamiOS payload in this boot image is damaged or of an unknown version.")
        segments = []
        for i in range(count):
            va, vmsize, off, size = struct.unpack_from("<4Q", raw, mkpayload.SEG_TABLE + 32 * i)
            if off + size > len(raw):
                raise InstallerError("The NamiOS payload in this boot image is cut short.")
            segments.append((va, vmsize, raw[off:off + size]))
        return cls(magic, pairs[magic], raw[:mkpayload.SEG_TABLE], segments, raw[adt_off:adt_off + adt_size])

    def build(self) -> bytes:
        out = bytearray(mkpayload.SEG_TABLE + 32 * len(self.segments))
        out[:mkpayload.SEG_TABLE] = self.head
        for i, (va, vmsize, data) in enumerate(self.segments):
            struct.pack_into("<4Q", out, mkpayload.SEG_TABLE + 32 * i, va, vmsize, len(out), len(data))
            out += data
            out += bytes(-len(out) & 0xF)
        adt_off = len(out)
        out += self.adt
        out += bytes(-len(out) & 0xF)
        out += struct.pack("<8sQ", self.end_magic, len(out) + 16)
        end = max(va + size for va, size, _d in self.segments)
        struct.pack_into("<I", out, 0xC, len(self.segments))
        struct.pack_into("<3Q", out, 0x20, adt_off, len(self.adt), (end + PAGE - 1) & ~(PAGE - 1))
        return bytes(out)

    @property
    def cmdline(self) -> str:
        return self.head[mkpayload.CMDLINE:mkpayload.RAMLOG].split(b"\0", 1)[0].decode("utf-8", "replace")


def _linker():
    return mkpayload._load_kext_linker()


@dataclass
class BootImage:
    path: Path
    raw: bytes
    header_version: int
    page: int
    kernel_size: int
    ramdisk_off: int
    ramdisk_size: int
    payload: Payload
    avb: dict[str, object] | None
    kext_index: int | None = None                       # its place among the payload's segments
    manifest: dict = field(default_factory=dict)
    _symbols: tuple[dict[str, int], int | None] | None = None

    @classmethod
    def open(cls, path: Path) -> "BootImage":
        if not path.is_file() or path.stat().st_size > 512 << 20:
            raise InstallerError(f"{path} is not a boot image.")
        raw = path.read_bytes()
        if raw[:8] == VENDOR_MAGIC:
            return cls._open_vendor(path, raw)
        if raw[:8] != b"ANDROID!":
            raise InstallerError(f"{path.name} is not an Android boot image.")
        version, = struct.unpack_from("<I", raw, 40)
        if version in (3, 4):
            kernel, ramdisk = struct.unpack_from("<II", raw, 8)
            page = 4096
        elif version <= 2:
            kernel, _ka, ramdisk = struct.unpack_from("<III", raw, 8)
            page, = struct.unpack_from("<I", raw, 36)
        else:
            raise InstallerError(f"{path.name}: boot image version {version} is not supported.")
        if page not in (2048, 4096, 8192, 16384):
            raise InstallerError(f"{path.name} is damaged.")
        off = page + (kernel + page - 1) // page * page
        body = raw[off:off + ramdisk]
        if len(body) != ramdisk or not ramdisk:
            raise InstallerError(f"{path.name} does not contain NamiOS. If it is the boot.img of a phone with init_boot or vendor_boot, "
                                 "open that image instead.")
        return cls(path, raw, version, page, kernel, off, ramdisk, Payload.parse(body), _avb_info(raw))._with_manifest()

    @classmethod
    def _open_vendor(cls, path: Path, raw: bytes) -> "BootImage":
        """A v4 vendor_boot image; NamiOS is one of its ramdisks."""
        version, page = struct.unpack_from("<II", raw, 8)
        if version != 4 or page not in (2048, 4096, 8192, 16384) or len(raw) < VENDOR_HEADER:
            raise InstallerError(f"{path.name}: vendor_boot image version {version} is not supported.")
        start = _pages(VENDOR_HEADER, page)
        for size, off, _type, _name, _board in _vendor_ramdisks(raw, page):
            if raw[start + off:start + off + 8] in dict(mkpayload.PAYLOAD_MAGICS.values()):
                body = raw[start + off:start + off + size]
                return cls(path, raw, version, page, 0, start + off, size, Payload.parse(body), _avb_info(raw))._with_manifest()
        raise InstallerError(f"{path.name} does not contain NamiOS.")

    def _with_manifest(self) -> "BootImage":
        out, path = self, self.path
        nkl = _linker()
        for i, (va, _size, data) in enumerate(out.payload.segments):
            if data[:8] == nkl.NAMI_KEXT_MAGIC:
                try:
                    out.manifest = nkl.verify_manifest(data, va)
                except nkl.KextLinkError as exc:
                    raise InstallerError(f"{path.name}: {exc}") from exc
                out.kext_index = i
        return out

    # ---- what is in it

    @property
    def partition(self) -> str:
        """The partition it goes to."""
        return "vendor_boot" if self.raw[:8] == VENDOR_MAGIC else "boot" if self.kernel_size else "init_boot"

    @property
    def kernel_segments(self) -> list[tuple[int, int, bytes]]:
        cut = self.kext_index if self.kext_index is not None else len(self.payload.segments)
        return self.payload.segments[:cut]

    def kernel_macho(self) -> bytes:
        """The kernel put back as a file, for its symbols (its pointers are resolved already)."""
        head = self.payload.segments[0][2]
        spots = {}
        at = 32
        for _ in range(struct.unpack_from("<I", head, 16)[0]):
            cmd, size = struct.unpack_from("<II", head, at)
            if cmd == mkpayload.LC_SEGMENT_64:
                va, _vs, off, _fs = struct.unpack_from("<4Q", head, at + 24)
                spots[va] = off
            at += size
        out = bytearray()
        for va, _size, data in self.kernel_segments:
            if data:
                out[len(out):] = bytes(max(0, spots[va] + len(data) - len(out)))
                out[spots[va]:spots[va] + len(data)] = data
        return bytes(out)

    @property
    def kernel_uuid(self) -> str:
        head = self.payload.segments[0][2]
        at = 32
        for _ in range(struct.unpack_from("<I", head, 16)[0]):
            cmd, size = struct.unpack_from("<II", head, at)
            if cmd == 0x1B:
                return str(uuid.UUID(bytes=head[at + 8:at + 24])).upper()
            at += size
        return ""

    def symbols(self) -> tuple[dict[str, int], int | None]:
        if self._symbols is None:
            nkl = _linker()
            with tempfile.TemporaryDirectory(prefix="nami-kernel-") as td:
                kernel = Path(td) / "kernel"
                kernel.write_bytes(self.kernel_macho())
                try:
                    self._symbols = nkl.extract_kernel_symbols(kernel)
                except (nkl.KextLinkError, struct.error) as exc:
                    raise InstallerError(f"Cannot read the kernel in {self.path.name}: {exc}") from exc
        return self._symbols

    @property
    def abi(self) -> int | None:
        return self.symbols()[1]

    @property
    def build_policy(self) -> int:
        syms = self.symbols()[0]
        return int(getattr(syms, "build_policy", 0))

    @property
    def kernel_abi_table(self) -> dict[int, bytes] | None:
        syms = self.symbols()[0]
        return getattr(syms, "kernel_abi_table", None)

    @property
    def drivers_built_in(self) -> bool:
        """An all-in-one kernel, or one from before kexts: nothing in it can be swapped."""
        syms, _abi = self.symbols()
        return KEXT_LOADER not in syms or any(s in syms for s in DRIVER_SENTINELS)

    @property
    def device(self) -> str:
        """The phone's codename, from the device tree's /chosen/nami-board."""
        adt = importlib.import_module("adt")
        try:
            root, _ = adt.parse(self.payload.adt)
        except Exception as exc:
            raise InstallerError(f"The device tree in {self.path.name} is damaged.") from exc
        chosen = next((c for c in root.children if c.name == "chosen"), None)
        board = next((c for c in chosen.children if c.name == "nami-board"), None) if chosen else None
        raw = board.prop("codename") if board else None
        return raw.split(b"\0", 1)[0].decode("utf-8", "replace") if raw else ""

    @property
    def kexts(self) -> list[dict[str, object]]:
        return [
            {"name": e["name"], "version": e["version"], "abi": e["kpi_abi_version"], "flags": e["flags"],
             "bytes": e["text_rx"][1] + e["data_const_ro"][1] + e["data_rw"][1]}
            for e in self.manifest.get("entries", [])
        ]

    def kext_parts(self) -> list[dict[str, bytes]]:
        """What each linked kext holds, in the order of `kexts`: code and constants (rx), read-only data (ro), data (rw)."""
        if self.kext_index is None:
            return []
        base, _size, blob = self.payload.segments[self.kext_index]
        ranges = {"rx": "text_rx", "ro": "data_const_ro", "rw": "data_rw"}
        return [{k: blob[max(0, e[r][0] - base):][:e[r][1]].ljust(e[r][1], b"\0") if e[r][1] else b"" for k, r in ranges.items()}
                for e in self.manifest["entries"]]

    # ---- a new one

    def link(self, kexts: list[Path], exports: Path | None = None, after: int | None = None) -> tuple[bytes, dict]:
        """Link kext files against this image's kernel; InstallerError says which one does not fit and why."""
        nkl = _linker()
        syms, abi = self.symbols()
        end = after or max(va + size for va, size, _d in self.kernel_segments)
        try:
            return nkl.prelink_kexts(
                self.path, [str(k) for k in kexts], base_va=(end + PAGE - 1) & ~(PAGE - 1),
                exports_dir=exports or REPO_ROOT / "xnu" / "src" / "config",
                kernel_syms=syms, expected_abi=abi, kernel_uuid=self.kernel_uuid or None,
            )
        except nkl.KextLinkError as exc:
            raise InstallerError(str(exc)) from exc

    def keep_and_link(self, keep: Collection[str], kexts: list[Path], exports: Path | None = None) -> tuple[bytes, dict]:
        """Like `link`, but the linked kexts named in `keep` stay as and where they are, so their files are not needed.

        The others' pages are cleared; the kernel maps pages no kext claims as plain data, never as code. New kexts come after the
        old region. Nothing that stays may use a kext that goes: linked code holds plain addresses.
        """
        nkl = _linker()
        base, _size, old = self.payload.segments[self.kext_index]
        blob, table, gone, deps_by_name = bytearray(old), {}, {}, {}
        for i, e in enumerate(self.manifest["entries"]):
            at = nkl.MANIFEST_SIZE + i * nkl.ENTRY_SIZE
            if e["name"] in keep:
                table[e["name"]] = bytes(old[at:at + nkl.ENTRY_SIZE])
                deps_by_name[e["name"]] = [d for d in e.get("depends", ()) if d in keep]
                continue
            gone[e["name"]] = [e[r] for r in ("text_rx", "data_const_ro", "data_rw")]
            for va, n in gone[e["name"]]:
                if n:
                    blob[va - base:va - base + n] = bytes(n)
        for e, parts in zip(self.manifest["entries"], self.kext_parts()):
            if e["name"] not in keep:
                continue
            if used := _uses(e["text_rx"][0], parts, gone):
                name = min(used)
                raise InstallerError(f"{e['name']} calls {name} directly, so {name} cannot be left out or replaced on its own. "
                                     f"Add the files of both kexts, or leave out {e['name']} too.")
        info: dict = {}
        if kexts:
            try:
                more, info = self.link(kexts, exports, after=base + len(blob))
            except InstallerError as exc:
                if "unresolved external symbol" not in str(exc):
                    raise
                raise InstallerError(f"{exc}. If another kext in this image provides it, add that kext's file too.") from exc
            more_manifest = nkl.verify_manifest(more)
            for i, e in enumerate(more_manifest["entries"]):
                at = nkl.MANIFEST_SIZE + i * nkl.ENTRY_SIZE
                table[e["name"]] = more[at:at + nkl.ENTRY_SIZE]
                deps_by_name[e["name"]] = list(e.get("depends", ()))
            first = min(e["text_rx"][0] or e["data_const_ro"][0] or e["data_rw"][0] for e in more_manifest["entries"])
            blob += bytes(first - base - len(blob)) + more[first - int(info["region_vmaddr"], 16):]
        if len(table) > nkl.NAMI_KEXT_MAX_BUNDLED:
            raise InstallerError(f"An image can hold at most {nkl.NAMI_KEXT_MAX_BUNDLED} kexts.")
        ordered = sorted(table)
        idx_map = {n: idx for idx, n in enumerate(ordered)}
        entries = b"".join(table[n] for n in ordered)
        dep_masks = None
        if self.build_policy >= 1 or self.manifest.get("has_deps"):
            dep_masks = []
            for n in ordered:
                m = 0
                for d in deps_by_name.get(n, ()):
                    if d != n and d in idx_map:
                        m |= 1 << idx_map[d]
                dep_masks.append(m)
        head, crc = nkl.pack_manifest(self.manifest["kpi_abi_version"], base, len(blob), entries, dep_masks=dep_masks)
        blob[:PAGE] = head.ljust(PAGE, b"\0")
        nkl.verify_manifest(bytes(blob), base)
        return bytes(blob), {**info, "region_vmaddr": hex(base), "region_vmsize": hex(len(blob)), "manifest_crc32": hex(crc),
                             "count": len(table)}

    def with_kexts(self, kexts: list[Path], out: Path, exports: Path | None = None, keep: Collection[str] = ()) -> dict:
        """Write a copy of the image whose kexts are exactly `kexts` and the linked ones named in `keep`; the linker's account."""
        if self.kext_index is not None and self.kext_index != len(self.payload.segments) - 1:
            raise InstallerError(f"{self.path.name} has a RAM disk after its kexts; the installer cannot change it.")
        if self.drivers_built_in:
            raise InstallerError(f"The kernel in {self.path.name} has its drivers built in. Build a new system to use kexts.")
        segments, adt = list(self.kernel_segments), self.payload.adt
        info: dict = {"kexts": [], "manifest_crc32": "0x0"}
        if kexts or keep:
            blob, info = self.keep_and_link(keep, kexts, exports) if keep else self.link(kexts, exports)
            va = int(info["region_vmaddr"], 16)
            virt_base, phys_base = (struct.unpack_from("<Q", self.payload.head, o)[0] for o in (0x10, 0x38))
            segments.append((va, len(blob), blob))
            adt = mkpayload.add_kexts_to_adt(adt, va - virt_base + phys_base, len(blob))
        elif self.kext_index is not None:
            adt = _without_kexts(adt)
        new = Payload(self.payload.magic, self.payload.end_magic, self.payload.head, segments, adt)
        self._write(new.build(), out)
        return info

    def _vendor_with(self, payload: bytes) -> bytes:
        """The vendor_boot image with this payload in place of its own; other ramdisks, device tree and boot settings stay."""
        def pad(b: bytes) -> bytes:
            return b + bytes(-len(b) % self.page)

        start, page = _pages(VENDOR_HEADER, self.page), self.page
        head = bytearray(self.raw[:start])
        total, dtb, table, bootconfig = (struct.unpack_from("<I", head, o)[0] for o in (24, 2100, 2112, 2124))
        ramdisks, entries, now = b"", b"", 0
        for size, off, kind, name, board in _vendor_ramdisks(self.raw, page):
            data = payload if start + off == self.ramdisk_off else self.raw[start + off:start + off + size]
            entries += RAMDISK_ENTRY.pack(len(data), now, kind, name, board)
            ramdisks, now = ramdisks + data, now + len(data)
        struct.pack_into("<I", head, 24, len(ramdisks))
        at = start + _pages(total, page)
        tree, at = self.raw[at:at + dtb], at + _pages(dtb, page) + _pages(table, page)
        return bytes(head) + pad(ramdisks) + pad(tree) + pad(entries) + pad(self.raw[at:at + bootconfig])

    def _write(self, payload: bytes, out: Path) -> None:
        self._save(self._vendor_with(payload) if self.partition == "vendor_boot" else self._boot_with(payload), out)

    def _boot_with(self, payload: bytes) -> bytes:
        def pad(b: bytes) -> bytes:
            return b + bytes(-len(b) % self.page)

        head = bytearray(self.raw[:self.page])
        struct.pack_into("<I", head, 12 if self.header_version >= 3 else 16, len(payload))
        kernel = self.raw[self.page:self.page + self.kernel_size]
        body = pad(kernel) + pad(payload)
        # what follows the payload stays: v4's signature; v0-v2's second stage, recovery DTBO and device tree
        at = self.ramdisk_off + (self.ramdisk_size + self.page - 1) // self.page * self.page
        if self.header_version >= 3:
            sizes = [struct.unpack_from("<I", head, 1580)[0]] if self.header_version == 4 else []
        else:
            sizes = [struct.unpack_from("<I", head, 24)[0]]
            sizes += [struct.unpack_from("<I", head, 1632)[0]] if self.header_version >= 1 else []
            sizes += [struct.unpack_from("<I", head, 1648)[0]] if self.header_version >= 2 else []
        rest = []
        for n in sizes:
            rest.append(self.raw[at:at + n])
            body += pad(rest[-1])
            at += (n + self.page - 1) // self.page * self.page
        if self.header_version <= 2:                    # the image's id is a hash of its parts
            sha = hashlib.sha1()
            for part in (kernel, payload, *rest):
                sha.update(part + struct.pack("<I", len(part)))
            struct.pack_into("32s", head, 576, sha.digest())
        return bytes(head) + body

    def _save(self, image: bytes, out: Path) -> None:
        out.parent.mkdir(parents=True, exist_ok=True)
        part = out.with_name(out.name + ".part")
        try:
            part.write_bytes(image)
            if self.avb:
                size = max(len(self.raw), (part.stat().st_size + 65536 + 0x100000 - 1) // 0x100000 * 0x100000)
                run_tool(AVBTOOL, [
                    "add_hash_footer", "--image", part, "--partition_size", size, "--partition_name", self.avb["partition"],
                    "--salt", self.avb["salt"], "--hash_algorithm", "sha256",
                ])
            os.replace(part, out)
        finally:
            part.unlink(missing_ok=True)


def _pages(size: int, page: int) -> int:
    return (size + page - 1) // page * page


def _vendor_ramdisks(raw: bytes, page: int) -> list[tuple]:
    """The ramdisk table of a v4 vendor_boot image: (size, offset, type, name, board id) of each."""
    total, dtb, table, count, entry = (struct.unpack_from("<I", raw, o)[0] for o in (24, 2100, 2112, 2116, 2120))
    at = _pages(VENDOR_HEADER, page) + _pages(total, page) + _pages(dtb, page)
    if entry != RAMDISK_ENTRY.size or not 0 < count <= 64 or table < count * entry or at + table > len(raw):
        raise InstallerError("This vendor_boot image is damaged.")
    out = [RAMDISK_ENTRY.unpack_from(raw, at + i * entry) for i in range(count)]
    if any(off + size > total for size, off, *_ in out):
        raise InstallerError("This vendor_boot image is damaged.")
    return out


def _uses(rx_va: int, parts: dict[str, bytes], others: dict[str, list[tuple[int, int]]]) -> set[str]:
    """Which of `others` (name: address ranges, its code first) a linked kext refers to: in branches, page addresses and pointers.

    Constants among the code can look like instructions. A branch counts only if it lands in code, which rules out most of them;
    the rest err on the side of a use.
    """
    spans = [(va, va + n, name, not i) for name, ranges in others.items() for i, (va, n) in enumerate(ranges) if n]
    if not spans:
        return set()
    low, high = min(s[0] for s in spans), max(s[1] for s in spans)
    found = set()

    def seen(va: int, branch: bool = False) -> None:
        if low <= va < high:
            found.update(name for a, b, name, code in spans if a <= va < b and (code or not branch))

    for at, (op,) in enumerate(struct.iter_unpack("<I", parts["rx"])):
        pc = rx_va + 4 * at
        if op & 0x7C000000 == 0x14000000:               # b, bl
            seen(pc + (((op & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4, branch=True)
        elif op & 0x9F000000 == 0x90000000:             # adrp
            pages = (op >> 5 & 0x7FFFF) << 2 | op >> 29 & 3
            seen((pc & ~0xFFF) + ((pages ^ 0x100000) - 0x100000) * 4096)
    for part in parts.values():
        for (value,) in struct.iter_unpack("<Q", part):
            seen(value)
    return found


def _without_kexts(adt_blob: bytes) -> bytes:
    adt = importlib.import_module("adt")
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == "chosen")
    memory = next(c for c in chosen.children if c.name == "memory-map")
    memory.props = [p for p in memory.props if p[0] != "NamiKexts"]
    return adt.serialize(root)


def _avb_info(raw: bytes) -> dict[str, object] | None:
    """Partition name and salt from an image's AVB hash footer."""
    foot = raw[-64:]
    if foot[:4] != b"AVBf":
        return None
    _image, off, size = struct.unpack_from(">QQQ", foot, 12)
    meta = raw[off:off + size]
    if meta[:4] != b"AVB0":
        return None
    auth, = struct.unpack_from(">Q", meta, 12)
    first, length = struct.unpack_from(">QQ", meta, 96)
    at = 256 + auth + first
    end = at + length
    while at + 16 <= end:
        tag, n = struct.unpack_from(">QQ", meta, at)
        if tag == 2:                                    # hash descriptor
            name_len, salt_len = struct.unpack_from(">II", meta, at + 16 + 8 + 32)
            data = at + 16 + 116
            return {"partition": meta[data:data + name_len].decode(),
                    "salt": meta[data + name_len:data + name_len + salt_len].hex()}
        at += 16 + n
    return None
