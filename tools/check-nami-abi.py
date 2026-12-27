#!/usr/bin/env python3
"""
tools/check-nami-abi.py — Static ABI versioning coverage audit for NamiOS
driver registration interfaces (SYS-23).

Verifies:
  1. core/nami_abi.h defines NAMI_ABI_HEADER, NAMI_OPS_INIT, NAMI_ABI_SET,
     nami_abi_valid(), and NAMI_ABI_CHECK.
  2. core/nami_kpi.{h,c} define NAMI_KPI_ABI_VERSION and implement
     nami_kpi_abi_version().
  3. 100% of ops/registration structs in core/nami_*.h and bsd/sys/redwood_net.h
     (every `struct nami_*_ops` plus every `struct nami_*` passed by pointer to
     any `nami_*_register*` / `nami_wlan_set_info` function):
       - begin with `NAMI_ABI_HEADER;` as their very first member,
       - define a `NAMI_*_ABI_VERSION` constant in their header,
       - are validated with `NAMI_ABI_CHECK(..., <expected_ver>)` inside every
         registration function body in core/*.c.
  4. Zero hot-path inline helpers in core/nami_*.h invoke NAMI_ABI_CHECK.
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
REDWOOD_NET_H = os.path.join(REPO_ROOT, "xnu", "src", "bsd", "sys", "redwood_net.h")
DRIVER_DIRS = [
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "qcom"),
    os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "periph"),
    os.path.join(REPO_ROOT, "xnu", "src", "iokit", "Kernel", "arm", "nami"),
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
    for sym in ("NAMI_ABI_HEADER", "NAMI_OPS_INIT", "NAMI_ABI_SET", "nami_abi_valid", "NAMI_ABI_CHECK"):
        if sym not in txt:
            errors.append(f"core/nami_abi.h missing required symbol {sym}")


def check_kpi_version(errors: list[str]) -> None:
    kpi_h = os.path.join(CORE_DIR, "nami_kpi.h")
    kpi_c = os.path.join(CORE_DIR, "nami_kpi.c")
    h_txt = strip_comments(open(kpi_h, encoding="utf-8").read())
    c_txt = strip_comments(open(kpi_c, encoding="utf-8").read())
    if not re.search(r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+\d+u?\b", h_txt):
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

        # Ensure no hot-path inline helper in headers runs NAMI_ABI_CHECK.
        if os.path.basename(hpath) != "nami_abi.h":
            if "NAMI_ABI_CHECK" in clean:
                errors.append(f"{rel}: NAMI_ABI_CHECK must not appear in header/hot-path code")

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
                rf"NAMI_ABI_CHECK\s*\([^,]+,\s*[a-zA-Z_][a-zA-Z0-9_]*\s*,\s*{re.escape(ver_macro)}\s*\)"
            )
            if not check_re.search(body):
                errors.append(
                    f"{crel}: {fn_name}() must validate struct {sname} via NAMI_ABI_CHECK(..., {ver_macro})"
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Audit NamiOS ops/KPI ABI versioning coverage (SYS-23)")
    ap.add_argument("--check", action="store_true", help="exit non-zero on any violation (default)")
    ap.add_argument("--verbose", "-v", action="store_true", help="print full audited interface table")
    args = ap.parse_args()

    errors: list[str] = []
    check_abi_header(errors)
    check_kpi_version(errors)
    target_structs, reg_fns = discover_interfaces(errors)
    check_structs(target_structs, errors)
    fn_locations = check_registrations(target_structs, reg_fns, errors)
    registrant_count = check_in_tree_registrants(target_structs, errors)

    if args.verbose:
        print(f"Audited {len(target_structs)} versioned structs, {len(reg_fns)} registration functions, "
              f"{registrant_count} static in-tree registrants:")
        for fn_name, (sname, hrel) in sorted(reg_fns.items()):
            crel = fn_locations.get(fn_name, "MISSING")
            print(f"  {sname:28s}  {expected_version_macro(sname):38s}  {fn_name}() -> {crel}")

    if errors:
        print(f"NAMI ABI AUDIT FAILED ({len(errors)} error(s)):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print(
        f"NAMI ABI AUDIT PASS: {len(target_structs)}/{len(target_structs)} ops/registration structs, "
        f"{len(reg_fns)}/{len(reg_fns)} registration checks, "
        f"{registrant_count} static registrants, nami_kpi_abi_version() OK"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
