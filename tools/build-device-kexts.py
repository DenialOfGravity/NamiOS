#!/usr/bin/env python3
"""Build all drop-in `.kext` bundles selected in `devices/<device>/kexts.toml`
from the central `kexts/` registry and validate them together against the
generic driverless base kernel (SYS-31/SYS-34/SYS-38/SYS-75).

`kexts/**/kext.toml` is the single source of truth for driver sources.

Usage:
  python3 tools/build-device-kexts.py --all-devices --check-sync
  python3 tools/build-device-kexts.py --device redfin --check-sync
  python3 tools/build-device-kexts.py --check-versions [--since REF]
  python3 tools/build-device-kexts.py --bump-versions [--since REF]
  python3 tools/build-device-kexts.py --device redfin --out OUT_DIR [--kernel KERNEL] [--only KEXT]
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import time
import tomllib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
DEFAULT_NODRIVERS_DIR = Path.home() / "redfin27-build" / "work" / "xnu-nodrivers"


def find_nodrivers_kernel(xnu_build_dir: Path | None = None) -> Path | None:
    """Locate the built Mach-O kernel (`kernel.release.nami` or `kernel.development.nami`)."""
    bdir = xnu_build_dir or DEFAULT_NODRIVERS_DIR
    kdir = bdir / "dst" / "System" / "Library" / "Kernels"
    if not kdir.is_dir():
        return None
    cfg = (os.environ.get("XNU_KERNEL_CONFIG") or os.environ.get("KERNEL_CONFIG") or "").strip().lower()
    if cfg:
        cand = kdir / f"kernel.{cfg}.nami"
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


DEFAULT_NODRIVERS_KERNEL = (
    find_nodrivers_kernel(DEFAULT_NODRIVERS_DIR)
    or (DEFAULT_NODRIVERS_DIR / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami")
)


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


VALID_KEXT_CLASSES = ("portable", "build-bound")

FORBIDDEN_XNU_KEXT_OPTIONS = (
    "config_nami_drivers",
    "config_nami_corecrypto",
    "config_nami_amfi",
)
# Backward-compatible alias for callers/tests inspecting retired monolithic options.
EXTERNAL_KEXT_OPTIONS = FORBIDDEN_XNU_KEXT_OPTIONS

FORBIDDEN_XNU_DRIVER_PREFIXES = (
    "bsd/dev/nami/qcom/",
    "bsd/dev/nami/periph/",
    "iokit/Kernel/arm/nami/qcom/",
)

FORBIDDEN_XNU_DRIVER_FILES = frozenset({
    "bsd/kern/nami_amfi.c",
    "libkern/crypto/nami_corecrypto.c",
})

IN_TREE_DRIVER_DIRS = (
    "xnu/src/bsd/dev/nami/qcom",
    "xnu/src/bsd/dev/nami/periph",
    "xnu/src/iokit/Kernel/arm/nami/qcom",
)
DRIVER_SOURCE_EXTS = (".c", ".cpp", ".s", ".S")


def list_forbidden_xnu_driver_entries(repo_root: Path = REPO_ROOT) -> set[str]:
    """Return any forbidden monolithic driver entries remaining in XNU conf/files* (must be empty)."""
    out: set[str] = set()
    for rel_dir in (
        "xnu/src/bsd/conf",
        "xnu/src/iokit/conf",
        "xnu/src/libkern/conf",
    ):
        cdir = repo_root / rel_dir
        if not cdir.is_dir():
            continue
        for p in sorted(cdir.glob("files*")):
            if not p.is_file():
                continue
            for line in p.read_text(encoding="utf-8", errors="replace").splitlines():
                s = line.strip()
                if not s or s.startswith("#"):
                    continue
                tokens = s.split()
                src = tokens[0]
                if (
                    any(opt in tokens[1:] for opt in FORBIDDEN_XNU_KEXT_OPTIONS)
                    or src.startswith(FORBIDDEN_XNU_DRIVER_PREFIXES)
                    or src in FORBIDDEN_XNU_DRIVER_FILES
                ):
                    out.add(f"xnu/src/{src}")
    return out


def list_xnu_config_nami_drivers(repo_root: Path = REPO_ROOT) -> set[str]:
    """Return any leftover monolithic driver entries in XNU conf/files* (expected empty since SYS-75)."""
    return list_forbidden_xnu_driver_entries(repo_root)


def list_on_disk_driver_sources(repo_root: Path = REPO_ROOT) -> set[str]:
    """Return every driver source file under xnu/src/{bsd/dev/nami/{qcom,periph},iokit/Kernel/arm/nami/qcom}/."""
    out: set[str] = set()
    for rel_dir in IN_TREE_DRIVER_DIRS:
        d = repo_root / rel_dir
        if not d.is_dir():
            continue
        for p in sorted(d.rglob("*")):
            if p.is_file() and p.suffix in DRIVER_SOURCE_EXTS:
                out.add(p.relative_to(repo_root).as_posix())
    return out


def _resolve_kext_path(raw_path: str, kext_dir: Path | None, repo_root: Path) -> Path:
    """Resolve a source or include path relative to kext_dir first, then repo_root."""
    p = Path(raw_path)
    if p.is_absolute():
        return p
    if kext_dir is not None:
        cand = kext_dir / p
        if cand.exists():
            return cand
    return repo_root / p


def _normalize_repo_rel(path: Path, repo_root: Path) -> str:
    """Return POSIX path relative to repo_root when inside repo_root, else full POSIX path."""
    try:
        return path.resolve().relative_to(repo_root.resolve()).as_posix()
    except ValueError:
        return path.as_posix()


def _load_kext_version():
    return _load_mod("kext_version", TOOLS_DIR / "kext_version.py")


def _normalize_kext_entry(
    kd: dict,
    *,
    manifest_path: Path,
    kext_dir: Path | None,
    repo_root: Path,
    expected_kpi_abi: int | None = None,
) -> dict:
    """Validate and resolve a single kext definition dict."""
    kv = _load_kext_version()
    name = kd.get("name", "")
    if not isinstance(name, str) or not name.strip():
        raise RuntimeError(f"{manifest_path}: kext entry missing valid 'name'")

    if "version" not in kd or not isinstance(kd.get("version"), str):
        raise RuntimeError(f"{manifest_path}: kext '{name}' missing valid string 'version'")
    version = kd["version"]

    raw_abi = kd.get("kpi_abi_version")
    if raw_abi is None:
        raw_abi = expected_kpi_abi if expected_kpi_abi is not None else kv.NAMI_KPI_ABI_VERSION_DEFAULT
    if isinstance(raw_abi, bool) or not isinstance(raw_abi, int):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has invalid 'kpi_abi_version': {raw_abi!r}")
    kv.validate_kext_version(
        version,
        kpi_abi_version=raw_abi,
        expected_kpi_abi=expected_kpi_abi,
        name=name,
        manifest_path=manifest_path,
    )

    sources_raw = kd.get("sources", [])
    if not isinstance(sources_raw, list) or not sources_raw:
        raise RuntimeError(f"{manifest_path}: kext '{name}' defines no sources")

    include_dirs_raw = kd.get("include_dirs", [])
    if not isinstance(include_dirs_raw, list):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has invalid 'include_dirs'")

    extra_cflags = kd.get("extra_cflags", [])
    if not isinstance(extra_cflags, list):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has invalid 'extra_cflags'")

    depends = kd.get("depends", [])
    if not isinstance(depends, list):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has invalid 'depends'")

    provides = kd.get("provides", [])
    if not isinstance(provides, list) or not all(isinstance(x, str) and x.strip() for x in provides):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has invalid 'provides' (expected list of interface names)")
    if len(set(provides)) != len(provides):
        raise RuntimeError(f"{manifest_path}: kext '{name}' has duplicate entries in 'provides'")

    missing_files: list[str] = []
    resolved_sources: list[Path] = []
    repo_rel_sources: list[str] = []
    seen_local_sources: set[str] = set()
    for raw in sources_raw:
        if not isinstance(raw, str) or not raw.strip():
            raise RuntimeError(f"{manifest_path}: kext '{name}' has empty source entry")
        rp = _resolve_kext_path(raw, kext_dir, repo_root)
        if not rp.is_file():
            missing_files.append(raw)
        else:
            rel = _normalize_repo_rel(rp, repo_root)
            if rel in seen_local_sources:
                raise RuntimeError(f"{manifest_path}: kext '{name}' lists duplicate source '{raw}'")
            seen_local_sources.add(rel)
            resolved_sources.append(rp)
            repo_rel_sources.append(rel)

    resolved_includes: list[Path] = []
    for raw in include_dirs_raw:
        if not isinstance(raw, str) or not raw.strip():
            raise RuntimeError(f"{manifest_path}: kext '{name}' has empty include_dirs entry")
        rp = _resolve_kext_path(raw, kext_dir, repo_root)
        if not rp.is_dir():
            missing_files.append(raw)
        else:
            resolved_includes.append(rp)

    if missing_files:
        raise RuntimeError(f"{manifest_path}: kext '{name}' missing source/include path(s): {missing_files}")

    is_platform = bool(kd.get("platform", False))
    raw_plat_abi = kd.get("platform_abi_version")
    plat_abi: int | None = None
    if raw_plat_abi is not None:
        if isinstance(raw_plat_abi, bool) or not isinstance(raw_plat_abi, int) or raw_plat_abi < 1:
            raise RuntimeError(
                f"{manifest_path}: kext '{name}' has invalid 'platform_abi_version': {raw_plat_abi!r} (must be integer >= 1)"
            )
        if not is_platform:
            raise RuntimeError(
                f"{manifest_path}: kext '{name}' sets 'platform_abi_version' without 'platform = true'"
            )
        plat_abi = int(raw_plat_abi)

    raw_class = kd.get("class")
    if raw_class is None:
        kext_class = "portable"
    else:
        if not isinstance(raw_class, str) or raw_class not in VALID_KEXT_CLASSES:
            raise RuntimeError(
                f"{manifest_path}: kext '{name}' has invalid 'class': {raw_class!r} "
                f"(expected one of {', '.join(VALID_KEXT_CLASSES)})"
            )
        kext_class = raw_class

    out = dict(kd)
    out["name"] = name
    out["version"] = version
    out["kpi_abi_version"] = raw_abi
    out["class"] = kext_class
    out["in_tree"] = bool(kd.get("in_tree", True))
    out["generic"] = bool(kd.get("generic", False))
    out["platform"] = is_platform
    out["platform_abi_version"] = plat_abi
    out["depends"] = list(depends)
    out["provides"] = list(provides)
    out["sources"] = list(sources_raw)
    out["include_dirs"] = list(include_dirs_raw)
    out["extra_cflags"] = list(extra_cflags)
    out["_manifest_path"] = str(manifest_path)
    out["_kext_dir"] = str(kext_dir) if kext_dir is not None else None
    out["_resolved_sources"] = resolved_sources
    out["_resolved_include_dirs"] = resolved_includes
    out["_repo_rel_sources"] = repo_rel_sources
    return out


def load_kext_registry(
    repo_root: Path = REPO_ROOT,
    *,
    registry_dir: Path | None = None,
) -> dict[str, dict]:
    """Discover and validate all `kexts/**/kext.toml` definitions in the central registry."""
    reg_root = registry_dir if registry_dir is not None else (repo_root / "kexts")
    if not reg_root.is_dir():
        raise FileNotFoundError(f"central kext registry not found: {reg_root}")

    toml_files = sorted(reg_root.rglob("kext.toml"))
    if not toml_files:
        raise RuntimeError(f"central kext registry contains no kext.toml files: {reg_root}")

    kv = _load_kext_version()
    expected_kpi_abi = kv.read_expected_kpi_abi(repo_root, default=None)

    registry: dict[str, dict] = {}
    claimed_sources: dict[str, str] = {}

    for mf in toml_files:
        cfg = tomllib.loads(mf.read_text(encoding="utf-8"))
        raw_kd = cfg.get("kext") if isinstance(cfg.get("kext"), dict) else cfg
        kd = _normalize_kext_entry(
            raw_kd,
            manifest_path=mf,
            kext_dir=mf.parent,
            repo_root=repo_root,
            expected_kpi_abi=expected_kpi_abi,
        )
        name = kd["name"]
        if name in registry:
            raise RuntimeError(
                f"duplicate kext name '{name}' in {registry[name]['_manifest_path']} and {mf}"
            )
        for rel in kd["_repo_rel_sources"]:
            if rel in claimed_sources:
                raise RuntimeError(
                    f"source '{rel}' declared in multiple registry kexts: "
                    f"'{claimed_sources[rel]}' and '{name}'"
                )
            claimed_sources[rel] = name
        registry[name] = kd

    for name, kd in registry.items():
        if name in kd["depends"]:
            raise RuntimeError(f"{kd['_manifest_path']}: kext '{name}' cannot depend on itself")
        bad_deps = [dep for dep in kd["depends"] if dep not in registry]
        if bad_deps:
            raise RuntimeError(
                f"{kd['_manifest_path']}: kext '{name}' depends on unknown registry kext(s): {bad_deps}"
            )

    return registry


def list_device_kext_manifests(repo_root: Path = REPO_ROOT) -> list[str]:
    """Return sorted device codenames under `devices/` that define a `kexts.toml` manifest."""
    devices_dir = repo_root / "devices"
    if not devices_dir.is_dir():
        return []
    return sorted(
        p.parent.name
        for p in devices_dir.glob("*/kexts.toml")
        if p.is_file()
    )


def resolve_device_kexts(
    device: str,
    *,
    repo_root: Path = REPO_ROOT,
    registry: dict[str, dict] | None = None,
) -> tuple[dict, list[dict]]:
    """Resolve `devices/<device>/kexts.toml` against the central `kexts/` registry.

    Supports canonical thin manifests (`[pack]` + `kexts = [...]`) as well as
    backward-compatible optional inline `[[kext]]` definitions/overrides.
    Enforces: no duplicate kexts, every selected kext exists, every `depends`
    target is selected in the device pack (dependency closure), all source/include
    paths exist, no source is claimed twice, and KPI ABI matches `[pack]`.
    """
    manifest_path = repo_root / "devices" / device / "kexts.toml"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"kext manifest not found: {manifest_path}")
    cfg = tomllib.loads(manifest_path.read_text(encoding="utf-8"))

    pack = dict(cfg.get("pack", {}))
    pack_device = pack.get("device")
    if pack_device is not None and pack_device != device:
        raise RuntimeError(
            f"{manifest_path}: [pack].device '{pack_device}' does not match directory '{device}'"
        )

    top_kexts = cfg.get("kexts")
    pack_kexts = pack.get("kexts")
    if top_kexts is not None and pack_kexts is not None:
        raise RuntimeError(f"{manifest_path}: specify 'kexts = [...]' only once (under [pack] or top-level)")
    selected_names = pack_kexts if pack_kexts is not None else (top_kexts or [])
    if not isinstance(selected_names, list):
        raise RuntimeError(f"{manifest_path}: 'kexts' must be a list of kext names")

    inline_defs = cfg.get("kext", [])
    if not isinstance(inline_defs, list):
        raise RuntimeError(f"{manifest_path}: '[[kext]]' must be a list of tables")

    if not selected_names and not inline_defs:
        raise RuntimeError(f"{manifest_path}: defines neither 'kexts = [...]' nor '[[kext]]' entries")

    if selected_names and registry is None:
        registry = load_kext_registry(repo_root)

    resolved_by_name: dict[str, dict] = {}
    ordered_names: list[str] = []

    for name in selected_names:
        if not isinstance(name, str) or not name.strip():
            raise RuntimeError(f"{manifest_path}: invalid kext name {name!r} in kexts list")
        if name in resolved_by_name:
            raise RuntimeError(f"{manifest_path}: duplicate kext name '{name}' in kexts list")
        assert registry is not None
        if name not in registry:
            raise RuntimeError(
                f"{manifest_path}: unknown kext '{name}' (not found in kexts/ registry; "
                f"known: {', '.join(sorted(registry))})"
            )
        resolved_by_name[name] = dict(registry[name])
        ordered_names.append(name)

    kv = _load_kext_version()
    expected_kpi_abi = kv.read_expected_kpi_abi(repo_root, default=None)

    seen_inline: set[str] = set()
    for raw_kd in inline_defs:
        kd = _normalize_kext_entry(
            raw_kd,
            manifest_path=manifest_path,
            kext_dir=manifest_path.parent,
            repo_root=repo_root,
            expected_kpi_abi=expected_kpi_abi,
        )
        name = kd["name"]
        if name in seen_inline:
            raise RuntimeError(f"{manifest_path}: duplicate inline [[kext]] name '{name}'")
        seen_inline.add(name)
        if name not in resolved_by_name:
            ordered_names.append(name)
        resolved_by_name[name] = kd

    resolved = [resolved_by_name[n] for n in ordered_names]
    selected_set = set(ordered_names)

    # Reject duplicate sources across selected kexts
    claimed_sources: dict[str, str] = {}
    for kd in resolved:
        for rel in kd["_repo_rel_sources"]:
            if rel in claimed_sources:
                raise RuntimeError(
                    f"{manifest_path}: source '{rel}' declared in multiple kexts: "
                    f"'{claimed_sources[rel]}' and '{kd['name']}'"
                )
            claimed_sources[rel] = kd["name"]

    # Enforce dependency closure within the device pack
    for kd in resolved:
        missing_deps = [dep for dep in kd.get("depends", []) if dep not in selected_set]
        if missing_deps:
            raise RuntimeError(
                f"{manifest_path}: kext '{kd['name']}' depends on kext(s) not selected in device pack: "
                f"{missing_deps}"
            )

    # Enforce KPI ABI consistency with [pack] and NAMI_KPI_ABI_VERSION
    pack_abi = pack.get("kpi_abi_version")
    if pack_abi is not None:
        if isinstance(pack_abi, bool) or not isinstance(pack_abi, int):
            raise RuntimeError(f"{manifest_path}: [pack].kpi_abi_version must be an integer (got {pack_abi!r})")
        pack_abi_int = int(pack_abi)
        if expected_kpi_abi is not None and pack_abi_int != expected_kpi_abi:
            raise RuntimeError(
                f"{manifest_path}: [pack].kpi_abi_version={pack_abi_int} does not match "
                f"NAMI_KPI_ABI_VERSION={expected_kpi_abi}"
            )
        for kd in resolved:
            if kd["kpi_abi_version"] != pack_abi_int:
                raise RuntimeError(
                    f"{manifest_path}: kext '{kd['name']}' targets kpi_abi_version={kd['kpi_abi_version']}, "
                    f"but [pack] specifies kpi_abi_version={pack_abi_int}"
                )

    return pack, resolved


def _check_xnu_sync(
    declared_sources: set[str],
    label: str,
    *,
    repo_root: Path,
) -> None:
    """Enforce SYS-75 single source of truth:
    1. Zero driver / config_nami_{drivers,corecrypto,amfi} entries in xnu/src/{bsd,iokit,libkern}/conf/files*.
    2. Every driver source under qcom/, periph/, and iokit/Kernel/arm/nami/qcom/ is claimed by a kexts/**/kext.toml.
    """
    forbidden = sorted(list_forbidden_xnu_driver_entries(repo_root))
    if forbidden:
        raise RuntimeError(
            f"forbidden monolithic driver entries remain in xnu/src/*/conf/files* "
            f"(kexts/**/kext.toml is the single source of truth): {forbidden}"
        )
    on_disk = list_on_disk_driver_sources(repo_root)
    unclaimed = sorted(on_disk - declared_sources)
    if unclaimed:
        raise RuntimeError(
            f"{label}: unclaimed driver source(s) on disk not declared in kexts/**/kext.toml: {unclaimed}"
        )


def _check_links(kext_defs: list[dict], label: str, *, repo_root: Path) -> None:
    """SYS-62: no new direct links between kexts and no loops (tools/nami_links.py), from `depends`."""
    links = _load_mod("nami_links", TOOLS_DIR / "nami_links.py")
    errors = links.link_errors(
        {kd["name"]: set(kd.get("depends", [])) for kd in kext_defs},
        {kd["name"] for kd in kext_defs if kd.get("platform")},
        links.read_allowed_links(str(repo_root / "tools" / "layer-audit.allow")),
    )
    if errors:
        raise RuntimeError(f"{label}: kext links:\n  " + "\n  ".join(errors))


def check_device_kexts_sync(
    device: str,
    *,
    repo_root: Path = REPO_ROOT,
    registry: dict[str, dict] | None = None,
) -> dict:
    """Fast host-only check: registry valid, device kexts.toml valid with dep closure, zero monolithic entries in files*, and every on-disk driver claimed."""
    if registry is None and (repo_root / "kexts").is_dir():
        registry = load_kext_registry(repo_root)

    manifest_path = repo_root / "devices" / device / "kexts.toml"
    pack, kext_defs = resolve_device_kexts(device, repo_root=repo_root, registry=registry)
    names = [kd["name"] for kd in kext_defs]
    declared_sources = {rel for kd in kext_defs for rel in kd["_repo_rel_sources"]}

    _check_links(kext_defs, str(manifest_path), repo_root=repo_root)

    if registry is not None:
        in_tree_sources = {
            rel
            for kd in registry.values()
            if kd.get("in_tree", True)
            for rel in kd["_repo_rel_sources"]
        }
        _check_xnu_sync(in_tree_sources, str(repo_root / "kexts"), repo_root=repo_root)
    elif device == "redfin":
        _check_xnu_sync(declared_sources, str(manifest_path), repo_root=repo_root)

    return {
        "device": device,
        "manifest": str(manifest_path),
        "status": pack.get("status", "unknown"),
        "kext_count": len(names),
        "source_count": len(declared_sources),
        "kexts": names,
        "registry_count": len(registry) if registry is not None else 0,
    }


def check_all_devices_kexts_sync(*, repo_root: Path = REPO_ROOT) -> dict:
    """Validate the central `kexts/` registry and every `devices/*/kexts.toml` manifest."""
    registry = load_kext_registry(repo_root)
    devices = list_device_kext_manifests(repo_root)
    if not devices:
        raise RuntimeError(f"no devices/*/kexts.toml manifests found under {repo_root / 'devices'}")
    if "redfin" not in devices:
        raise RuntimeError(f"reference device manifest devices/redfin/kexts.toml missing (found: {devices})")

    in_tree_sources = {
        rel
        for kd in registry.values()
        if kd.get("in_tree", True)
        for rel in kd["_repo_rel_sources"]
    }
    _check_xnu_sync(in_tree_sources, str(repo_root / "kexts"), repo_root=repo_root)
    _check_links(list(registry.values()), str(repo_root / "kexts"), repo_root=repo_root)

    results = [
        check_device_kexts_sync(dev, repo_root=repo_root, registry=registry)
        for dev in devices
    ]
    return {
        "registry_count": len(registry),
        "device_count": len(results),
        "devices": results,
    }


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _git_repo_state(repo_root: Path) -> tuple[str | None, set[str]]:
    """Return `(head_sha_40_or_None, dirty_repo_rel_paths)` for `repo_root`."""
    rev = subprocess.run(
        ["git", "-C", str(repo_root), "rev-parse", "--verify", "HEAD"],
        capture_output=True,
        text=True,
    )
    if rev.returncode != 0:
        return None, set()
    git_sha = rev.stdout.strip().lower()
    if len(git_sha) != 40 or any(c not in "0123456789abcdef" for c in git_sha):
        return None, set()

    st = subprocess.run(
        ["git", "-C", str(repo_root), "status", "--porcelain", "--untracked-files=all", "-z"],
        capture_output=True,
    )
    if st.returncode != 0:
        return git_sha, set()

    dirty_paths: set[str] = set()
    tokens = st.stdout.split(b"\x00")
    i = 0
    while i < len(tokens):
        entry = tokens[i]
        i += 1
        if len(entry) < 4:
            continue
        xy = entry[:2].decode("ascii", "replace")
        path_a = entry[3:].decode("utf-8", "surrogateescape")
        if path_a:
            dirty_paths.add(path_a)
        if ("R" in xy or "C" in xy) and i < len(tokens):
            path_b = tokens[i].decode("utf-8", "surrogateescape")
            i += 1
            if path_b:
                dirty_paths.add(path_b)
    return git_sha, dirty_paths


def _is_kext_dirty(
    kd: dict,
    *,
    manifest_path: Path,
    repo_root: Path,
    git_sha: str | None,
    dirty_paths: set[str],
) -> bool:
    """Return True if any source, header, or manifest affecting `kd` has uncommitted edits."""
    if git_sha is None:
        return True
    if not dirty_paths:
        return False

    rel_sources = set(kd["_repo_rel_sources"])
    kext_manifest_rel = _normalize_repo_rel(Path(kd["_manifest_path"]), repo_root)
    dev_manifest_rel = _normalize_repo_rel(manifest_path, repo_root)
    src_parent_dirs = {Path(r).parent.as_posix() for r in rel_sources}
    inc_dirs = {_normalize_repo_rel(p, repo_root) for p in kd["_resolved_include_dirs"]}
    in_tree = bool(kd.get("in_tree", True))
    header_exts = (".h", ".hpp", ".hh", ".inc", ".def")

    for dp in dirty_paths:
        if dp in rel_sources or dp == kext_manifest_rel or dp == dev_manifest_rel:
            return True
        if dp.endswith(header_exts):
            parent = Path(dp).parent.as_posix()
            if parent in src_parent_dirs or parent in inc_dirs:
                return True
            if in_tree and parent == "xnu/src/bsd/dev/nami/core":
                return True
            for d in inc_dirs:
                if d not in ("", ".") and dp.startswith(d + "/"):
                    return True
    return False


def _load_existing_kext_entries(
    out_dir: Path,
    device: str,
    valid_names: set[str],
) -> dict[str, dict]:
    """Load unmodified sibling kext provenance entries from an existing `kexts-manifest.json`."""
    mpath = out_dir / "kexts-manifest.json"
    if not mpath.is_file():
        return {}
    try:
        data = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    if not isinstance(data, dict) or data.get("device") != device:
        return {}
    raw_entries = data.get("kext_entries")
    if not isinstance(raw_entries, list):
        return {}

    preserved: dict[str, dict] = {}
    for ent in raw_entries:
        if not isinstance(ent, dict):
            continue
        name = ent.get("name")
        filename = ent.get("filename")
        sha = ent.get("sha256")
        sources = ent.get("sources")
        dirty = ent.get("dirty")
        git_sha = ent.get("git_sha")
        if (
            not isinstance(name, str)
            or name not in valid_names
            or not isinstance(filename, str)
            or not filename
            or not isinstance(sha, str)
            or len(sha) != 64
            or not isinstance(sources, list)
            or not all(isinstance(s, str) for s in sources)
            or not isinstance(dirty, bool)
            or (git_sha is not None and not isinstance(git_sha, str))
        ):
            continue
        kfile = out_dir / filename
        if not kfile.is_file():
            continue
        if _sha256_file(kfile) != sha:
            continue
        preserved[name] = {
            "name": name,
            "filename": filename,
            "version": ent.get("version"),
            "kpi_abi_version": ent.get("kpi_abi_version"),
            "class": ent.get("class"),
            "build_id_kind": ent.get("build_id_kind"),
            "kernel_uuid": ent.get("kernel_uuid"),
            "abi_hash": ent.get("abi_hash"),
            "abi_dep_count": ent.get("abi_dep_count"),
            "platform_provides": dict(ent.get("platform_provides") or {}),
            "platform_requires": dict(ent.get("platform_requires") or {}),
            "sha256": sha,
            "git_sha": git_sha,
            "dirty": dirty,
            "sources": list(sources),
        }
    return preserved


def build_device_kexts(
    device: str,
    out_dir: Path,
    *,
    kernel_path: Path | None = None,
    xnu_build_dir: Path | None = None,
    repo_root: Path = REPO_ROOT,
    verify_sync: bool = True,
    only: list[str] | None = None,
    extra_defines: list[str] | None = None,
    build_id_kind: str = "auto",
    jobs: int = 0,
    verbose: bool = False,
) -> dict:
    mk = _load_mod("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
    nkl = _load_mod("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")

    registry = load_kext_registry(repo_root) if (repo_root / "kexts").is_dir() else None
    manifest_path = repo_root / "devices" / device / "kexts.toml"
    pack, all_kext_defs = resolve_device_kexts(device, repo_root=repo_root, registry=registry)
    all_kext_by_name = {kd["name"]: kd for kd in all_kext_defs}

    if verify_sync:
        if registry is not None:
            reg_sources = {
                rel
                for kd in registry.values()
                if kd.get("in_tree", True)
                for rel in kd["_repo_rel_sources"]
            }
            _check_xnu_sync(reg_sources, str(repo_root / "kexts"), repo_root=repo_root)
        elif device == "redfin":
            declared_sources = {rel for kd in all_kext_defs for rel in kd["_repo_rel_sources"]}
            _check_xnu_sync(declared_sources, str(manifest_path), repo_root=repo_root)

    if only:
        wanted = set(only)
        selected = [kd for kd in all_kext_defs if kd["name"] in wanted]
        unknown = sorted(wanted - {kd["name"] for kd in selected})
        if unknown:
            raise RuntimeError(
                f"{manifest_path}: unknown --only kext(s): {', '.join(unknown)} "
                f"(known: {', '.join(sorted(kd['name'] for kd in all_kext_defs))})"
            )
        kext_defs = selected
    else:
        kext_defs = list(all_kext_defs)

    git_sha, dirty_paths = _git_repo_state(repo_root)
    out_dir.mkdir(parents=True, exist_ok=True)
    preserved_entries = (
        _load_existing_kext_entries(out_dir, device, set(all_kext_by_name))
        if only
        else {}
    )
    kpath = kernel_path
    if kpath is None:
        kpath = find_nodrivers_kernel(xnu_build_dir)
        if kpath is None and DEFAULT_NODRIVERS_KERNEL.is_file():
            kpath = DEFAULT_NODRIVERS_KERNEL
    kernel_uuid: str | None = None
    kernel_abi_table: dict[int, bytes] | None = None
    nah = _load_mod("nami_abi_hash", TOOLS_DIR / "nami_abi_hash.py") if (TOOLS_DIR / "nami_abi_hash.py").is_file() else None
    eff_kpath = kpath
    if (eff_kpath is None or not eff_kpath.is_file()) and xnu_build_dir is not None:
        cand_k = find_nodrivers_kernel(xnu_build_dir)
        if cand_k is not None and cand_k.is_file():
            eff_kpath = cand_k
    if eff_kpath is not None and eff_kpath.is_file():
        kernel_uuid = nkl.extract_kernel_uuid(eff_kpath)
        if nah is not None:
            kernel_abi_table = nah.read_kernel_abi_table(eff_kpath)
    detected_kernel_config = mk.detect_kernel_config(kernel_path=eff_kpath, xnu_build_dir=xnu_build_dir)
    manifest_kernel_config = (
        detected_kernel_config.lower()
        if detected_kernel_config and (eff_kpath is not None or xnu_build_dir is not None)
        else None
    )

    new_entries: dict[str, dict] = {}
    t0 = time.monotonic()

    for kd in kext_defs:
        name = kd["name"]
        version = kd["version"]
        kpi_abi = int(kd["kpi_abi_version"])
        kext_class = kd["class"]
        in_tree = bool(kd.get("in_tree", True))
        sources = list(kd["_resolved_sources"])
        include_dirs = list(kd["_resolved_include_dirs"])
        extra_cflags = list(kd.get("extra_cflags", []))
        out_kext = out_dir / f"{name}.kext"
        t_k = time.monotonic()
        # Individual packs may reference peer pack symbols (e.g. periph -> QcomSoC);
        # we validate the complete bundle strictly against the base kernel & KPI allowlist below.
        info = mk.compile_kext(
            sources,
            out_kext,
            xnu_build_dir=xnu_build_dir,
            kernel_config=detected_kernel_config,
            kernel_uuid=kernel_uuid if kext_class == "build-bound" else None,
            kernel_abi_table=kernel_abi_table if kext_class == "build-bound" else None,
            build_id_kind=build_id_kind,
            bundle_meta=(name, version),
            platform=bool(kd.get("platform")),
            kext_class=kext_class,
            include_dirs=include_dirs,
            defines=extra_defines,
            extra_cflags=extra_cflags,
            in_tree=in_tree,
            check_meta=True,
            check_kpi=False,
            jobs=jobs,
            verbose=verbose,
        )
        # Verify the compiled .kext binary's embedded __nami_kext_meta matches kext.toml
        bin_meta = nkl.read_kext_meta(out_kext)
        if (
            bin_meta["name"] != name
            or bin_meta["version"] != version
            or bin_meta["kpi_abi_version"] != kpi_abi
            or bin_meta["class"] != kext_class
        ):
            out_kext.unlink(missing_ok=True)
            raise RuntimeError(
                f"{out_kext}: embedded __nami_kext_meta mismatch: "
                f"got {bin_meta['name']}@{bin_meta['version']} (abi={bin_meta['kpi_abi_version']}, class={bin_meta['class']}), "
                f"expected {name}@{version} (abi={kpi_abi}, class={kext_class})"
            )
        if kext_class == "build-bound":
            if bin_meta["build_id_kind"] == nkl.NAMI_BUILD_ID_KIND_UUID:
                if kernel_uuid and bin_meta["kernel_uuid"] != kernel_uuid:
                    out_kext.unlink(missing_ok=True)
                    raise RuntimeError(
                        f"{out_kext}: embedded kernel UUID {bin_meta['kernel_uuid']} != target kernel UUID {kernel_uuid}"
                    )
            elif bin_meta["build_id_kind"] == nkl.NAMI_BUILD_ID_KIND_ABI_HASH:
                if not bin_meta["abi_hash"] or bin_meta["abi_dep_count"] <= 0:
                    out_kext.unlink(missing_ok=True)
                    raise RuntimeError(f"{out_kext}: invalid kind=2 ABI_HASH metadata")
        want_plat_abi = kd.get("platform_abi_version")
        got_plat_prov = bin_meta["platform_provides"]
        if want_plat_abi is not None:
            if got_plat_prov.get(name) != want_plat_abi or set(got_plat_prov) != {name}:
                out_kext.unlink(missing_ok=True)
                raise RuntimeError(
                    f"{out_kext}: platform ABI version mismatch: binary provides {got_plat_prov}, "
                    f"kext.toml declares platform_abi_version = {want_plat_abi} for '{name}'"
                )
        elif got_plat_prov:
            out_kext.unlink(missing_ok=True)
            raise RuntimeError(
                f"{out_kext}: binary embeds platform_provides {got_plat_prov} without "
                f"platform = true and platform_abi_version in kext.toml"
            )
        kext_dirty = _is_kext_dirty(
            kd,
            manifest_path=manifest_path,
            repo_root=repo_root,
            git_sha=git_sha,
            dirty_paths=dirty_paths,
        )
        new_entries[name] = {
            "name": name,
            "filename": out_kext.name,
            "version": version,
            "kpi_abi_version": kpi_abi,
            "class": kext_class,
            "build_id_kind": bin_meta["build_id_kind"],
            "kernel_uuid": bin_meta["kernel_uuid"],
            "abi_hash": bin_meta["abi_hash"],
            "abi_dep_count": bin_meta["abi_dep_count"],
            "platform_provides": dict(bin_meta["platform_provides"]),
            "platform_requires": dict(bin_meta["platform_requires"]),
            "sha256": _sha256_file(out_kext),
            "git_sha": git_sha,
            "dirty": kext_dirty,
            "sources": list(kd["_repo_rel_sources"]),
        }
        bid_note = ""
        if bin_meta["build_id_kind"] == nkl.NAMI_BUILD_ID_KIND_ABI_HASH:
            bid_note = f", bid=abi-hash({bin_meta['abi_dep_count']}t)"
        elif bin_meta["build_id_kind"] == nkl.NAMI_BUILD_ID_KIND_UUID:
            fb = info.get("build_id_fallback_reason")
            bid_note = f", bid=uuid(fallback: {fb})" if fb else ", bid=uuid"
        print(
            f"[build-device-kexts] built {name}@{version} "
            f"(class={kext_class}{bid_note}, abi={kpi_abi}, {info['objects'] - 1} sources, "
            f"{info['size'] // 1024} KiB, {time.monotonic() - t_k:.1f}s) -> {out_kext}"
        )

    merged_entries: list[dict] = []
    for kd in all_kext_defs:
        name = kd["name"]
        if name in new_entries:
            merged_entries.append(new_entries[name])
        elif name in preserved_entries:
            pent = dict(preserved_entries[name])
            if pent.get("version") is None or pent.get("kpi_abi_version") is None or pent.get("class") is None:
                pmeta = nkl.read_kext_meta(out_dir / pent["filename"])
                pent["version"] = pmeta["version"]
                pent["kpi_abi_version"] = pmeta["kpi_abi_version"]
                pent["class"] = pmeta["class"]
                pent["build_id_kind"] = pmeta["build_id_kind"]
                pent["kernel_uuid"] = pmeta["kernel_uuid"]
                pent["abi_hash"] = pmeta["abi_hash"]
                pent["abi_dep_count"] = pmeta["abi_dep_count"]
            merged_entries.append(pent)
    final_paths = [out_dir / ent["filename"] for ent in merged_entries]

    link_info = None
    if kpath is not None:
        _, link_info = nkl.prelink_kexts(
            kpath,
            final_paths,
            base_va=0xFFFFFE0008000000,
            depends_map={
                name: list(kd.get("depends", []))
                for name, kd in all_kext_by_name.items()
            },
        )

    # SYS-62/SYS-64: what each built .kext really imports from the others must match its `depends`
    # and any versioned platform interface ABI.
    links = _load_mod("nami_links", TOOLS_DIR / "nami_links.py")
    parsed = [nkl.parse_kext(p) for p in final_paths]
    exported = nkl.extract_kernel_symbols(kpath)[0].exported if kpath is not None else frozenset()
    peer_imp = links.peer_imports(parsed, exported)
    link_errors = links.import_errors(
        peer_imp,
        {name: set(kd.get("depends", [])) for name, kd in all_kext_by_name.items()},
        {k.meta_name for k in parsed if k.meta_flags & nkl.NAMI_KEXT_F_PLATFORM},
        links.read_allowed_links(str(repo_root / "tools" / "layer-audit.allow")),
    )
    link_errors += links.platform_abi_errors(parsed, peer_imp, platform_flag=nkl.NAMI_KEXT_F_PLATFORM)
    if link_errors:
        raise RuntimeError("kext imports:\n  " + "\n  ".join(link_errors))
    if link_info is not None:
        for k in link_info["kexts"]:
            secs = k["sections"]
            print(
                f"[build-device-kexts] VERIFIED {k['name']}@{k['version']} "
                f"(abi={k['kpi_abi_version']}, relocs={k['relocs']}, got={k['got_slots']}, "
                f"peer_imports={k['peer_imports']}, fdt={secs['fdt']}B, mod_init={secs['mod_init']}B, "
                f"iokit_pub={secs['iokit_pub']}B, startup={secs['startup']}B, xnu_init={secs['xnu_init']}B)"
            )

    summary = {
        "schema_version": 2,
        "device": device,
        "manifest": str(manifest_path),
        "pack": {k: v for k, v in pack.items() if k != "kexts"},
        "git_sha": git_sha,
        "dirty": any(bool(ent.get("dirty", True)) for ent in merged_entries),
        "elapsed_s": round(time.monotonic() - t0, 2),
        "kexts": [str(p) for p in final_paths],
        "kext_entries": merged_entries,
        "kext_sources": {ent["name"]: list(ent["sources"]) for ent in merged_entries},
        "depends": {
            ent["name"]: list(all_kext_by_name[ent["name"]].get("depends", []))
            for ent in merged_entries
        },
        "kernel_verified": str(kpath) if kpath else None,
        "kernel_uuid": kernel_uuid,
        "kernel_config": manifest_kernel_config,
        "prelink_check": link_info,
    }
    (out_dir / "kexts-manifest.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & validate NamiOS drop-in device .kext packs")
    ap.add_argument("--device", default="redfin", help="device codename under devices/ (default: redfin)")
    ap.add_argument(
        "--all-devices",
        action="store_true",
        help="validate the central kexts/ registry and every devices/*/kexts.toml manifest (with --check-sync)",
    )
    ap.add_argument(
        "--out",
        "-o",
        type=Path,
        default=None,
        help="output directory for *.kext bundles (required unless --check-sync)",
    )
    ap.add_argument(
        "--check-sync",
        action="store_true",
        help="fast source-only check that kexts/ registry covers all on-disk drivers, XNU conf/files* has zero driver entries, and kexts.toml dep closure & SemVer/ABI are valid",
    )
    ap.add_argument(
        "--check-versions",
        action="store_true",
        help="fail closed if any kext modified since --since (default: latest v* tag) did not increment its SemVer version",
    )
    ap.add_argument(
        "--bump-versions",
        action="store_true",
        help="bump version in-place in kexts/**/kext.toml for every modified unbumped kext since --since",
    )
    ap.add_argument(
        "--since",
        default=None,
        help="base git tag or commit ref for --check-versions / --bump-versions (default: latest v* tag)",
    )
    ap.add_argument("--dry-run", action="store_true", help="preview --bump-versions without editing files")
    ap.add_argument("--kernel", type=Path, default=None, help="generic base kernel for strict prelink check")
    ap.add_argument("--build-id-kind", choices=("auto", "abi-hash", "uuid"), default="auto",
                    help="build-bound stamp mode (default: auto = kind=2 ABI_HASH with kind=1 fallback)")
    ap.add_argument("--xnu-build-dir", type=Path, default=None, help="XNU build work dir containing EXPORT_HDRS")
    ap.add_argument("--no-sync-check", action="store_true", help="skip checking registry/on-disk driver sync and XNU files* cleanliness")
    ap.add_argument(
        "--only",
        action="append",
        default=[],
        help="build only the named kext(s) from kexts.toml (repeatable or comma-separated)",
    )
    ap.add_argument("-j", "--jobs", type=int, default=0, help="parallel compile workers (0 = auto)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    only_list = [x.strip() for item in args.only for x in item.split(",") if x.strip()] or None

    try:
        if args.check_versions and args.bump_versions:
            ap.error("use either --check-versions or --bump-versions, not both")
        if args.check_versions:
            kv = _load_kext_version()
            res = kv.check_kext_versions(REPO_ROOT, since=args.since)
            counts = {
                s: sum(1 for it in res["items"] if it["status"] == s)
                for s in ("unchanged", "bumped", "new")
            }
            print(
                f"build-device-kexts: versions ok since {res['since']} "
                f"({res['total']} kexts: {counts['bumped']} bumped, {counts['new']} new, {counts['unchanged']} unchanged)"
            )
            return 0
        if args.bump_versions:
            kv = _load_kext_version()
            res = kv.bump_kext_versions(REPO_ROOT, since=args.since, dry_run=args.dry_run)
            print(kv.format_bump_table(res["bumped"], since=res["since"], dry_run=args.dry_run))
            return 0
        if args.check_sync:
            if args.all_devices:
                res = check_all_devices_kexts_sync(repo_root=REPO_ROOT)
                for dev in res["devices"]:
                    print(
                        f"build-device-kexts: sync ok ({dev['device']}: {dev['kext_count']} kexts, "
                        f"{dev['source_count']} sources, status={dev['status']})"
                    )
                print(
                    f"build-device-kexts: all-devices sync ok "
                    f"({res['registry_count']} registry kexts, {res['device_count']} devices)"
                )
                return 0
            res = check_device_kexts_sync(args.device, repo_root=REPO_ROOT)
            print(
                f"build-device-kexts: sync ok ({res['device']}: {res['kext_count']} kexts, "
                f"{res['source_count']} sources)"
            )
            return 0
        if args.all_devices:
            ap.error("--all-devices requires --check-sync")
        if args.out is None:
            ap.error("--out/-o is required unless --check-sync is passed")
        build_device_kexts(
            args.device,
            args.out.expanduser().resolve(),
            kernel_path=args.kernel.expanduser().resolve() if args.kernel else None,
            xnu_build_dir=args.xnu_build_dir.expanduser().resolve() if args.xnu_build_dir else None,
            verify_sync=not args.no_sync_check,
            only=only_list,
            build_id_kind=args.build_id_kind,
            jobs=args.jobs,
            verbose=args.verbose,
        )
        return 0
    except Exception as exc:
        print(f"build-device-kexts: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
