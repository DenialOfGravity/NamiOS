#!/usr/bin/env python3
"""Build all drop-in `.kext` bundles declared in `devices/<device>/kexts.toml` and
validate them together against a zero-driver `NAMI_NO_DRIVERS=1` base kernel (SYS-31/SYS-34).

Usage:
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


def check_device_kexts_sync(device: str, *, repo_root: Path = REPO_ROOT) -> dict:
    """Fast host-only check: kexts.toml matches XNU config_nami_* files, all paths exist, and depends are valid."""
    manifest_path = repo_root / "devices" / device / "kexts.toml"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"kext manifest not found: {manifest_path}")
    cfg = tomllib.loads(manifest_path.read_text(encoding="utf-8"))
    kext_defs = cfg.get("kext", [])
    if not kext_defs:
        raise RuntimeError(f"{manifest_path} defines no [[kext]] entries")

    names: list[str] = []
    seen_names: set[str] = set()
    declared_sources: set[str] = set()
    missing_files: list[str] = []

    for kd in kext_defs:
        name = kd.get("name", "")
        if not name:
            raise RuntimeError(f"{manifest_path}: [[kext]] entry missing name")
        if name in seen_names:
            raise RuntimeError(f"{manifest_path}: duplicate kext name '{name}'")
        seen_names.add(name)
        names.append(name)
        for s in kd.get("sources", []):
            if s in declared_sources:
                raise RuntimeError(f"{manifest_path}: source '{s}' declared in multiple kexts")
            declared_sources.add(s)
            if not (repo_root / s).is_file():
                missing_files.append(s)
        for d in kd.get("include_dirs", []):
            if not (repo_root / d).is_dir():
                missing_files.append(d)

    if missing_files:
        raise RuntimeError(f"{manifest_path}: missing source/include path(s): {missing_files}")

    for kd in kext_defs:
        bad_deps = [dep for dep in kd.get("depends", []) if dep not in seen_names]
        if bad_deps:
            raise RuntimeError(f"{manifest_path}: kext '{kd['name']}' depends on unknown kext(s): {bad_deps}")

    if device == "redfin":
        xnu_drivers = list_xnu_config_nami_drivers(repo_root)
        missing = sorted(xnu_drivers - declared_sources)
        extra = sorted(declared_sources - xnu_drivers)
        if missing or extra:
            raise RuntimeError(
                f"{manifest_path} out of sync with config_nami_{{drivers,corecrypto,amfi}}: "
                f"missing={missing} extra={extra}"
            )

    return {
        "device": device,
        "manifest": str(manifest_path),
        "kext_count": len(names),
        "source_count": len(declared_sources),
        "kexts": names,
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

    manifest_path = repo_root / "devices" / device / "kexts.toml"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"kext manifest not found: {manifest_path}")
    cfg = tomllib.loads(manifest_path.read_text(encoding="utf-8"))
    kext_defs = cfg.get("kext", [])
    if not kext_defs:
        raise RuntimeError(f"{manifest_path} defines no [[kext]] entries")

    declared_sources: set[str] = set()
    for kd in kext_defs:
        declared_sources.update(kd.get("sources", []))

    if verify_sync and device == "redfin":
        xnu_drivers = list_xnu_config_nami_drivers(repo_root)
        missing = sorted(xnu_drivers - declared_sources)
        extra = sorted(declared_sources - xnu_drivers)
        if missing or extra:
            raise RuntimeError(
                f"{manifest_path} out of sync with config_nami_{{drivers,corecrypto,amfi}}: "
                f"missing={missing} extra={extra}"
            )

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
        sources = [repo_root / s for s in kd["sources"]]
        include_dirs = [repo_root / d for d in kd.get("include_dirs", [])]
        extra_cflags = list(kd.get("extra_cflags", []))
        out_kext = out_dir / f"{name}.kext"
        t_k = time.monotonic()
        # Individual packs may reference peer pack symbols (e.g. periph <-> qcom);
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
    ap.add_argument("--out", "-o", type=Path, default=None, help="output directory for *.kext bundles (required unless --check-sync)")
    ap.add_argument("--check-sync", action="store_true", help="fast source-only check that kexts.toml matches XNU conf/files* and paths exist")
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
            res = check_device_kexts_sync(args.device, repo_root=REPO_ROOT)
            print(
                f"build-device-kexts: sync ok ({res['device']}: {res['kext_count']} kexts, "
                f"{res['source_count']} sources)"
            )
            return 0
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
