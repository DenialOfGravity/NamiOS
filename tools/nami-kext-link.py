#!/usr/bin/env python3
"""Host-side drop-in kext prelinker & validator for NamiOS (SYS-29).

Parses standalone relocatable ARM64 Mach-O `.kext` binaries (`ld -arch arm64 -kext -r`),
validates each kext's `__DATA_CONST,__nami_kext_meta` (`NAMI_KEXT_META`) and strict
KPI export allowlist (`xnu/src/config/*.exports` + `core/nami_*`), lays out contiguous
16 KiB-aligned RX/RO/RW segments directly above `kernel_end`, resolves all ARM64
relocations (plus GOT and ±128 MiB branch veneers if needed), and emits a flat blob
prefixed with the CRC32-protected `NAMIKEXT` boot manifest (matching `core/nami_kext.h`).

CLI usage:
  python3 tools/nami-kext-link.py inspect KEXT
  python3 tools/nami-kext-link.py check --kernel KERNEL [--exports-dir DIR] KEXT...
  python3 tools/nami-kext-link.py prelink --kernel KERNEL --base-va HEX --out BLOB KEXT...
"""
from __future__ import annotations

import argparse
import fnmatch
import glob
import os
import re
import struct
import sys
import uuid
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXPORTS_DIR = REPO_ROOT / "xnu" / "src" / "config"
if not DEFAULT_EXPORTS_DIR.is_dir() and (REPO_ROOT / "kpi-exports.txt").is_file():
    DEFAULT_EXPORTS_DIR = REPO_ROOT / "kpi-exports.txt"  # running from an unpacked nami-kext-sdk
DEFAULT_CORE_EXPORTS = REPO_ROOT / "tools" / "nami-core.exports"

PAGE_SIZE = 0x4000  # 16 KiB ARM64 granule
PAGE_MASK = PAGE_SIZE - 1

NAMI_KEXT_MAGIC = b"NAMIKEXT"
NAMI_KEXT_META_VERSION = 1
NAMI_KEXT_F_PLATFORM = 0x1  # meta flags: a chip layer other kexts may call directly (core/nami_kext.h)
NAMI_KEXT_F_BUILD_BOUND = 0x2  # meta flags: private-header kext bound to kernel LC_UUID (SYS-61)
NAMI_KEXT_F_PORTABLE = 0x4  # meta flags: public-KPI-only portable kext (SYS-61)
NAMI_KEXT_MANIFEST_VERSION = 1
NAMI_KEXT_MANIFEST_F_DEPS = 0x1  # uint64_t dep_mask[count] follows entries[count] (SYS-61)
NAMI_KEXT_MAX_BUNDLED = 64
NAMI_KEXT_NAME_MAX = 48
NAMI_KEXT_VERSION_MAX = 24
NAMI_KPI_ABI_VERSION_DEFAULT = 2

# Kernel build-binding records in __DATA_CONST,__nami_build_id (SYS-61, SYS-74, core/nami_kext.h).
# Separate section so struct nami_kext_meta stays 96 bytes unchanged.
NAMI_BUILD_ID_MAGIC = b"NAMIBLD1"
NAMI_BUILD_ID_SECTION = "__nami_build_id"
NAMI_BUILD_ID_KIND_UUID = 1
NAMI_BUILD_ID_KIND_ABI_HASH = 2

# Companion per-kext type-ID dependency list in __DATA_CONST,__nami_abi_deps (SYS-74).
NAMI_ABI_DEPS_MAGIC = b"NAMIABID"
NAMI_ABI_DEPS_SECTION = "__nami_abi_deps"
NAMI_ABI_DEPS_VERSION = 1

ABI_DEPS_HDR_FMT = "<8sII"
ABI_DEPS_HDR_SIZE = struct.calcsize(ABI_DEPS_HDR_FMT)
assert ABI_DEPS_HDR_SIZE == 16

# Platform interface ABI records in __DATA_CONST,__nami_plat_abi (SYS-64, core/nami_kext.h).
# Separate section so struct nami_kext_meta stays 96 bytes unchanged.
NAMI_PLAT_ABI_MAGIC = b"NAMIPLAT"
NAMI_PLAT_ABI_SECTION = "__nami_plat_abi"
NAMI_PLAT_ABI_PROVIDES = 1
NAMI_PLAT_ABI_REQUIRES = 2

# Struct formats matching xnu/src/bsd/dev/nami/core/nami_kext.h (_Static_assert verified)
META_FMT = "<8sIIII48s24s"
META_SIZE = struct.calcsize(META_FMT)
assert META_SIZE == 96

BUILD_ID_FMT = "<8sBB6s32s"
BUILD_ID_SIZE = struct.calcsize(BUILD_ID_FMT)
assert BUILD_ID_SIZE == 48

PLAT_ABI_FMT = "<8sII48s"
PLAT_ABI_SIZE = struct.calcsize(PLAT_ABI_FMT)
assert PLAT_ABI_SIZE == 64

RANGE_FMT = "<QQ"
ENTRY_FMT = "<48s24sII" + "QQ" * 10
ENTRY_SIZE = struct.calcsize(ENTRY_FMT)
assert ENTRY_SIZE == 240

MANIFEST_FMT = "<8sIIIIIIQQQQ"
MANIFEST_SIZE = struct.calcsize(MANIFEST_FMT)
assert MANIFEST_SIZE == 64

# Mach-O constants
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x02
LC_UUID = 0x1B

S_ZEROFILL = 0x1
S_GB_ZEROFILL = 0xC
SECTION_TYPE_MASK = 0xFF
S_ATTR_DEBUG = 0x02000000

N_STAB = 0xE0
N_TYPE = 0x0E
N_EXT = 0x01
N_PEXT = 0x10
N_UNDF = 0x0
N_ABS = 0x2
N_INDR = 0xA
N_SECT = 0xE
N_WEAK_DEF = 0x0080

# ARM64 Mach-O relocation types (<mach-o/arm64/reloc.h>)
ARM64_RELOC_UNSIGNED = 0
ARM64_RELOC_SUBTRACTOR = 1
ARM64_RELOC_BRANCH26 = 2
ARM64_RELOC_PAGE21 = 3
ARM64_RELOC_PAGEOFF12 = 4
ARM64_RELOC_GOT_LOAD_PAGE21 = 5
ARM64_RELOC_GOT_LOAD_PAGEOFF12 = 6
ARM64_RELOC_POINTER_TO_GOT = 7
ARM64_RELOC_TLVP_LOAD_PAGE21 = 8
ARM64_RELOC_TLVP_LOAD_PAGEOFF12 = 9
ARM64_RELOC_ADDEND = 10

# Compiler runtime helpers permitted in portable kexts as well
PORTABLE_RUNTIME_HELPERS = frozenset({
    "___stack_chk_guard",
    "___stack_chk_fail",
    "___bzero",
})

# XNU macro-expanded helpers permitted in build-bound drivers (matches tools/layer-audit.py FROM_MACROS)
FROM_MACROS = frozenset({
    "_sysctl_register_oid_early",
    "_lck_grp_startup_init",
    "_lck_attr_startup_init",
    "_lck_mtx_startup_init",
    "_lck_rw_startup_init",
    "_lck_spin_startup_init",
    "_kernel_startup_tunable_init",
    "_kalloc_ext",
    "_kfree_ext",
    "_IOMalloc_internal",
    "___zone_site_register",
    "_KHEAP_DATA_PRIVATE",
    "_KHEAP_DEFAULT",
}) | PORTABLE_RUNTIME_HELPERS


# SYS-58: symbols that a released kext and a released base kernel both define, where one of the two copies is a
# weak stub. The linker refuses every other such pair; these keep the released sets linkable and get a warning.
# (kext name, symbol) -> the released kext versions that have it.
RELEASED_COLLISIONS = {
    # Weak stub inside the kext; it hides the kernel's sweet_pm_notify_external_changed.
    ("NamiPMICQcom", "_sweet_pm_notify_external_changed"): ("1.0.0", "2.0.0"),
    # Real functions in the kext; kernels before SYS-58 have weak stubs that their callers stay bound to.
    ("QcomAdrenoA6xx", "__Z23sweet_mtl_evict_surfacejyy"): ("1.0.0", "2.0.0"),
    ("QcomAdrenoA6xx", "__Z24sweet_mtl_reback_surfacejP18IOMemoryDescriptoryy"): ("1.0.0", "2.0.0"),
    # The same three in v27.3-alpha1, which had two combined kexts.
    ("periph-redfin", "_sweet_pm_notify_external_changed"): ("1.0.0",),
    ("qcom-sm7250", "__Z23sweet_mtl_evict_surfacejyy"): ("1.0.0",),
    ("qcom-sm7250", "__Z24sweet_mtl_reback_surfacejP18IOMemoryDescriptoryy"): ("1.0.0",),
}


def _load_abi_hash():
    mod_name = "nami_abi_hash"
    if mod_name in sys.modules:
        return sys.modules[mod_name]
    import importlib.util
    path = Path(__file__).resolve().parent / "nami_abi_hash.py"
    if not path.is_file():
        return None
    spec = importlib.util.spec_from_file_location(mod_name, path)
    if not (spec and spec.loader):
        return None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    spec.loader.exec_module(mod)
    return mod


def _is_sysctl_oid_symbol(name: str) -> bool:
    return name.startswith("_sysctl__")


class KernelSymbols(dict):
    """Kernel symbol addresses by name. `exported`: the external and private-external ones, which a kext must not
    define again (the others are file-local statics). `all_defined`: every defined (`N_SECT`/`N_ABS`) symbol in
    the kernel symtab, including non-exported/static ones. `sysctl_oids`: every defined `_sysctl__*` OID symbol
    in the kernel symtab (including static/private-extern OIDs). `weak`: the ones that are weak definitions.
    `kernel_uuid`: uppercase Mach-O LC_UUID string if present. `build_policy`: SYS-61 enforcement version (>=1).
    `kernel_abi_table`: optional `{type_id: layout_hash16}` embedded in `__DATA_CONST,__nami_kabi` (SYS-74)."""

    def __init__(
        self,
        symbols=(),
        exported=(),
        weak=(),
        *,
        all_defined=None,
        sysctl_oids=None,
        kernel_uuid: str | None = None,
        build_policy: int = 0,
        kernel_abi_table: dict[int, bytes] | None = None,
    ):
        super().__init__(symbols)
        self.exported = frozenset(exported)
        self.weak = frozenset(weak)
        self.all_defined = frozenset(self.keys()) if all_defined is None else frozenset(all_defined)
        if sysctl_oids is None:
            self.sysctl_oids = frozenset(n for n in self.all_defined if _is_sysctl_oid_symbol(n))
        else:
            self.sysctl_oids = frozenset(sysctl_oids)
        self.kernel_uuid = kernel_uuid.upper() if kernel_uuid else None
        self.build_policy = int(build_policy)
        self.kernel_abi_table = dict(kernel_abi_table) if kernel_abi_table is not None else None


class KextLinkError(RuntimeError):
    """Raised when a kext fails metadata, ABI, KPI allowlist, or relocation checks."""


def align_up(value: int, align: int) -> int:
    if align <= 1:
        return value
    return (value + align - 1) & ~(align - 1)


