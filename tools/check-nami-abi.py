#!/usr/bin/env python3
"""
tools/check-nami-abi.py — Static ABI versioning coverage audit for NamiOS
driver registration interfaces (SYS-23).

Verifies:
  1. core/nami_abi.h defines NAMI_ABI_HEADER, NAMI_OPS_INIT, NAMI_ABI_SET,
     nami_abi_valid(), and NAMI_ABI_ADOPT.
  2. core/nami_kpi.{h,c} define NAMI_KPI_ABI_VERSION and implement
     nami_kpi_abi_version().
  3. 100% of ops/registration structs in core/nami_*.h and bsd/sys/redwood_net.h
     (every `struct nami_*_ops` plus every `struct nami_*` passed by pointer to
     any `nami_*_register*` / `nami_wlan_set_info` function):
       - begin with `NAMI_ABI_HEADER;` as their very first member,
       - define a `NAMI_*_ABI_VERSION` constant in their header,
       - take their table from `NAMI_ABI_ADOPT(..., <expected_ver>)` (which extends a
         shorter table, SYS-62) inside every registration function in core/*.c,
         assigned back so the caller's pointer is not what gets stored.
  4. Zero hot-path inline helpers in core/nami_*.h invoke NAMI_ABI_ADOPT.
  5. Every in-tree static ops table initializer in core/, qcom/, periph/, and
     iokit/Kernel/arm/nami/ uses NAMI_OPS_INIT(...) with the matching version
     macro and struct type.
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CORE_DIR = os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core")
CONFIG_DIR = os.path.join(REPO_ROOT, "xnu", "src", "config")
CORE_EXPORTS = os.path.join(REPO_ROOT, "tools", "nami-core.exports")
REDWOOD_NET_H = os.path.join(REPO_ROOT, "xnu", "src", "bsd", "sys", "redwood_net.h")
DEPRECATED_EXPORTS_MARKER = "# --- DEPRECATED v1 compat"
# Symbols removed in the KPI ABI v2 cutover (SYS-56): must not reappear in nami-core.exports or driver sources.
REMOVED_V1_KPI_FUNCTIONS = (
    "nami_kpi_io_map_unmappable",
    "nami_kpi_io_map_wcomb",
    "nami_kpi_clean_dcache",
    "nami_kpi_clean_dcache64",
    "nami_kpi_clean_poc_dcache",
    "nami_kpi_flush_poc_dcache",
    "nami_kpi_kernel_uuid_string",
    "sweet_smc",
    # Note: nami_kpi_kmem_alloc / nami_kpi_kmem_free were reintroduced in SYS-69 as
    # portable-safe v2 wrappers (no vm_map_t/kernel_map) replacing Unsupported kmem_alloc_external.
    "nami_kpi_vnode_size",
    "nami_kpi_vnode_setsize",
    "nami_kpi_cpu_broadcast_xcall_simple",
    "sweet_spi_attach",
    "sweet_spi_route_any",
    "sweet_spi_mask",
    "sweet_vmmu_pin_user",
    "sweet_vmmu_pin_phys",
    "sweet_vmmu_pin_surface",
    "sweet_vmmu_pa",
    "sweet_vmmu_unpin",
    "sweet_vmmu_alloc_kbuf",
    "sweet_venus_surf_acquire",
    "sweet_venus_surf_lock",
    "sweet_venus_surf_unlock",
    "sweet_venus_surf_release",
)
V1_COMPAT_FILES = (
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core", "nami_kpi.h"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core", "nami_kpi.c"),
    os.path.join(REPO_ROOT, "xnu", "src", "osfmk", "arm64", "nami_gic_spi.h"),
    os.path.join(REPO_ROOT, "xnu", "src", "osfmk", "platform", "nami", "nami_gic_spi.c"),
    os.path.join(REPO_ROOT, "xnu", "src", "iokit", "Kernel", "arm", "nami", "NamiVideoMMU.cpp"),
)
DRIVER_DIRS = [
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "qcom"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "periph"),
    os.path.join(REPO_ROOT, "xnu", "src", "iokit", "Kernel", "arm", "nami"),
]
EXTERNAL_DRIVER_DIRS = [
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "qcom"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "periph"),
    os.path.join(REPO_ROOT, "xnu", "src", "iokit", "Kernel", "arm", "nami", "qcom"),
    os.path.join(REPO_ROOT, "xnu", "src", "libkern", "crypto", "nami"),
]
EXTERNAL_DRIVER_FILES = [
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "kern", "nami_amfi.c"),
]


def strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def extract_brace_body(src: str, open_brace_idx: int) -> str | None:
    depth = 0
    for i in range(open_brace_idx, len(src)):
        ch = src[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return src[open_brace_idx + 1 : i]
    return None


def expected_version_macro(struct_name: str) -> str:
    return f"{struct_name.upper()}_ABI_VERSION"


def check_abi_header(errors: list[str]) -> None:
    abi_h = os.path.join(CORE_DIR, "nami_abi.h")
    if not os.path.isfile(abi_h):
        errors.append(f"missing {os.path.relpath(abi_h, REPO_ROOT)}")
        return
    txt = open(abi_h, encoding="utf-8").read()
    for sym in ("NAMI_ABI_HEADER", "NAMI_OPS_INIT", "NAMI_ABI_SET", "nami_abi_valid", "NAMI_ABI_ADOPT"):
        if sym not in txt:
            errors.append(f"core/nami_abi.h missing required symbol {sym}")


def check_kpi_version(errors: list[str]) -> int:
    kpi_h = os.path.join(CORE_DIR, "nami_kpi.h")
    kpi_c = os.path.join(CORE_DIR, "nami_kpi.c")
    h_txt = strip_comments(open(kpi_h, encoding="utf-8").read())
    c_txt = strip_comments(open(kpi_c, encoding="utf-8").read())
    vm = re.search(r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+(\d+)u?\b", h_txt)
    kpi_ver = int(vm.group(1)) if vm else 0
    if not vm:
        errors.append("core/nami_kpi.h missing #define NAMI_KPI_ABI_VERSION")
    if not re.search(r"\buint32_t\s+nami_kpi_abi_version\s*\(\s*void\s*\)\s*;", h_txt):
        errors.append("core/nami_kpi.h missing declaration uint32_t nami_kpi_abi_version(void)")
    m = re.search(r"\buint32_t\s+nami_kpi_abi_version\s*\(\s*void\s*\)\s*\{", c_txt)
    if not m:
        errors.append("core/nami_kpi.c missing definition of nami_kpi_abi_version(void)")
    else:
        body = extract_brace_body(c_txt, m.end() - 1) or ""
        if "return NAMI_KPI_ABI_VERSION" not in body:
            errors.append("core/nami_kpi.c nami_kpi_abi_version() does not return NAMI_KPI_ABI_VERSION")
    return kpi_ver


def discover_interfaces(errors: list[str]) -> tuple[dict[str, dict], dict[str, tuple[str, str]]]:
    """
    Return:
      structs: { struct_name: { 'header': relpath, 'body': str, 'ver_macro': str } }
      reg_fns: { fn_name: (struct_name, header_relpath) }
    """
    headers = sorted(glob.glob(os.path.join(CORE_DIR, "nami_*.h")))
    if os.path.isfile(REDWOOD_NET_H):
        headers.append(REDWOOD_NET_H)

    all_structs: dict[str, dict] = {}
    reg_fns: dict[str, tuple[str, str]] = {}

    for hpath in headers:
        rel = os.path.relpath(hpath, REPO_ROOT)
        raw = open(hpath, encoding="utf-8").read()
        clean = strip_comments(raw)

        # Ensure no hot-path inline helper in headers runs NAMI_ABI_ADOPT.
        if os.path.basename(hpath) != "nami_abi.h":
            if "NAMI_ABI_ADOPT" in clean:
                errors.append(f"{rel}: NAMI_ABI_ADOPT must not appear in header/hot-path code")

        # Collect all struct nami_* definitions in this header.
        for m in re.finditer(r"\bstruct\s+(nami_[a-z0-9_]+)\s*\{", clean):
            sname = m.group(1)
            body = extract_brace_body(clean, m.end() - 1)
            if body is not None:
                all_structs[sname] = {
                    "header": rel,
                    "header_clean": clean,
                    "body": body,
                    "ver_macro": expected_version_macro(sname),
                }

        # Collect all registration declarations taking `const struct nami_* *`.
        reg_decl_re = re.compile(
            r"\b((?:nami_[a-z0-9_]*_register(?:_[a-z0-9_]+)?|nami_wlan_set_info))\s*\(([^;)]*)\)\s*;",
            re.S,
        )
        for m in reg_decl_re.finditer(clean):
            fn_name = m.group(1)
            params = m.group(2)
            # First parameter is the ops/descriptor struct pointer (ignore auxiliary initial_info params).
            first_param = params.split(",")[0]
            sm = re.search(r"\bstruct\s+(nami_[a-z0-9_]+)\s*\*", first_param)
            if sm:
                reg_fns[fn_name] = (sm.group(1), rel)

    # Target structs: every struct ending in `_ops` plus every struct registered via reg_fns.
    target_names = {s for s in all_structs if s.endswith("_ops")}
    for sname, _ in reg_fns.values():
        target_names.add(sname)

    target_structs: dict[str, dict] = {}
    for sname in sorted(target_names):
        if sname not in all_structs:
            errors.append(f"registration references struct {sname}, but definition not found in core headers")
            continue
        target_structs[sname] = all_structs[sname]

    return target_structs, reg_fns


def check_structs(target_structs: dict[str, dict], errors: list[str]) -> None:
    for sname, info in sorted(target_structs.items()):
        rel = info["header"]
        body = info["body"].strip()
        ver_macro = info["ver_macro"]
        clean = info["header_clean"]

        if not re.match(r"^NAMI_ABI_HEADER\s*;", body):
            errors.append(f"{rel}: struct {sname} must start with `NAMI_ABI_HEADER;` as its first field")

        if not re.search(rf"#\s*define\s+{re.escape(ver_macro)}\s+\d+u?\b", clean):
            errors.append(f"{rel}: missing `#define {ver_macro}` for struct {sname}")

        if "nami_abi.h" not in clean:
            errors.append(f"{rel}: missing `#include \"nami_abi.h\"`")


def check_registrations(
    target_structs: dict[str, dict],
    reg_fns: dict[str, tuple[str, str]],
    errors: list[str],
) -> dict[str, str]:
    core_c_files = sorted(glob.glob(os.path.join(CORE_DIR, "*.c")))
    core_sources = {
        os.path.relpath(p, REPO_ROOT): strip_comments(open(p, encoding="utf-8").read())
        for p in core_c_files
    }

    fn_locations: dict[str, str] = {}
    for fn_name, (sname, hrel) in sorted(reg_fns.items()):
        ver_macro = expected_version_macro(sname)
        found = False
        fn_re = re.compile(rf"\b{re.escape(fn_name)}\s*\([^;)]*\)\s*\{{", re.S)
        for crel, csrc in core_sources.items():
            m = fn_re.search(csrc)
            if not m:
                continue
            found = True
            fn_locations[fn_name] = crel
            body = extract_brace_body(csrc, m.end() - 1) or ""
            check_re = re.compile(
                rf"\b([a-zA-Z_][a-zA-Z0-9_]*)\s*=\s*NAMI_ABI_ADOPT\s*\([^,]+,\s*\1\s*,\s*{re.escape(ver_macro)}\s*\)"
            )
            if not check_re.search(body):
                errors.append(
                    f"{crel}: {fn_name}() must take struct {sname} via `p = NAMI_ABI_ADOPT(..., p, {ver_macro})`"
                )
            break
        if not found:
            errors.append(f"{hrel}: registration function {fn_name}() has no implementation in core/*.c")

    # Also ensure every target struct has at least one registration function.
    registered_structs = {sname for sname, _ in reg_fns.values()}
    for sname in sorted(target_structs):
        if sname not in registered_structs:
            errors.append(f"{target_structs[sname]['header']}: struct {sname} has no registration function")

    return fn_locations


def check_in_tree_registrants(target_structs: dict[str, dict], errors: list[str]) -> int:
    struct_alt = "|".join(sorted(target_structs.keys()))
    init_re = re.compile(
        rf"\bstruct\s+({struct_alt})\s+([a-zA-Z_][a-zA-Z0-9_]*)\s*=\s*\{{",
        re.S,
    )
    checked = 0
    seen_files: set[str] = set()
    for base in DRIVER_DIRS:
        for root, _, files in os.walk(base):
            for fname in sorted(files):
                if not fname.endswith((".c", ".cpp")):
                    continue
                fpath = os.path.join(root, fname)
                if fpath in seen_files:
                    continue
                seen_files.add(fpath)
                rel = os.path.relpath(fpath, REPO_ROOT)
                clean = strip_comments(open(fpath, encoding="utf-8").read())
                for m in init_re.finditer(clean):
                    sname = m.group(1)
                    vname = m.group(2)
                    body = extract_brace_body(clean, m.end() - 1)
                    if body is None:
                        continue
                    checked += 1
                    ver_macro = expected_version_macro(sname)
                    pat = re.compile(
                        rf"^\s*NAMI_OPS_INIT\s*\(\s*{re.escape(ver_macro)}\s*,\s*struct\s+{re.escape(sname)}\s*\)"
                    )
                    if not pat.search(body):
                        errors.append(
                            f"{rel}: `{vname}` (struct {sname}) must initialize with "
                            f"NAMI_OPS_INIT({ver_macro}, struct {sname})"
                        )
    return checked


def parse_core_exports(errors: list[str]) -> tuple[list[str], list[str], list[str]]:
    """Split tools/nami-core.exports into (active_symbols, v1_compat_symbols, v2_deprecated_symbols)."""
    if not os.path.isfile(CORE_EXPORTS):
        errors.append("missing tools/nami-core.exports")
        return [], [], []
    active: list[str] = []
    v1_compat: list[str] = []
    v2_deprecated: list[str] = []
    section = "active"
    for raw in open(CORE_EXPORTS, encoding="utf-8").read().splitlines():
        if raw.strip().startswith(DEPRECATED_EXPORTS_MARKER):
            section = "v1_compat"
            continue
        sym = raw.split("#", 1)[0].strip()
        if not sym:
            continue
        low = sym.lower()
        if low == "[deprecated]":
            section = "v2_deprecated"
            continue
        if low == "[active]":
            section = "active"
            continue
        if section == "v1_compat":
            v1_compat.append(sym)
        elif section == "v2_deprecated":
            v2_deprecated.append(sym)
        else:
            active.append(sym)
    return active, v1_compat, v2_deprecated


def parse_deprecated_kpi_header(errors: list[str]) -> list[str]:
    """Extract C function names declared inside `#if NAMI_KPI_ABI_V1_COMPAT` in core/nami_kpi.h."""
    kpi_h = os.path.join(CORE_DIR, "nami_kpi.h")
    raw = strip_comments(open(kpi_h, encoding="utf-8").read())
    if not re.search(r"#\s*define\s+NAMI_KPI_ABI_V1_COMPAT\s+[01]\b", raw):
        errors.append("core/nami_kpi.h missing #define NAMI_KPI_ABI_V1_COMPAT")
        return []

    # Find the final `#if NAMI_KPI_ABI_V1_COMPAT` block containing deprecated declarations.
    blocks = list(re.finditer(r"#\s*if\s+NAMI_KPI_ABI_V1_COMPAT\b", raw))
    if not blocks:
        return []

    # Collect declarations from blocks that contain NAMI_KPI_DEPRECATED(...) prototypes.
    dep_fns: list[str] = []
    for m in blocks:
        # Walk lines from m.end() until matching #endif at depth 0
        depth = 1
        lines = raw[m.end() :].splitlines()
        block_lines: list[str] = []
        for ln in lines:
            st = ln.strip()
            if re.match(r"#\s*if(?:def|ndef)?\b", st):
                depth += 1
            elif re.match(r"#\s*endif\b", st):
                depth -= 1
                if depth == 0:
                    break
            block_lines.append(ln)
        block = "\n".join(block_lines)
        if "NAMI_KPI_DEPRECATED(" not in block:
            continue
        # Every declaration inside the deprecated compat block must be preceded by NAMI_KPI_DEPRECATED(...)
        for dm in re.finditer(
            r'NAMI_KPI_DEPRECATED\s*\(\s*"[^"]*"\s*\)\s*[A-Za-z_][A-Za-z0-9_\s\*]*?\b([a-zA-Z_][a-zA-Z0-9_]*)\s*\(',
            block,
            flags=re.S,
        ):
            dep_fns.append(dm.group(1))
    return sorted(set(dep_fns))


def check_v1_compat_hygiene(
    errors: list[str],
    *,
    kpi_ver: int = 2,
    kexts_dir: str | None = None,
) -> tuple[int, int, int]:
    """
    Verify:
      - active & [deprecated] tools/nami-core.exports have 0 overlap with each other or Apple config/*.exports
      - under KPI ABI v2+, zero NAMI_KPI_ABI_V1_COMPAT blocks or deprecated v1 shims remain
      - 0 in-tree driver source files call removed/deprecated v1 symbols
      - when --kexts DIR is given, 0 .kext Mach-Os import any removed v1 or [deprecated] v2 symbol (SYS-73)
    Returns (active_exports_count, v2_deprecated_exports_count, kext_checked_count).
    """
    active_exp, v1_dep_exp, v2_dep_exp = parse_core_exports(errors)
    both_exp = set(active_exp) | set(v2_dep_exp)
    dup_active_dep = sorted(set(active_exp) & set(v2_dep_exp))
    if dup_active_dep:
        errors.append(
            f"tools/nami-core.exports lists symbol(s) in both active and [deprecated]: {dup_active_dep[:8]}"
        )
    if kpi_ver >= 2:
        if v1_dep_exp:
            errors.append(
                f"tools/nami-core.exports still contains {len(v1_dep_exp)} deprecated v1 compat export(s) under KPI ABI v{kpi_ver}"
            )
        for fp in V1_COMPAT_FILES:
            if os.path.isfile(fp):
                txt = open(fp, encoding="utf-8", errors="replace").read()
                if "NAMI_KPI_ABI_V1_COMPAT" in txt:
                    errors.append(
                        f"{os.path.relpath(fp, REPO_ROOT)}: leftover NAMI_KPI_ABI_V1_COMPAT under KPI ABI v{kpi_ver}"
                    )
        removed_sym_set = {f"_{fn}" for fn in REMOVED_V1_KPI_FUNCTIONS}
        reintroduced = sorted(both_exp & removed_sym_set)
        if reintroduced:
            errors.append(
                f"tools/nami-core.exports reintroduces removed v1 symbol(s): {reintroduced}"
            )
        dep_kpi_fns = list(REMOVED_V1_KPI_FUNCTIONS)
    else:
        dep_kpi_fns = parse_deprecated_kpi_header(errors)

    # Check nami-core.exports has zero overlap with Apple's config/*.exports
    apple_syms: set[str] = set()
    for ef in sorted(glob.glob(os.path.join(CONFIG_DIR, "*.exports"))):
        if re.search(r"\.x86_64|^Unused|^Kasan|^Kcov", os.path.basename(ef)):
            continue
        for ln in open(ef, encoding="utf-8", errors="replace"):
            clean = ln.split("#", 1)[0].strip()
            for tok in clean.split(":"):
                t = tok.strip()
                if t and "*" not in t:
                    apple_syms.add(t)
    overlap = sorted(both_exp & apple_syms)
    if overlap:
        errors.append(
            f"tools/nami-core.exports overlaps Apple config/*.exports: {overlap[:8]}"
        )

    # Static source check: zero external driver sources call any deprecated v1 KPI function
    if dep_kpi_fns:
        dep_call_re = re.compile(r"\b(" + "|".join(re.escape(f) for f in dep_kpi_fns) + r")\s*\(")
        src_paths: list[str] = []
        for d in EXTERNAL_DRIVER_DIRS:
            if not os.path.isdir(d):
                continue
            for root, _, files in os.walk(d):
                for fn in sorted(files):
                    if fn.endswith((".c", ".cpp", ".h")):
                        src_paths.append(os.path.join(root, fn))
        for fp in EXTERNAL_DRIVER_FILES:
            if os.path.isfile(fp):
                src_paths.append(fp)
        for sp in src_paths:
            clean = strip_comments(open(sp, encoding="utf-8", errors="replace").read())
            hits = sorted(set(dep_call_re.findall(clean)))
            if hits:
                rel = os.path.relpath(sp, REPO_ROOT)
                errors.append(f"{rel}: calls deprecated v1 KPI symbol(s): {', '.join(hits)}")

    # Optional Mach-O check on compiled .kext directory
    kext_count = 0
    if kexts_dir:
        import importlib.util

        nkl_path = os.path.join(REPO_ROOT, "tools", "nami-kext-link.py")
        spec = importlib.util.spec_from_file_location("nami_kext_link_abi", nkl_path)
        assert spec and spec.loader
        nkl = importlib.util.module_from_spec(spec)
        sys.modules["nami_kext_link_abi"] = nkl
        spec.loader.exec_module(nkl)

        dep_sym_set = set(v1_dep_exp) | set(v2_dep_exp) | {f"_{fn}" for fn in dep_kpi_fns}
        kpaths = nkl.collect_kext_paths(kext_dirs=[os.path.expanduser(kexts_dir)])
        if not kpaths:
            errors.append(f"--kexts {kexts_dir}: no *.kext files found")
        for kp in kpaths:
            kext_count += 1
            meta = nkl.read_kext_meta(kp)
            bad = sorted(s for s in meta["undef_symbols"] if s in dep_sym_set)
            if bad:
                errors.append(
                    f"{meta['name']} ({os.path.basename(kp)}): imports deprecated symbol(s): {', '.join(bad)}"
                )

    return len(active_exp), len(v2_dep_exp), kext_count


def main() -> int:
    ap = argparse.ArgumentParser(description="Audit NamiOS ops/KPI ABI versioning coverage (SYS-23, SYS-43)")
    ap.add_argument("--check", action="store_true", help="exit non-zero on any violation (default)")
    ap.add_argument("--kexts", metavar="DIR", help="also verify 0 deprecated v1 symbol imports across *.kext in DIR")
    ap.add_argument("--verbose", "-v", action="store_true", help="print full audited interface table")
    args = ap.parse_args()

    errors: list[str] = []
    check_abi_header(errors)
    kpi_ver = check_kpi_version(errors)
    target_structs, reg_fns = discover_interfaces(errors)
    check_structs(target_structs, errors)
    fn_locations = check_registrations(target_structs, reg_fns, errors)
    registrant_count = check_in_tree_registrants(target_structs, errors)
    active_exp_n, dep_exp_n, kext_n = check_v1_compat_hygiene(errors, kpi_ver=kpi_ver, kexts_dir=args.kexts)

    if args.verbose:
        print(f"Audited {len(target_structs)} versioned structs, {len(reg_fns)} registration functions, "
              f"{registrant_count} static in-tree registrants:")
        for fn_name, (sname, hrel) in sorted(reg_fns.items()):
            crel = fn_locations.get(fn_name, "MISSING")
            print(f"  {sname:28s}  {expected_version_macro(sname):38s}  {fn_name}() -> {crel}")
        print(f"Core exports: {active_exp_n} active, {dep_exp_n} [deprecated] v2 compat")

    if errors:
        print(f"NAMI ABI AUDIT FAILED ({len(errors)} error(s)):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    kext_msg = f", {kext_n} kexts 0 deprecated imports" if kext_n else ""
    print(
        f"NAMI ABI AUDIT PASS: {len(target_structs)}/{len(target_structs)} ops/registration structs, "
        f"{len(reg_fns)}/{len(reg_fns)} registration checks, "
        f"{registrant_count} static registrants, nami_kpi_abi_version() OK"
        f"{kext_msg}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
