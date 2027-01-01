#!/usr/bin/env python3
"""Resolve and dump loaded NamiOS drop-in .kext symbols from mkpayload.log and .kext Mach-O binaries.

Usage:
  python3 tools/agent/kext_syms.py --image-dir DIR [--kexts DIR] [--include-data] --dump-nm
  python3 tools/agent/kext_syms.py --image-dir DIR [--kexts DIR] --resolve 0xfffffe0008c4c100 ...
"""
from __future__ import annotations

import argparse
import ast
import bisect
import os
import re
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

_HERE = os.path.dirname(os.path.realpath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from pf_env import get_pf

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

_README_KEXTS_RE = re.compile(r"^kexts\b.*?\bfrom\s+(\S+)", re.M)
_LOCAL_LABEL_RE = re.compile(
    r"^(?:ltmp\d+|L[A-Z0-9_.].*|l_\.str.*|l___const\..*|l_switch\.table.*|l_objc_.*)$"
)
_PAGE_ALIGN_MAX_POW = 14


def _align_up(v: int, align: int) -> int:
    return (v + align - 1) & ~(align - 1)


def _parse_int(val: int | str | None) -> int:
    if val is None:
        return 0
    if isinstance(val, int):
        return val
    return int(str(val), 0)


@dataclass(frozen=True)
class KextRange:
    """Loaded virtual address buckets for one prelinked drop-in .kext."""

    name: str
    text_va: int
    text_size: int
    ro_va: int = 0
    ro_size: int = 0
    rw_va: int = 0
    rw_size: int = 0
    version: str = ""
    kext_class: str = ""

    def bucket_for(self, addr: int) -> tuple[str, int, int] | None:
        """Return (bucket_tag, base_va, size) if addr lies within this kext."""
        if self.text_size > 0 and self.text_va <= addr < self.text_va + self.text_size:
            return ("rx", self.text_va, self.text_size)
        if self.ro_size > 0 and self.ro_va <= addr < self.ro_va + self.ro_size:
            return ("ro", self.ro_va, self.ro_size)
        if self.rw_size > 0 and self.rw_va <= addr < self.rw_va + self.rw_size:
            return ("rw", self.rw_va, self.rw_size)
        return None


@dataclass
class KextSymbolTable:
    """Merged symbol table and loaded VA ranges for prelinked NamiOS kexts."""

    ranges: list[KextRange] = field(default_factory=list)
    # Per-kext, per-bucket sorted symbols: (kext_name, bucket) -> (addrs, names, types)
    _by_bucket: dict[tuple[str, str], tuple[list[int], list[str], list[str]]] = field(default_factory=dict)
    # Flat sorted (addr, sym_type, display_name) across all kexts
    entries: list[tuple[int, str, str]] = field(default_factory=list)
    addrs: list[int] = field(default_factory=list)
    names: list[str] = field(default_factory=list)
    types: list[str] = field(default_factory=list)
    kexts_dir: str | None = None
    missing_kexts: list[str] = field(default_factory=list)

    def __bool__(self) -> bool:
        return bool(self.ranges or self.entries)

    def find_range(self, addr: int) -> tuple[KextRange, str, int] | None:
        """Find owning (KextRange, bucket, offset_in_bucket) for addr, or None."""
        for kr in self.ranges:
            hit = kr.bucket_for(addr)
            if hit is not None:
                btag, bva, _bsz = hit
                return (kr, btag, addr - bva)
        return None

    def resolve(self, addr: int, *, max_off: int = 0x100000, fmt: str = "hex") -> str | None:
        """Resolve an unslid kernel VA inside any loaded kext range, or return None.

        fmt:
          - "hex":  "QcomUSB!_ud_thread+0x14" (or "QcomUSB!_ud_thread" at +0), fallback "QcomUSB+0x120"
          - "dec":  "QcomUSB!_ud_thread + 20" (spindump style), fallback "QcomUSB + 288"
          - "name": "QcomUSB!_ud_thread" (function aggregation, irq-pc style), fallback "QcomUSB+0x120"
        """
        hit = self.find_range(addr)
        if hit is None:
            return None
        kr, btag, boff = hit
        bucket_syms = self._by_bucket.get((kr.name, btag))
        if bucket_syms is not None:
            b_addrs, b_names, _b_types = bucket_syms
            i = bisect.bisect_right(b_addrs, addr) - 1
            if i >= 0 and addr - b_addrs[i] <= max_off:
                off = addr - b_addrs[i]
                sym_name = b_names[i]
                if fmt == "dec":
                    return f"{sym_name} + {off}"
                if fmt == "name":
                    return sym_name
                return f"{sym_name}+0x{off:x}" if off else sym_name

        # Range-only fallback when .kext Mach-O is unavailable or addr precedes first symbol
        label = kr.name if btag == "rx" else f"{kr.name}:{btag}"
        if fmt == "dec":
            return f"{label} + {boff}"
        return f"{label}+0x{boff:x}" if boff else label


def find_nm(explicit: str | None = None) -> str | None:
    """Locate llvm-nm (or nm) for reading Mach-O symbol tables."""
    if explicit:
        return explicit if shutil.which(explicit) or os.path.isfile(explicit) else None
    for name in ("llvm-nm", "nm"):
        found = shutil.which(name)
        if found:
            return found
    home = os.path.expanduser("~")
    for cand in (
        os.path.join(home, ".local/share/swiftly/bin/llvm-nm"),
        os.path.join(home, "redfin27-build/toolchain/bin/llvm-nm"),
        os.path.join(home, "redfin-build/toolchain/bin/llvm-nm"),
    ):
        if os.path.isfile(cand):
            return cand
    return None


def find_booted_image_dir(pf: str | None = None) -> str | None:
    """Return the active boot image directory under $PF, or None."""
    pf_dir = pf or get_pf()
    lb = ""
    try:
        import phonelog

        lb = phonelog.running_image() or ""
    except Exception:
        lb = ""
    if not lb:
        try:
            lb = Path(pf_dir, "agent", "last-boot.txt").read_text(encoding="utf-8", errors="replace").strip()
        except OSError:
            lb = ""
    if not lb:
        return None
    cand = os.path.join(pf_dir, lb)
    return cand if os.path.isdir(cand) else None


def parse_mkpayload_log(path: str | os.PathLike[str]) -> list[KextRange]:
    """Parse loaded kext VA ranges from mkpayload.py's `kexts: {...}` log line."""
    p = Path(path)
    if not p.is_file():
        return []
    text = p.read_text(encoding="utf-8", errors="replace")
    payload: dict | None = None
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("kexts:"):
            raw = s[len("kexts:"):].strip()
            try:
                parsed = ast.literal_eval(raw)
            except (SyntaxError, ValueError):
                continue
            if isinstance(parsed, dict) and isinstance(parsed.get("kexts"), list):
                payload = parsed
    if payload is None:
        return []

    out: list[KextRange] = []
    for entry in payload["kexts"]:
        if not isinstance(entry, dict) or not entry.get("name"):
            continue
        tx = entry.get("text_rx") or (0, 0)
        ro = entry.get("data_const_ro") or (0, 0)
        rw = entry.get("data_rw") or (0, 0)
        out.append(
            KextRange(
                name=str(entry["name"]),
                text_va=_parse_int(tx[0]),
                text_size=_parse_int(tx[1]),
                ro_va=_parse_int(ro[0]),
                ro_size=_parse_int(ro[1]),
                rw_va=_parse_int(rw[0]),
                rw_size=_parse_int(rw[1]),
                version=str(entry.get("version", "")),
                kext_class=str(entry.get("class", "")),
            )
        )
    out.sort(key=lambda r: r.text_va)
    return out


def find_kexts_dir(
    image_dir: str | os.PathLike[str] | None = None,
    kexts_dir: str | os.PathLike[str] | None = None,
    *,
    env: dict[str, str] | None = None,
) -> str | None:
    """Locate the directory holding built `.kext` Mach-O files for an image."""
    env_map = os.environ if env is None else env
    candidates: list[str] = []
    if kexts_dir:
        candidates.append(os.path.expanduser(str(kexts_dir)))
    if image_dir:
        readme = Path(image_dir) / "README.txt"
        if readme.is_file():
            m = _README_KEXTS_RE.search(readme.read_text(encoding="utf-8", errors="replace"))
            if m:
                candidates.append(os.path.expanduser(m.group(1)))
    env_dir = env_map.get("NAMI_KEXTS_DIR")
    if env_dir:
        candidates.append(os.path.expanduser(env_dir))
    if image_dir:
        candidates.append(str(image_dir))

    for cand in candidates:
        if cand and os.path.isdir(cand):
            if any(fn.endswith(".kext") for fn in os.listdir(cand)):
                return cand
    return None


def _classify_macho_section(segname: str, sectname: str, flags: int) -> str | None:
    """Mirror tools/nami-kext-link.py section-to-bucket classification."""
    if segname == "__DWARF" or sectname in ("__compact_unwind", "__eh_frame", "__eh_frame_hdr"):
        return None
    if segname == "__TEXT":
        if sectname == "__text" or (flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)):
            return "rx"
        return "ro"
    if segname == "__DATA_CONST":
        return "ro"
    if segname in ("__DATA", "__BOOTDATA", "__HIB"):
        return "rw"
    return "ro"