def _cstr(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("utf-8", "replace")


def _encode_fixed_cstr(text: str, size: int) -> bytes:
    raw = text.encode("utf-8")[: size - 1]
    return raw + b"\x00" * (size - len(raw))


@dataclass
class MachOSection:
    index: int  # 1-based section ordinal
    segname: str
    sectname: str
    orig_addr: int
    size: int
    offset: int
    align: int  # power of two (byte alignment = 1 << align)
    reloff: int
    nreloc: int
    flags: int
    data: bytes
    relocs: list[tuple[int, int, int, int, int, int]] = field(default_factory=list)
    # Assigned during layout:
    bucket: str = ""  # "rx", "ro", "rw", or "" (skipped debug)
    new_va: int = 0
    bucket_off: int = 0

    @property
    def is_zerofill(self) -> bool:
        return (self.flags & SECTION_TYPE_MASK) in (S_ZEROFILL, S_GB_ZEROFILL)

    @property
    def is_debug(self) -> bool:
        return bool(self.flags & S_ATTR_DEBUG) or self.segname.startswith("__DWARF")


@dataclass
class MachOSymbol:
    index: int
    name: str
    n_type: int
    n_sect: int  # 1-based if N_SECT
    n_desc: int
    n_value: int

    @property
    def is_stab(self) -> bool:
        return (self.n_type & N_STAB) != 0

    @property
    def kind(self) -> int:
        return self.n_type & N_TYPE

    @property
    def is_ext(self) -> bool:
        return (self.n_type & N_EXT) != 0

    @property
    def is_undef(self) -> bool:
        return (not self.is_stab) and self.kind == N_UNDF and self.n_value == 0

    @property
    def is_common(self) -> bool:
        return (not self.is_stab) and self.kind == N_UNDF and self.n_value != 0

    @property
    def is_defined(self) -> bool:
        return (not self.is_stab) and self.kind in (N_SECT, N_ABS)

    @property
    def is_weak_def(self) -> bool:
        return (self.n_desc & N_WEAK_DEF) != 0


@dataclass
class ParsedKext:
    path: str
    sections: list[MachOSection]  # 0-based list; sec.index is 1-based
    symbols: list[MachOSymbol]
    meta_name: str
    meta_version: str
    meta_kpi_abi: int
    meta_flags: int
    meta_section_index: int  # 1-based
    platform_provides: dict[str, int] = field(default_factory=dict)
    platform_requires: dict[str, int] = field(default_factory=dict)
    build_id_kind: int | None = None
    build_id_bytes: bytes | None = None
    build_id_uuid: str | None = None
    build_id_abi_hash: str | None = None
    abi_dep_type_ids: list[int] = field(default_factory=list)

    @property
    def kext_class(self) -> str:
        if self.meta_flags & NAMI_KEXT_F_PORTABLE:
            return "portable"
        if self.meta_flags & NAMI_KEXT_F_BUILD_BOUND:
            return "build-bound"
        return "unstamped"


def parse_macho_object(buf: bytes, label: str = "<kext>") -> tuple[list[MachOSection], list[MachOSymbol]]:
    if len(buf) < 32:
        raise KextLinkError(f"{label}: truncated Mach-O header")
    magic, cputype, _cpusub, _ftype, ncmds, sizeofcmds, _flags, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64:
        raise KextLinkError(f"{label}: not a 64-bit Mach-O (magic={magic:#x})")
    if cputype != CPU_TYPE_ARM64:
        raise KextLinkError(f"{label}: not an ARM64 Mach-O (cputype={cputype:#x})")
    if 32 + sizeofcmds > len(buf):
        raise KextLinkError(f"{label}: load commands exceed file size")

    sections: list[MachOSection] = []
    symtab_info: tuple[int, int, int, int] | None = None
    off = 32
    sec_idx = 0

    for _ in range(ncmds):
        if off + 8 > len(buf):
            raise KextLinkError(f"{label}: truncated load command")
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmdsize < 8 or off + cmdsize > len(buf):
            raise KextLinkError(f"{label}: invalid load command size {cmdsize}")
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", buf, off + 64)[0]
            so = off + 72
            for _s in range(nsects):
                if so + 80 > off + cmdsize:
                    raise KextLinkError(f"{label}: truncated section_64 header")
                sectname = _cstr(buf[so : so + 16])
                segname = _cstr(buf[so + 16 : so + 32])
                addr, size, foff, align, reloff, nreloc, sflags = struct.unpack_from("<QQIIIII", buf, so + 32)
                sec_idx += 1
                is_zf = (sflags & SECTION_TYPE_MASK) in (S_ZEROFILL, S_GB_ZEROFILL)
                if is_zf:
                    sdata = b"\x00" * size
                else:
                    if foff + size > len(buf):
                        raise KextLinkError(f"{label}: section {segname},{sectname} exceeds file bounds")
                    sdata = buf[foff : foff + size]
                relocs: list[tuple[int, int, int, int, int, int]] = []
                if nreloc > 0:
                    if reloff + nreloc * 8 > len(buf):
                        raise KextLinkError(f"{label}: relocations for {segname},{sectname} exceed file bounds")
                    for ri in range(nreloc):
                        r_addr, r_word = struct.unpack_from("<II", buf, reloff + ri * 8)
                        if r_addr & 0x80000000:
                            raise KextLinkError(f"{label}: scattered relocations not supported on ARM64")
                        r_sym = r_word & 0x00FFFFFF
                        r_pcrel = (r_word >> 24) & 1
                        r_len = (r_word >> 25) & 3
                        r_ext = (r_word >> 27) & 1
                        r_type = (r_word >> 28) & 0xF
                        relocs.append((r_addr, r_sym, r_pcrel, r_len, r_ext, r_type))
                sections.append(
                    MachOSection(
                        index=sec_idx,
                        segname=segname,
                        sectname=sectname,
                        orig_addr=addr,
                        size=size,
                        offset=foff,
                        align=align,
                        reloff=reloff,
                        nreloc=nreloc,
                        flags=sflags,
                        data=sdata,
                        relocs=relocs,
                    )
                )
                so += 80
        elif cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", buf, off + 8)
            symtab_info = (symoff, nsyms, stroff, strsize)
        off += cmdsize

    symbols: list[MachOSymbol] = []
    if symtab_info is not None:
        symoff, nsyms, stroff, strsize = symtab_info
        if symoff + nsyms * 16 > len(buf) or stroff + strsize > len(buf):
            raise KextLinkError(f"{label}: symtab/strtab exceeds file bounds")
        strtab = buf[stroff : stroff + strsize]
        for idx in range(nsyms):
            n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from("<IBBHQ", buf, symoff + idx * 16)
            if n_strx < len(strtab):
                end = strtab.find(b"\x00", n_strx)
                name = strtab[n_strx : end if end != -1 else len(strtab)].decode("utf-8", "replace")
            else:
                name = ""
            symbols.append(MachOSymbol(idx, name, n_type, n_sect, n_desc, n_value))

    return sections, symbols


def _parse_platform_abi_sections(
    sections: list[MachOSection], label: str
) -> tuple[dict[str, int], dict[str, int]]:
    """Parse optional __DATA_CONST,__nami_plat_abi records (64 bytes each, core/nami_kext.h)."""
    provides: dict[str, int] = {}
    requires: dict[str, int] = {}
    for sec in sections:
        if sec.segname != "__DATA_CONST" or sec.sectname != NAMI_PLAT_ABI_SECTION:
            continue
        if len(sec.data) % PLAT_ABI_SIZE != 0:
            raise KextLinkError(
                f"{label}: {sec.segname},{sec.sectname} size {len(sec.data)} is not a multiple of {PLAT_ABI_SIZE}"
            )
        for off in range(0, len(sec.data), PLAT_ABI_SIZE):
            magic, role, abi_ver, raw_plat = struct.unpack_from(PLAT_ABI_FMT, sec.data, off)
            if magic != NAMI_PLAT_ABI_MAGIC:
                raise KextLinkError(
                    f"{label}: invalid {NAMI_PLAT_ABI_SECTION} magic {magic!r} at +{off:#x} "
                    f"(expected {NAMI_PLAT_ABI_MAGIC!r})"
                )
            if role not in (NAMI_PLAT_ABI_PROVIDES, NAMI_PLAT_ABI_REQUIRES):
                raise KextLinkError(f"{label}: unsupported {NAMI_PLAT_ABI_SECTION} role {role} at +{off:#x}")
            if abi_ver < 1:
                raise KextLinkError(f"{label}: invalid {NAMI_PLAT_ABI_SECTION} abi_version {abi_ver} at +{off:#x}")
            plat = _cstr(raw_plat).strip()
            if not plat:
                raise KextLinkError(f"{label}: empty platform name in {NAMI_PLAT_ABI_SECTION} at +{off:#x}")
            target = provides if role == NAMI_PLAT_ABI_PROVIDES else requires
            prev = target.get(plat)
            if prev is not None and prev != abi_ver:
                kind = "provides" if role == NAMI_PLAT_ABI_PROVIDES else "requires"
                raise KextLinkError(
                    f"{label}: conflicting platform ABI {kind} versions for '{plat}' inside one kext "
                    f"(v{prev} vs v{abi_ver})"
                )
            target[plat] = abi_ver
    return provides, requires


def _parse_build_id_sections(
    sections: list[MachOSection], label: str
) -> tuple[int | None, bytes | None, str | None, str | None]:
    """Parse optional __DATA_CONST,__nami_build_id record (48 bytes, core/nami_kext.h, SYS-61, SYS-74)."""
    found: tuple[int, bytes, str | None, str | None] | None = None
    for sec in sections:
        if sec.segname != "__DATA_CONST" or sec.sectname != NAMI_BUILD_ID_SECTION:
            continue
        if len(sec.data) == 0 or len(sec.data) % BUILD_ID_SIZE != 0:
            raise KextLinkError(
                f"{label}: {sec.segname},{sec.sectname} size {len(sec.data)} is not a positive multiple of {BUILD_ID_SIZE}"
            )
        for off in range(0, len(sec.data), BUILD_ID_SIZE):
            magic, kind, vlen, _res, raw_val = struct.unpack_from(BUILD_ID_FMT, sec.data, off)
            if magic != NAMI_BUILD_ID_MAGIC:
                raise KextLinkError(
                    f"{label}: invalid {NAMI_BUILD_ID_SECTION} magic {magic!r} at +{off:#x} "
                    f"(expected {NAMI_BUILD_ID_MAGIC!r})"
                )
            if kind == NAMI_BUILD_ID_KIND_UUID:
                if vlen != 16:
                    raise KextLinkError(
                        f"{label}: invalid {NAMI_BUILD_ID_SECTION} UUID length {vlen} (expected 16)"
                    )
                val = raw_val[:16]
                u_str = str(uuid.UUID(bytes=val)).upper()
                rec = (kind, val, u_str, None)
            elif kind == NAMI_BUILD_ID_KIND_ABI_HASH:
                if vlen != 32:
                    raise KextLinkError(
                        f"{label}: invalid {NAMI_BUILD_ID_SECTION} ABI_HASH length {vlen} (expected 32)"
                    )
                val = raw_val[:32]
                rec = (kind, val, None, val.hex())
            else:
                raise KextLinkError(
                    f"{label}: unsupported {NAMI_BUILD_ID_SECTION} kind {kind} at +{off:#x}"
                )
            if found is not None and found != rec:
                raise KextLinkError(
                    f"{label}: conflicting {NAMI_BUILD_ID_SECTION} stamps inside one kext "
                    f"({found[2] or found[3]} vs {rec[2] or rec[3]})"
                )
            found = rec
    if found is None:
        return None, None, None, None
    return found


def _parse_abi_deps_sections(sections: list[MachOSection], label: str) -> list[int]:
    """Parse optional __DATA_CONST,__nami_abi_deps type-ID list (SYS-74)."""
    found: list[int] | None = None
    for sec in sections:
        if sec.segname != "__DATA_CONST" or sec.sectname != NAMI_ABI_DEPS_SECTION:
            continue
        if len(sec.data) < ABI_DEPS_HDR_SIZE:
            raise KextLinkError(
                f"{label}: {sec.segname},{sec.sectname} truncated ({len(sec.data)} < {ABI_DEPS_HDR_SIZE})"
            )
        magic, ver, count = struct.unpack_from(ABI_DEPS_HDR_FMT, sec.data, 0)
        if magic != NAMI_ABI_DEPS_MAGIC:
            raise KextLinkError(
                f"{label}: invalid {NAMI_ABI_DEPS_SECTION} magic {magic!r} (expected {NAMI_ABI_DEPS_MAGIC!r})"
            )
        if ver != NAMI_ABI_DEPS_VERSION or count == 0:
            raise KextLinkError(
                f"{label}: invalid {NAMI_ABI_DEPS_SECTION} header (version={ver}, count={count})"
            )
        need = ABI_DEPS_HDR_SIZE + count * 8
        if len(sec.data) < need:
            raise KextLinkError(
                f"{label}: {sec.segname},{sec.sectname} truncated ({len(sec.data)} < {need})"
            )
        tids = list(struct.unpack_from(f"<{count}Q", sec.data, ABI_DEPS_HDR_SIZE))
        for i in range(1, len(tids)):
            if tids[i] <= tids[i - 1]:
                raise KextLinkError(
                    f"{label}: {sec.segname},{sec.sectname} type_ids are not strictly ascending"
                )
        if found is not None and found != tids:
            raise KextLinkError(f"{label}: conflicting {NAMI_ABI_DEPS_SECTION} sections inside one kext")
        found = tids
    return found or []


def parse_kext(path_or_bytes: str | os.PathLike[str] | bytes, label: str | None = None) -> ParsedKext:
    if isinstance(path_or_bytes, (bytes, bytearray)):
        buf = bytes(path_or_bytes)
        lbl = label or "<memory>"
    else:
        p = Path(path_or_bytes)
        buf = p.read_bytes()
        lbl = label or str(p)

    sections, symbols = parse_macho_object(buf, lbl)
    meta_secs = [s for s in sections if s.segname == "__DATA_CONST" and s.sectname == "__nami_kext_meta"]
    if not meta_secs:
        raise KextLinkError(f"{lbl}: missing __DATA_CONST,__nami_kext_meta section (add NAMI_KEXT_META)")
    meta_sec = meta_secs[0]
    if len(meta_sec.data) < META_SIZE:
        raise KextLinkError(f"{lbl}: __nami_kext_meta too small ({len(meta_sec.data)} < {META_SIZE})")
    magic, meta_ver, kpi_abi, flags, _res, raw_name, raw_ver = struct.unpack_from(META_FMT, meta_sec.data, 0)
    if magic != NAMI_KEXT_MAGIC:
        raise KextLinkError(f"{lbl}: invalid __nami_kext_meta magic {magic!r} (expected {NAMI_KEXT_MAGIC!r})")
    if meta_ver != NAMI_KEXT_META_VERSION:
        raise KextLinkError(f"{lbl}: unsupported __nami_kext_meta version {meta_ver} (expected {NAMI_KEXT_META_VERSION})")
    name = _cstr(raw_name).strip()
    version = _cstr(raw_ver).strip()
    if not name:
        raise KextLinkError(f"{lbl}: __nami_kext_meta has empty kext name")
    if not version:
        version = "0.0.0"

    plat_provides, plat_requires = _parse_platform_abi_sections(sections, lbl)
    bid_kind, bid_bytes, bid_uuid, bid_abi_hash = _parse_build_id_sections(sections, lbl)
    abi_dep_tids = _parse_abi_deps_sections(sections, lbl)

    is_portable = bool(flags & NAMI_KEXT_F_PORTABLE)
    is_build_bound = bool(flags & NAMI_KEXT_F_BUILD_BOUND)
    if is_portable and is_build_bound:
        raise KextLinkError(
            f"{lbl}: kext '{name}@{version}' sets both NAMI_KEXT_F_PORTABLE and NAMI_KEXT_F_BUILD_BOUND"
        )
    if is_build_bound and bid_kind is None:
        raise KextLinkError(
            f"{lbl}: build-bound kext '{name}@{version}' is missing __DATA_CONST,{NAMI_BUILD_ID_SECTION} kernel stamp"
        )
    if bid_kind is not None and not is_build_bound:
        raise KextLinkError(
            f"{lbl}: kext '{name}@{version}' embeds __DATA_CONST,{NAMI_BUILD_ID_SECTION} without NAMI_KEXT_F_BUILD_BOUND"
        )
    if bid_kind == NAMI_BUILD_ID_KIND_ABI_HASH and not abi_dep_tids:
        raise KextLinkError(
            f"{lbl}: build-bound kext '{name}@{version}' uses ABI_HASH (kind=2) without __DATA_CONST,{NAMI_ABI_DEPS_SECTION}"
        )
    if abi_dep_tids and bid_kind != NAMI_BUILD_ID_KIND_ABI_HASH:
        raise KextLinkError(
            f"{lbl}: kext '{name}@{version}' embeds __DATA_CONST,{NAMI_ABI_DEPS_SECTION} without kind=2 ABI_HASH"
        )

    return ParsedKext(
        path=lbl,
        sections=sections,
        symbols=symbols,
        meta_name=name,
        meta_version=version,
        meta_kpi_abi=kpi_abi,
        meta_flags=flags,
        meta_section_index=meta_sec.index,
        platform_provides=plat_provides,
        platform_requires=plat_requires,
        build_id_kind=bid_kind,
        build_id_bytes=bid_bytes,
        build_id_uuid=bid_uuid,
        build_id_abi_hash=bid_abi_hash,
        abi_dep_type_ids=abi_dep_tids,
    )


def read_kext_meta(path_or_bytes: str | os.PathLike[str] | bytes) -> dict:
    """Return metadata, section list, and symbol lists for a standalone .kext."""
    k = parse_kext(path_or_bytes)
    undef = sorted({s.name for s in k.symbols if s.is_undef and s.name})
    defined = sorted({s.name for s in k.symbols if s.is_defined and s.is_ext and s.name})
    return {
        "path": k.path,
        "name": k.meta_name,
        "version": k.meta_version,
        "kpi_abi_version": k.meta_kpi_abi,
        "flags": k.meta_flags,
        "class": k.kext_class,
        "build_id_kind": k.build_id_kind,
        "kernel_uuid": k.build_id_uuid,
        "abi_hash": k.build_id_abi_hash,
        "abi_dep_count": len(k.abi_dep_type_ids),
        "abi_dep_type_ids": list(k.abi_dep_type_ids),
        "platform_provides": dict(k.platform_provides),
        "platform_requires": dict(k.platform_requires),
        "sections": [(s.segname, s.sectname, s.size) for s in k.sections if not s.is_debug],
        "undef_symbols": undef,
        "defined_symbols": defined,
    }


def extract_kernel_uuid(kernel_path: str | os.PathLike[str]) -> str | None:
    """Read uppercase LC_UUID from a 64-bit ARM64 Mach-O kernel binary, or None if absent."""
    buf = Path(kernel_path).read_bytes()
    if len(buf) < 32:
        raise KextLinkError(f"{kernel_path}: truncated kernel Mach-O")
    magic, cputype, _sub, _ft, ncmds, _sizeofcmds, _fl, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise KextLinkError(f"{kernel_path}: not a 64-bit ARM64 Mach-O kernel")
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(buf):
            break
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == LC_UUID and cmdsize >= 24 and off + 24 <= len(buf):
            return str(uuid.UUID(bytes=buf[off + 8 : off + 24])).upper()
        if cmdsize < 8:
            break
        off += cmdsize
    return None


def extract_kernel_symbols(kernel_path: str | os.PathLike[str]) -> tuple[dict[str, int], int | None]:
    """Read defined external/global symbols and embedded KPI ABI version from a Mach-O kernel.

    Pure Python LC_SYMTAB reader: works on Linux/macOS/Windows without `llvm-nm` or Apple `nm`.
    Returns `(symbols_by_name, kernel_kpi_abi_version_or_None)`.
    """
    buf = Path(kernel_path).read_bytes()
    if len(buf) < 32:
        raise KextLinkError(f"{kernel_path}: truncated kernel Mach-O")
    magic, cputype, _sub, _ft, ncmds, sizeofcmds, _fl, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise KextLinkError(f"{kernel_path}: not a 64-bit ARM64 Mach-O kernel")

    segs: list[tuple[int, int, int, int]] = []  # (vmaddr, vmsize, fileoff, filesize)
    symtab_info: tuple[int, int, int, int] | None = None
    kernel_uuid: str | None = None
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == LC_SEGMENT_64:
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", buf, off + 24)
            segs.append((vmaddr, vmsize, fileoff, filesize))
        elif cmd == LC_SYMTAB:
            symtab_info = struct.unpack_from("<IIII", buf, off + 8)
        elif cmd == LC_UUID and cmdsize >= 24 and off + 24 <= len(buf):
            kernel_uuid = str(uuid.UUID(bytes=buf[off + 8 : off + 24])).upper()
        off += cmdsize

    if symtab_info is None:
        raise KextLinkError(f"{kernel_path}: kernel Mach-O has no LC_SYMTAB")

    symoff, nsyms, stroff, strsize = symtab_info
    strtab = buf[stroff : stroff + strsize]
    syms: dict[str, int] = {}
    local_syms: dict[str, int] = {}
    local_counts: dict[str, int] = {}
    exported: set[str] = set()
    weak: set[str] = set()
    all_defined: set[str] = set()
    sysctl_oids: set[str] = set()
    for idx in range(nsyms):
        n_strx, n_type, _n_sect, n_desc, n_value = struct.unpack_from("<IBBHQ", buf, symoff + idx * 16)
        if n_type & N_STAB:
            continue
        kind = n_type & N_TYPE
        if kind not in (N_SECT, N_ABS):
            continue
        if n_strx >= len(strtab):
            continue
        end = strtab.find(b"\x00", n_strx)
        name = strtab[n_strx : end if end != -1 else len(strtab)].decode("utf-8", "replace")
        if not name:
            continue
        all_defined.add(name)
        if _is_sysctl_oid_symbol(name):
            sysctl_oids.add(name)
        if n_type & (N_EXT | N_PEXT):
            exported.add(name)
            if n_desc & N_WEAK_DEF:
                weak.add(name)
        if n_type & N_EXT:
            syms[name] = n_value
        else:
            local_counts[name] = local_counts.get(name, 0) + 1
            local_syms[name] = n_value

    # Include uniquely-named private-extern/hidden kernel symbols (e.g., XNU's
    # __exported_push_hidden startup helpers ___zone_site_register, _lck_*_startup_init,
    # _sysctl_register_oid_early, and _sysctl__nami_*_children) without shadowing globals.
    for name, val in local_syms.items():
        if name not in syms and local_counts.get(name) == 1:
            syms[name] = val

    def _read_u32_sym(sym_name: str) -> int | None:
        va = syms.get(sym_name)
        if va is None:
            return None
        for vmaddr, _vmsize, fileoff, filesize in segs:
            if vmaddr <= va < vmaddr + filesize and (va - vmaddr) + 4 <= filesize:
                return struct.unpack_from("<I", buf, fileoff + (va - vmaddr))[0]
        return None

    # Read embedded `nami_kext_kernel_kpi_abi_version`, `nami_kext_kernel_build_policy`,
    # and optional `__DATA_CONST,__nami_kabi` type-layout table (SYS-74).
    kpi_ver = _read_u32_sym("_nami_kext_kernel_kpi_abi_version")
    build_policy = _read_u32_sym("_nami_kext_kernel_build_policy") or 0
    abi_table: dict[int, bytes] | None = None
    nah = _load_abi_hash()
    if nah is not None:
        try:
            abi_table = nah.read_kernel_abi_table_from_bytes(buf)
        except ValueError as exc:
            raise KextLinkError(f"{kernel_path}: {exc}") from exc

    result = KernelSymbols(
        syms,
        exported={n for n in exported if n in syms},
        weak=weak,
        all_defined=all_defined,
        sysctl_oids=sysctl_oids,
        kernel_uuid=kernel_uuid,
        build_policy=build_policy,
        kernel_abi_table=abi_table,
    )
    return result, kpi_ver


def read_header_kpi_abi_version(repo_root: Path = REPO_ROOT) -> int:
    for kpi_h in (
        repo_root / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_kpi.h",
        repo_root / "include" / "nami" / "core" / "nami_kpi.h",  # nami-kext-sdk
    ):
        if not kpi_h.is_file():
            continue
        m = re.search(r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+(\d+)u?\b", kpi_h.read_text(encoding="utf-8"))
        if m:
            return int(m.group(1))
    return NAMI_KPI_ABI_VERSION_DEFAULT


def parse_core_exports_file(path: str | os.PathLike[str]) -> tuple[set[str], set[str]]:
    """Parse `tools/nami-core.exports` into `(active_symbols, deprecated_symbols)`.

    Supports `[active]` (default) and `[deprecated]` section headers (SYS-73).
    """
    active: set[str] = set()
    deprecated: set[str] = set()
    in_deprecated = False
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        clean = line.split("#", 1)[0].strip()
        if not clean:
            continue
        low = clean.lower()
        if low == "[deprecated]":
            in_deprecated = True
            continue
        if low == "[active]":
            in_deprecated = False
            continue
        for token in clean.split(":"):
            sym = token.strip()
            if not sym:
                continue
            if in_deprecated:
                deprecated.add(sym)
            else:
                active.add(sym)
    return active, deprecated


def load_deprecated_core_exports(
    exports_dir: str | os.PathLike[str] | None = None,
) -> frozenset[str]:
    """Return the set of `[deprecated]` KPI v2 core symbols from `nami-core.exports` (SYS-73)."""
    exp_path = Path(exports_dir) if exports_dir else DEFAULT_EXPORTS_DIR
    candidates: list[Path] = []
    if exp_path.is_file():
        candidates.append(exp_path)
    elif exp_path.is_dir():
        local_core = exp_path / "nami-core.exports"
        if local_core.is_file():
            candidates.append(local_core)
        elif exp_path.resolve() == DEFAULT_EXPORTS_DIR.resolve() and DEFAULT_CORE_EXPORTS.is_file():
            candidates.append(DEFAULT_CORE_EXPORTS)
        elif (exp_path / "kpi-exports.txt").is_file():
            candidates.append(exp_path / "kpi-exports.txt")
    deprecated: set[str] = set()
    for cand in candidates:
        _, dep = parse_core_exports_file(cand)
        deprecated.update(dep)
    return frozenset(deprecated)


def load_kpi_allowlist(
    exports_dir: str | os.PathLike[str] | None = None,
    extra_exports: list[str] | None = None,
    *,
    portable: bool = False,
    strict: bool = False,
) -> Callable[[str], bool]:
    """Build strict closed kext KPI export predicate from `xnu/src/config/*.exports` or `kpi-exports.txt`.

    Closed list (SYS-61): unlisted `_nami_*` and `_sysctl__nami_*` symbols are REFUSED.
    - When `portable=True`: permits only Apple public exports (`BSDKernel`, `IOKit`, `Libkern`, `Mach`,
      excluding `Private` and `Unsupported`), explicitly listed `tools/nami-core.exports`, and
      minimal compiler runtime helpers (no `FROM_MACROS`).
    - When `portable=False` (`build-bound` / legacy unstamped): permits all arm64 `config/*.exports`,
      explicitly listed `tools/nami-core.exports`, and `FROM_MACROS`.
    - When `strict=True` (SYS-73): refuses symbols in `[deprecated]` of `tools/nami-core.exports`.
      Default `strict=False` permits `[deprecated]` so released KPI v2 `.kext` binaries keep linking.
    """
    names: set[str] = set(PORTABLE_RUNTIME_HELPERS if portable else FROM_MACROS)
    globs: list[str] = []

    if extra_exports:
        for item in extra_exports:
            if "*" in item:
                globs.append(item)
            elif item:
                names.add(item)

    exp_path = Path(exports_dir) if exports_dir else DEFAULT_EXPORTS_DIR
    files: list[Path] = []
    excl_pat = (
        r"\.x86_64|^Unused|^Kasan|^Kcov|^Private|^Unsupported"
        if portable
        else r"\.x86_64|^Unused|^Kasan|^Kcov"
    )
    if exp_path.is_file():
        files = [exp_path]
    elif exp_path.is_dir():
        txt = exp_path / "kpi-exports.txt"
        exp_files = sorted(exp_path.glob("*.exports"))
        if exp_files:
            files = [f for f in exp_files if not re.search(excl_pat, f.name)]
            if exp_path.resolve() == DEFAULT_EXPORTS_DIR.resolve() and DEFAULT_CORE_EXPORTS.is_file():
                files.append(DEFAULT_CORE_EXPORTS)
        elif txt.is_file():
            files = [txt]

    if not files:
        raise KextLinkError(f"KPI export allowlist not found in {exp_path}")

    for f in files:
        in_deprecated = False
        for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
            clean = line.split("#", 1)[0].strip()
            if not clean:
                continue
            low = clean.lower()
            if low == "[deprecated]":
                in_deprecated = True
                continue
            if low == "[active]":
                in_deprecated = False
                continue
            if strict and in_deprecated:
                continue
            for token in clean.split(":"):
                sym = token.strip()
                if not sym:
                    continue
                if "*" in sym:
                    globs.append(sym)
                else:
                    names.add(sym)

    if len(names) < 100:
        raise KextLinkError(f"KPI export allowlist in {exp_path} looks empty ({len(names)} symbols)")

    def is_allowed(sym: str) -> bool:
        if sym in names:
            return True
        return any(fnmatch.fnmatchcase(sym, g) for g in globs)

    return is_allowed


def dump_kpi_export_list(
    exports_dir: str | os.PathLike[str] | None = None,
    *,
    portable: bool = True,
    include_deprecated: bool = False,
) -> list[str]:
    """Return sorted deduplicated export patterns from `xnu/src/config/*.exports` + `nami-core.exports`.

    Defaults to `portable=True` and `include_deprecated=False` (active public Apple exports +
    active `tools/nami-core.exports` only) for `nami-kext-sdk`.
    """
    exp_path = Path(exports_dir) if exports_dir else DEFAULT_EXPORTS_DIR
    excl_pat = (
        r"\.x86_64|^Unused|^Kasan|^Kcov|^Private|^Unsupported"
        if portable
        else r"\.x86_64|^Unused|^Kasan|^Kcov"
    )
    entries: set[str] = set()
    files = [f for f in sorted(exp_path.glob("*.exports")) if not re.search(excl_pat, f.name)]
    if exp_path.resolve() == DEFAULT_EXPORTS_DIR.resolve() and DEFAULT_CORE_EXPORTS.is_file():
        files.append(DEFAULT_CORE_EXPORTS)
    for f in files:
        in_deprecated = False
        for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
            clean = line.split("#", 1)[0].strip()
            if not clean:
                continue
            low = clean.lower()
            if low == "[deprecated]":
                in_deprecated = True
                continue
            if low == "[active]":
                in_deprecated = False
                continue
            if in_deprecated and not include_deprecated:
                continue
            for token in clean.split(":"):
                sym = token.strip()
                if sym:
                    entries.add(sym)
    return sorted(entries)


def _classify_section(sec: MachOSection) -> str:
    if sec.is_debug:
        return ""
    if sec.segname in ("__TEXT", "__TEXT_EXEC"):
        return "rx"
    if sec.segname in ("__DATA_CONST", "__KLDDATA"):
        return "ro"
    if sec.segname in ("__DATA", "__BOOTDATA", "__HIBDATA", "__LASTDATA_CONST"):
        return "rw"
    # Fallback: executable/pure-instruction sections go to rx, everything else to rw
    if sec.flags & 0x80000000:  # S_ATTR_PURE_INSTRUCTIONS
        return "rx"
    return "rw"


def _signed24(val: int) -> int:
    val &= 0xFFFFFF
    return val - 0x1000000 if (val & 0x800000) else val


def _pageoff12_shift(insn: int) -> int:
    # ADD (immediate): bits[28:24] == 0b10001 -> shift 0
    if (insn & 0x1F000000) == 0x11000000:
        return 0
    # LDR/STR unsigned immediate: bits[29:27] == 0b111 and bits[25:24] == 0b01
    if (insn & 0x3B000000) == 0x39000000:
        size = (insn >> 30) & 3
        is_simd = (insn >> 26) & 1
        opc = (insn >> 22) & 3
        if is_simd and size == 0 and (opc & 2):
            return 4  # 128-bit Q-register load/store
        return size
    raise KextLinkError(f"unsupported instruction {insn:#010x} for ARM64_RELOC_PAGEOFF12")


def _patch_adrp(insn: int, pc_va: int, target_va: int, label: str) -> int:
    page_delta = (target_va & ~0xFFF) - (pc_va & ~0xFFF)
    imm = page_delta >> 12
    if imm < -(1 << 20) or imm >= (1 << 20):
        raise KextLinkError(
            f"{label}: ADRP PAGE21 out of ±4 GiB range (pc={pc_va:#x} target={target_va:#x})"
        )
    imm &= 0x1FFFFF
    immlo = imm & 0x3
    immhi = (imm >> 2) & 0x7FFFF
    insn &= ~((0x3 << 29) | (0x7FFFF << 5))
    insn |= (immlo << 29) | (immhi << 5)
    return insn


def _patch_pageoff12(insn: int, target_va: int, label: str) -> int:
    shift = _pageoff12_shift(insn)
    off = target_va & 0xFFF
    if off & ((1 << shift) - 1):
        raise KextLinkError(
            f"{label}: PAGEOFF12 misaligned target {target_va:#x} for shift={shift}"
        )
    imm12 = (off >> shift) & 0xFFF
    insn &= ~(0xFFF << 10)
    insn |= imm12 << 10
    return insn


def _patch_branch26(insn: int, pc_va: int, target_va: int, label: str) -> int:
    delta = target_va - pc_va
    if delta & 3:
        raise KextLinkError(f"{label}: BRANCH26 target {target_va:#x} not 4-byte aligned")
    if delta < -(1 << 27) or delta >= (1 << 27):
        raise KextLinkError(
            f"{label}: BRANCH26 out of ±128 MiB range (pc={pc_va:#x} target={target_va:#x})"
        )
    imm26 = (delta >> 2) & 0x03FFFFFF
    return (insn & 0xFC000000) | imm26


def _make_arm64_veneer(target_va: int) -> bytes:
    """16-byte ARM64 absolute branch veneer: LDR X16, #8; BR X16; .quad target_va."""
    ldr_x16_pc8 = 0x58000050  # ldr x16, .+8
    br_x16 = 0xD61F0200       # br x16
    return struct.pack("<IIQ", ldr_x16_pc8, br_x16, target_va)


def compute_manifest_crc32(header_without_crc: bytes, entries_bytes: bytes) -> int:
    assert len(header_without_crc) == MANIFEST_SIZE
    return zlib.crc32(header_without_crc + entries_bytes) & 0xFFFFFFFF


@dataclass
class _KextLayout:
    kext: ParsedKext
    rx_secs: list[MachOSection]
    ro_secs: list[MachOSection]
    rw_secs: list[MachOSection]
    common_syms: list[tuple[MachOSymbol, int, int]]  # (sym, bucket_off, size)
    got_syms: list[tuple[int, int]]  # ordered unique (sym_idx, addend)
    got_map: dict[tuple[int, int], int]  # (sym_idx, addend) -> bucket_off in ro
    veneer_targets: dict[int, int]  # target_va -> bucket_off in rx
    rx_raw_size: int = 0
    ro_raw_size: int = 0
    rw_raw_size: int = 0
    text_va: int = 0
    text_size: int = 0
    ro_va: int = 0
    ro_size: int = 0
    rw_va: int = 0
    rw_size: int = 0
    common_va: dict[int, int] = field(default_factory=dict)  # sym_idx -> VA
    veneer_va_base: int = 0
    got_va_base: int = 0


def _prepare_layout(kext: ParsedKext, reserve_veneers: int = 0) -> _KextLayout:
    rx_secs, ro_secs, rw_secs = [], [], []
    for s in kext.sections:
        b = _classify_section(s)
        s.bucket = b
        if b == "rx":
            rx_secs.append(s)
        elif b == "ro":
            ro_secs.append(s)
        elif b == "rw":
            rw_secs.append(s)

    # Scan relocs for GOT slots needed
    got_syms: list[tuple[int, int]] = []
    got_seen: set[tuple[int, int]] = set()
    for s in rx_secs + ro_secs + rw_secs:
        pending_addend = 0
        for _addr, r_sym, _pcrel, _len, r_ext, r_type in s.relocs:
            if r_type == ARM64_RELOC_ADDEND:
                pending_addend = _signed24(r_sym)
                continue
            if r_type in (ARM64_RELOC_GOT_LOAD_PAGE21, ARM64_RELOC_GOT_LOAD_PAGEOFF12, ARM64_RELOC_POINTER_TO_GOT):
                if not r_ext:
                    raise KextLinkError(f"{kext.path}: non-extern GOT relocation unsupported")
                key = (r_sym, pending_addend)
                if key not in got_seen:
                    got_seen.add(key)
                    got_syms.append(key)
            pending_addend = 0

    def pack_bucket(secs: list[MachOSection]) -> int:
        cur = 0
        for s in secs:
            al = 1 << min(s.align, 14)
            cur = align_up(cur, al)
            s.bucket_off = cur
            cur += s.size
        return cur

    rx_off = pack_bucket(rx_secs)
    if reserve_veneers > 0:
        rx_off = align_up(rx_off, 8)
        rx_off += reserve_veneers * 16

    ro_off = pack_bucket(ro_secs)
    got_map: dict[tuple[int, int], int] = {}
    if got_syms:
        ro_off = align_up(ro_off, 8)
        for key in got_syms:
            got_map[key] = ro_off
            ro_off += 8

    rw_off = pack_bucket(rw_secs)
    common_syms: list[tuple[MachOSymbol, int, int]] = []
    for sym in kext.symbols:
        if sym.is_common:
            al_pow = (sym.n_desc >> 8) & 0xF
            al = 1 << min(al_pow if al_pow else 3, 14)
            rw_off = align_up(rw_off, al)
            common_syms.append((sym, rw_off, sym.n_value))
            rw_off += sym.n_value

    return _KextLayout(
        kext=kext,
        rx_secs=rx_secs,
        ro_secs=ro_secs,
        rw_secs=rw_secs,
        common_syms=common_syms,
        got_syms=got_syms,
        got_map=got_map,
        veneer_targets={},
        rx_raw_size=rx_off,
        ro_raw_size=ro_off,
        rw_raw_size=rw_off,
    )


def _assign_vas(layouts: list[_KextLayout], start_va: int) -> int:
    cur = start_va
    for lay in layouts:
        if lay.rx_raw_size > 0:
            lay.text_va = cur
            lay.text_size = align_up(lay.rx_raw_size, PAGE_SIZE)
            cur += lay.text_size
            for s in lay.rx_secs:
                s.new_va = lay.text_va + s.bucket_off
        else:
            lay.text_va = 0
            lay.text_size = 0

        if lay.ro_raw_size > 0:
            lay.ro_va = cur
            lay.ro_size = align_up(lay.ro_raw_size, PAGE_SIZE)
            cur += lay.ro_size
            for s in lay.ro_secs:
                s.new_va = lay.ro_va + s.bucket_off
        else:
            lay.ro_va = 0
            lay.ro_size = 0

        if lay.rw_raw_size > 0:
            lay.rw_va = cur
            lay.rw_size = align_up(lay.rw_raw_size, PAGE_SIZE)
            cur += lay.rw_size
            for s in lay.rw_secs:
                s.new_va = lay.rw_va + s.bucket_off
            lay.common_va = {sym.index: lay.rw_va + boff for sym, boff, _ in lay.common_syms}
        else:
            lay.rw_va = 0
            lay.rw_size = 0
            lay.common_va = {}
    return cur


def _resolve_sym_va(
    lay: _KextLayout,
    sym: MachOSymbol,
    peer_syms: dict[str, int],
    kernel_syms: dict[str, int],
    allow_fn: Callable[[str], bool],
    allow_private: bool,
    deprecated_syms: frozenset[str] = frozenset(),
) -> int:
    if sym.is_common:
        return lay.common_va[sym.index]
    if sym.kind == N_ABS:
        return sym.n_value
    if sym.kind == N_SECT:
        if sym.n_sect < 1 or sym.n_sect > len(lay.kext.sections):
            raise KextLinkError(f"{lay.kext.path}: symbol {sym.name} has invalid section {sym.n_sect}")
        sec = lay.kext.sections[sym.n_sect - 1]
        if not sec.bucket:
            raise KextLinkError(f"{lay.kext.path}: symbol {sym.name} references non-loaded section {sec.segname},{sec.sectname}")
        return sec.new_va + (sym.n_value - sec.orig_addr)
    if sym.kind == N_UNDF:
        name = sym.name
        # The base kernel comes first: a kext cannot shadow a kernel symbol for another kext.
        if name in peer_syms and name not in kernel_syms.exported:
            return peer_syms[name]
        if name not in kernel_syms:
            raise KextLinkError(f"{lay.kext.path}: unresolved external symbol '{name}'")
        if not allow_private and not allow_fn(name):
            if name in deprecated_syms:
                raise KextLinkError(
                    f"{lay.kext.path}: disallowed [deprecated] kernel symbol '{name}' "
                    f"(--strict mode; migrate to active core/ KPI v2 API)"
                )
            raise KextLinkError(
                f"{lay.kext.path}: disallowed private kernel symbol '{name}' "
                f"(not in xnu/src/config/*.exports or core/nami_kpi)"
            )
        return kernel_syms[name]
    raise KextLinkError(f"{lay.kext.path}: unsupported symbol type {sym.n_type:#x} for '{sym.name}'")


def check_kernel_collisions(kexts: list[ParsedKext], kernel_syms: KernelSymbols) -> list[str]:
    """Refuse duplicate symbols and duplicate sysctl OIDs across base kernel and kexts (SYS-58, AGT-14).

    The base kernel is linked before any kext is added, so neither copy can replace the other: kernel callers
    stay on the kernel's, the kext's own callers on the kext's. A weak stub on either side then silently does
    nothing. Likewise, duplicate `_sysctl__*` OID definitions (even `static` / `N_PEXT` ones) silently shadow
    each other when registered at boot (`SYSCTL_DECL` references are `N_UNDF` and are allowed).
    Returns one warning for each pair allowed by RELEASED_COLLISIONS.
    """
    warnings: list[str] = []
    errors: list[str] = []
    peer_sysctl_owners: dict[str, str] = {}

    for k in kexts:
        owner_label = f"{k.meta_name}@{k.meta_version}"
        seen_sysctl_in_kext: set[str] = set()
        sysctl_collided: set[str] = set()

        # 1) Defined `_sysctl__*` OID symbols (external, private-extern, or static)
        for sym in k.symbols:
            if not (sym.name and _is_sysctl_oid_symbol(sym.name) and (sym.is_defined or sym.is_common)):
                continue
            name = sym.name
            if name in seen_sysctl_in_kext:
                errors.append(
                    f"{k.path}: duplicate sysctl OID '{name}' defined multiple times within kext "
                    f"'{owner_label}'; remove the duplicate definition"
                )
                sysctl_collided.add(name)
                continue
            seen_sysctl_in_kext.add(name)
            if name in kernel_syms.sysctl_oids:
                errors.append(
                    f"{k.path}: duplicate sysctl OID '{name}' defined in both kext '{owner_label}' "
                    f"and the base kernel; remove one definition"
                )
                sysctl_collided.add(name)
            prev_owner = peer_sysctl_owners.get(name)
            if prev_owner is not None:
                errors.append(
                    f"{k.path}: duplicate sysctl OID '{name}' defined in both kext '{prev_owner}' "
                    f"and kext '{owner_label}'; remove one definition"
                )
                sysctl_collided.add(name)
            else:
                peer_sysctl_owners[name] = owner_label

        # 2) External symbol collisions against base kernel (exported and non-exported)
        for sym in k.symbols:
            if not (sym.is_ext and sym.name and (sym.is_defined or sym.is_common)):
                continue
            name = sym.name
            if name in sysctl_collided:
                continue
            kext_weak = sym.is_defined and sym.is_weak_def
            if name in kernel_syms.exported:
                kern_weak = name in kernel_syms.weak
                text = (
                    f"'{name}' is defined by both kext '{owner_label}' "
                    f"({'weak' if kext_weak else 'strong'}) and the base kernel ({'weak' if kern_weak else 'strong'})"
                )
                released = k.meta_version in RELEASED_COLLISIONS.get((k.meta_name, name), ())
                if released and (kext_weak or kern_weak):
                    warnings.append(f"{text}: the kext's and the kernel's callers use different copies; update this kext")
                else:
                    errors.append(f"{k.path}: {text}; remove one definition, or register it through an ops table in core/")
            elif (not kext_weak) and (name in kernel_syms.all_defined or name in kernel_syms):
                text = (
                    f"'{name}' is defined by both kext '{owner_label}' "
                    f"(strong) and the base kernel (non-exported)"
                )
                errors.append(f"{k.path}: {text}; remove one definition, or register it through an ops table in core/")

    if errors:
        raise KextLinkError("\n".join(errors))
    return warnings


def check_platform_abi(kexts: list[ParsedKext], kernel_syms: KernelSymbols) -> None:
    """Enforce generic platform interface ABI versioning (__DATA_CONST,__nami_plat_abi, SYS-64).

    No kext or symbol names are hard-coded here: any kext with `platform = true` (NAMI_KEXT_F_PLATFORM)
    may stamp PROVIDES(name, ver), and consumers built against its header stamp REQUIRES(name, ver).
    - Matching versions pass.
    - Mismatched versions are refused (naming both versions).
    - A consumer stamping REQUIRES(P, v) against an unversioned P is refused.
    - An unversioned consumer (e.g. alpha5 kext or a raw manual `extern` caller) importing symbols from
      a versioned platform P is refused.
    - A complete unversioned pack (e.g. all alpha5 kexts together) or a standalone kext importing nothing
      from P is not blocked here.
    """
    by_name = {k.meta_name: k for k in kexts}
    owners: dict[str, set[str]] = {}
    for k in kexts:
        for s in k.symbols:
            if s.is_ext and s.name and (s.is_defined or s.is_common):
                owners.setdefault(s.name, set()).add(k.meta_name)

    errors: list[str] = []
    for k in kexts:
        for plat, ver in sorted(k.platform_provides.items()):
            if plat != k.meta_name:
                errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' declares platform ABI provider for "
                    f"'{plat}' v{ver} (must match kext name)"
                )
            if not (k.meta_flags & NAMI_KEXT_F_PLATFORM):
                errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' provides platform '{plat}' ABI v{ver} "
                    "but is not marked platform = true (NAMI_KEXT_F_PLATFORM)"
                )

        for plat, req_ver in sorted(k.platform_requires.items()):
            if plat == k.meta_name:
                errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' requires its own platform ABI '{plat}' v{req_ver}"
                )
                continue
            prov = by_name.get(plat)
            if prov is None:
                errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' is missing required platform "
                    f"dependency '{plat}' (ABI v{req_ver})"
                )
                continue
            prov_ver = prov.platform_provides.get(plat)
            if prov_ver is None:
                errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' requires platform '{plat}' ABI v{req_ver}, "
                    f"but '{prov.meta_name}@{prov.meta_version}' carries no platform ABI version"
                )
            elif prov_ver != req_ver:
                errors.append(
                    f"{k.path}: platform '{plat}' ABI mismatch: '{k.meta_name}@{k.meta_version}' requires v{req_ver}, "
                    f"'{prov.meta_name}@{prov.meta_version}' provides v{prov_ver}"
                )

        mine = {s.name for s in k.symbols if s.is_ext and s.name and (s.is_defined or s.is_common)}
        imported_by_plat: dict[str, list[str]] = {}
        for s in k.symbols:
            if not (s.is_undef and s.name) or s.name in mine or s.name in kernel_syms.exported:
                continue
            sym_owners = owners.get(s.name)
            if not sym_owners:
                continue
            versioned_owners = [
                o for o in sorted(sym_owners)
                if o != k.meta_name and o in by_name and o in by_name[o].platform_provides
            ]
            if not versioned_owners or len(versioned_owners) != len(sym_owners):
                continue
            if any(o in k.platform_requires for o in versioned_owners):
                continue
            imported_by_plat.setdefault(versioned_owners[0], []).append(s.name)

        for plat, syms in sorted(imported_by_plat.items()):
            prov = by_name[plat]
            prov_ver = prov.platform_provides[plat]
            uniq = sorted(set(syms))
            sample = ", ".join(uniq[:3]) + (f" (+{len(uniq) - 3} more)" if len(uniq) > 3 else "")
            errors.append(
                f"{k.path}: kext '{k.meta_name}@{k.meta_version}' imports {sample} from platform "
                f"'{prov.meta_name}@{prov.meta_version}' (ABI v{prov_ver}) without a platform ABI version stamp; "
                f"include '{prov.meta_name}'s interface header and rebuild"
            )

    if errors:
        raise KextLinkError("\n".join(errors))


