#!/usr/bin/env python3
"""Compile one or more C/C++ NamiOS driver sources into a standalone relocatable
ARM64 Mach-O `.kext` binary (`ld -arch arm64 -kext -r`), validating `NAMI_KEXT_META`
and enforcing the strict NamiOS KPI export allowlist (SYS-29).

Usage:
  python3 tools/mk-nami-kext.py -o OUT.kext [options] SRC1.c [SRC2.cpp ...]
  python3 tools/mk-nami-kext.py --export-sdk OUT_SDK_DIR
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent


def _load_linker():
    if "nami_kext_link" in sys.modules:
        return sys.modules["nami_kext_link"]
    spec = importlib.util.spec_from_file_location("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["nami_kext_link"] = mod
    spec.loader.exec_module(mod)
    return mod


def find_toolchain() -> tuple[Path, Path]:
    """Locate the NamiOS XNU clang and cctools ld64 matching tools/agent/localbuild/env.sh."""
    tc_env = os.environ.get("TC")
    if tc_env:
        tc = Path(tc_env)
    elif (Path.home() / "redfin-build" / "toolchain").is_dir():
        tc = Path.home() / "redfin-build" / "toolchain"
    else:
        tc = Path.home() / "redfin27-build" / "toolchain"

    clang = Path(os.environ.get("XNU_CLANG", str(tc / "llvm" / "bin" / "clang")))
    ld = Path(os.environ.get("XNU_LD", str(tc / "CommandLineTools" / "usr" / "bin" / "ld")))
    if not clang.is_file():
        raise FileNotFoundError(f"XNU clang not found at {clang} (run localbuild setup or set XNU_CLANG)")
    if not ld.is_file():
        raise FileNotFoundError(f"cctools ld64 not found at {ld} (set XNU_LD)")
    return clang, ld


def default_xnu_sdk() -> Path:
    return Path(os.environ.get("XNU_SDK_DIR", str(Path.home() / "redfin27-build" / "work" / "xnu-sdk")))


def include_flags_for_tree(repo_root: Path, xnu_sdk: Path | None, in_tree: bool = False) -> list[str]:
    """Build compiler -I flags targeting public Kernel.framework + nami/core (or nami-kext-sdk)."""
    flags: list[str] = []
    # Standalone exported nami-kext-sdk layout
    if xnu_sdk is not None and (xnu_sdk / "nami-kext-sdk.json").is_file():
        inc_base = xnu_sdk / "include"
        for sub in (
            "nami/core",
            "nami/qcom",
            "nami/periph",
            "pexpert",
            "Kernel.framework/PrivateHeaders",
            "Kernel.framework/Headers",
            "usr/local/include",
            "usr/include",
            "EXTERNAL_HEADERS",
        ):
            p = inc_base / sub
            if p.is_dir():
                flags += ["-I", str(p)]
        return flags

    xnu_src = repo_root / "xnu" / "src"
    for p in (
        xnu_src / "bsd" / "dev" / "nami" / "core",
        xnu_src / "bsd" / "dev" / "nami" / "qcom",
        xnu_src / "bsd" / "dev" / "nami" / "periph",
        xnu_src / "pexpert",
    ):
        if p.is_dir():
            flags += ["-I", str(p)]

    if in_tree:
        # In-tree driver builds may include <kern/startup.h> / generated config headers
        for slot_glob in (
            Path.home() / "redfin27-build" / "work" / "xnu-slot-0" / "build" / "xnu.obj" / "DEVELOPMENT_ARM64_NAMI" / "bsd" / "DEVELOPMENT",
            Path.home() / "redfin27-build" / "work" / "xnu-slot-0" / "build" / "xnu.obj" / "DEVELOPMENT_ARM64_NAMI" / "osfmk" / "DEVELOPMENT",
        ):
            if slot_glob.is_dir():
                flags += ["-I", str(slot_glob)]
        for p in (xnu_src / "bsd", xnu_src / "osfmk", xnu_src / "iokit", xnu_src / "libkern"):
            if p.is_dir():
                flags += ["-I", str(p)]

    if xnu_sdk is not None and xnu_sdk.is_dir():
        for p in (
            xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "PrivateHeaders",
            xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Headers",
            xnu_sdk / "usr" / "local" / "include",
            xnu_sdk / "usr" / "include",
        ):
            if p.is_dir():
                flags += ["-I", str(p)]

    ext = xnu_src / "EXTERNAL_HEADERS"
    if ext.is_dir():
        flags += ["-I", str(ext)]
    return flags


def export_nami_kext_sdk(dest_dir: Path, repo_root: Path = REPO_ROOT) -> dict:
    """Export an open-source, self-contained `nami-kext-sdk` directory (headers + KPI export list)."""
    nkl = _load_linker()
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    inc = dest_dir / "include"
    nami_core_dst = inc / "nami" / "core"
    nami_core_dst.mkdir(parents=True, exist_ok=True)

    # Copy NamiOS core headers (100% open-source, our own files)
    core_src = repo_root / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
    copied_headers = 0
    for h in sorted(core_src.glob("*.h")):
        shutil.copy2(h, nami_core_dst / h.name)
        copied_headers += 1

    # Copy board schema headers (open-source pexpert/arm64/nami_board*.h)
    pexp_dst = inc / "pexpert" / "arm64"
    pexp_dst.mkdir(parents=True, exist_ok=True)
    for h in sorted((repo_root / "xnu" / "src" / "pexpert" / "pexpert" / "arm64").glob("nami_board*.h")):
        shutil.copy2(h, pexp_dst / h.name)
        copied_headers += 1

    # Export KPI allowlist (open-source Apple APSL config/*.exports symbol list)
    exports = nkl.dump_kpi_export_list(repo_root / "xnu" / "src" / "config")
    (dest_dir / "kpi-exports.txt").write_text("\n".join(exports) + "\n", encoding="utf-8")

    # Copy host kext tools so community porters can build/validate kexts directly from the SDK
    tools_dst = dest_dir / "tools"
    tools_dst.mkdir(parents=True, exist_ok=True)
    for tname in ("mk-nami-kext.py", "nami-kext-link.py"):
        src = repo_root / "tools" / tname
        if src.is_file():
            shutil.copy2(src, tools_dst / tname)

    abi_ver = nkl.read_header_kpi_abi_version(repo_root)
    manifest = {
        "schema_version": 1,
        "kpi_abi_version": abi_ver,
        "headers": copied_headers,
        "kpi_exports": len(exports),
    }
    (dest_dir / "nami-kext-sdk.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def compile_kext(
    sources: list[Path],
    output: Path,
    *,
    sdk_dir: Path | None = None,
    kernel_path: Path | None = None,
    exports_dir: Path | None = None,
    include_dirs: list[Path] | None = None,
    defines: list[str] | None = None,
    extra_cflags: list[str] | None = None,
    in_tree: bool = False,
    check_meta: bool = True,
    check_kpi: bool = True,
    verbose: bool = False,
) -> dict:
    nkl = _load_linker()
    clang, ld = find_toolchain()
    if sdk_dir is None:
        sdk_dir = default_xnu_sdk()

    base_flags = [
        "-target", "arm64-apple-macos26.0",
        "-mcpu=generic",
        "-march=armv8.2-a+crypto",
        "-mkernel",
        "-nostdinc",
        "-Os",
        "-fno-common",
        "-fno-builtin",
        "-fno-stack-protector",
        "-mno-outline-atomics",
        "-fno-asynchronous-unwind-tables",
        "-mllvm", "-disable-atexit-based-global-dtor-lowering",
        "-Wno-error=incompatible-pointer-types",
        "-Wno-comment",
        "-DKERNEL=1",
        "-DKERNEL_PRIVATE=1",
        "-DPRIVATE=1",
        "-DAPPLE=1",
        "-DARM64_BOARD_CONFIG_NAMI=1",
        "-DARM64_BOARD_CONFIG_SWEET=1",
        "-DSWEET=1",
        "-DCONFIG_NAMI=1",
        "-D__arm64__=1",
        "-DARM64=1",
        "-DLP64=1",
        "-DDEVELOPMENT=1",
    ]
    if in_tree:
        base_flags += ["-DXNU_KERNEL_PRIVATE=1", "-DBSD_KERNEL_PRIVATE=1", "-DMACH_KERNEL_PRIVATE=1"]
    base_flags += include_flags_for_tree(REPO_ROOT, sdk_dir, in_tree=in_tree)
    for inc in include_dirs or []:
        base_flags += ["-I", str(inc)]
    for d in defines or []:
        base_flags += [f"-D{d}"]
    if extra_cflags:
        base_flags += list(extra_cflags)

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="nami-kext-build-") as td:
        tmp = Path(td)
        objs: list[Path] = []
        for idx, src in enumerate(sources):
            if not src.is_file():
                raise FileNotFoundError(f"source file not found: {src}")
            obj = tmp / f"obj_{idx}_{src.stem}.o"
            cmd = [str(clang)] + base_flags
            if src.suffix in (".cpp", ".cc", ".cxx", ".mm"):
                cmd += ["-std=gnu++20", "-fno-rtti", "-fno-exceptions", "-fapple-kext"]
            else:
                cmd += ["-std=gnu11"]
            cmd += ["-c", str(src), "-o", str(obj)]
            if verbose:
                print("+", " ".join(cmd))
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"clang failed for {src}:\n{r.stderr or r.stdout}")
            objs.append(obj)

        ld_cmd = [str(ld), "-arch", "arm64", "-kext", "-r", *[str(o) for o in objs], "-o", str(output)]
        if verbose:
            print("+", " ".join(ld_cmd))
        r = subprocess.run(ld_cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"ld64 -kext -r failed:\n{r.stderr or r.stdout}")

    info: dict = {"output": str(output), "size": output.stat().st_size}
    if check_meta:
        meta = nkl.read_kext_meta(output)
        info["meta"] = meta
        if check_kpi:
            allow_fn = nkl.load_kpi_allowlist(exports_dir=exports_dir)
            bad = [s for s in meta["undef_symbols"] if not allow_fn(s)]
            if bad:
                output.unlink(missing_ok=True)
                raise nkl.KextLinkError(
                    f"{output}: kext references disallowed private kernel symbol(s): {', '.join(bad)}"
                )
        if kernel_path is not None:
            # Dry-run full prelink check against base kernel
            nkl.prelink_kexts(
                kernel_path,
                [output],
                base_va=0xFFFFFE0008000000,
                exports_dir=exports_dir,
                allow_private=not check_kpi,
            )
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a standalone NamiOS ARM64 relocatable .kext")
    ap.add_argument("-o", "--output", type=Path, help="output .kext path")
    ap.add_argument("--sdk", type=Path, default=None, help="NamiOS xnu-sdk or nami-kext-sdk path")
    ap.add_argument("--kernel", type=Path, default=None, help="base kernel Mach-O for immediate KPI/ABI check")
    ap.add_argument("--exports-dir", type=Path, default=None, help="KPI export directory or kpi-exports.txt")
    ap.add_argument("-I", dest="includes", action="append", type=Path, default=[], help="extra include dir")
    ap.add_argument("-D", dest="defines", action="append", default=[], help="extra preprocessor define")
    ap.add_argument("--extra-cflag", action="append", default=[], help="extra clang flag (repeatable)")
    ap.add_argument("--in-tree", action="store_true", help="enable XNU_KERNEL_PRIVATE headers for in-tree drivers")
    ap.add_argument("--no-abi-check", action="store_true", help="skip __nami_kext_meta verification")
    ap.add_argument("--allow-private", action="store_true", help="skip KPI allowlist check (test-only)")
    ap.add_argument("--export-sdk", type=Path, default=None, help="export open-source nami-kext-sdk to DIR and exit")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("sources", nargs="*", type=Path)
    args = ap.parse_args()

    try:
        if args.export_sdk is not None:
            manifest = export_nami_kext_sdk(args.export_sdk)
            print(
                f"exported nami-kext-sdk -> {args.export_sdk} "
                f"(abi={manifest['kpi_abi_version']}, headers={manifest['headers']}, exports={manifest['kpi_exports']})"
            )
            return 0
        if not args.output or not args.sources:
            ap.error("-o/--output and at least one source file are required")
        info = compile_kext(
            args.sources,
            args.output,
            sdk_dir=args.sdk,
            kernel_path=args.kernel,
            exports_dir=args.exports_dir,
            include_dirs=args.includes,
            defines=args.defines,
            extra_cflags=args.extra_cflag,
            in_tree=args.in_tree,
            check_meta=not args.no_abi_check,
            check_kpi=not args.allow_private,
            verbose=args.verbose,
        )
        meta = info.get("meta")
        if meta:
            print(
                f"built {meta['name']}@{meta['version']} (abi={meta['kpi_abi_version']}, "
                f"{info['size']} bytes, {len(meta['undef_symbols'])} KPI imports) -> {args.output}"
            )
        else:
            print(f"built {args.output} ({info['size']} bytes)")
        return 0
    except Exception as exc:
        print(f"mk-nami-kext: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