def _macho_data_symbols(kext_path: Path, kr: KextRange) -> list[tuple[int, str, str]]:
    """Extract exact runtime-VA data/rodata symbols from a 64-bit Mach-O MH_OBJECT .kext.

    Mirrors tools/nami-kext-link.py's per-bucket section packing so wait-channel
    addresses in __DATA / __DATA_CONST / __bss / __common resolve cleanly in wake-top.sh.
    """
    try:
        data = kext_path.read_bytes()
    except OSError:
        return []
    if len(data) < 32:
        return []
    magic, _cpu, _sub, _ft, ncmds, _scmds, _flags, _res = struct.unpack_from("<IIIIIIII", data, 0)
    if magic != MH_MAGIC_64:
        return []

    sections: list[tuple[str, str, int, int, int, int]] = []  # (seg, sect, addr, size, align, flags)
    symoff = nsyms = stroff = strsize = 0
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            break
        if cmd == LC_SEGMENT_64 and cmdsize >= 72:
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            soff = off + 72
            for _s in range(nsects):
                if soff + 80 > off + cmdsize:
                    break
                raw_sect, raw_seg, saddr, ssize, _foff, salign, _reloff, _nrel, sflags = struct.unpack_from(
                    "<16s16sQQIIIII", data, soff
                )
                sect = raw_sect.split(b"\0", 1)[0].decode("ascii", errors="replace")
                seg = raw_seg.split(b"\0", 1)[0].decode("ascii", errors="replace")
                sections.append((seg, sect, saddr, ssize, salign, sflags))
                soff += 80
        elif cmd == LC_SYMTAB and cmdsize >= 24:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", data, off + 8)
        off += cmdsize

    if not sections or not nsyms or symoff + nsyms * 16 > len(data):
        return []

    # Reconstruct bucket offsets identically to nami-kext-link.py._prepare_layout
    bucket_cur = {"rx": 0, "ro": 0, "rw": 0}
    bucket_base = {"rx": kr.text_va, "ro": kr.ro_va, "rw": kr.rw_va}
    sec_map: list[tuple[str | None, int, int]] = []  # (bucket, new_va, orig_addr)
    for seg, sect, saddr, ssize, salign, sflags in sections:
        b = _classify_macho_section(seg, sect, sflags)
        if b is None or bucket_base[b] == 0:
            sec_map.append((None, 0, saddr))
            continue
        al = 1 << min(salign, _PAGE_ALIGN_MAX_POW)
        cur = _align_up(bucket_cur[b], al)
        sec_map.append((b, bucket_base[b] + cur, saddr))
        bucket_cur[b] = cur + ssize

    # Parse nlist_64 symbols (common symbols follow rw sections in symbol-table order)
    strtab = data[stroff : stroff + strsize]
    out: list[tuple[int, str, str]] = []
    rw_cur = bucket_cur["rw"]
    for i in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
        if n_type & 0xE0:  # N_STAB debug entry
            continue
        kind = n_type & 0x0E
        is_ext = bool(n_type & 0x01)
        if n_strx >= len(strtab):
            continue
        end = strtab.find(b"\0", n_strx)
        name = strtab[n_strx : (end if end >= 0 else len(strtab))].decode("utf-8", errors="replace")
        if not name or _LOCAL_LABEL_RE.match(name):
            continue
        if kind == 0x00 and is_ext and n_value > 0:
            # Tentative / common symbol placed after rw_secs
            if kr.rw_va:
                al_pow = (n_desc >> 8) & 0xF
                al = 1 << min(al_pow if al_pow else 3, _PAGE_ALIGN_MAX_POW)
                rw_cur = _align_up(rw_cur, al)
                out.append((kr.rw_va + rw_cur, "C", name))
                rw_cur += n_value
            continue
        if kind != 0x0E or n_sect == 0 or n_sect > len(sec_map):
            continue
        b, new_va, orig_addr = sec_map[n_sect - 1]
        if b in ("ro", "rw"):
            sym_va = new_va + (n_value - orig_addr)
            if b == "ro":
                typ = "S" if is_ext else "s"
            else:
                typ = "D" if is_ext else "d"
            out.append((sym_va, typ, name))
    return out