def check_build_id(
    kexts: list[ParsedKext],
    kernel_syms: KernelSymbols,
    *,
    kernel_uuid: str | None = None,
    allow_unstamped: bool = False,
) -> None:
    """Enforce SYS-61 / SYS-74 kext build binding and alpha5 transition rules.

    - `portable` kexts (NAMI_KEXT_F_PORTABLE): work on every KPI v2 kernel with no build-id check.
    - `build-bound` kexts (NAMI_KEXT_F_BUILD_BOUND + __nami_build_id):
        - `kind = 1` (NAMI_BUILD_ID_KIND_UUID): must match the kernel's LC_UUID.
        - `kind = 2` (NAMI_BUILD_ID_KIND_ABI_HASH): validated against the kernel's embedded
          `__DATA_CONST,__nami_kabi` DWARF type-layout table (survives unrelated LC_UUID rebuilds;
          refuses when any referenced XNU type is missing or its layout changed).
    - `unstamped` pre-SYS-61 kexts (e.g. v27.3-alpha5): allowed on pre-SYS-61 kernels (`build_policy == 0`)
      so existing alpha5 boot images remain editable; refused on post-SYS-61 kernels (`build_policy >= 1`).
    """
    eff_uuid = (kernel_uuid or kernel_syms.kernel_uuid or "").upper() or None
    strict_post_sys61 = kernel_syms.build_policy >= 1
    errors: list[str] = []

    for k in kexts:
        cls = k.kext_class
        if cls == "portable":
            continue
        if cls == "build-bound":
            if k.build_id_kind == NAMI_BUILD_ID_KIND_UUID:
                if eff_uuid is not None and k.build_id_uuid != eff_uuid:
                    errors.append(
                        f"{k.path}: build-bound kext '{k.meta_name}@{k.meta_version}' was built for kernel "
                        f"UUID {k.build_id_uuid}, but target kernel has UUID {eff_uuid}; "
                        f"download or rebuild the matching kext pack for this kernel"
                    )
            elif k.build_id_kind == NAMI_BUILD_ID_KIND_ABI_HASH:
                nah = _load_abi_hash()
                if nah is None:
                    errors.append(
                        f"{k.path}: build-bound kext '{k.meta_name}@{k.meta_version}' uses ABI_HASH (kind=2), "
                        f"but tools/nami_abi_hash.py is unavailable"
                    )
                    continue
                ok, reason = nah.verify_kext_abi_hash(
                    k.build_id_bytes or b"",
                    k.abi_dep_type_ids,
                    kernel_syms.kernel_abi_table,
                )
                if not ok:
                    errors.append(
                        f"{k.path}: build-bound kext '{k.meta_name}@{k.meta_version}' failed ABI_HASH (kind=2) "
                        f"validation against target kernel: {reason}; rebuild the kext against this kernel"
                    )
            else:
                errors.append(
                    f"{k.path}: build-bound kext '{k.meta_name}@{k.meta_version}' has unsupported build_id kind {k.build_id_kind}"
                )
            continue
        # Unstamped pre-SYS-61 kext
        if strict_post_sys61 and not allow_unstamped:
            errors.append(
                f"{k.path}: kext '{k.meta_name}@{k.meta_version}' was built before SYS-61 "
                f"(missing class/build stamp) and cannot link onto this kernel "
                f"(UUID {eff_uuid or 'unknown'}); download the matching kext pack for this kernel release"
            )

    if errors:
        raise KextLinkError("\n".join(errors))


