#!/usr/bin/env python3
"""One-command reproducible NamiOS OSS Release Packager (SYS-31).

Builds the device's drop-in `.kext` pack (optional, via `tools/build-device-kexts.py`),
validates all `.kext` bundles against the zero-driver `NAMI_NO_DRIVERS=1` base kernel,
and invokes `installer.oss_pack.pack_oss_release()` to produce a clean, verified
GitHub Release artifact directory:
  - `namios-oss-<tag>.tar.gz` (directly consumable by `installer/`)
  - `nami-kext-sdk-<tag>.tar.gz`
  - `namios-kexts-<device>-<tag>.tar.gz`
  - `shim-Image.lz4`
  - `kernel.development.nami.gz` (generic `NAMI_NO_DRIVERS=1`)
  - `namios-licenses-<tag>.tar.gz` (also inside each archive as `licenses/`)
  - `release-manifest.json` + `SHA256SUMS`

Takes only builds whose sources are the same as in HEAD, and refuses otherwise (SYS-49, installer/release_builds.py).
Strictly enforces `PROPRIETARY_DENY_RE` + `secret-scan.py` (zero proprietary/PII files).
Never uploads or publishes a GitHub Release on its own.

Usage:
  python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 [--build-kexts]
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from installer import InstallerError, default_pf27_dir  # noqa: E402
from installer.oss_pack import pack_oss_release  # noqa: E402
from installer.catalog import load_device_profile  # noqa: E402
from installer.release_builds import check_kexts, stage_current_builds  # noqa: E402


def _load_tool(name: str, filename: str):
    if name in sys.modules:
        return sys.modules[name]
    p = REPO_ROOT / "tools" / filename
    spec = importlib.util.spec_from_file_location(name, p)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_builder():
    return _load_tool("build_device_kexts", "build-device-kexts.py")


def _load_kext_version():
    return _load_tool("kext_version", "kext_version.py")


def _load_linker():
    return _load_tool("nami_kext_link", "nami-kext-link.py")


def verify_release_kext_binaries(
    repo_root: Path,
    kexts_dir: Path,
    device: str,
    kernel_path: Path,
) -> list[dict]:
    """Verify every compiled `.kext` binary in `kexts_dir` matches `kext.toml` and base kernel KPI ABI."""
    bdk = _load_builder()
    kv = _load_kext_version()
    nkl = _load_linker()

    _, resolved = bdk.resolve_device_kexts(device, repo_root=repo_root)
    by_name = {kd["name"]: kd for kd in resolved}
    _, kernel_abi = nkl.extract_kernel_symbols(kernel_path)
    if kernel_abi is None:
        kernel_abi = nkl.read_header_kpi_abi_version(repo_root)

    kext_files = sorted(p for p in kexts_dir.glob("*.kext") if p.is_file())
    if not kext_files:
        raise InstallerError(f"{kexts_dir} contains no *.kext files")

    verified: list[dict] = []
    for kf in kext_files:
        meta = nkl.read_kext_meta(kf)
        name = meta["name"]
        ver = meta["version"]
        abi = meta["kpi_abi_version"]
        kv.validate_kext_version(
            ver,
            kpi_abi_version=abi,
            expected_kpi_abi=kernel_abi,
            name=name,
            manifest_path=kf,
        )
        expected = by_name.get(name)
        if expected is not None:
            if ver != expected["version"]:
                raise InstallerError(
                    f"{kf.name}: embedded version '{ver}' does not match kext.toml version "
                    f"'{expected['version']}' (rebuild kexts)"
                )
            if abi != expected["kpi_abi_version"]:
                raise InstallerError(
                    f"{kf.name}: embedded kpi_abi_version={abi} does not match kext.toml "
                    f"kpi_abi_version={expected['kpi_abi_version']} (rebuild kexts)"
                )
        verified.append(meta)
    return verified


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build a verified, reproducible NamiOS OSS release pack")
    ap.add_argument("--out", "-o", type=Path, required=True, help="Output release directory")
    ap.add_argument("--tag", default=None, help="Release tag (e.g. v27.3-redfin)")
    ap.add_argument("--device", default="redfin", help="Device codename (default: redfin)")
    ap.add_argument("--generic-kernel", type=Path, default=None, help="Generic NAMI_NO_DRIVERS=1 base kernel Mach-O")
    ap.add_argument("--kexts-dir", type=Path, default=None, help="Prebuilt *.kext directory (skips --build-kexts)")
    ap.add_argument("--build-kexts", action="store_true", help="Compile devices/<device>/kexts.toml before packaging")
    ap.add_argument("--pf27", type=Path, default=None, help="Local PF27 builds directory")
    ap.add_argument(
        "--since-tag",
        default=None,
        help="Previous release tag/ref for kext version-increment verification (default: latest v* tag)",
    )
    ap.add_argument(
        "--no-version-check",
        action="store_true",
        help="Skip kext version-increment gate against previous release tag (local dry-runs only)",
    )
    ap.add_argument("--no-pacstrip", action="store_true", help="Omit host pacstrip binary")
    ap.add_argument("--allow-drivers", action="store_true", help="Skip NAMI_NO_DRIVERS=1 check (testing only)")
    ap.add_argument("--json", action="store_true", help="Print release-manifest.json to stdout")
    args = ap.parse_args(argv)

    try:
        if not args.no_version_check:
            kv = _load_kext_version()
            kv.check_kext_versions(REPO_ROOT, since=args.since_tag, include_worktree=False)

        with tempfile.TemporaryDirectory(prefix="mk-release-kexts-") as td:
            kdir = args.kexts_dir.expanduser().resolve() if args.kexts_dir else None
            pf27, kpath = stage_current_builds(
                REPO_ROOT,
                args.pf27.expanduser().resolve() if args.pf27 else default_pf27_dir(),
                Path(td) / "pf27",
                generic_kernel=args.generic_kernel.expanduser().resolve() if args.generic_kernel else None,
                metal_bundle=load_device_profile(args.device).metal_bundle,
            )
            if kdir is None and args.build_kexts:
                kdir = Path(td) / "kexts"
                bdk = _load_builder()
                bdk.build_device_kexts(
                    args.device,
                    kdir,
                    kernel_path=kpath,
                    repo_root=REPO_ROOT,
                )
            if kdir is not None:
                check_kexts(REPO_ROOT, kdir, args.device)
                verify_release_kext_binaries(REPO_ROOT, kdir, args.device, kpath)

            manifest = pack_oss_release(
                release_dir=args.out.expanduser().resolve(),
                tag=args.tag,
                device=args.device,
                repo_root=REPO_ROOT,
                pf27_dir=pf27,
                generic_kernel=kpath,
                kexts_dir=kdir,
                include_host_pacstrip=not args.no_pacstrip,
                verify_driverless=not args.allow_drivers,
            )
        if args.json:
            print(json.dumps(manifest, indent=2))
        return 0
    except (InstallerError, Exception) as exc:
        print(f"mk-release: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