def _read_kext_text_symbols_nm(
    kext_path: Path,
    text_va: int,
    nm: str,
) -> list[tuple[int, str, str]]:
    """Run `llvm-nm -n --defined-only` on a `.kext` and rebase __TEXT,__text symbols to `text_va`."""
    r = subprocess.run([nm, "-n", "--defined-only", str(kext_path)], capture_output=True, text=True)
    if r.returncode != 0:
        return []
    # Deduplicate same-address entries, preferring global ('T') over local ('t')
    by_addr: dict[int, tuple[str, str]] = {}
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        addr_s, typ, name = parts[0], parts[1], parts[2]
        if typ not in ("t", "T"):
            continue
        if _LOCAL_LABEL_RE.match(name):
            continue
        try:
            off = int(addr_s, 16)
        except ValueError:
            continue
        va = text_va + off
        prev = by_addr.get(va)
        if prev is None or (prev[0] == "t" and typ == "T"):
            by_addr[va] = (typ, name)
    return [(va, typ, name) for va, (typ, name) in sorted(by_addr.items())]


def load_kext_symbols(
    *,
    image_dir: str | os.PathLike[str] | None = None,
    mkpayload_log: str | os.PathLike[str] | None = None,
    kexts_dir: str | os.PathLike[str] | None = None,
    nm: str | None = None,
    include_data: bool = False,
) -> KextSymbolTable:
    """Load loaded kext ranges and symbols for a boot image directory or mkpayload.log."""
    log_path: Path | None = None
    if mkpayload_log is not None:
        log_path = Path(mkpayload_log)
    elif image_dir is not None:
        log_path = Path(image_dir) / "mkpayload.log"

    if log_path is None or not log_path.is_file():
        return KextSymbolTable()

    ranges = parse_mkpayload_log(log_path)
    if not ranges:
        return KextSymbolTable()

    resolved_kdir = find_kexts_dir(image_dir=image_dir, kexts_dir=kexts_dir)
    nm_bin = find_nm(nm)

    by_bucket: dict[tuple[str, str], tuple[list[int], list[str], list[str]]] = {}
    all_entries: list[tuple[int, str, str]] = []
    missing: list[str] = []

    for kr in ranges:
        kfile = Path(resolved_kdir) / f"{kr.name}.kext" if resolved_kdir else None
        if kfile is None or not kfile.is_file():
            missing.append(kr.name)
            continue

        # 1. Text symbols via llvm-nm -n --defined-only
        if nm_bin and kr.text_va and kr.text_size:
            text_syms = _read_kext_text_symbols_nm(kfile, kr.text_va, nm_bin)
            if text_syms:
                b_addrs: list[int] = []
                b_names: list[str] = []
                b_types: list[str] = []
                for va, typ, raw_name in text_syms:
                    disp = f"{kr.name}!{raw_name}"
                    b_addrs.append(va)
                    b_names.append(disp)
                    b_types.append(typ)
                    all_entries.append((va, typ, disp))
                by_bucket[(kr.name, "rx")] = (b_addrs, b_names, b_types)

        # 2. Optional data/rodata symbols (for wake-top.sh wait channels)
        if include_data:
            dsyms = _macho_data_symbols(kfile, kr)
            for btag, bva, bsz in (("ro", kr.ro_va, kr.ro_size), ("rw", kr.rw_va, kr.rw_size)):
                if not bva or not bsz:
                    continue
                dedup: dict[int, tuple[str, str]] = {}
                for va, typ, raw_name in dsyms:
                    if bva <= va < bva + bsz:
                        prev = dedup.get(va)
                        if prev is None or (prev[0].islower() and typ.isupper()):
                            dedup[va] = (typ, raw_name)
                if dedup:
                    items = sorted(dedup.items())
                    b_addrs = [va for va, _ in items]
                    b_names = [f"{kr.name}!{nm_}" for _, (_, nm_) in items]
                    b_types = [tp for _, (tp, _) in items]
                    by_bucket[(kr.name, btag)] = (b_addrs, b_names, b_types)
                    for va, (tp, nm_) in items:
                        all_entries.append((va, tp, f"{kr.name}!{nm_}"))

    all_entries.sort(key=lambda e: e[0])
    return KextSymbolTable(
        ranges=ranges,
        _by_bucket=by_bucket,
        entries=all_entries,
        addrs=[e[0] for e in all_entries],
        types=[e[1] for e in all_entries],
        names=[e[2] for e in all_entries],
        kexts_dir=resolved_kdir,
        missing_kexts=missing,
    )