def _section_range(lay: _KextLayout, segnames: tuple[str, ...], sectname: str) -> tuple[int, int]:
    matches = [
        s for s in (lay.rx_secs + lay.ro_secs + lay.rw_secs)
        if s.segname in segnames and s.sectname == sectname and s.size > 0
    ]
    if not matches:
        return (0, 0)
    if len(matches) > 1:
        raise KextLinkError(f"{lay.kext.path}: multiple sections matching {segnames},{sectname}")
    s = matches[0]
    return (s.new_va, s.size)


def prelink_kexts(
    kernel_path: str | os.PathLike[str],
    kext_paths: list[str | os.PathLike[str]],
    base_va: int,
    exports_dir: str | os.PathLike[str] | None = None,
    allow_abi_mismatch: bool = False,
    allow_private: bool = False,
    expected_abi: int | None = None,
    kernel_syms: dict[str, int] | None = None,
    extra_exports: list[str] | None = None,
    kernel_uuid: str | None = None,
    allow_unstamped: bool = False,
    depends_map: dict[str, set[str] | list[str]] | None = None,
    emit_deps: bool | None = None,
    strict: bool = False,
) -> tuple[bytes, dict]:
    """Prelink one or more `.kext` objects above `base_va` and return `(blob, info)`."""
    if not kext_paths:
        raise KextLinkError("no kext files supplied")
    if len(kext_paths) > NAMI_KEXT_MAX_BUNDLED:
        raise KextLinkError(f"too many kexts ({len(kext_paths)} > {NAMI_KEXT_MAX_BUNDLED})")
    if base_va & PAGE_MASK:
        raise KextLinkError(f"base_va {base_va:#x} is not 16 KiB aligned")

    if kernel_syms is None:
        kernel_syms, binary_abi = extract_kernel_symbols(kernel_path)
    else:
        binary_abi = None
    if not isinstance(kernel_syms, KernelSymbols):
        kernel_syms = KernelSymbols(kernel_syms, exported=kernel_syms)

    if expected_abi is None:
        expected_abi = binary_abi if binary_abi is not None else read_header_kpi_abi_version()

    bb_allow_fn = load_kpi_allowlist(exports_dir=exports_dir, extra_exports=extra_exports, portable=False, strict=strict)
    portable_allow_fn = load_kpi_allowlist(exports_dir=exports_dir, extra_exports=extra_exports, portable=True, strict=strict)
    deprecated_syms = load_deprecated_core_exports(exports_dir=exports_dir) if strict else frozenset()

    parsed: list[ParsedKext] = []
    seen_names: set[str] = set()
    for kp in kext_paths:
        k = parse_kext(kp)
        if k.meta_name in seen_names:
            raise KextLinkError(f"duplicate kext name '{k.meta_name}' ({kp})")
        seen_names.add(k.meta_name)
        if not allow_abi_mismatch and k.meta_kpi_abi != expected_abi:
            raise KextLinkError(
                f"{k.path}: kext '{k.meta_name}@{k.meta_version}' KPI ABI mismatch: "
                f"kext={k.meta_kpi_abi}, kernel={expected_abi}"
            )
        parsed.append(k)

    if depends_map:
        for k in parsed:
            missing = sorted(d for d in depends_map.get(k.meta_name, ()) if d not in seen_names)
            if missing:
                raise KextLinkError(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' is missing required "
                    f"dependency(ies): {', '.join(missing)}"
                )

    warnings = check_kernel_collisions(parsed, kernel_syms)
    for w in warnings:
        print(f"nami-kext-link: WARNING: {w}", file=sys.stderr)

    check_build_id(parsed, kernel_syms, kernel_uuid=kernel_uuid, allow_unstamped=allow_unstamped)
    check_platform_abi(parsed, kernel_syms)

    if strict and not allow_private and deprecated_syms:
        dep_errors: list[str] = []
        for k in parsed:
            bad = sorted({
                s.name for s in k.symbols
                if s.is_undef and s.name and s.name in deprecated_syms and s.name in kernel_syms
            })
            if bad:
                dep_errors.append(
                    f"{k.path}: kext '{k.meta_name}@{k.meta_version}' imports [deprecated] core symbol(s) "
                    f"under --strict: {', '.join(bad)}"
                )
        if dep_errors:
            raise KextLinkError("\n".join(dep_errors))

    include_deps = (kernel_syms.build_policy >= 1) if emit_deps is None else bool(emit_deps)
    manifest_raw_size = MANIFEST_SIZE + len(parsed) * ENTRY_SIZE + (len(parsed) * 8 if include_deps else 0)
    manifest_pages = align_up(manifest_raw_size, PAGE_SIZE)
    payload_start_va = base_va + manifest_pages

    def _allow_for(k: ParsedKext) -> Callable[[str], bool]:
        return portable_allow_fn if k.kext_class == "portable" else bb_allow_fn

    # Pass 1: build layouts (retry once if any BRANCH26 needs veneers exceeding initial padding)
    reserve_veneers = [0] * len(parsed)
    for _attempt in range(3):
        layouts = [_prepare_layout(k, reserve_veneers=reserve_veneers[i]) for i, k in enumerate(parsed)]
        end_va = _assign_vas(layouts, payload_start_va)

        # Build inter-kext external defined symbol table (with weak coalescing & conflict check)
        peer_syms: dict[str, int] = {}
        peer_owners: dict[str, tuple[str, bool]] = {}  # sym -> (kext_name, is_weak)
        for lay in layouts:
            for sym in lay.kext.symbols:
                if not (sym.is_ext and sym.name):
                    continue
                va: int | None = None
                if sym.is_defined:
                    if sym.kind == N_ABS:
                        va = sym.n_value
                    elif sym.kind == N_SECT:
                        sec = lay.kext.sections[sym.n_sect - 1]
                        if sec.bucket:
                            va = sec.new_va + (sym.n_value - sec.orig_addr)
                elif sym.is_common:
                    va = lay.common_va[sym.index]
                if va is None:
                    continue
                prev = peer_owners.get(sym.name)
                if prev is not None:
                    prev_owner, prev_weak = prev
                    if prev_owner != lay.kext.meta_name:
                        if (not prev_weak) and (not sym.is_weak_def):
                            raise KextLinkError(
                                f"duplicate external symbol '{sym.name}' defined by both "
                                f"'{prev_owner}' and '{lay.kext.meta_name}'"
                            )
                        # Each kext's own callers stay on its own copy, so a weak stub would silently stay in
                        # use beside the real one (SYS-58). Weak in both is vague linkage (C++ inline): allowed.
                        if prev_weak != sym.is_weak_def:
                            stub, real = (prev_owner, lay.kext.meta_name) if prev_weak else (lay.kext.meta_name, prev_owner)
                            raise KextLinkError(
                                f"external symbol '{sym.name}' is weak in kext '{stub}' and strong in kext '{real}': "
                                f"'{stub}' would call its own copy; remove the weak definition"
                            )
                else:
                    peer_syms[sym.name] = va
                    peer_owners[sym.name] = (lay.kext.meta_name, sym.is_weak_def)

        # Check all symbols and determine if any BRANCH26 exceeds ±128 MiB
        need_retry = False
        for li, lay in enumerate(layouts):
            lay_allow_fn = _allow_for(lay.kext)
            needed_veneers: set[int] = set()
            for sec in lay.rx_secs:
                pending_addend = 0
                for r_addr, r_sym, _pcrel, _len, r_ext, r_type in sec.relocs:
                    if r_type == ARM64_RELOC_ADDEND:
                        pending_addend = _signed24(r_sym)
                        continue
                    if r_type == ARM64_RELOC_BRANCH26:
                        if r_ext:
                            tva = _resolve_sym_va(lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, lay_allow_fn, allow_private) + pending_addend
                        else:
                            tsec = lay.kext.sections[r_sym - 1]
                            tva = tsec.new_va + pending_addend
                        pc_va = sec.new_va + r_addr
                        delta = tva - pc_va
                        if delta < -(1 << 27) or delta >= (1 << 27):
                            needed_veneers.add(tva)
                    pending_addend = 0
            if len(needed_veneers) > reserve_veneers[li]:
                reserve_veneers[li] = len(needed_veneers)
                need_retry = True
        if not need_retry:
            break

    # Compute per-kext dependency bitmask (SYS-61 step 4) from peer symbol imports,
    # platform ABI requirements, and any explicit depends_map.
    idx_by_name = {k.meta_name: i for i, k in enumerate(parsed)}
    dep_masks: list[int] = []
    for li, k in enumerate(parsed):
        mask = 0
        for sym in k.symbols:
            if sym.is_undef and sym.name and sym.name not in kernel_syms.exported:
                owner_info = peer_owners.get(sym.name)
                if owner_info is not None:
                    oname = owner_info[0]
                    if oname != k.meta_name and oname in idx_by_name:
                        mask |= 1 << idx_by_name[oname]
        for plat in k.platform_requires:
            if plat != k.meta_name and plat in idx_by_name:
                mask |= 1 << idx_by_name[plat]
        if depends_map:
            for dep in depends_map.get(k.meta_name, ()):
                if dep != k.meta_name and dep in idx_by_name:
                    mask |= 1 << idx_by_name[dep]
        dep_masks.append(mask)

    # Pass 2: materialize segments and apply all ARM64 relocations
    region_size = end_va - base_va
    blob = bytearray(region_size)
    entries_bytes = bytearray()
    kext_summaries: list[dict] = []

    for li, lay in enumerate(layouts):
        allow_fn = _allow_for(lay.kext)
        rx_buf = bytearray(lay.text_size)
        ro_buf = bytearray(lay.ro_size)
        rw_buf = bytearray(lay.rw_size)

        for s in lay.rx_secs:
            rx_buf[s.bucket_off : s.bucket_off + s.size] = s.data
        for s in lay.ro_secs:
            ro_buf[s.bucket_off : s.bucket_off + s.size] = s.data
        for s in lay.rw_secs:
            rw_buf[s.bucket_off : s.bucket_off + s.size] = s.data

        # Fill GOT entries
        for (sym_idx, addend), boff in lay.got_map.items():
            sym = lay.kext.symbols[sym_idx]
            target_va = _resolve_sym_va(lay, sym, peer_syms, kernel_syms, allow_fn, allow_private) + addend
            struct.pack_into("<Q", ro_buf, boff, target_va & 0xFFFFFFFFFFFFFFFF)

        # Track allocated branch veneers at end of rx sections
        veneer_cursor = align_up(
            max((s.bucket_off + s.size for s in lay.rx_secs), default=0), 8
        )
        veneer_map: dict[int, int] = {}

        def get_veneer(target_va: int) -> int:
            nonlocal veneer_cursor
            if target_va not in veneer_map:
                if veneer_cursor + 16 > lay.text_size:
                    raise KextLinkError(f"{lay.kext.path}: veneer buffer overflow")
                rx_buf[veneer_cursor : veneer_cursor + 16] = _make_arm64_veneer(target_va)
                veneer_map[target_va] = lay.text_va + veneer_cursor
                veneer_cursor += 16
            return veneer_map[target_va]

        bucket_bufs = {"rx": rx_buf, "ro": ro_buf, "rw": rw_buf}
        reloc_count = 0

        for sec in lay.rx_secs + lay.ro_secs + lay.rw_secs:
            bbuf = bucket_bufs[sec.bucket]
            pending_addend = 0
            pending_sub_va: int | None = None
            pending_sub_addr: int | None = None

            for r_addr, r_sym, r_pcrel, r_len, r_ext, r_type in sec.relocs:
                if r_type == ARM64_RELOC_ADDEND:
                    pending_addend = _signed24(r_sym)
                    continue

                if r_addr >= sec.size:
                    raise KextLinkError(
                        f"{lay.kext.path}: relocation offset {r_addr:#x} out of bounds in {sec.segname},{sec.sectname}"
                    )
                loc = sec.bucket_off + r_addr
                pc_va = sec.new_va + r_addr
                lbl = f"{lay.kext.path}:{sec.segname},{sec.sectname}+{r_addr:#x}"

                if r_type == ARM64_RELOC_SUBTRACTOR:
                    if r_ext:
                        pending_sub_va = _resolve_sym_va(
                            lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                        )
                    else:
                        tsec = lay.kext.sections[r_sym - 1]
                        pending_sub_va = tsec.new_va
                    pending_sub_addr = r_addr
                    continue

                if r_type == ARM64_RELOC_UNSIGNED:
                    if r_len not in (2, 3):
                        raise KextLinkError(f"{lbl}: unsupported UNSIGNED r_length={r_len}")
                    width = 8 if r_len == 3 else 4
                    fmt = "<q" if r_len == 3 else "<i"
                    ufmt = "<Q" if r_len == 3 else "<I"
                    implicit = struct.unpack_from(fmt, bbuf, loc)[0]

                    if pending_sub_va is not None:
                        if pending_sub_addr != r_addr:
                            raise KextLinkError(f"{lbl}: SUBTRACTOR/UNSIGNED offset mismatch")
                        if r_ext:
                            tva = _resolve_sym_va(
                                lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                            )
                        else:
                            tsec = lay.kext.sections[r_sym - 1]
                            tva = tsec.new_va
                        val = (tva - pending_sub_va + implicit) & ((1 << (width * 8)) - 1)
                        pending_sub_va = None
                        pending_sub_addr = None
                    else:
                        if r_ext:
                            tva = _resolve_sym_va(
                                lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                            )
                            val = (tva + implicit) & ((1 << (width * 8)) - 1)
                        else:
                            tsec = lay.kext.sections[r_sym - 1]
                            val = (tsec.new_va + (implicit - tsec.orig_addr)) & ((1 << (width * 8)) - 1)
                    struct.pack_into(ufmt, bbuf, loc, val)
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if pending_sub_va is not None:
                    raise KextLinkError(f"{lbl}: dangling ARM64_RELOC_SUBTRACTOR before type {r_type}")

                if r_type == ARM64_RELOC_BRANCH26:
                    insn = struct.unpack_from("<I", bbuf, loc)[0]
                    if r_ext:
                        tva = _resolve_sym_va(
                            lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                        ) + pending_addend
                    else:
                        tsec = lay.kext.sections[r_sym - 1]
                        raw_imm = insn & 0x03FFFFFF
                        if raw_imm & 0x02000000:
                            raw_imm -= 0x04000000
                        orig_target = (sec.orig_addr + r_addr) + (raw_imm << 2)
                        tva = tsec.new_va + (orig_target - tsec.orig_addr) + pending_addend
                    delta = tva - pc_va
                    if delta < -(1 << 27) or delta >= (1 << 27):
                        tva = get_veneer(tva)
                    struct.pack_into("<I", bbuf, loc, _patch_branch26(insn, pc_va, tva, lbl))
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if r_type == ARM64_RELOC_PAGE21:
                    insn = struct.unpack_from("<I", bbuf, loc)[0]
                    if r_ext:
                        tva = _resolve_sym_va(
                            lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                        ) + pending_addend
                    else:
                        tsec = lay.kext.sections[r_sym - 1]
                        immlo = (insn >> 29) & 0x3
                        immhi = (insn >> 5) & 0x7FFFF
                        raw_p = (immhi << 2) | immlo
                        if raw_p & 0x100000:
                            raw_p -= 0x200000
                        orig_page = ((sec.orig_addr + r_addr) & ~0xFFF) + (raw_p << 12)
                        tva = tsec.new_va + (orig_page - tsec.orig_addr) + pending_addend
                    struct.pack_into("<I", bbuf, loc, _patch_adrp(insn, pc_va, tva, lbl))
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if r_type == ARM64_RELOC_PAGEOFF12:
                    insn = struct.unpack_from("<I", bbuf, loc)[0]
                    if r_ext:
                        tva = _resolve_sym_va(
                            lay, lay.kext.symbols[r_sym], peer_syms, kernel_syms, allow_fn, allow_private
                        ) + pending_addend
                    else:
                        tsec = lay.kext.sections[r_sym - 1]
                        shift = _pageoff12_shift(insn)
                        orig_off = ((insn >> 10) & 0xFFF) << shift
                        # Best-effort reconstruction for local section-relative PAGEOFF12
                        tva = tsec.new_va + orig_off + pending_addend
                    struct.pack_into("<I", bbuf, loc, _patch_pageoff12(insn, tva, lbl))
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if r_type == ARM64_RELOC_GOT_LOAD_PAGE21:
                    insn = struct.unpack_from("<I", bbuf, loc)[0]
                    got_va = lay.ro_va + lay.got_map[(r_sym, pending_addend)]
                    struct.pack_into("<I", bbuf, loc, _patch_adrp(insn, pc_va, got_va, lbl))
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if r_type == ARM64_RELOC_GOT_LOAD_PAGEOFF12:
                    insn = struct.unpack_from("<I", bbuf, loc)[0]
                    got_va = lay.ro_va + lay.got_map[(r_sym, pending_addend)]
                    struct.pack_into("<I", bbuf, loc, _patch_pageoff12(insn, got_va, lbl))
                    reloc_count += 1
                    pending_addend = 0
                    continue

                if r_type == ARM64_RELOC_POINTER_TO_GOT:
                    got_va = lay.ro_va + lay.got_map[(r_sym, pending_addend)]
                    if r_pcrel and r_len == 2:
                        delta = got_va - pc_va
                        if delta < -(1 << 31) or delta >= (1 << 31):
                            raise KextLinkError(f"{lbl}: POINTER_TO_GOT PC-rel overflow")
                        struct.pack_into("<i", bbuf, loc, delta)
                    elif (not r_pcrel) and r_len == 3:
                        struct.pack_into("<Q", bbuf, loc, got_va & 0xFFFFFFFFFFFFFFFF)
                    else:
                        raise KextLinkError(f"{lbl}: unsupported POINTER_TO_GOT pcrel={r_pcrel} len={r_len}")
                    reloc_count += 1
                    pending_addend = 0
                    continue

                raise KextLinkError(f"{lbl}: unsupported ARM64 relocation type {r_type}")

        # Copy relocated kext buckets into the unified region blob
        if lay.text_size:
            blob[lay.text_va - base_va : lay.text_va - base_va + lay.text_size] = rx_buf
        if lay.ro_size:
            blob[lay.ro_va - base_va : lay.ro_va - base_va + lay.ro_size] = ro_buf
        if lay.rw_size:
            blob[lay.rw_va - base_va : lay.rw_va - base_va + lay.rw_size] = rw_buf

        sec_fdt = _section_range(lay, ("__DATA_CONST",), "__nami_fdt")
        sec_mod_init = _section_range(lay, ("__DATA", "__DATA_CONST"), "__mod_init_func")
        sec_rootdev = _section_range(lay, ("__DATA_CONST",), "__nami_rootdev")
        sec_iokit_pub = _section_range(lay, ("__DATA_CONST",), "__nami_iokit_pub")
        sec_startup = _section_range(lay, ("__DATA_CONST",), "__nami_init")
        sec_xnu_init = _section_range(lay, ("__BOOTDATA", "__DATA_CONST", "__DATA", "__KLDDATA"), "__init_entry_set")
        sec_meta = _section_range(lay, ("__DATA_CONST",), "__nami_kext_meta")

        entries_bytes += struct.pack(
            ENTRY_FMT,
            _encode_fixed_cstr(lay.kext.meta_name, NAMI_KEXT_NAME_MAX),
            _encode_fixed_cstr(lay.kext.meta_version, NAMI_KEXT_VERSION_MAX),
            lay.kext.meta_kpi_abi,
            lay.kext.meta_flags,
            lay.text_va, lay.text_size,
            lay.ro_va, lay.ro_size,
            lay.rw_va, lay.rw_size,
            *sec_fdt,
            *sec_mod_init,
            *sec_rootdev,
            *sec_iokit_pub,
            *sec_startup,
            *sec_xnu_init,
            *sec_meta,
        )

        # Count inter-kext symbol imports resolved from peer kexts in this bundle
        peer_imports = sorted(
            {
                s.name for s in lay.kext.symbols
                if s.is_undef and s.name and s.name in peer_syms
            }
        )

        kext_summaries.append({
            "name": lay.kext.meta_name,
            "version": lay.kext.meta_version,
            "class": lay.kext.kext_class,
            "kpi_abi_version": lay.kext.meta_kpi_abi,
            "depends": [parsed[j].meta_name for j in range(len(parsed)) if dep_masks[li] & (1 << j)],
            "text_rx": (hex(lay.text_va), hex(lay.text_size)),
            "data_const_ro": (hex(lay.ro_va), hex(lay.ro_size)),
            "data_rw": (hex(lay.rw_va), hex(lay.rw_size)),
            "relocs": reloc_count,
            "got_slots": len(lay.got_syms),
            "veneers": len(veneer_map),
            "peer_imports": len(peer_imports),
            "sections": {
                "fdt": sec_fdt[1],
                "mod_init": sec_mod_init[1],
                "rootdev": sec_rootdev[1],
                "iokit_pub": sec_iokit_pub[1],
                "startup": sec_startup[1],
                "xnu_init": sec_xnu_init[1],
            },
        })

    manifest, crc32 = pack_manifest(
        expected_abi,
        base_va,
        region_size,
        bytes(entries_bytes),
        dep_masks=dep_masks if include_deps else None,
    )
    blob[0:len(manifest)] = manifest

    info = {
        "region_vmaddr": hex(base_va),
        "region_vmsize": hex(region_size),
        "manifest_crc32": hex(crc32),
        "expected_abi": expected_abi,
        "count": len(parsed),
        "has_deps": include_deps,
        "kexts": kext_summaries,
        "warnings": warnings,
    }
    return bytes(blob), info


