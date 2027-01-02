#!/usr/bin/env python3
"""Deterministic DWARF type-layout ABI hashing for NamiOS KPI v2 Tier B (SYS-74).

Computes canonical per-type DWARF layout hashes for XNU/kernel header types so
`build-bound` kexts can use `NAMI_BUILD_ID_KIND_ABI_HASH = 2` instead of brittle
per-build `LC_UUID` (`kind = 1`) matching:
  - Survives base-kernel rebuilds whose `LC_UUID` changes without changing any
    XNU struct/class/union/enum layout referenced by the kext.
  - Fails closed (rejects at prelink and boot) when any referenced layout changes.
  - Automatically falls back to `kind = 1` (`LC_UUID`) if DWARF extraction is
    unavailable or if a kext references an uncovered / ambiguous XNU private type.

Binary wire formats (matching xnu/src/bsd/dev/nami/core/nami_kext.h):
  1. Kernel embedded table (`__DATA_CONST,__nami_kabi`, symbol `_nami_kext_kernel_abi_table`):
       struct nami_kernel_abi_table {
           char     magic[8];          // "NAMIKABI"
           uint32_t version;           // 1
           uint32_t count;             // active sorted entries
           uint32_t max_entries;       // table capacity
           uint32_t flags;             // 0
           uint64_t reserved;          // 0
           struct {
               uint64_t type_id;       // LE uint64 prefix of SHA-256("nami-type-id-v1:" + key)
               uint8_t  layout_hash[16]; // first 16 bytes of SHA-256(canonical DWARF layout)
           } entries[max_entries];
       };
  2. Per-kext dependency list (`__DATA_CONST,__nami_abi_deps`):
       struct nami_abi_deps_header {
           char     magic[8];          // "NAMIABID"
           uint32_t version;           // 1
           uint32_t count;             // number of sorted uint64_t type_id entries following
       };
       uint64_t type_ids[count];
  3. Per-kext build ID (`__DATA_CONST,__nami_build_id`, `kind = 2`, `len = 32`):
       SHA-256(b"nami-abi-hash-v1\x00" + le32(count) +
               b"".join(le64(tid) + layout_hash_16B for tid in sorted_type_ids))
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

NAMI_KERNEL_ABI_MAGIC = b"NAMIKABI"
NAMI_KERNEL_ABI_VERSION = 1
NAMI_KERNEL_ABI_HDR_FMT = "<8sIIIIQ"
NAMI_KERNEL_ABI_HDR_SIZE = struct.calcsize(NAMI_KERNEL_ABI_HDR_FMT)
assert NAMI_KERNEL_ABI_HDR_SIZE == 32

NAMI_KERNEL_ABI_ENTRY_FMT = "<Q16s"
NAMI_KERNEL_ABI_ENTRY_SIZE = struct.calcsize(NAMI_KERNEL_ABI_ENTRY_FMT)
assert NAMI_KERNEL_ABI_ENTRY_SIZE == 24

NAMI_ABI_DEPS_MAGIC = b"NAMIABID"
NAMI_ABI_DEPS_SECTION = "__nami_abi_deps"
NAMI_ABI_DEPS_VERSION = 1
NAMI_ABI_DEPS_HDR_FMT = "<8sII"
NAMI_ABI_DEPS_HDR_SIZE = struct.calcsize(NAMI_ABI_DEPS_HDR_FMT)
assert NAMI_ABI_DEPS_HDR_SIZE == 16

NAMI_KERNEL_ABI_SECTION = "__nami_kabi"

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19

HEADER_EXTS = (".h", ".hpp", ".hh", ".hxx", ".inc", ".def", ".defs")

# Regexes for parsing llvm-dwarfdump --debug-info output cleanly and rapidly.
_CU_RE = re.compile(r"^0x[0-9a-fA-F]+:\s+Compile Unit:")
_DIE_RE = re.compile(r"^(0x[0-9a-fA-F]+):(\s+)(DW_TAG_\w+)")
_ATTR_RE = re.compile(r"^\s+(DW_AT_\w+)\s+\((.*)\)\s*$")
_HEX_RE = re.compile(r"0x([0-9a-fA-F]+)")
_INT_RE = re.compile(r"(-?0x[0-9a-fA-F]+|-?\d+)")
_STR_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


def find_dwarfdump() -> str | None:
    env = os.environ.get("LLVM_DWARFDUMP")
    if env and os.path.isfile(env):
        return env
    for cand in ("llvm-dwarfdump", "dwarfdump"):
        p = shutil.which(cand)
        if p:
            return p
    for extra in (
        Path.home() / "redfin-build" / "toolchain" / "llvm" / "bin" / "llvm-dwarfdump",
        Path.home() / "redfin27-build" / "toolchain" / "llvm" / "bin" / "llvm-dwarfdump",
        Path.home() / ".local" / "share" / "swiftly" / "bin" / "llvm-dwarfdump",
    ):
        if extra.is_file():
            return str(extra)
    return None


def type_key_to_id(type_key: str) -> int:
    digest = hashlib.sha256(f"nami-type-id-v1:{type_key}".encode("utf-8")).digest()
    return struct.unpack_from("<Q", digest, 0)[0]


def layout_to_hash16(canonical_layout: str) -> bytes:
    return hashlib.sha256(canonical_layout.encode("utf-8")).digest()[:16]


def compute_abi_hash(type_entries: list[tuple[int, bytes]]) -> bytes:
    """Compute the 32-byte NAMI_BUILD_ID_KIND_ABI_HASH digest from sorted (type_id, hash16) pairs."""
    ordered = sorted(type_entries, key=lambda x: x[0])
    h = hashlib.sha256()
    h.update(b"nami-abi-hash-v1\x00")
    h.update(struct.pack("<I", len(ordered)))
    for tid, lh in ordered:
        if len(lh) != 16:
            raise ValueError(f"layout_hash must be 16 bytes (got {len(lh)})")
        h.update(struct.pack("<Q", tid))
        h.update(lh)
    return h.digest()


def _parse_int(val: str) -> int | None:
    m = _INT_RE.search(val)
    if not m:
        return None
    try:
        return int(m.group(1), 0)
    except ValueError:
        return None


def _parse_str(val: str) -> str | None:
    m = _STR_RE.search(val)
    return m.group(1) if m else None


def _parse_ref(val: str) -> int | None:
    m = _HEX_RE.match(val.strip())
    return int(m.group(1), 16) if m else None


def _is_header_path(path: str | None) -> bool:
    if not path:
        return False
    low = path.lower()
    return any(low.endswith(ext) for ext in HEADER_EXTS)


def is_xnu_kernel_header(path: str | None) -> bool:
    """Return True if decl_file belongs to Apple XNU kernel headers (not NamiOS driver/KPI headers)."""
    if not _is_header_path(path):
        return False
    norm = path.replace("\\", "/")
    # Exclude NamiOS's own driver-private and KPI-versioned core headers (core/ is already
    # covered by NAMI_KPI_ABI_VERSION + NAMI_ABI_ADOPT; qcom/periph/flame_wlan.h are driver headers).
    if any(
        excl in norm
        for excl in (
            "/bsd/dev/nami/qcom/",
            "/bsd/dev/nami/periph/",
            "/bsd/dev/nami/core/",
            "/iokit/Kernel/arm/nami/",
            "/bsd/sys/flame_wlan.h",
            "/bsd/sys/redwood_net.h",
            "/bsd/sys/redwood_audio.h",
            "/libkern/crypto/sweet_bearssl/",
        )
    ):
        return False
    if any(
        tok in norm
        for tok in (
            "/EXPORT_HDRS/",
            "/Kernel.framework/PrivateHeaders/",
            "/Kernel.framework/Headers/",
            "/EXTERNAL_HEADERS/",
            "/osfmk/",
            "/bsd/",
            "/iokit/",
            "/libkern/",
            "/pexpert/",
            "/security/",
        )
    ):
        return True
    return False


class _DIE:
    __slots__ = ("off", "depth", "tag", "attrs", "children", "parent")

    def __init__(self, off: int, depth: int, tag: str) -> None:
        self.off = off
        self.depth = depth
        self.tag = tag
        self.attrs: dict[str, str] = {}
        self.children: list[_DIE] = []
        self.parent: _DIE | None = None


def _normalize_encoding(enc_val: str | None, byte_size: int) -> str:
    if not enc_val:
        return f"x{byte_size}"
    if "DW_ATE_unsigned" in enc_val:
        return f"u{byte_size}"
    if "DW_ATE_signed" in enc_val:
        return f"s{byte_size}"
    if "DW_ATE_boolean" in enc_val:
        return f"b{byte_size}"
    if "DW_ATE_float" in enc_val:
        return f"f{byte_size}"
    return f"x{byte_size}"


def _qual_name(die: _DIE) -> str | None:
    name = _parse_str(die.attrs.get("DW_AT_name", ""))
    if not name:
        return None
    parts = [name]
    cur = die.parent
    while cur is not None:
        if cur.tag in ("DW_TAG_namespace", "DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type"):
            pname = _parse_str(cur.attrs.get("DW_AT_name", ""))
            if not pname:
                return None  # inside anonymous scope -> not a stable top-level type
            parts.append(pname)
        elif cur.tag in ("DW_TAG_subprogram", "DW_TAG_lexical_block", "DW_TAG_inlined_subroutine"):
            return None  # function-local type -> never cross-TU ABI
        cur = cur.parent
    parts.reverse()
    return "::".join(parts)


def _strip_qualifiers(die: _DIE | None, die_map: dict[int, _DIE]) -> _DIE | None:
    seen: set[int] = set()
    cur = die
    while cur is not None and cur.off not in seen:
        seen.add(cur.off)
        if cur.tag in (
            "DW_TAG_typedef",
            "DW_TAG_const_type",
            "DW_TAG_volatile_type",
            "DW_TAG_restrict_type",
            "DW_TAG_atomic_type",
        ):
            tref = _parse_ref(cur.attrs.get("DW_AT_type", ""))
            if tref is None:
                return None  # void
            cur = die_map.get(tref)
        else:
            return cur
    return cur


def _canonical_type_ref(
    tref: int | None,
    die_map: dict[int, _DIE],
    *,
    shallow: bool = False,
    depth: int = 0,
) -> str:
    if tref is None or depth > 12:
        return "void"
    die = _strip_qualifiers(die_map.get(tref), die_map)
    if die is None:
        return "void"
    tag = die.tag
    if tag == "DW_TAG_base_type":
        bsz = _parse_int(die.attrs.get("DW_AT_byte_size", "")) or 0
        return _normalize_encoding(die.attrs.get("DW_AT_encoding"), bsz)
    if tag in ("DW_TAG_pointer_type", "DW_TAG_reference_type", "DW_TAG_rvalue_reference_type"):
        # On ARM64 LP64 all data/function pointers have identical 8-byte ABI layout; any pointee
        # struct actually dereferenced by a kext is emitted as its own top-level DIE and hashed
        # independently. Canonicalizing pointers to "ptr" avoids spurious mismatches between
        # opaque vs named forward declarations (e.g. lck_mtx_t* in osfmk vs bsd/libkern).
        return "ptr"
    if tag == "DW_TAG_subroutine_type":
        return "fn"
    if tag == "DW_TAG_array_type":
        eref = _parse_ref(die.attrs.get("DW_AT_type", ""))
        elem = _canonical_type_ref(eref, die_map, shallow=shallow, depth=depth + 1)
        dims: list[str] = []
        for ch in die.children:
            if ch.tag == "DW_TAG_subrange_type":
                cnt = _parse_int(ch.attrs.get("DW_AT_count", ""))
                if cnt is None:
                    ub = _parse_int(ch.attrs.get("DW_AT_upper_bound", ""))
                    if ub is not None:
                        cnt = ub + 1
                dims.append(str(cnt) if cnt is not None else "?")
        return f"arr({elem},{','.join(dims) if dims else '?'})"
    if tag == "DW_TAG_enumeration_type":
        qname = _qual_name(die)
        bsz = _parse_int(die.attrs.get("DW_AT_byte_size", "")) or 0
        return f"enum:{qname or 'anon'}:{bsz}"
    if tag in ("DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type"):
        kind = "union" if tag == "DW_TAG_union_type" else "record"
        qname = _qual_name(die)
        if qname:
            # XNU headers toggle OSObject* vs OSSharedPtr<OSObject> per-TU (same 8-byte pointer ABI).
            if qname in ("OSSharedPtr", "OSTaggedSharedPtr") or qname.startswith(("OSSharedPtr<", "OSTaggedSharedPtr<", "libkern::intrusive_shared_ptr")):
                return "ptr"
            return f"{kind}:{qname}"
        if shallow:
            bsz = _parse_int(die.attrs.get("DW_AT_byte_size", "")) or 0
            return f"{kind}:anon:{bsz}"
        # Inline anonymous nested struct/union layout directly.
        return _canonical_composite_body(die, die_map, depth=depth + 1)
    if tag == "DW_TAG_ptr_to_member_type":
        return "ptrmem"
    return tag


def _member_location(die: _DIE) -> str:
    if "DW_AT_data_bit_offset" in die.attrs:
        boff = _parse_int(die.attrs["DW_AT_data_bit_offset"])
        bsz = _parse_int(die.attrs.get("DW_AT_bit_size", ""))
        return f"b{boff}:{bsz}"
    loc_raw = die.attrs.get("DW_AT_data_member_location")
    off = _parse_int(loc_raw) if loc_raw else 0
    if "DW_AT_bit_size" in die.attrs:
        bsz = _parse_int(die.attrs["DW_AT_bit_size"])
        boff = _parse_int(die.attrs.get("DW_AT_bit_offset", ""))
        return f"{off}:bit({boff},{bsz})"
    return str(off if off is not None else 0)


def _canonical_composite_body(die: _DIE, die_map: dict[int, _DIE], *, depth: int = 0) -> str:
    kind = "union" if die.tag == "DW_TAG_union_type" else "record"
    bsz = _parse_int(die.attrs.get("DW_AT_byte_size", ""))
    bases: list[str] = []
    fields: list[str] = []
    vtable: list[tuple[int, str]] = []

    for ch in die.children:
        if ch.tag == "DW_TAG_inheritance":
            bt = _canonical_type_ref(_parse_ref(ch.attrs.get("DW_AT_type", "")), die_map, shallow=True, depth=depth + 1)
            loc = _member_location(ch)
            bases.append(f"{bt}@{loc}")
        elif ch.tag == "DW_TAG_member":
            if "DW_AT_declaration" in ch.attrs and "true" in ch.attrs["DW_AT_declaration"]:
                continue  # static class member (no instance layout impact)
            mname = _parse_str(ch.attrs.get("DW_AT_name", "")) or ""
            mt = _canonical_type_ref(_parse_ref(ch.attrs.get("DW_AT_type", "")), die_map, shallow=False, depth=depth + 1)
            loc = _member_location(ch)
            fields.append(f"{mname}:{mt}@{loc}")
        elif ch.tag == "DW_TAG_subprogram":
            if "DW_AT_artificial" in ch.attrs and "true" in ch.attrs["DW_AT_artificial"]:
                continue  # compiler-synthesized implicit dtor/copy only emitted in TUs that ODR-use it
            if "DW_AT_vtable_elem_location" in ch.attrs:
                slot = _parse_int(ch.attrs["DW_AT_vtable_elem_location"])
                if slot is not None:
                    sname = _parse_str(ch.attrs.get("DW_AT_linkage_name", "")) or _parse_str(ch.attrs.get("DW_AT_name", "")) or "?"
                    vtable.append((slot, sname))

    vtable.sort()
    vstr = ",".join(f"{s}:{n}" for s, n in vtable)
    return f"{kind}:{bsz}|b:[{','.join(bases)}]|f:[{','.join(fields)}]|v:[{vstr}]"


def _canonical_enum_body(die: _DIE) -> str | None:
    bsz = _parse_int(die.attrs.get("DW_AT_byte_size", ""))
    if bsz is None:
        return None
    items: list[tuple[int, str]] = []
    for ch in die.children:
        if ch.tag == "DW_TAG_enumerator":
            ename = _parse_str(ch.attrs.get("DW_AT_name", ""))
            eval_ = _parse_int(ch.attrs.get("DW_AT_const_value", ""))
            if ename is not None and eval_ is not None:
                items.append((eval_, ename))
    if not items:
        return None
    items.sort()
    return f"enum:{bsz}|[{','.join(f'{n}={v}' for v, n in items)}]"


def _extract_cu_types(
    cu_dies: list[_DIE],
    *,
    headers_only: bool,
    xnu_headers_only: bool,
) -> dict[str, tuple[bytes, str]]:
    """Return {type_key: (layout_hash16, decl_file)} for one Compile Unit."""
    die_map = {d.off: d for d in cu_dies}
    out: dict[str, tuple[bytes, str]] = {}

    for d in cu_dies:
        tag = d.tag
        if tag not in ("DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type", "DW_TAG_enumeration_type"):
            continue
        if "DW_AT_declaration" in d.attrs and "true" in d.attrs["DW_AT_declaration"]:
            continue
        if "DW_AT_byte_size" not in d.attrs:
            continue
        qname = _qual_name(d)
        if not qname:
            continue
        if qname.startswith("__block_literal_"):
            continue
        if any(
            ch.tag in ("DW_TAG_template_type_parameter", "DW_TAG_template_value_parameter")
            for ch in d.children
        ):
            continue
        decl_file = _parse_str(d.attrs.get("DW_AT_decl_file", "")) or ""
        if headers_only and not _is_header_path(decl_file):
            continue
        if xnu_headers_only and not is_xnu_kernel_header(decl_file):
            continue

        if tag == "DW_TAG_enumeration_type":
            body = _canonical_enum_body(d)
            if body is None:
                continue
            key = f"enum:{qname}"
        else:
            body = _canonical_composite_body(d, die_map)
            kind = "union" if tag == "DW_TAG_union_type" else "record"
            key = f"{kind}:{qname}"

        out[key] = (layout_to_hash16(body), decl_file)
    return out


def _parse_dwarfdump_batch(
    obj_paths: list[str],
    dwarfdump: str,
    headers_only: bool,
    xnu_headers_only: bool,
) -> tuple[dict[str, bytes], dict[str, str], set[str]]:
    """Run llvm-dwarfdump on a batch of objects; return (types, decl_files, conflicts)."""
    if not obj_paths:
        return {}, {}, set()
    r = subprocess.run(
        [dwarfdump, "--debug-info", *obj_paths],
        capture_output=True,
        text=True,
        errors="replace",
    )
    if r.returncode != 0 and not r.stdout:
        raise RuntimeError(f"llvm-dwarfdump failed (rc={r.returncode}): {r.stderr[:400]}")

    types: dict[str, bytes] = {}
    decl_files: dict[str, str] = {}
    conflicts: set[str] = set()

    cu_dies: list[_DIE] = []
    stack: list[_DIE] = []
    cur_die: _DIE | None = None

    def flush_cu() -> None:
        if not cu_dies:
            return
        cu_out = _extract_cu_types(cu_dies, headers_only=headers_only, xnu_headers_only=xnu_headers_only)
        for k, (lh, df) in cu_out.items():
            if k in conflicts:
                continue
            prev = types.get(k)
            if prev is None:
                types[k] = lh
                decl_files[k] = df
            elif prev != lh:
                conflicts.add(k)
                types.pop(k, None)
        cu_dies.clear()
        stack.clear()

    for line in r.stdout.splitlines():
        if _CU_RE.match(line):
            flush_cu()
            cur_die = None
            continue
        m = _DIE_RE.match(line)
        if m:
            off = int(m.group(1), 16)
            depth = len(m.group(2))
            tag = m.group(3)
            if tag == "DW_TAG_null":
                cur_die = None
                continue
            d = _DIE(off, depth, tag)
            while stack and stack[-1].depth >= depth:
                stack.pop()
            if stack:
                d.parent = stack[-1]
                stack[-1].children.append(d)
            stack.append(d)
            cu_dies.append(d)
            cur_die = d
            continue
        if cur_die is not None:
            am = _ATTR_RE.match(line)
            if am:
                cur_die.attrs[am.group(1)] = am.group(2)

    flush_cu()
    return types, decl_files, conflicts


def _parse_dwarfdump_batch_variants(
    obj_paths: list[str],
    dwarfdump: str,
    headers_only: bool,
    xnu_headers_only: bool,
) -> dict[str, set[bytes]]:
    """Run llvm-dwarfdump on a batch of objects; return {type_key: set_of_layout_hash16}."""
    if not obj_paths:
        return {}
    r = subprocess.run(
        [dwarfdump, "--debug-info", *obj_paths],
        capture_output=True,
        text=True,
        errors="replace",
    )
    if r.returncode != 0 and not r.stdout:
        raise RuntimeError(f"llvm-dwarfdump failed (rc={r.returncode}): {r.stderr[:400]}")

    variants: dict[str, set[bytes]] = {}
    cu_dies: list[_DIE] = []
    stack: list[_DIE] = []
    cur_die: _DIE | None = None

    def flush_cu() -> None:
        if not cu_dies:
            return
        cu_out = _extract_cu_types(cu_dies, headers_only=headers_only, xnu_headers_only=xnu_headers_only)
        for k, (lh, _df) in cu_out.items():
            s = variants.get(k)
            if s is None:
                variants[k] = {lh}
            else:
                s.add(lh)
        cu_dies.clear()
        stack.clear()

    for line in r.stdout.splitlines():
        if _CU_RE.match(line):
            flush_cu()
            cur_die = None
            continue
        m = _DIE_RE.match(line)
        if m:
            off = int(m.group(1), 16)
            depth = len(m.group(2))
            tag = m.group(3)
            if tag == "DW_TAG_null":
                cur_die = None
                continue
            d = _DIE(off, depth, tag)
            while stack and stack[-1].depth >= depth:
                stack.pop()
            if stack:
                d.parent = stack[-1]
                stack[-1].children.append(d)
            stack.append(d)
            cu_dies.append(d)
            cur_die = d
            continue
        if cur_die is not None:
            am = _ATTR_RE.match(line)
            if am:
                cur_die.attrs[am.group(1)] = am.group(2)

    flush_cu()
    return variants


def _pool_cls():
    main_file = getattr(sys.modules.get("__main__"), "__file__", None)
    if main_file and os.path.isfile(main_file) and importlib.util.find_spec("nami_abi_hash") is not None:
        return concurrent.futures.ProcessPoolExecutor
    return concurrent.futures.ThreadPoolExecutor


def _extract_variants_parallel(
    obj_paths: list[Path],
    *,
    headers_only: bool,
    xnu_headers_only: bool,
    jobs: int,
    dwarfdump: str,
) -> dict[str, set[bytes]]:
    str_paths = [str(p) for p in obj_paths if Path(p).is_file()]
    if not str_paths:
        return {}
    workers = jobs if jobs > 0 else min(max(os.cpu_count() or 4, 1), 16)
    if len(str_paths) <= 8 or workers <= 1:
        return _parse_dwarfdump_batch_variants(str_paths, dwarfdump, headers_only, xnu_headers_only)
    batch_size = max(1, (len(str_paths) + workers * 2 - 1) // (workers * 2))
    batches = [str_paths[i : i + batch_size] for i in range(0, len(str_paths), batch_size)]
    merged: dict[str, set[bytes]] = {}
    with _pool_cls()(max_workers=workers) as ex:
        futs = [
            ex.submit(_parse_dwarfdump_batch_variants, b, dwarfdump, headers_only, xnu_headers_only)
            for b in batches
        ]
        for fut in concurrent.futures.as_completed(futs):
            for k, s in fut.result().items():
                cur = merged.get(k)
                if cur is None:
                    merged[k] = set(s)
                else:
                    cur.update(s)
    return merged


def extract_kernel_dwarf_types(
    obj_paths: list[Path],
    *,
    jobs: int = 0,
    dwarfdump: str | None = None,
) -> tuple[dict[str, bytes], set[str]]:
    """Extract canonical kernel ABI types across XNU components cleanly.

    XNU compiles `osfmk` with `MACH_KERNEL_PRIVATE`, `security` without
    `BSD_KERNEL_PRIVATE`, and `bsd/pthread/sweet_libpthread` (`pthread_kern.o`,
    `pthread_synch.o`, etc.) as a pthread kext shim without `XNU_KERNEL_PRIVATE`,
    while `build-bound` kexts compile with `BSD_KERNEL_PRIVATE` + `IOKIT` +
    `XNU_KERNEL_PRIVATE`. Grouping `pthread_*.o` / `workqueue_*.o` separately after
    core `bsd`/`iokit`/`libkern` yields the exact kext-visible view while still
    excluding any genuinely ambiguous type (fail closed).
    """
    dd = dwarfdump or find_dwarfdump()
    if not dd:
        raise FileNotFoundError("llvm-dwarfdump not found on host")

    groups: dict[str, list[Path]] = {
        "bsd": [],
        "iokit": [],
        "libkern": [],
        "pexpert": [],
        "security": [],
        "osfmk": [],
        "bsd_pthread": [],
        "other": [],
    }
    for p in obj_paths:
        norm = str(p).replace("\\", "/")
        if "/bsd/" in norm and (
            p.name.startswith(("pthread_", "workqueue_", "sweet_pthread_"))
            or p.name in ("kern_init.o", "kern_support.o", "kern_synch.o")
        ):
            groups["bsd_pthread"].append(p)
            continue
        placed = False
        for comp in ("bsd", "iokit", "libkern", "pexpert", "security", "osfmk"):
            if f"/{comp}/" in norm:
                groups[comp].append(p)
                placed = True
                break
        if not placed:
            groups["other"].append(p)

    # Extract each non-empty component's variant map.
    comp_vars: dict[str, dict[str, set[bytes]]] = {}
    for comp, paths in groups.items():
        if paths:
            comp_vars[comp] = _extract_variants_parallel(
                paths, headers_only=True, xnu_headers_only=False, jobs=jobs, dwarfdump=dd
            )

    types: dict[str, bytes] = {}
    conflicts: set[str] = set()

    for comp in ("bsd", "iokit", "libkern", "pexpert", "security", "osfmk", "bsd_pthread", "other"):
        cv = comp_vars.get(comp)
        if not cv:
            continue
        for k, vset in cv.items():
            if k in types or k in conflicts:
                continue
            if len(vset) == 1:
                types[k] = next(iter(vset))
            else:
                conflicts.add(k)

    return types, conflicts


def extract_dwarf_types(
    obj_paths: list[Path],
    *,
    headers_only: bool = True,
    xnu_headers_only: bool = False,
    jobs: int = 0,
    dwarfdump: str | None = None,
) -> tuple[dict[str, bytes], dict[str, str], set[str]]:
    """Extract canonical {type_key: layout_hash16} across object files in parallel.

    Returns `(types, decl_files, conflicts)` where `conflicts` lists any type_key that
    had differing layouts across TUs (excluded from `types` to stay fail-closed).
    """
    dd = dwarfdump or find_dwarfdump()
    if not dd:
        raise FileNotFoundError("llvm-dwarfdump not found on host")
    str_paths = [str(p) for p in obj_paths if Path(p).is_file()]
    if not str_paths:
        return {}, {}, set()

    workers = jobs if jobs > 0 else min(max(os.cpu_count() or 4, 1), 16)
    if len(str_paths) <= 8 or workers <= 1:
        return _parse_dwarfdump_batch(str_paths, dd, headers_only, xnu_headers_only)

    batch_size = max(1, (len(str_paths) + workers * 2 - 1) // (workers * 2))
    batches = [str_paths[i : i + batch_size] for i in range(0, len(str_paths), batch_size)]

    merged: dict[str, bytes] = {}
    decl_files: dict[str, str] = {}
    conflicts: set[str] = set()

    with _pool_cls()(max_workers=workers) as ex:
        futs = [
            ex.submit(_parse_dwarfdump_batch, b, dd, headers_only, xnu_headers_only)
            for b in batches
        ]
        for fut in concurrent.futures.as_completed(futs):
            bt, bdf, bc = fut.result()
            conflicts.update(bc)
            for k in bc:
                merged.pop(k, None)
            for k, lh in bt.items():
                if k in conflicts:
                    continue
                prev = merged.get(k)
                if prev is None:
                    merged[k] = lh
                    decl_files[k] = bdf[k]
                elif prev != lh:
                    conflicts.add(k)
                    merged.pop(k, None)

    return merged, decl_files, conflicts


def collect_kernel_objects(obj_dir: Path) -> list[Path]:
    """Return kernel .o / .cpo object paths from link.filelist (or rglob fallback)."""
    fl = obj_dir / "link.filelist"
    if fl.is_file():
        objs: list[Path] = []
        for raw in fl.read_text(encoding="utf-8", errors="replace").splitlines():
            s = raw.strip()
            if not s:
                continue
            p = Path(s)
            if not p.is_absolute():
                p = obj_dir / p
            if p.is_file():
                objs.append(p)
        if objs:
            return objs
    return sorted(
        p for p in obj_dir.rglob("*")
        if p.is_file() and p.suffix in (".o", ".cpo")
    )


def _find_section_in_macho(buf: bytes, segname: str, sectname: str) -> tuple[int, int] | None:
    """Return (fileoff, size) for a named section inside a 64-bit ARM64 Mach-O binary."""
    if len(buf) < 32:
        return None
    magic, _cpu, _sub, _ft, ncmds, _sizeofcmds, _fl, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64:
        return None
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(buf):
            break
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == LC_SEGMENT_64 and off + 72 <= len(buf):
            nsects = struct.unpack_from("<I", buf, off + 64)[0]
            so = off + 72
            for _s in range(nsects):
                if so + 80 > off + cmdsize:
                    break
                sn = buf[so : so + 16].split(b"\x00", 1)[0].decode("utf-8", "replace")
                gn = buf[so + 16 : so + 32].split(b"\x00", 1)[0].decode("utf-8", "replace")
                if gn == segname and sn == sectname:
                    _addr, size, foff = struct.unpack_from("<QQI", buf, so + 32)
                    return foff, size
                so += 80
        if cmdsize < 8:
            break
        off += cmdsize
    return None


def pack_kernel_abi_table(
    types_by_key: dict[str, bytes],
    *,
    max_entries: int,
) -> bytes:
    """Serialize sorted `struct nami_kernel_abi_table` bytes."""
    by_id: dict[int, bytes] = {}
    id_conflicts: set[int] = set()
    for key, lh in types_by_key.items():
        tid = type_key_to_id(key)
        prev = by_id.get(tid)
        if prev is not None and prev != lh:
            id_conflicts.add(tid)
            by_id.pop(tid, None)
        elif tid not in id_conflicts:
            by_id[tid] = lh

    entries = sorted(by_id.items(), key=lambda x: x[0])
    if len(entries) > max_entries:
        raise ValueError(
            f"kernel ABI table overflow: {len(entries)} types > capacity {max_entries} "
            f"(raise NAMI_KERNEL_ABI_MAX_ENTRIES in core/nami_kext.h)"
        )

    out = bytearray(NAMI_KERNEL_ABI_HDR_SIZE + max_entries * NAMI_KERNEL_ABI_ENTRY_SIZE)
    struct.pack_into(
        NAMI_KERNEL_ABI_HDR_FMT,
        out,
        0,
        NAMI_KERNEL_ABI_MAGIC,
        NAMI_KERNEL_ABI_VERSION,
        len(entries),
        max_entries,
        0,
        0,
    )
    pos = NAMI_KERNEL_ABI_HDR_SIZE
    for tid, lh in entries:
        struct.pack_into(NAMI_KERNEL_ABI_ENTRY_FMT, out, pos, tid, lh)
        pos += NAMI_KERNEL_ABI_ENTRY_SIZE
    return bytes(out)


def read_kernel_abi_table_from_bytes(buf: bytes) -> dict[int, bytes] | None:
    """Read embedded `__DATA_CONST,__nami_kabi` type-layout table from a Mach-O kernel buffer.

    Returns `{type_id: layout_hash16}` when stamped (`count > 0`), or `None` when absent/unstamped.
    """
    loc = _find_section_in_macho(buf, "__DATA_CONST", NAMI_KERNEL_ABI_SECTION)
    if loc is None:
        return None
    foff, fsize = loc
    if fsize < NAMI_KERNEL_ABI_HDR_SIZE or foff + fsize > len(buf):
        return None
    magic, ver, count, max_entries, _flags, _res = struct.unpack_from(NAMI_KERNEL_ABI_HDR_FMT, buf, foff)
    if magic != NAMI_KERNEL_ABI_MAGIC or ver != NAMI_KERNEL_ABI_VERSION:
        return None
    if count == 0:
        return None
    need = NAMI_KERNEL_ABI_HDR_SIZE + count * NAMI_KERNEL_ABI_ENTRY_SIZE
    if count > max_entries or need > fsize:
        raise ValueError(f"corrupt __nami_kabi header: count={count} max={max_entries} fsize={fsize}")
    table: dict[int, bytes] = {}
    pos = foff + NAMI_KERNEL_ABI_HDR_SIZE
    prev_tid = -1
    for _ in range(count):
        tid, lh = struct.unpack_from(NAMI_KERNEL_ABI_ENTRY_FMT, buf, pos)
        if tid <= prev_tid:
            raise ValueError("corrupt __nami_kabi table: type_ids are not strictly ascending")
        prev_tid = tid
        table[tid] = lh
        pos += NAMI_KERNEL_ABI_ENTRY_SIZE
    return table


def read_kernel_abi_table(kernel_path: str | os.PathLike[str]) -> dict[int, bytes] | None:
    return read_kernel_abi_table_from_bytes(Path(kernel_path).read_bytes())


def stamp_kernel_abi_table(
    kernel_path: Path,
    types_by_key: dict[str, bytes],
) -> dict:
    """Stamp sorted `NAMIKABI` table directly into `__DATA_CONST,__nami_kabi` of a Mach-O kernel."""
    buf = bytearray(kernel_path.read_bytes())
    loc = _find_section_in_macho(buf, "__DATA_CONST", NAMI_KERNEL_ABI_SECTION)
    if loc is None:
        raise ValueError(f"{kernel_path}: missing __DATA_CONST,{NAMI_KERNEL_ABI_SECTION} section")
    foff, fsize = loc
    if fsize < NAMI_KERNEL_ABI_HDR_SIZE or foff + fsize > len(buf):
        raise ValueError(f"{kernel_path}: invalid __nami_kabi section bounds")
    magic, ver, _old_count, max_entries, _flags, _res = struct.unpack_from(NAMI_KERNEL_ABI_HDR_FMT, buf, foff)
    if magic != NAMI_KERNEL_ABI_MAGIC or ver != NAMI_KERNEL_ABI_VERSION:
        raise ValueError(f"{kernel_path}: invalid __nami_kabi header magic={magic!r} ver={ver}")
    need_total = NAMI_KERNEL_ABI_HDR_SIZE + max_entries * NAMI_KERNEL_ABI_ENTRY_SIZE
    if fsize < need_total:
        raise ValueError(f"{kernel_path}: __nami_kabi size {fsize} < expected {need_total}")

    packed = pack_kernel_abi_table(types_by_key, max_entries=max_entries)
    buf[foff : foff + len(packed)] = packed
    kernel_path.write_bytes(bytes(buf))
    count = struct.unpack_from("<I", packed, 12)[0]
    return {"kernel": str(kernel_path), "types_stamped": count, "capacity": max_entries}


def compute_kext_abi_hash(
    obj_paths: list[Path],
    kernel_abi_table: dict[int, bytes],
    *,
    headers_only: bool = True,
    xnu_headers_only: bool = True,
    require_full_coverage: bool = True,
    jobs: int = 0,
) -> dict:
    """Compute a kext's `NAMI_BUILD_ID_KIND_ABI_HASH` (32B) and sorted `type_ids` against a kernel table.

    Returns dict:
      - `ok`: bool (True if `kind = 2` can be emitted safely; False => caller must fall back to `kind = 1`)
      - `abi_hash`: 32-byte digest (when `ok`)
      - `type_ids`: sorted list[int] (when `ok`)
      - `matched_types`: sorted list[str]
      - `uncovered_types`: sorted list[str] (XNU header types missing from kernel table)
      - `mismatched_types`: sorted list[str] (XNU header types whose layout differs from kernel table)
      - `conflict_types`: sorted list[str] (types with conflicting layouts inside kext TUs)
      - `reason`: str (fallback explanation when `not ok`)
    """
    kext_types, _decl_files, conflicts = extract_dwarf_types(
        obj_paths,
        headers_only=headers_only,
        xnu_headers_only=xnu_headers_only,
        jobs=jobs,
    )
    if conflicts:
        return {
            "ok": False,
            "reason": f"conflicting internal type layouts across kext TUs ({', '.join(sorted(conflicts)[:5])})",
            "matched_types": [],
            "uncovered_types": [],
            "mismatched_types": [],
            "conflict_types": sorted(conflicts),
        }

    matched: list[tuple[int, bytes, str]] = []
    uncovered: list[str] = []
    mismatched: list[str] = []
    seen_ids: set[int] = set()

    for key, k_lh in sorted(kext_types.items()):
        tid = type_key_to_id(key)
        k_entry = kernel_abi_table.get(tid)
        if k_entry is None:
            uncovered.append(key)
            continue
        if k_entry != k_lh:
            mismatched.append(key)
            continue
        if tid not in seen_ids:
            seen_ids.add(tid)
            matched.append((tid, k_lh, key))

    if mismatched:
        return {
            "ok": False,
            "reason": f"kext/kernel layout mismatch at build time for {', '.join(mismatched[:5])}",
            "matched_types": [m[2] for m in matched],
            "uncovered_types": uncovered,
            "mismatched_types": mismatched,
            "conflict_types": [],
        }

    if require_full_coverage and uncovered:
        sample = ", ".join(uncovered[:5])
        more = f" (+{len(uncovered) - 5} more)" if len(uncovered) > 5 else ""
        return {
            "ok": False,
            "reason": f"{len(uncovered)} referenced kernel header type(s) not in kernel ABI table: {sample}{more}",
            "matched_types": [m[2] for m in matched],
            "uncovered_types": uncovered,
            "mismatched_types": [],
            "conflict_types": [],
        }

    if not matched:
        return {
            "ok": False,
            "reason": "no covered kernel header types found in kext DWARF",
            "matched_types": [],
            "uncovered_types": uncovered,
            "mismatched_types": [],
            "conflict_types": [],
        }

    matched.sort(key=lambda x: x[0])
    type_ids = [m[0] for m in matched]
    digest = compute_abi_hash([(m[0], m[1]) for m in matched])
    return {
        "ok": True,
        "abi_hash": digest,
        "abi_hash_hex": digest.hex(),
        "type_ids": type_ids,
        "matched_types": [m[2] for m in matched],
        "uncovered_types": uncovered,
        "mismatched_types": [],
        "conflict_types": [],
    }


def verify_kext_abi_hash(
    expected_hash: bytes,
    type_ids: list[int],
    kernel_abi_table: dict[int, bytes] | None,
) -> tuple[bool, str]:
    """Validate a kext's `kind = 2` ABI hash against a kernel's embedded `NAMIKABI` table."""
    if len(expected_hash) != 32:
        return False, f"invalid ABI hash length {len(expected_hash)} (expected 32)"
    if not type_ids:
        return False, "empty __nami_abi_deps type list"
    if not kernel_abi_table:
        return False, "target kernel does not carry an embedded __nami_kabi ABI layout table"

    pairs: list[tuple[int, bytes]] = []
    prev = -1
    for tid in type_ids:
        if tid <= prev:
            return False, "corrupt __nami_abi_deps: type_ids are not strictly ascending"
        prev = tid
        lh = kernel_abi_table.get(tid)
        if lh is None:
            return False, f"referenced kernel type_id 0x{tid:016x} is absent from target kernel ABI table"
        pairs.append((tid, lh))

    actual = compute_abi_hash(pairs)
    if actual != expected_hash:
        return False, (
            f"ABI layout hash mismatch: kext={expected_hash.hex()[:16]}... "
            f"!= kernel={actual.hex()[:16]}... (a referenced kernel struct/class/enum layout changed)"
        )
    return True, "ok"


def main() -> int:
    ap = argparse.ArgumentParser(description="NamiOS DWARF ABI layout hashing & kernel stamping (SYS-74)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_stamp = sub.add_parser("stamp-kernel", help="Extract DWARF layouts from kernel objects and stamp __nami_kabi")
    p_stamp.add_argument("--kernel", type=Path, required=True)
    p_stamp.add_argument("--obj-dir", type=Path, required=True)
    p_stamp.add_argument("-j", "--jobs", type=int, default=0)

    p_dump = sub.add_parser("dump-objs", help="Count/inspect DWARF header types in an object directory")
    p_dump.add_argument("--obj-dir", type=Path, required=True)
    p_dump.add_argument("-j", "--jobs", type=int, default=0)

    p_inspect = sub.add_parser("inspect-kernel", help="Inspect embedded __nami_kabi table in a kernel Mach-O")
    p_inspect.add_argument("kernel", type=Path)

    args = ap.parse_args()
    if args.cmd == "dump-objs":
        import time
        t0 = time.monotonic()
        objs = collect_kernel_objects(args.obj_dir)
        types, conflicts = extract_kernel_dwarf_types(objs, jobs=args.jobs)
        dt = time.monotonic() - t0
        print(f"objects={len(objs)} header_types={len(types)} conflicts={len(conflicts)} elapsed={dt:.2f}s")
        if conflicts:
            print("sample conflicts:", sorted(conflicts)[:10])
        return 0
    if args.cmd == "stamp-kernel":
        import time
        t0 = time.monotonic()
        objs = collect_kernel_objects(args.obj_dir)
        types, conflicts = extract_kernel_dwarf_types(objs, jobs=args.jobs)
        res = stamp_kernel_abi_table(args.kernel, types)
        dt = time.monotonic() - t0
        print(
            f"nami_abi_hash: stamped {res['types_stamped']}/{res['capacity']} types "
            f"from {len(objs)} objects ({len(conflicts)} ambiguous excluded) in {dt:.2f}s -> {res['kernel']}"
        )
        return 0
    if args.cmd == "inspect-kernel":
        tbl = read_kernel_abi_table(args.kernel)
        if tbl is None:
            print(f"{args.kernel}: no stamped __nami_kabi table")
            return 1
        print(f"{args.kernel}: __nami_kabi has {len(tbl)} types")
        return 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