def resolve_addr(
    table: KextSymbolTable | None,
    addr: int,
    *,
    max_off: int = 0x100000,
    fmt: str = "hex",
) -> str | None:
    """Resolve an unslid kernel VA against a loaded KextSymbolTable, or return None."""
    if not table:
        return None
    return table.resolve(addr, max_off=max_off, fmt=fmt)


def dump_nm_lines(table: KextSymbolTable, *, include_range_fallbacks: bool = True) -> list[str]:
    """Emit `llvm-nm -n`-formatted lines (`<hex16> <type> <name>`) for shell tools like wake-top.sh.

    For kexts without a `.kext` binary on disk (or with no symbol at offset 0), emits a
    synthetic bucket-base entry (`<KextName>` / `<KextName>:rw`) so downstream `bisect`
    tools automatically print `<KextName>+0x<off>` instead of raw hex.
    """
    rows: list[tuple[int, str, str]] = list(table.entries)
    if include_range_fallbacks:
        have_addr = {va for va, _, _ in rows}
        for kr in table.ranges:
            if kr.text_va and kr.text_size and kr.text_va not in have_addr:
                rows.append((kr.text_va, "t", kr.name))
                have_addr.add(kr.text_va)
            if kr.ro_va and kr.ro_size and kr.ro_va not in have_addr:
                rows.append((kr.ro_va, "s", f"{kr.name}:ro"))
                have_addr.add(kr.ro_va)
            if kr.rw_va and kr.rw_size and kr.rw_va not in have_addr:
                rows.append((kr.rw_va, "d", f"{kr.name}:rw"))
                have_addr.add(kr.rw_va)
    rows.sort(key=lambda r: r[0])
    return [f"{va:016x} {typ} {name}" for va, typ, name in rows]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image-dir", help="boot image directory containing mkpayload.log and README.txt")
    ap.add_argument("--mkpayload-log", help="explicit path to mkpayload.log (overrides --image-dir)")
    ap.add_argument("--kexts", help="directory containing .kext Mach-O files (overrides README.txt / $NAMI_KEXTS_DIR)")
    ap.add_argument("--nm", help="path to llvm-nm / nm binary")
    ap.add_argument("--include-data", action="store_true", help="also emit __DATA/__DATA_CONST/__bss kext symbols")
    ap.add_argument("--dump-nm", action="store_true", help="print merged kext symbols in llvm-nm -n format")
    ap.add_argument("--resolve", nargs="+", metavar="ADDR", help="resolve one or more hex kernel VAs")
    ap.add_argument("--fmt", choices=("hex", "dec", "name"), default="hex", help="format for --resolve output")
    a = ap.parse_args(argv)

    img_dir = a.image_dir
    if not img_dir and not a.mkpayload_log:
        img_dir = find_booted_image_dir()

    table = load_kext_symbols(
        image_dir=img_dir,
        mkpayload_log=a.mkpayload_log,
        kexts_dir=a.kexts,
        nm=a.nm,
        include_data=a.include_data,
    )

    if a.dump_nm:
        for line in dump_nm_lines(table):
            print(line)
        return 0

    if a.resolve:
        for raw in a.resolve:
            addr = int(raw, 0)
            res = resolve_addr(table, addr, fmt=a.fmt)
            print(f"0x{addr:x} -> {res or 'unresolved'}")
        return 0

    print(
        f"loaded {len(table.ranges)} kext ranges, {len(table.entries)} symbols "
        f"(kexts_dir={table.kexts_dir or 'none'}, missing={len(table.missing_kexts)})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