def pack_manifest(
    abi: int,
    region_va: int,
    region_size: int,
    entries: bytes,
    *,
    dep_masks: list[int] | None = None,
) -> tuple[bytes, int]:
    """The header, entry table, and optional dependency bitmasks at the start of a kext region, and their CRC32."""
    count = len(entries) // ENTRY_SIZE
    flags = 0
    dep_bytes = b""
    if dep_masks is not None:
        if len(dep_masks) != count:
            raise KextLinkError(f"dep_masks length {len(dep_masks)} != entry count {count}")
        flags |= NAMI_KEXT_MANIFEST_F_DEPS
        dep_bytes = struct.pack(f"<{count}Q", *(int(m) & 0xFFFFFFFFFFFFFFFF for m in dep_masks)) if count else b""
    tail = entries + dep_bytes
    head = [NAMI_KEXT_MAGIC, NAMI_KEXT_MANIFEST_VERSION, abi, count, MANIFEST_SIZE, ENTRY_SIZE, flags,
            region_va, region_size, 0, 0]
    head[9] = compute_manifest_crc32(struct.pack(MANIFEST_FMT, *head), tail)
    return struct.pack(MANIFEST_FMT, *head) + tail, head[9]


def verify_manifest(blob: bytes, expected_base_va: int | None = None) -> dict:
    """Validate a serialized NAMIKEXT manifest blob (mirrors core/nami_kext.c checks)."""
    if len(blob) < MANIFEST_SIZE:
        raise KextLinkError("corrupt manifest: truncated header")
    magic, ver, abi, count, hdr_sz, ent_sz, flags, reg_va, reg_sz, stored_crc, _pad = struct.unpack_from(
        MANIFEST_FMT, blob, 0
    )
    if magic != NAMI_KEXT_MAGIC:
        raise KextLinkError(f"corrupt manifest: bad magic {magic!r}")
    if ver != NAMI_KEXT_MANIFEST_VERSION or hdr_sz != MANIFEST_SIZE or ent_sz != ENTRY_SIZE:
        raise KextLinkError(f"corrupt manifest: bad version/sizes ({ver}, {hdr_sz}, {ent_sz})")
    if count > NAMI_KEXT_MAX_BUNDLED:
        raise KextLinkError(f"corrupt manifest: count {count} > {NAMI_KEXT_MAX_BUNDLED}")
    if flags & ~NAMI_KEXT_MANIFEST_F_DEPS:
        raise KextLinkError(f"corrupt manifest: unsupported flags {flags:#x}")
    if expected_base_va is not None and reg_va != expected_base_va:
        raise KextLinkError(f"corrupt manifest: region_vmaddr {reg_va:#x} != {expected_base_va:#x}")
    if reg_sz != len(blob) or (reg_va & PAGE_MASK) or (reg_sz & PAGE_MASK):
        raise KextLinkError(f"corrupt manifest: invalid region bounds ({reg_va:#x}, {reg_sz:#x}, blob={len(blob):#x})")
    has_deps = bool(flags & NAMI_KEXT_MANIFEST_F_DEPS)
    ent_end = MANIFEST_SIZE + count * ENTRY_SIZE
    tail_end = ent_end + (count * 8 if has_deps else 0)
    if tail_end > len(blob):
        raise KextLinkError("corrupt manifest: truncated entry table")
    hdr_zero = struct.pack(
        MANIFEST_FMT, magic, ver, abi, count, hdr_sz, ent_sz, flags, reg_va, reg_sz, 0, _pad
    )
    want_crc = compute_manifest_crc32(hdr_zero, blob[MANIFEST_SIZE:tail_end])
    if want_crc != stored_crc:
        raise KextLinkError(f"corrupt manifest: CRC32 mismatch ({stored_crc:#x} != {want_crc:#x})")

    dep_masks = list(struct.unpack_from(f"<{count}Q", blob, ent_end)) if (has_deps and count) else [0] * count
    entries = []
    for i in range(count):
        eo = MANIFEST_SIZE + i * ENTRY_SIZE
        vals = struct.unpack_from(ENTRY_FMT, blob, eo)
        name = _cstr(vals[0])
        version = _cstr(vals[1])
        entries.append({
            "name": name,
            "version": version,
            "kpi_abi_version": vals[2],
            "flags": vals[3],
            "dep_mask": dep_masks[i],
            "text_rx": (vals[4], vals[5]),
            "data_const_ro": (vals[6], vals[7]),
            "data_rw": (vals[8], vals[9]),
            "sec_fdt": (vals[10], vals[11]),
            "sec_mod_init": (vals[12], vals[13]),
            "sec_rootdev": (vals[14], vals[15]),
            "sec_iokit_pub": (vals[16], vals[17]),
            "sec_startup": (vals[18], vals[19]),
            "sec_xnu_init": (vals[20], vals[21]),
            "sec_meta": (vals[22], vals[23]),
        })
    names = [e["name"] for e in entries]
    for e in entries:
        m = e["dep_mask"]
        e["depends"] = [names[j] for j in range(count) if m & (1 << j)]
    return {
        "version": ver,
        "kpi_abi_version": abi,
        "flags": flags,
        "has_deps": has_deps,
        "count": count,
        "region_vmaddr": reg_va,
        "region_vmsize": reg_sz,
        "manifest_crc32": stored_crc,
        "entries": entries,
    }


