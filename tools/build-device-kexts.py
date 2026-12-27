#!/usr/bin/env python3
"""Build all drop-in `.kext` bundles selected in `devices/<device>/kexts.toml`
from the central `kexts/` registry and validate them together against a
zero-driver `NAMI_NO_DRIVERS=1` base kernel (SYS-31/SYS-34/SYS-38).

Usage:
  python3 tools/build-device-kexts.py --all-devices --check-sync
  python3 tools/build-device-kexts.py --device redfin --check-sync
  python3 tools/build-device-kexts.py --device redfin --out OUT_DIR [--kernel KERNEL] [--only KEXT]
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import sys
import time
import tomllib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
DEFAULT_NODRIVERS_KERNEL = (
    Path.home()
    / "redfin27-build"
    / "work"
    / "xnu-nodrivers"
    / "dst"
    / "System"
    / "Library"
    / "Kernels"
    / "kernel.development.nami"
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


EXTERNAL_KEXT_OPTIONS = (
    "config_nami_drivers",
    "config_nami_corecrypto",
    "config_nami_amfi",
)


def list_xnu_config_nami_drivers(repo_root: Path = REPO_ROOT) -> set[str]:
    """Return every source path tagged for external drop-in kext extraction in XNU conf/files*."""
    out: set[str] = set()
    for rel_conf in (
        "xnu/src/bsd/conf/files",
        "xnu/src/iokit/conf/files.arm64",
        "xnu/src/libkern/conf/files",
    ):
        p = repo_root / rel_conf
        if not p.is_file():
            continue
        for line in p.read_text(encoding="utf-8").splitlines():
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            tokens = s.split()
            if any(opt in tokens[1:] for opt in EXTERNAL_KEXT_OPTIONS):
                out.add(f"xnu/src/{tokens[0]}")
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


def _normalize_kext_entry(
    kd: dict,
    *,
    manifest_path: Path,
    kext_dir: Path | None,
    repo_root: Path,
) -> dict:
    """Validate and resolve a single kext definition dict."""
    name = kd.get("name", "")
    if not isinstance(name, str) or not name.strip():
        raise RuntimeError(f"{manifest_path}: kext entry missing valid 'name'")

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

    out = dict(kd)
    out["name"] = name
    out["version"] = str(kd.get("version", "1.0.0"))
    out["kpi_abi_version"] = int(kd.get("kpi_abi_version", 1))
    out["in_tree"] = bool(kd.get("in_tree", True))
    out["generic"] = bool(kd.get("generic", False))
    out["depends"] = list(depends)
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

    seen_inline: set[str] = set()
    for raw_kd in inline_defs:
        kd = _normalize_kext_entry(
            raw_kd,
            manifest_path=manifest_path,
            kext_dir=manifest_path.parent,
            repo_root=repo_root,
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

    # Enforce KPI ABI consistency with [pack]
    pack_abi = pack.get("kpi_abi_version")
    if pack_abi is not None:
        pack_abi_int = int(pack_abi)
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
    xnu_drivers = list_xnu_config_nami_drivers(repo_root)
    missing = sorted(xnu_drivers - declared_sources)
    extra = sorted(declared_sources - xnu_drivers)
    if missing or extra:
        raise RuntimeError(
            f"{label} out of sync with config_nami_{{drivers,corecrypto,amfi}}: "
            f"missing={missing} extra={extra}"
        )


def check_device_kexts_sync(
    device: str,
    *,
    repo_root: Path = REPO_ROOT,
    registry: dict[str, dict] | None = None,
) -> dict:
    """Fast host-only check: registry valid, device kexts.toml valid with dep closure, and XNU config_nami_* in sync."""
    if registry is None and (repo_root / "kexts").is_dir():
        registry = load_kext_registry(repo_root)

    manifest_path = repo_root / "devices" / device / "kexts.toml"
    pack, kext_defs = resolve_device_kexts(device, repo_root=repo_root, registry=registry)
    names = [kd["name"] for kd in kext_defs]
    declared_sources = {rel for kd in kext_defs for rel in kd["_repo_rel_sources"]}

    if device == "redfin":
        _check_xnu_sync(declared_sources, str(manifest_path), repo_root=repo_root)
        if registry is not None:
            in_tree_sources = {
                rel
                for kd in registry.values()
                if kd.get("in_tree", True)
                for rel in kd["_repo_rel_sources"]
            }
            _check_xnu_sync(in_tree_sources, str(repo_root / "kexts"), repo_root=repo_root)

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

    results = [
        check_device_kexts_sync(dev, repo_root=repo_root, registry=registry)
        for dev in devices
    ]
    return {
        "registry_count": len(registry),
        "device_count": len(results),
        "devices": results,
    }


def build_device_kexts(
    device: str,
    out_dir: Path,
    *,
    kernel_path: Path | None = None,
    xnu_build_dir: Path | None = None,
    repo_root: Path = REPO_ROOT,
    verify_sync: bool = True,
    only: list[str] | None = None,
    jobs: int = 0,
    verbose: bool = False,
) -> dict:
    mk = _load_mod("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
    nkl = _load_mod("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")

    registry = load_kext_registry(repo_root) if (repo_root / "kexts").is_dir() else None
    manifest_path = repo_root / "devices" / device / "kexts.toml"
    pack, kext_defs = resolve_device_kexts(device, repo_root=repo_root, registry=registry)

    if verify_sync and device == "redfin":
        declared_sources = {rel for kd in kext_defs for rel in kd["_repo_rel_sources"]}
        _check_xnu_sync(declared_sources, str(manifest_path), repo_root=repo_root)

    if only:
        wanted = set(only)
        selected = [kd for kd in kext_defs if kd["name"] in wanted]
        unknown = sorted(wanted - {kd["name"] for kd in selected})
        if unknown:
            raise RuntimeError(
                f"{manifest_path}: unknown --only kext(s): {', '.join(unknown)} "
                f"(known: {', '.join(sorted(kd['name'] for kd in kext_defs))})"
            )
        kext_defs = selected

    out_dir.mkdir(parents=True, exist_ok=True)
    built_paths: list[Path] = []
    t0 = time.monotonic()

    for kd in kext_defs:
        name = kd["name"]
        version = kd.get("version", "1.0.0")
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
            bundle_meta=(name, version),
            include_dirs=include_dirs,
            extra_cflags=extra_cflags,
            in_tree=in_tree,
            check_meta=True,
            check_kpi=False,
            jobs=jobs,
            verbose=verbose,
        )
        built_paths.append(out_kext)
        print(
            f"[build-device-kexts] built {name}@{version} "
            f"({info['objects'] - 1} sources, {info['size'] // 1024} KiB, {time.monotonic() - t_k:.1f}s) -> {out_kext}"
        )

    kpath = kernel_path
    if kpath is None and DEFAULT_NODRIVERS_KERNEL.is_file():
        kpath = DEFAULT_NODRIVERS_KERNEL

    link_info = None
    if kpath is not None:
        _, link_info = nkl.prelink_kexts(
            kpath,
            built_paths,
            base_va=0xFFFFFE0008000000,
        )
        for k in link_info["kexts"]:
            secs = k["sections"]
            print(
                f"[build-device-kexts] VERIFIED {k['name']}@{k['version']} "
                f"(abi={k['kpi_abi_version']}, relocs={k['relocs']}, got={k['got_slots']}, "
                f"peer_imports={k['peer_imports']}, fdt={secs['fdt']}B, mod_init={secs['mod_init']}B, "
                f"iokit_pub={secs['iokit_pub']}B, startup={secs['startup']}B, xnu_init={secs['xnu_init']}B)"
            )

    summary = {
        "device": device,
        "manifest": str(manifest_path),
        "pack": {k: v for k, v in pack.items() if k != "kexts"},
        "elapsed_s": round(time.monotonic() - t0, 2),
        "kexts": [str(p) for p in built_paths],
        "depends": {kd["name"]: list(kd.get("depends", [])) for kd in kext_defs},
        "kernel_verified": str(kpath) if kpath else None,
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
        help="fast source-only check that kexts/ registry, kexts.toml dep closure, paths, and XNU conf/files* are in sync",
    )
    ap.add_argument("--kernel", type=Path, default=None, help="NAMI_NO_DRIVERS=1 base kernel for strict check")
    ap.add_argument("--xnu-build-dir", type=Path, default=None, help="XNU build work dir containing EXPORT_HDRS")
    ap.add_argument("--no-sync-check", action="store_true", help="skip checking sync against XNU config_nami_*")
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
            jobs=args.jobs,
            verbose=args.verbose,
        )
        return 0
    except Exception as exc:
        print(f"build-device-kexts: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
