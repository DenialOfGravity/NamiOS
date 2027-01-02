#!/usr/bin/env python3
"""Compile one or more C/C++ NamiOS driver sources into a standalone relocatable
ARM64 Mach-O `.kext` binary (`ld -arch arm64 -kext -r`), validating `NAMI_KEXT_META`
and enforcing the strict NamiOS KPI export allowlist (SYS-29).

Usage:
  python3 tools/mk-nami-kext.py -o OUT.kext [options] SRC1.c [SRC2.cpp ...]
  python3 tools/mk-nami-kext.py --kext-toml path/to/kext.toml [-o OUT.kext] [options]
  python3 tools/mk-nami-kext.py --export-sdk OUT_SDK_DIR
"""
from __future__ import annotations

import argparse
import concurrent.futures
import importlib.util
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import tomllib
import uuid
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
VALID_KEXT_CLASSES = ("portable", "build-bound")
VALID_BUILD_ID_KINDS = ("auto", "abi-hash", "uuid")


def _load_module(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_linker():
    return _load_module("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")


def _load_kext_version():
    return _load_module("kext_version", TOOLS_DIR / "kext_version.py")


def _load_abi_hash():
    p = TOOLS_DIR / "nami_abi_hash.py"
    if not p.is_file():
        return None
    return _load_module("nami_abi_hash", p)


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


def is_nami_kext_sdk(sdk_dir: Path | None) -> bool:
    return sdk_dir is not None and (sdk_dir / "nami-kext-sdk.json").is_file()


def default_xnu_sdk() -> Path:
    if "XNU_SDK_DIR" not in os.environ and is_nami_kext_sdk(REPO_ROOT):
        return REPO_ROOT  # these tools run from an unpacked nami-kext-sdk
    return Path(os.environ.get("XNU_SDK_DIR", str(Path.home() / "redfin27-build" / "work" / "xnu-sdk")))


def default_xnu_build_dir() -> Path | None:
    env_dir = os.environ.get("NAMI_XNU_BUILD_DIR")
    if env_dir and Path(env_dir).is_dir():
        return Path(env_dir)
    for name in ("xnu-nodrivers", "xnu-nodrivers-slot-1"):
        cand = Path.home() / "redfin27-build" / "work" / name
        if (cand / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            return cand
    return None


def include_flags_for_tree(
    repo_root: Path,
    xnu_sdk: Path | None,
    in_tree: bool = False,
    xnu_build_dir: Path | None = None,
    *,
    kext_class: str = "portable",
    portable_pexpert_dir: Path | None = None,
) -> list[str]:
    """Build compiler -I flags targeting public Kernel.framework + nami/core (or in-tree EXPORT_HDRS)."""
    flags: list[str] = []
    use_private = kext_class == "build-bound"

    # Standalone exported nami-kext-sdk layout
    if is_nami_kext_sdk(xnu_sdk):
        inc_base = xnu_sdk / "include"
        if not (inc_base / "Kernel.framework").is_dir():
            raise FileNotFoundError(f"{xnu_sdk} has no XNU headers (exported before SYS-48): use a newer nami-kext-sdk")
        subs = (
            (
                "nami/core",
                "nami/iokit",
                "nami/qcom",
                "nami/periph",
                "pexpert",
                "Kernel.framework/PrivateHeaders",
                "Kernel.framework/Headers",
                "usr/local/include",
                "usr/include",
                "EXTERNAL_HEADERS",
            )
            if use_private
            else (
                "nami/core",
                "nami/qcom",
                "pexpert",
                "Kernel.framework/Headers",
                "EXTERNAL_HEADERS",
            )
        )
        for sub in subs:
            p = inc_base / sub
            if p.is_dir():
                flags += ["-I", str(p)]
        return flags

    xnu_src = repo_root / "xnu" / "src"
    if not use_private:
        # Portable class: NamiOS core/ headers + public Kernel.framework/Headers + board schema only.
        for p in (
            xnu_src / "bsd" / "dev" / "nami" / "core",
            portable_pexpert_dir,
        ):
            if p is not None and p.is_dir():
                flags += ["-I", str(p)]
        if xnu_sdk is not None and xnu_sdk.is_dir():
            pub_hdrs = xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Headers"
            if pub_hdrs.is_dir():
                flags += ["-I", str(pub_hdrs)]
        for p in (
            xnu_src / "EXTERNAL_HEADERS",
            repo_root / "tools" / "kext-sdk",
        ):
            if p.is_dir():
                flags += ["-I", str(p)]
        return flags

    for p in (
        xnu_src / "bsd" / "dev" / "nami" / "core",
        xnu_src / "bsd" / "dev" / "nami" / "qcom",
        xnu_src / "bsd" / "dev" / "nami" / "periph",
        xnu_src / "iokit" / "Kernel" / "arm" / "nami",
        xnu_src / "iokit" / "Kernel" / "arm" / "nami" / "qcom",
        xnu_src / "iokit" / "Kernel" / "arm" / "hid",
    ):
        if p.is_dir():
            flags += ["-I", str(p)]

    if in_tree:
        bdir = xnu_build_dir or default_xnu_build_dir()
        if bdir is not None and (bdir / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            exphdrs = bdir / "build" / "xnu.obj" / "EXPORT_HDRS"
            for comp in ("bsd", "osfmk", "libkern", "iokit", "pexpert", "libsa", "security", "san"):
                p = exphdrs / comp
                if p.is_dir():
                    flags += ["-I", str(p)]
            ext = xnu_src / "EXTERNAL_HEADERS"
            if ext.is_dir():
                flags += ["-I", str(ext)]
            for extra in (
                bdir / "dst" / "usr" / "local" / "include" / "kernel",
                bdir / "fake-kdk" / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A" / "PrivateHeaders",
            ):
                if extra.is_dir():
                    flags += ["-I", str(extra)]
            return flags
        # Fallback if EXPORT_HDRS is absent
        for p in (xnu_src / "bsd", xnu_src / "osfmk", xnu_src / "iokit", xnu_src / "libkern", xnu_src / "pexpert"):
            if p.is_dir():
                flags += ["-I", str(p)]

    if (xnu_src / "pexpert").is_dir():
        flags += ["-I", str(xnu_src / "pexpert")]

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


# Apple's corecrypto licence forbids passing its files on, so no header under it may enter the SDK.
NO_REDISTRIBUTION = b"Internal Use License"
# Refused by name in every release (installer/oss_pack.py PROPRIETARY_DENY_RE); no driver needs them.
SKIPPED_HEADERS = ("fairplay",)


def _copy_header_file(src_h: Path, dst_h: Path, rules: dict) -> int:
    data = src_h.read_bytes()
    if src_h.name.startswith(SKIPPED_HEADERS) or NO_REDISTRIBUTION in data:
        return 0
    dst_h.parent.mkdir(parents=True, exist_ok=True)
    text = rules["personal-email"].sub("address removed", data.decode("latin-1"))
    dst_h.write_bytes(text.encode("latin-1"))
    return 1


def _copy_headers(src_dir: Path, dst_dir: Path, *, recurse: bool) -> int:
    """Copy the redistributable headers of src_dir (symlinks as files) and return how many.

    Private e-mail addresses (net/bpf.h credits people by theirs) are taken out: the release audit refuses them.
    """
    rules = dict(_load_module("nami_secret_scan", TOOLS_DIR / "agent" / "secret-scan.py").TEXT_RULES)
    n = 0
    for h in sorted(src_dir.rglob("*.h") if recurse else src_dir.glob("*.h")):
        n += _copy_header_file(h, dst_dir / h.relative_to(src_dir), rules)
    return n


def export_nami_kext_sdk(dest_dir: Path, repo_root: Path = REPO_ROOT, xnu_sdk: Path | None = None) -> dict:
    """Export a self-contained, redistributable `nami-kext-sdk` directory.

    It holds NamiOS's and XNU's kernel headers, the KPI export list, the kext tools and the licences. XNU's headers are
    the ones a kernel build installs (`xnu_sdk`, default `default_xnu_sdk()`), so one must have run. Only
    Kernel.framework is taken from there: usr/include also holds files of Apple's proprietary macOS SDK.
    """
    nkl = _load_linker()
    xnu_sdk = xnu_sdk or default_xnu_sdk()
    kfw = xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A"
    for need in (kfw / "PrivateHeaders", kfw / "Headers"):
        if not any(need.glob("*/*.h")):
            raise FileNotFoundError(
                f"XNU's kernel headers are not in {need}: build a kernel once (tools/agent/localbuild/build.sh xnu) "
                "or set XNU_SDK_DIR"
            )
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    inc = dest_dir / "include"
    xnu_src = repo_root / "xnu" / "src"

    # NamiOS core headers, platform interface headers (SYS-64), general IOKit headers (SYS-55), and board schema
    rules = dict(_load_module("nami_secret_scan", TOOLS_DIR / "agent" / "secret-scan.py").TEXT_RULES)
    nami_headers = _copy_headers(xnu_src / "bsd" / "dev" / "nami" / "core", inc / "nami" / "core", recurse=False)
    qcom_src = xnu_src / "bsd" / "dev" / "nami" / "qcom"
    qcom_dst = inc / "nami" / "qcom"
    qcom_export_headers = [
        "nami_qcom_soc.h",
        "nami_qcom_ipc.h",
        "nami_qcom_scm.h",
        "nami_spmi.h",
        "nami_tlmm.h",
        "nami_geni.h",
        "nami_bb.h",
        "nami_ssr.h",
        "nami_qcom_alpha_pll.h",
    ]
    for h in sorted(qcom_src.glob("*_profile.h")):
        if h.name not in qcom_export_headers:
            qcom_export_headers.append(h.name)
    for qh in qcom_export_headers:
        src_h = qcom_src / qh
        if src_h.is_file():
            nami_headers += _copy_header_file(src_h, qcom_dst / qh, rules)
    iokit_dst = inc / "nami" / "iokit"
    for src_h in (
        xnu_src / "iokit" / "Kernel" / "arm" / "nami" / "NamiSurface.h",
        xnu_src / "iokit" / "Kernel" / "arm" / "nami" / "NamiTrace.h",
        xnu_src / "iokit" / "Kernel" / "arm" / "hid" / "SweetMotion.h",
    ):
        if src_h.is_file():
            nami_headers += _copy_header_file(src_h, iokit_dst / src_h.name, rules)
    pexp_dst = inc / "pexpert" / "pexpert" / "arm64"
    pexp_dst.mkdir(parents=True)
    for h in sorted((xnu_src / "pexpert" / "pexpert" / "arm64").glob("nami_board*.h")):
        shutil.copyfile(h, pexp_dst / h.name)
        nami_headers += 1

    # XNU's own headers (APSL-2.0, some BSD and MIT) and our TargetConditionals.h
    xnu_headers = 0
    for sub in ("PrivateHeaders", "Headers"):
        xnu_headers += _copy_headers(kfw / sub, inc / "Kernel.framework" / sub, recurse=True)
    xnu_headers += _copy_headers(xnu_src / "EXTERNAL_HEADERS", inc / "EXTERNAL_HEADERS", recurse=False)
    sdk_files = repo_root / "tools" / "kext-sdk"
    shutil.copyfile(sdk_files / "TargetConditionals.h", inc / "EXTERNAL_HEADERS" / "TargetConditionals.h")
    nami_headers += 1

    # Export closed portable KPI allowlist (public Apple exports + tools/nami-core.exports)
    exports = nkl.dump_kpi_export_list(xnu_src / "config", portable=True)
    (dest_dir / "kpi-exports.txt").write_text("\n".join(exports) + "\n", encoding="utf-8")

    # Host kext tools, so that kexts can be built, checked, and versioned with the SDK alone
    tools_dst = dest_dir / "tools"
    tools_dst.mkdir()
    for tname in ("mk-nami-kext.py", "nami-kext-link.py", "nami_links.py", "kext_version.py", "nami_abi_hash.py"):
        shutil.copy2(repo_root / "tools" / tname, tools_dst / tname)

    shutil.copyfile(sdk_files / "README.md", dest_dir / "README.md")
    for rel in ("LICENSE", "xnu/src/APPLE_LICENSE"):
        lic = dest_dir / "licenses" / rel
        lic.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(repo_root / rel, lic)

    manifest = {
        "schema_version": 1,
        "kpi_abi_version": nkl.read_header_kpi_abi_version(repo_root),
        "default_class": "portable",
        "headers": nami_headers + xnu_headers,
        "xnu_headers": xnu_headers,
        "kpi_exports": len(exports),
    }
    (dest_dir / "nami-kext-sdk.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def load_kext_toml(
    toml_path: Path,
    *,
    sdk_dir: Path | None = None,
    repo_root: Path = REPO_ROOT,
) -> dict:
    """Parse and validate a `kext.toml` manifest for standalone or in-tree building."""
    kv = _load_kext_version()
    nkl = _load_linker()
    mf = toml_path.expanduser().resolve()
    if not mf.is_file():
        raise FileNotFoundError(f"kext.toml not found: {mf}")

    cfg = tomllib.loads(mf.read_text(encoding="utf-8"))
    kd = cfg.get("kext") if isinstance(cfg.get("kext"), dict) else cfg
    if not isinstance(kd, dict):
        raise RuntimeError(f"{mf}: invalid kext.toml structure")

    name = kd.get("name", "")
    if not isinstance(name, str) or not name.strip():
        raise RuntimeError(f"{mf}: missing valid 'name'")

    version = kd.get("version")
    if not isinstance(version, str) or not version.strip():
        raise RuntimeError(f"{mf}: kext '{name}' missing valid string 'version'")

    effective_sdk = sdk_dir if sdk_dir is not None else default_xnu_sdk()
    if is_nami_kext_sdk(effective_sdk):
        expected_abi = kv.read_expected_kpi_abi(effective_sdk, default=nkl.NAMI_KPI_ABI_VERSION_DEFAULT)
    else:
        expected_abi = kv.read_expected_kpi_abi(repo_root, default=nkl.read_header_kpi_abi_version(repo_root))

    raw_abi = kd.get("kpi_abi_version")
    if raw_abi is None:
        raise RuntimeError(f"{mf}: kext '{name}' missing required 'kpi_abi_version'")
    kv.validate_kext_version(
        version,
        kpi_abi_version=raw_abi,
        expected_kpi_abi=expected_abi,
        name=name,
        manifest_path=mf,
    )

    sources_raw = kd.get("sources", [])
    if not isinstance(sources_raw, list) or not sources_raw:
        raise RuntimeError(f"{mf}: kext '{name}' defines no sources")

    def _resolve_rel(raw: str, *, expect_dir: bool = False) -> Path:
        p = Path(raw)
        if p.is_absolute():
            return p
        cand = mf.parent / p
        if cand.is_dir() if expect_dir else cand.is_file():
            return cand
        if not is_nami_kext_sdk(effective_sdk):
            repo_cand = repo_root / p
            if repo_cand.is_dir() if expect_dir else repo_cand.is_file():
                return repo_cand
        return cand

    sources: list[Path] = []
    for raw in sources_raw:
        if not isinstance(raw, str) or not raw.strip():
            raise RuntimeError(f"{mf}: kext '{name}' has empty source entry")
        rp = _resolve_rel(raw, expect_dir=False)
        if not rp.is_file():
            raise FileNotFoundError(f"{mf}: kext '{name}' source not found: {raw} (resolved: {rp})")
        sources.append(rp)

    include_dirs: list[Path] = []
    for raw in kd.get("include_dirs", []):
        if not isinstance(raw, str) or not raw.strip():
            raise RuntimeError(f"{mf}: kext '{name}' has empty include_dirs entry")
        rp = _resolve_rel(raw, expect_dir=True)
        if not rp.is_dir():
            raise FileNotFoundError(f"{mf}: kext '{name}' include_dir not found: {raw} (resolved: {rp})")
        include_dirs.append(rp)

    extra_cflags = kd.get("extra_cflags", [])
    if not isinstance(extra_cflags, list) or not all(isinstance(x, str) for x in extra_cflags):
        raise RuntimeError(f"{mf}: kext '{name}' has invalid 'extra_cflags'")

    in_tree_flag = bool(kd.get("in_tree", False))
    if is_nami_kext_sdk(effective_sdk):
        in_tree_flag = False

    raw_class = kd.get("class")
    if raw_class is None:
        kext_class = "portable"
    else:
        if not isinstance(raw_class, str) or raw_class not in VALID_KEXT_CLASSES:
            raise RuntimeError(
                f"{mf}: kext '{name}' has invalid 'class': {raw_class!r} "
                f"(expected one of {', '.join(VALID_KEXT_CLASSES)})"
            )
        kext_class = raw_class

    is_platform = bool(kd.get("platform", False))
    raw_plat_abi = kd.get("platform_abi_version")
    plat_abi: int | None = None
    if raw_plat_abi is not None:
        if isinstance(raw_plat_abi, bool) or not isinstance(raw_plat_abi, int) or raw_plat_abi < 1:
            raise RuntimeError(
                f"{mf}: kext '{name}' has invalid 'platform_abi_version': {raw_plat_abi!r} (must be integer >= 1)"
            )
        if not is_platform:
            raise RuntimeError(f"{mf}: kext '{name}' sets 'platform_abi_version' without 'platform = true'")
        plat_abi = int(raw_plat_abi)

    return {
        "name": name,
        "version": version,
        "kpi_abi_version": int(raw_abi),
        "class": kext_class,
        "sources": sources,
        "include_dirs": include_dirs,
        "extra_cflags": list(extra_cflags),
        "in_tree": in_tree_flag,
        "platform": is_platform,
        "platform_abi_version": plat_abi,
        "manifest": str(mf),
    }


KERNEL_CONFIG_NAMES = ("RELEASE", "DEVELOPMENT", "DEBUG", "KASAN", "PROFILE", "SPTM")


def find_slot_kernel(xnu_build_dir: Path | None, kernel_config: str | None = None) -> Path | None:
    """Locate the built Mach-O kernel inside `xnu_build_dir/dst/System/Library/Kernels/`."""
    if xnu_build_dir is None:
        return None
    kdir = xnu_build_dir / "dst" / "System" / "Library" / "Kernels"
    if not kdir.is_dir():
        return None
    cfg = (kernel_config or os.environ.get("XNU_KERNEL_CONFIG") or os.environ.get("KERNEL_CONFIG") or "").strip().upper()
    if cfg:
        cand = kdir / f"kernel.{cfg.lower()}.nami"
        if cand.is_file():
            return cand
    found: list[tuple[float, Path]] = []
    for name in ("kernel.release.nami", "kernel.development.nami", "kernel.debug.nami"):
        p = kdir / name
        if p.is_file():
            found.append((p.stat().st_mtime, p))
    if not found:
        return None
    found.sort(key=lambda item: item[0], reverse=True)
    return found[0][1]


def detect_kernel_config(
    kernel_path: Path | None = None,
    xnu_build_dir: Path | None = None,
    kernel_config: str | None = None,
) -> str:
    """Determine XNU kernel build configuration (`RELEASE`, `DEVELOPMENT`, etc.) for a target kernel."""
    if kernel_config:
        cfg = kernel_config.strip().upper()
        if cfg in KERNEL_CONFIG_NAMES:
            return cfg
    if kernel_path is not None:
        kname = kernel_path.name.lower()
        for cfg in KERNEL_CONFIG_NAMES:
            if kname.startswith(f"kernel.{cfg.lower()}."):
                return cfg
    env_cfg = (os.environ.get("XNU_KERNEL_CONFIG") or os.environ.get("KERNEL_CONFIG") or "").strip().upper()
    if env_cfg in KERNEL_CONFIG_NAMES:
        return env_cfg
    slot_k = find_slot_kernel(xnu_build_dir)
    if slot_k is not None:
        kname = slot_k.name.lower()
        for cfg in KERNEL_CONFIG_NAMES:
            if kname.startswith(f"kernel.{cfg.lower()}."):
                return cfg
    if xnu_build_dir is not None:
        obj = xnu_build_dir / "build" / "xnu.obj"
        found: list[tuple[float, str]] = []
        for cfg in ("RELEASE", "DEVELOPMENT", "DEBUG"):
            mf = obj / f"{cfg}_ARM64_NAMI" / "bsd" / cfg / "Makefile"
            if mf.is_file():
                found.append((mf.stat().st_mtime, cfg))
        if found:
            found.sort(key=lambda item: item[0], reverse=True)
            return found[0][1]
    return "RELEASE"


def _read_xnu_config_defines(comp_dir: Path | None) -> list[str]:
    """Read `export CONFIG_DEFINES = ...` generated by XNU doconf in `<comp>/<CONFIG>/Makefile`.

    Passing the exact kernel `CONFIG_DEFINES` (e.g. `-DCONFIG_PROC_RESOURCE_LIMITS`,
    `-DIOKITSTATS`, `-DCONTENT_FILTER`, `-DSKYWALK`) ensures in-tree `build-bound` kexts
    see the identical private XNU struct layouts (`filedesc`, `kqworkloop`, `socket`,
    `IOUserClient::ExpansionData`, etc.) as the running kernel binary (SYS-74).
    """
    if comp_dir is None:
        return []
    mf = comp_dir / "Makefile"
    if not mf.is_file():
        return []
    try:
        for line in mf.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("export CONFIG_DEFINES"):
                _, _, rhs = line.partition("=")
                toks = shlex.split(rhs.strip())
                return [
                    t for t in toks
                    if t.startswith(("-D", "-U"))
                    and not t.startswith("-DCONFIG_NAMI_BRINGUP_DEBUG")
                ]
    except (OSError, ValueError):
        return []
    return []


def _parse_uuid_bytes(raw_uuid: str) -> tuple[str, bytes]:
    try:
        u = uuid.UUID(raw_uuid.strip())
    except ValueError as exc:
        raise ValueError(f"invalid kernel UUID {raw_uuid!r}: {exc}") from exc
    return str(u).upper(), u.bytes


def compile_kext(
    sources: list[Path],
    output: Path,
    *,
    sdk_dir: Path | None = None,
    xnu_build_dir: Path | None = None,
    kernel_path: Path | None = None,
    kernel_config: str | None = None,
    kernel_uuid: str | None = None,
    kernel_abi_table: dict[int, bytes] | None = None,
    build_id_kind: str = "auto",
    abi_xnu_headers_only: bool = True,
    exports_dir: Path | None = None,
    dep_kexts: list[Path] | None = None,
    bundle_meta: tuple[str, str] | None = None,
    platform: bool = False,
    kext_class: str | None = None,
    include_dirs: list[Path] | None = None,
    defines: list[str] | None = None,
    extra_cflags: list[str] | None = None,
    in_tree: bool = False,
    check_meta: bool = True,
    check_kpi: bool = True,
    jobs: int = 0,
    verbose: bool = False,
) -> dict:
    nkl = _load_linker()
    nah = _load_abi_hash()
    clang, ld = find_toolchain()
    if sdk_dir is None:
        sdk_dir = default_xnu_sdk()
    if exports_dir is None and is_nami_kext_sdk(sdk_dir):
        exports_dir = sdk_dir / "kpi-exports.txt"

    if kext_class is None:
        kext_class = "build-bound" if in_tree else "portable"
    if kext_class not in VALID_KEXT_CLASSES:
        raise ValueError(f"invalid kext class {kext_class!r} (expected one of {', '.join(VALID_KEXT_CLASSES)})")
    if build_id_kind not in VALID_BUILD_ID_KINDS:
        raise ValueError(f"invalid build_id_kind {build_id_kind!r} (expected one of {', '.join(VALID_BUILD_ID_KINDS)})")
    use_private = kext_class == "build-bound"
    use_in_tree_hdrs = use_private and in_tree

    if use_in_tree_hdrs and xnu_build_dir is None:
        xnu_build_dir = default_xnu_build_dir()

    resolved_uuid_str: str | None = None
    resolved_uuid_bytes: bytes | None = None
    eff_abi_table: dict[int, bytes] | None = None
    want_abi_hash = False
    if use_private:
        cand_k = kernel_path
        if (cand_k is None or not cand_k.is_file()) and kernel_uuid is None and xnu_build_dir is not None:
            ck = find_slot_kernel(xnu_build_dir)
            if ck is not None and ck.is_file():
                cand_k = ck

        raw_u = kernel_uuid
        if raw_u is None and cand_k is not None and cand_k.is_file():
            raw_u = nkl.extract_kernel_uuid(cand_k)
        if raw_u is not None:
            resolved_uuid_str, resolved_uuid_bytes = _parse_uuid_bytes(raw_u)

        if build_id_kind != "uuid" and nah is not None:
            if kernel_abi_table is not None:
                eff_abi_table = kernel_abi_table
            elif cand_k is not None and cand_k.is_file():
                eff_abi_table = nah.read_kernel_abi_table(cand_k)
            if eff_abi_table and nah.find_dwarfdump():
                want_abi_hash = True

        if build_id_kind == "abi-hash" and not want_abi_hash:
            raise ValueError(
                "build-bound kext requested --build-id-kind abi-hash, but either llvm-dwarfdump is missing "
                "or the target kernel has no embedded __DATA_CONST,__nami_kabi ABI layout table"
            )
        if not want_abi_hash and resolved_uuid_bytes is None:
            raise ValueError(
                "build-bound kext requires --kernel or --kernel-uuid to stamp the kernel build ID "
                "(or declare class = \"portable\" if it uses only public XNU + core/ KPIs)"
            )

    kcfg = detect_kernel_config(kernel_path=kernel_path, xnu_build_dir=xnu_build_dir, kernel_config=kernel_config)
    base_flags = [
        # Portable (!use_in_tree_hdrs) kexts target arm64-apple-ios26.0 so xnu-sdk's
        # OSMetaClass.h sets APPLE_KEXT_VTABLE_PADDING=0 (matching NamiOS's USR-13
        # iOS vtable layout, zero _RESERVED* slots). Build-bound in-tree builds set
        # XNU_KERNEL_PRIVATE where OSMetaClass.h already forces padding=0.
        "-target", "arm64-apple-macos26.0" if use_in_tree_hdrs else "arm64-apple-ios26.0",
        "-mcpu=generic",
        "-march=armv8.2-a+crypto",
        "-mbranch-protection=none",
        "-UXNU_BUILT_WITH_BTI",
        "-mkernel",
        "-nostdlibinc" if use_in_tree_hdrs else "-nostdinc",
        "-O2" if use_in_tree_hdrs else "-Os",
        "-fno-common",
        "-fno-builtin",
        "-fno-strict-aliasing",
        "-fno-stack-protector",
        "-mno-outline-atomics",
        "-fno-asynchronous-unwind-tables",
        "-ftrivial-auto-var-init=zero",
        "-fsigned-bitfields",
        "-fno-c++-static-destructors",
        "-mllvm", "-disable-atexit-based-global-dtor-lowering",
        "-Wno-error=incompatible-pointer-types",
        "-Wno-comment",
        "-Wno-unknown-warning-option",
        "-DKERNEL=1",
        "-DAPPLE=1",
        "-DARM64_BOARD_CONFIG_NAMI=1",
        "-DARM64_BOARD_CONFIG_SWEET=1",
        "-DSWEET=1",
        "-DCONFIG_NAMI=1",
        "-DNAMI_KEXT_BUILD=1",
        "-D__ARM_ARCH_8_2__=1",
        "-Darm64",
        "-D__arm64__=1",
        "-D__ARM64__=1",
        "-DARM64=1",
        "-DLP64=1",
        "-DPAGE_SIZE_FIXED=1",
        f"-D{kcfg}=1",
    ]
    if use_private:
        base_flags += [
            "-DKERNEL_PRIVATE=1",
            "-DPRIVATE=1",
        ]
    if use_in_tree_hdrs:
        base_flags += [
            "-D__API__=v4",
            "-DXNU_TARGET_OS_OSX",
            "-DXNU_PLATFORM_MacOSX",
            "-DXNU_KERNEL_PRIVATE=1",
            "-D__MACHO__=1",
            "-Dvolatile=__volatile",
            "-DCURRENT_MACHINE_CONFIG_LC=nami",
            "-DMACH",
            "-DMACH_BSD",
            "-DIOKIT",
            "-DIOKITCPP",
            "-DLIBKERNCPP",
            "-DDRIVER_PRIVATE",
            "-D_KERNEL_BUILD",
            "-DKERNEL_BUILD",
        ]
    for d in defines or []:
        base_flags += [f"-D{d}"]
    if extra_cflags:
        base_flags += list(extra_cflags)

    def _find_comp_cfg_dir(comp: str) -> Path | None:
        if not (use_in_tree_hdrs and xnu_build_dir is not None):
            return None
        obj = xnu_build_dir / "build" / "xnu.obj"
        primary = obj / f"{kcfg}_ARM64_NAMI" / comp / kcfg
        if (primary / "Makefile").is_file():
            return primary
        for alt in ("RELEASE", "DEVELOPMENT", "DEBUG"):
            if alt == kcfg:
                continue
            cand = obj / f"{alt}_ARM64_NAMI" / comp / alt
            if (cand / "Makefile").is_file():
                return cand
        return primary

    bsd_dev = _find_comp_cfg_dir("bsd")
    iokit_dev = _find_comp_cfg_dir("iokit")
    bsd_cfg_defs = _read_xnu_config_defines(bsd_dev)
    iokit_cfg_defs = _read_xnu_config_defines(iokit_dev)

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="nami-kext-build-") as td:
        tmp = Path(td)
        portable_pexpert_dir: Path | None = None
        if not use_private and not is_nami_kext_sdk(sdk_dir):
            # Expose only NamiOS's public board schema headers (nami_board*.h) and pure-data
            # hardware profile schema headers (*_profile.h), never private XNU headers.
            portable_pexpert_dir = tmp / "pexpert_inc"
            pexp_src = REPO_ROOT / "xnu" / "src" / "pexpert" / "pexpert" / "arm64"
            if pexp_src.is_dir():
                dst_arm64 = portable_pexpert_dir / "pexpert" / "arm64"
                dst_arm64.mkdir(parents=True, exist_ok=True)
                for h in sorted(pexp_src.glob("nami_board*.h")):
                    shutil.copyfile(h, dst_arm64 / h.name)
            qcom_src = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
            if qcom_src.is_dir():
                portable_pexpert_dir.mkdir(parents=True, exist_ok=True)
                for h in sorted(qcom_src.glob("*_profile.h")):
                    shutil.copyfile(h, portable_pexpert_dir / h.name)
                alpha_pll_h = qcom_src / "nami_qcom_alpha_pll.h"
                if alpha_pll_h.is_file():
                    shutil.copyfile(alpha_pll_h, portable_pexpert_dir / alpha_pll_h.name)
                # Also expose versioned public QcomSoC platform interface headers (same set as --export-sdk).
                for name in ("nami_qcom_soc.h", "nami_qcom_scm.h", "nami_spmi.h", "nami_tlmm.h", "nami_geni.h"):
                    src_h = qcom_src / name
                    if src_h.is_file():
                        shutil.copyfile(src_h, portable_pexpert_dir / name)

        inc_flags = include_flags_for_tree(
            REPO_ROOT,
            sdk_dir,
            in_tree=use_in_tree_hdrs,
            xnu_build_dir=xnu_build_dir,
            kext_class=kext_class,
            portable_pexpert_dir=portable_pexpert_dir,
        )
        for inc in include_dirs or []:
            inc_flags += ["-I", str(inc)]

        def _compile_one(item: tuple[int, Path, bool]) -> Path:
            idx, src, emit_dwarf = item
            if not src.is_file():
                raise FileNotFoundError(f"source file not found: {src}")
            obj = tmp / f"obj_{idx:03d}_{src.stem}.o"
            cmd = [str(clang)] + list(base_flags)
            if emit_dwarf:
                cmd += ["-g"]
            is_cpp = src.suffix in (".cpp", ".cc", ".cxx", ".mm")
            if use_in_tree_hdrs:
                if is_cpp:
                    cmd += iokit_cfg_defs
                    if iokit_dev is not None and (iokit_dev / "meta_features.h").is_file():
                        cmd += ["-I", str(iokit_dev), "-include", str(iokit_dev / "meta_features.h")]
                    cmd += ["-I", str(REPO_ROOT / "xnu" / "src" / "iokit")]
                else:
                    cmd += bsd_cfg_defs
                    if bsd_dev is not None and (bsd_dev / "meta_features.h").is_file():
                        cmd += ["-I", str(bsd_dev), "-include", str(bsd_dev / "meta_features.h")]
                    cmd += [
                        "-I", str(REPO_ROOT / "xnu" / "src" / "bsd"),
                        "-DMACH_KERNEL",
                        "-DBSD_BUILD",
                        "-DBSD_KERNEL_PRIVATE",
                        "-include", "kern/thread_call.h",
                    ]
            cmd += inc_flags
            if is_cpp:
                cmd += ["-std=gnu++20", "-fno-rtti", "-fno-exceptions", "-fapple-kext"]
            else:
                cmd += ["-std=gnu11"]
            cmd += ["-c", str(src), "-o", str(obj)]
            if verbose:
                print("+", " ".join(cmd))
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"clang failed for {src}:\n{r.stderr or r.stdout}")
            return obj

        driver_items = [(idx + 1, src, want_abi_hash) for idx, src in enumerate(sources)]
        workers = jobs if jobs > 0 else min(max(os.cpu_count() or 4, 1), max(len(driver_items), 1))
        if workers > 1 and len(driver_items) > 1:
            with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
                driver_objs = list(ex.map(_compile_one, driver_items))
        else:
            driver_objs = [_compile_one(item) for item in driver_items]

        # SYS-74: compute kind=2 ABI_HASH from compiled driver DWARF when available,
        # falling back safely to kind=1 LC_UUID if any referenced XNU type is uncovered.
        abi_hash_bytes: bytes | None = None
        abi_dep_tids: list[int] = []
        build_id_fallback_reason: str | None = None
        if want_abi_hash and nah is not None and eff_abi_table is not None:
            abi_res = nah.compute_kext_abi_hash(
                driver_objs,
                eff_abi_table,
                headers_only=True,
                xnu_headers_only=abi_xnu_headers_only,
                require_full_coverage=True,
                jobs=jobs,
            )
            if abi_res["ok"]:
                abi_hash_bytes = abi_res["abi_hash"]
                abi_dep_tids = list(abi_res["type_ids"])
            else:
                build_id_fallback_reason = abi_res["reason"]
                if build_id_kind == "abi-hash":
                    raise ValueError(
                        f"cannot emit NAMI_BUILD_ID_KIND_ABI_HASH (kind=2) for {output.name}: "
                        f"{build_id_fallback_reason}"
                    )
                if resolved_uuid_bytes is None:
                    raise ValueError(
                        f"cannot emit kind=2 ABI_HASH ({build_id_fallback_reason}) and no kernel UUID "
                        f"was provided for kind=1 fallback"
                    )

        meta_lines: list[str] = []
        if bundle_meta is not None:
            bname, bver = bundle_meta
            kv = _load_kext_version()
            kv.parse_semver(bver, context=f"bundle_meta '{bname}'")
            flag_parts = [
                "NAMI_KEXT_F_BUILD_BOUND" if use_private else "NAMI_KEXT_F_PORTABLE",
            ]
            if platform:
                flag_parts.append("NAMI_KEXT_F_PLATFORM")
            meta_lines.append('#include "nami_kext.h"')
            meta_lines.append(f'NAMI_KEXT_META_FLAGS("{bname}", "{bver}", {" | ".join(flag_parts)});')

        if use_private:
            if not meta_lines:
                meta_lines.append('#include "nami_kext.h"')
            if abi_hash_bytes is not None and abi_dep_tids:
                hex_bytes = ", ".join(f"0x{b:02x}u" for b in abi_hash_bytes)
                tid_lits = ", ".join(f"0x{tid:016x}ULL" for tid in abi_dep_tids)
                meta_lines.append(f"NAMI_KEXT_BUILD_ID_ABI_HASH({hex_bytes});")
                meta_lines.append(f"NAMI_KEXT_ABI_DEPS({len(abi_dep_tids)}u, {tid_lits});")
            elif resolved_uuid_bytes is not None:
                hex_bytes = ", ".join(f"0x{b:02x}u" for b in resolved_uuid_bytes)
                meta_lines.append(f"NAMI_KEXT_BUILD_ID_UUID({hex_bytes});")

        objs: list[Path] = []
        if meta_lines:
            meta_src = tmp / ("__nami_bundle_meta.c" if bundle_meta is not None else "__nami_bundle_build_id.c")
            meta_src.write_text("\n".join(meta_lines) + "\n", encoding="utf-8")
            objs.append(_compile_one((0, meta_src, False)))
        objs.extend(driver_objs)

        ld_cmd = [str(ld), "-arch", "arm64", "-kext", "-r", *[str(o) for o in objs], "-o", str(output)]
        if verbose:
            print("+", " ".join(ld_cmd))
        r = subprocess.run(ld_cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"ld64 -kext -r failed:\n{r.stderr or r.stdout}")

    info: dict = {
        "output": str(output),
        "size": output.stat().st_size,
        "objects": len(objs),
        "build_id_kind": (2 if abi_hash_bytes is not None else (1 if use_private else None)),
        "abi_hash": abi_hash_bytes.hex() if abi_hash_bytes is not None else None,
        "abi_dep_count": len(abi_dep_tids),
        "build_id_fallback_reason": build_id_fallback_reason,
    }
    if check_meta:
        meta = nkl.read_kext_meta(output)
        info["meta"] = meta
        peer_defined: set[str] = set()
        for dk in dep_kexts or []:
            dm = nkl.read_kext_meta(dk)
            peer_defined.update(dm["defined_symbols"])
        if check_kpi:
            allow_fn = nkl.load_kpi_allowlist(exports_dir=exports_dir, portable=(kext_class == "portable"))
            bad = [s for s in meta["undef_symbols"] if s not in peer_defined and not allow_fn(s)]
            if bad:
                output.unlink(missing_ok=True)
                raise nkl.KextLinkError(
                    f"{output}: kext references disallowed private kernel symbol(s): {', '.join(bad)}"
                )
        if kernel_path is not None:
            # Dry-run full prelink check against base kernel (plus any dep kexts)
            nkl.prelink_kexts(
                kernel_path,
                [*(dep_kexts or []), output],
                base_va=0xFFFFFE0008000000,
                exports_dir=exports_dir,
                allow_private=not check_kpi,
            )
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a standalone NamiOS ARM64 relocatable .kext")
    ap.add_argument("-o", "--output", type=Path, help="output .kext path")
    ap.add_argument("--sdk", type=Path, default=None, help="NamiOS xnu-sdk or nami-kext-sdk path")
    ap.add_argument("--xnu-build-dir", type=Path, default=None, help="XNU build work dir containing EXPORT_HDRS (for --in-tree)")
    ap.add_argument("--kernel", type=Path, default=None, help="base kernel Mach-O for immediate KPI/ABI check and LC_UUID stamping")
    ap.add_argument("--kernel-uuid", default=None, help="explicit kernel LC_UUID to stamp into build-bound kexts")
    ap.add_argument("--build-id-kind", choices=VALID_BUILD_ID_KINDS, default="auto",
                    help="build-bound stamp mode: 'auto' (kind=2 ABI_HASH with kind=1 fallback), 'abi-hash', or 'uuid'")
    ap.add_argument("--class", dest="kext_class", choices=VALID_KEXT_CLASSES, default=None,
                    help="kext class: 'portable' (default; public headers + closed KPI) or 'build-bound' (tied to kernel LC_UUID)")
    ap.add_argument("--exports-dir", type=Path, default=None, help="KPI export directory or kpi-exports.txt")
    ap.add_argument("--dep-kext", action="append", type=Path, default=[], help="peer .kext providing inter-kext imports (repeatable)")
    ap.add_argument("--kext-toml", type=Path, default=None, help="build from kext.toml (validates SemVer & KPI ABI, stamps NAMI_KEXT_META)")
    ap.add_argument("--bundle-meta", default=None, help="auto-emit NAMI_KEXT_META(name, version) as NAME:VERSION")
    ap.add_argument("-j", "--jobs", type=int, default=0, help="parallel compile workers (0 = auto)")
    ap.add_argument("-I", dest="includes", action="append", type=Path, default=[], help="extra include dir")
    ap.add_argument("-D", dest="defines", action="append", default=[], help="extra preprocessor define")
    ap.add_argument("--extra-cflag", action="append", default=[], help="extra clang flag (repeatable)")
    ap.add_argument("--in-tree", action="store_true", help="enable XNU_KERNEL_PRIVATE + EXPORT_HDRS for in-tree drivers")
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
        sources = list(args.sources)
        includes = list(args.includes)
        extra_cflags = list(args.extra_cflag)
        in_tree = bool(args.in_tree)
        out_path = args.output
        bmeta = None
        platform = False
        kext_class = args.kext_class
        expected_toml_abi: int | None = None
        expected_plat_abi: int | None = None

        if args.kext_toml is not None:
            if args.bundle_meta:
                ap.error("use either --kext-toml or --bundle-meta, not both")
            tinfo = load_kext_toml(args.kext_toml, sdk_dir=args.sdk, repo_root=REPO_ROOT)
            sources = list(tinfo["sources"]) + sources
            includes = list(tinfo["include_dirs"]) + includes
            extra_cflags = list(tinfo["extra_cflags"]) + extra_cflags
            if tinfo["in_tree"]:
                in_tree = True
            if kext_class is None:
                kext_class = tinfo["class"]
            bmeta = (tinfo["name"], tinfo["version"])
            expected_toml_abi = tinfo["kpi_abi_version"]
            expected_plat_abi = tinfo["platform_abi_version"]
            platform = tinfo["platform"]
            if out_path is None:
                out_path = Path(f"{tinfo['name']}.kext")
        else:
            if not out_path or not sources:
                ap.error("-o/--output and at least one source file are required (or pass --kext-toml)")
            if args.bundle_meta:
                if ":" not in args.bundle_meta:
                    ap.error("--bundle-meta must be NAME:VERSION")
                bname, bver = args.bundle_meta.split(":", 1)
                bmeta = (bname, bver)

        info = compile_kext(
            sources,
            out_path,
            sdk_dir=args.sdk,
            xnu_build_dir=args.xnu_build_dir,
            kernel_path=args.kernel,
            kernel_uuid=args.kernel_uuid,
            build_id_kind=args.build_id_kind,
            exports_dir=args.exports_dir,
            dep_kexts=args.dep_kext,
            bundle_meta=bmeta,
            platform=platform,
            kext_class=kext_class,
            include_dirs=includes,
            defines=args.defines,
            extra_cflags=extra_cflags,
            in_tree=in_tree,
            check_meta=not args.no_abi_check,
            check_kpi=not args.allow_private,
            jobs=args.jobs,
            verbose=args.verbose,
        )
        meta = info.get("meta")
        if meta and expected_toml_abi is not None and bmeta is not None:
            if (
                meta["name"] != bmeta[0]
                or meta["version"] != bmeta[1]
                or meta["kpi_abi_version"] != expected_toml_abi
            ):
                out_path.unlink(missing_ok=True)
                raise RuntimeError(
                    f"{out_path}: embedded metadata {meta['name']}@{meta['version']} "
                    f"(abi={meta['kpi_abi_version']}) does not match {args.kext_toml} "
                    f"({bmeta[0]}@{bmeta[1]}, abi={expected_toml_abi})"
                )
            if expected_plat_abi is not None:
                got_pabi = meta["platform_provides"].get(bmeta[0])
                if got_pabi != expected_plat_abi or set(meta["platform_provides"]) != {bmeta[0]}:
                    out_path.unlink(missing_ok=True)
                    raise RuntimeError(
                        f"{out_path}: embedded platform_provides {meta['platform_provides']} does not match "
                        f"{args.kext_toml} (platform_abi_version={expected_plat_abi} for '{bmeta[0]}')"
                    )
            elif meta["platform_provides"]:
                out_path.unlink(missing_ok=True)
                raise RuntimeError(
                    f"{out_path}: kext embeds platform_provides {meta['platform_provides']} without "
                    f"platform = true and platform_abi_version in {args.kext_toml}"
                )
        if meta:
            print(
                f"built {meta['name']}@{meta['version']} (abi={meta['kpi_abi_version']}, "
                f"{info['size']} bytes, {len(meta['undef_symbols'])} KPI imports) -> {out_path}"
            )
        else:
            print(f"built {out_path} ({info['size']} bytes)")
        return 0
    except Exception as exc:
        print(f"mk-nami-kext: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