def collect_kext_paths(kext_files: list[str] | None = None, kext_dirs: list[str] | None = None) -> list[str]:
    out: list[str] = []
    for f in kext_files or []:
        if not os.path.isfile(f):
            raise KextLinkError(f"kext file not found: {f}")
        out.append(f)
    for d in kext_dirs or []:
        if not os.path.isdir(d):
            raise KextLinkError(f"kext directory not found: {d}")
        for f in sorted(glob.glob(os.path.join(d, "*.kext"))):
            if os.path.isfile(f):
                out.append(f)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="NamiOS host drop-in kext prelinker & validator")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="inspect metadata and symbols of a .kext")
    p_ins.add_argument("kext")

    p_chk = sub.add_parser("check", help="validate .kext ABI and KPI symbols against a base kernel")
    p_chk.add_argument("--kernel", required=True)
    p_chk.add_argument("--exports-dir", default=None)
    p_chk.add_argument("--strict", action="store_true", help="reject [deprecated] core KPI exports (SYS-73)")
    p_chk.add_argument("kexts", nargs="+")

    p_pre = sub.add_parser("prelink", help="prelink .kexts at --base-va into a NAMIKEXT blob")
    p_pre.add_argument("--kernel", required=True)
    p_pre.add_argument("--base-va", required=True)
    p_pre.add_argument("--out", required=True)
    p_pre.add_argument("--exports-dir", default=None)
    p_pre.add_argument("--allow-abi-mismatch", action="store_true")
    p_pre.add_argument("--strict", action="store_true", help="reject [deprecated] core KPI exports (SYS-73)")
    p_pre.add_argument("kexts", nargs="+")

    args = ap.parse_args()
    try:
        if args.cmd == "inspect":
            meta = read_kext_meta(args.kext)
            cls = meta["class"]
            if meta["build_id_kind"] == NAMI_BUILD_ID_KIND_ABI_HASH and meta["abi_hash"]:
                ku = f", abi_hash={meta['abi_hash'][:16]}... (deps={meta['abi_dep_count']})"
            elif meta["kernel_uuid"]:
                ku = f", kernel_uuid={meta['kernel_uuid']}"
            else:
                ku = ""
            print(
                f"{meta['name']}@{meta['version']} "
                f"(class={cls}, kpi_abi={meta['kpi_abi_version']}, flags={meta['flags']:#x}{ku})"
            )
            if meta["platform_provides"]:
                prov_s = ", ".join(f"{p}=v{v}" for p, v in sorted(meta["platform_provides"].items()))
                print(f"  platform_provides: {prov_s}")
            if meta["platform_requires"]:
                req_s = ", ".join(f"{p}=v{v}" for p, v in sorted(meta["platform_requires"].items()))
                print(f"  platform_requires: {req_s}")
            print(f"  sections: {len(meta['sections'])}, defined: {len(meta['defined_symbols'])}, undef: {len(meta['undef_symbols'])}")
            for s in meta["undef_symbols"]:
                print(f"    U {s}")
            return 0
        if args.cmd == "check":
            _, info = prelink_kexts(
                args.kernel,
                args.kexts,
                base_va=0xFFFFFE0008000000,
                exports_dir=args.exports_dir,
                strict=args.strict,
            )
            for k in info["kexts"]:
                secs = k["sections"]
                print(
                    f"OK: {k['name']}@{k['version']} abi={k['kpi_abi_version']} "
                    f"relocs={k['relocs']} got={k['got_slots']} peer_imports={k['peer_imports']} "
                    f"(fdt={secs['fdt']} mod_init={secs['mod_init']} iokit_pub={secs['iokit_pub']} "
                    f"startup={secs['startup']} xnu_init={secs['xnu_init']})"
                )
            return 0
        if args.cmd == "prelink":
            base_va = int(args.base_va, 0)
            blob, info = prelink_kexts(
                args.kernel,
                args.kexts,
                base_va=base_va,
                exports_dir=args.exports_dir,
                allow_abi_mismatch=args.allow_abi_mismatch,
                strict=args.strict,
            )
            Path(args.out).write_bytes(blob)
            print(f"prelinked {info['count']} kext(s) -> {args.out} ({len(blob)} bytes, crc32={info['manifest_crc32']})")
            return 0
    except KextLinkError as exc:
        print(f"nami-kext-link: ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
