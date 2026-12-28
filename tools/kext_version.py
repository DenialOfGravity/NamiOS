#!/usr/bin/env python3
"""Strict SemVer validation, release version-increment checking, and auto-bumping
for NamiOS drop-in `.kext` manifests (`kexts/**/kext.toml` or standalone `kext.toml`) (SYS-56).

Rules enforced:
  - Clean numeric SemVer `MAJOR.MINOR.PATCH` (max 23 chars to fit `NAMI_KEXT_VERSION_MAX`
    without git-SHA suffixes so `installer/kexts.py`'s `_number()` comparison stays unambiguous).
  - `kpi_abi_version == NAMI_KPI_ABI_VERSION` (when checking against a NamiOS tree or SDK).
  - `MAJOR >= kpi_abi_version` (so KPI ABI v2 kexts carry `2.x.y` or higher).
  - Any kext whose declared `sources`, `kext.toml`, or `kpi_abi_version` changed since the
    previous release tag (`--since REF`, default: latest `v*` tag) must strictly increment
    its SemVer version above `<since>`.

CLI usage (works in both the NamiOS repository and an unpacked `nami-kext-sdk`):
  python3 tools/kext_version.py --check-versions [--since REF] [--kext-toml PATH]
  python3 tools/kext_version.py --bump-versions [--since REF] [--kext-toml PATH] [--dry-run]
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tomllib
from pathlib import Path

NAMI_KEXT_VERSION_MAX_LEN = 23  # char version[24] in core/nami_kext.h (NUL-terminated)
NAMI_KPI_ABI_VERSION_DEFAULT = 2
SEMVER_RE = re.compile(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$")


class KextVersionError(RuntimeError):
    """Raised when a kext version or kpi_abi_version fails SemVer/ABI/release checks."""


def parse_semver(version: str, *, context: str = "") -> tuple[int, int, int]:
    """Parse strict numeric `MAJOR.MINOR.PATCH` (<= 23 chars, no suffixes/leading zeros)."""
    prefix = f"{context}: " if context else ""
    if not isinstance(version, str) or not version:
        raise KextVersionError(f"{prefix}version must be a non-empty string")
    if len(version) > NAMI_KEXT_VERSION_MAX_LEN:
        raise KextVersionError(
            f"{prefix}version '{version}' exceeds max length {NAMI_KEXT_VERSION_MAX_LEN} "
            f"(NAMI_KEXT_VERSION_MAX - 1)"
        )
    m = SEMVER_RE.fullmatch(version)
    if not m:
        raise KextVersionError(
            f"{prefix}version '{version}' must be strict numeric MAJOR.MINOR.PATCH "
            f"(e.g. '2.0.0', no git SHA or prerelease suffixes)"
        )
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


def format_semver(ver: tuple[int, int, int]) -> str:
    return f"{ver[0]}.{ver[1]}.{ver[2]}"


def validate_kext_version(
    version: str,
    *,
    kpi_abi_version: int,
    expected_kpi_abi: int | None = None,
    name: str = "",
    manifest_path: Path | str = "",
) -> tuple[int, int, int]:
    """Validate SemVer, `kpi_abi_version == expected_kpi_abi`, and `MAJOR >= kpi_abi_version`."""
    ctx_parts = [p for p in (str(manifest_path) if manifest_path else "", f"kext '{name}'" if name else "") if p]
    ctx = ": ".join(ctx_parts)

    if isinstance(kpi_abi_version, bool) or not isinstance(kpi_abi_version, int) or kpi_abi_version < 1:
        raise KextVersionError(f"{ctx}: invalid kpi_abi_version={kpi_abi_version!r} (must be positive integer)")

    if expected_kpi_abi is not None and kpi_abi_version != expected_kpi_abi:
        raise KextVersionError(
            f"{ctx}: kpi_abi_version={kpi_abi_version} does not match expected NAMI_KPI_ABI_VERSION={expected_kpi_abi}"
        )

    parsed = parse_semver(version, context=ctx)
    if parsed[0] < kpi_abi_version:
        raise KextVersionError(
            f"{ctx}: version '{version}' has MAJOR={parsed[0]} < kpi_abi_version={kpi_abi_version} "
            f"(expected >= '{kpi_abi_version}.0.0')"
        )
    return parsed


def read_expected_kpi_abi(root: Path, *, default: int | None = None) -> int | None:
    """Read `NAMI_KPI_ABI_VERSION` from `core/nami_kpi.h` or `nami-kext-sdk.json` under `root`."""
    for kpi_h in (
        root / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_kpi.h",
        root / "include" / "nami" / "core" / "nami_kpi.h",
    ):
        if kpi_h.is_file():
            m = re.search(
                r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+(\d+)u?\b",
                kpi_h.read_text(encoding="utf-8", errors="replace"),
            )
            if m:
                return int(m.group(1))
    sdk_json = root / "nami-kext-sdk.json"
    if sdk_json.is_file():
        try:
            data = json.loads(sdk_json.read_text(encoding="utf-8"))
            if isinstance(data, dict) and isinstance(data.get("kpi_abi_version"), int):
                return int(data["kpi_abi_version"])
        except (OSError, ValueError):
            pass
    return default


def _git(repo_root: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", "-C", str(repo_root), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def detect_since_ref(repo_root: Path, since: str | None = None) -> str:
    """Resolve explicit `--since REF` or auto-detect the latest `v*` git tag."""
    if since:
        r = _git(repo_root, "rev-parse", "--verify", f"{since}^{{commit}}")
        if r.returncode != 0:
            raise KextVersionError(f"invalid --since ref '{since}': {(r.stderr or r.stdout).strip()}")
        return since
    r = _git(repo_root, "describe", "--tags", "--abbrev=0", "--match", "v*")
    if r.returncode != 0 or not r.stdout.strip():
        raise KextVersionError(
            "no previous 'v*' git tag found (create a tag or pass --since REF)"
        )
    return r.stdout.strip()


def discover_kext_manifests(repo_root: Path, *, kext_toml: Path | None = None) -> list[Path]:
    """Locate registry `kexts/**/kext.toml` files, or an explicit/single `kext.toml`."""
    if kext_toml is not None:
        p = kext_toml.expanduser().resolve()
        if not p.is_file():
            raise FileNotFoundError(f"kext manifest not found: {p}")
        return [p]
    reg_dir = repo_root / "kexts"
    if reg_dir.is_dir():
        found = sorted(reg_dir.rglob("kext.toml"))
        if found:
            return found
    single = repo_root / "kext.toml"
    if single.is_file():
        return [single]
    raise FileNotFoundError(f"no kext.toml manifests found under {repo_root}")


def _extract_kext_table(cfg: dict, manifest_path: Path) -> dict:
    raw = cfg.get("kext") if isinstance(cfg.get("kext"), dict) else cfg
    if not isinstance(raw, dict):
        raise KextVersionError(f"{manifest_path}: invalid TOML structure")
    return raw


def _resolve_repo_rel_source(
    raw_src: str,
    *,
    kext_dir: Path,
    repo_root: Path,
    since: str | None = None,
) -> str:
    p = Path(raw_src)
    if p.is_absolute():
        try:
            return p.resolve().relative_to(repo_root.resolve()).as_posix()
        except ValueError:
            return p.as_posix()
    cand_local = kext_dir / p
    if cand_local.exists():
        try:
            return cand_local.resolve().relative_to(repo_root.resolve()).as_posix()
        except ValueError:
            return cand_local.as_posix()
    cand_repo = repo_root / p
    if cand_repo.exists():
        return cand_repo.resolve().relative_to(repo_root.resolve()).as_posix()
    # Deleted/renamed source that existed at <since>
    if since is not None:
        try:
            kext_dir_rel = kext_dir.resolve().relative_to(repo_root.resolve()).as_posix()
            local_rel = f"{kext_dir_rel}/{p.as_posix()}" if kext_dir_rel not in ("", ".") else p.as_posix()
            if _git(repo_root, "cat-file", "-e", f"{since}:{local_rel}").returncode == 0:
                return local_rel
        except ValueError:
            pass
    return p.as_posix()


def update_kext_toml_version(path: Path, new_version: str) -> None:
    """Update `version = "..."` in-place in `kext.toml`, preserving comments and formatting."""
    parse_semver(new_version, context=str(path))
    raw_text = path.read_text(encoding="utf-8")
    lines = raw_text.splitlines(keepends=True)

    in_kext_section = False
    has_kext_header = any(re.match(r"^\s*\[kext\]\s*(?:#.*)?$", ln) for ln in lines)
    replaced = False

    ver_re = re.compile(r'^(\s*version\s*=\s*)"[^"]*"(.*)$')
    for idx, ln in enumerate(lines):
        stripped = ln.strip()
        if stripped.startswith("[") and not stripped.startswith("[["):
            in_kext_section = bool(re.match(r"^\[kext\]\s*(?:#.*)?$", stripped))
            continue
        if has_kext_header and not in_kext_section:
            continue
        m = ver_re.match(ln.rstrip("\r\n"))
        if m:
            eol = ln[len(ln.rstrip("\r\n")) :]
            lines[idx] = f'{m.group(1)}"{new_version}"{m.group(2)}{eol}'
            replaced = True
            break

    if not replaced:
        raise KextVersionError(f"{path}: could not locate `version = \"...\"` line to update")

    new_text = "".join(lines)
    # Sanity-check TOML parses cleanly and carries the exact new version
    parsed = _extract_kext_table(tomllib.loads(new_text), path)
    if parsed.get("version") != new_version:
        raise KextVersionError(f"{path}: post-update verification failed (got {parsed.get('version')!r})")
    path.write_text(new_text, encoding="utf-8")


def _compute_next_version(
    old_ver: tuple[int, int, int],
    cur_ver: tuple[int, int, int],
    *,
    old_abi: int | None,
    cur_abi: int,
) -> tuple[int, int, int]:
    """Compute next SemVer: `<abi>.0.0` on KPI ABI bump (if > old/cur), else `X.Y.(Z+1)`."""
    base = max(old_ver, cur_ver)
    abi_bumped = (old_abi is not None and cur_abi > old_abi) or base[0] < cur_abi
    if abi_bumped and (cur_abi, 0, 0) > base:
        return (cur_abi, 0, 0)
    return (base[0], base[1], base[2] + 1)


def analyze_kext_versions(
    repo_root: Path,
    *,
    since: str | None = None,
    expected_kpi_abi: int | None = None,
    kext_toml: Path | None = None,
    include_worktree: bool = True,
) -> dict:
    """Analyze every kext manifest against `<since>` and classify unchanged/bumped/new/needs_bump/invalid."""
    repo_root = repo_root.resolve()
    since_ref = detect_since_ref(repo_root, since)
    if expected_kpi_abi is None:
        expected_kpi_abi = read_expected_kpi_abi(repo_root, default=None)

    manifests = discover_kext_manifests(repo_root, kext_toml=kext_toml)
    items: list[dict] = []

    for mf in manifests:
        rel_mf = mf.resolve().relative_to(repo_root).as_posix()
        cfg = tomllib.loads(mf.read_text(encoding="utf-8"))
        kd = _extract_kext_table(cfg, mf)
        name = str(kd.get("name", "")).strip() or mf.parent.name
        cur_ver_str = kd.get("version")
        cur_abi = kd.get("kpi_abi_version")

        # Validate version format & ABI (track major < abi separately so --bump-versions can fix it)
        invalid_reason: str | None = None
        cur_ver_tuple: tuple[int, int, int] | None = None
        major_below_abi = False
        if isinstance(cur_abi, bool) or not isinstance(cur_abi, int) or cur_abi < 1:
            invalid_reason = f"invalid kpi_abi_version={cur_abi!r}"
        elif expected_kpi_abi is not None and cur_abi != expected_kpi_abi:
            invalid_reason = (
                f"kpi_abi_version={cur_abi} != expected NAMI_KPI_ABI_VERSION={expected_kpi_abi}"
            )
        else:
            try:
                cur_ver_tuple = parse_semver(cur_ver_str, context=f"{rel_mf}: kext '{name}'")
                if cur_ver_tuple[0] < cur_abi:
                    major_below_abi = True
            except KextVersionError as exc:
                invalid_reason = str(exc)

        cur_sources_raw = kd.get("sources", [])
        if not isinstance(cur_sources_raw, list):
            cur_sources_raw = []

        # Inspect manifest as it existed at <since>
        r_old = _git(repo_root, "show", f"{since_ref}:{rel_mf}")
        existed_at_since = r_old.returncode == 0
        old_ver_str: str | None = None
        old_ver_tuple: tuple[int, int, int] | None = None
        old_abi: int | None = None
        old_sources_raw: list[str] = []

        if existed_at_since:
            try:
                old_kd = _extract_kext_table(tomllib.loads(r_old.stdout), mf)
                ov = old_kd.get("version")
                if isinstance(ov, str):
                    old_ver_str = ov
                    try:
                        old_ver_tuple = parse_semver(ov)
                    except KextVersionError:
                        old_ver_tuple = None
                oa = old_kd.get("kpi_abi_version")
                if isinstance(oa, int) and not isinstance(oa, bool):
                    old_abi = oa
                osrcs = old_kd.get("sources", [])
                if isinstance(osrcs, list):
                    old_sources_raw = [s for s in osrcs if isinstance(s, str)]
            except Exception:
                old_ver_str = None

        # Collect all repo-relative tracked paths for this kext (manifest + declared sources)
        watch_paths: list[str] = [rel_mf]
        seen_paths: set[str] = {rel_mf}
        for raw_src in [*cur_sources_raw, *old_sources_raw]:
            if not isinstance(raw_src, str) or not raw_src.strip():
                continue
            rp = _resolve_repo_rel_source(raw_src, kext_dir=mf.parent, repo_root=repo_root, since=since_ref)
            if rp not in seen_paths:
                seen_paths.add(rp)
                watch_paths.append(rp)

        changed_files: list[str] = []
        if existed_at_since:
            diff_args = ["diff", "--name-only", since_ref]
            if not include_worktree:
                diff_args[-1] = f"{since_ref}..HEAD"
            diff_args += ["--", *watch_paths]
            rd = _git(repo_root, *diff_args)
            if rd.returncode == 0:
                changed_files = [ln.strip() for ln in rd.stdout.splitlines() if ln.strip()]
            # Also treat untracked newly added sources referenced by kext.toml as changes
            if include_worktree:
                for p in watch_paths:
                    if p not in changed_files and (repo_root / p).is_file():
                        if _git(repo_root, "cat-file", "-e", f"{since_ref}:{p}").returncode != 0:
                            changed_files.append(p)

        abi_changed = (
            existed_at_since
            and isinstance(cur_abi, int)
            and not isinstance(cur_abi, bool)
            and old_abi is not None
            and cur_abi != old_abi
        )
        changed = bool(changed_files) or abi_changed

        status: str
        suggested: str | None = None
        reason: str = ""

        if invalid_reason is not None:
            status = "invalid"
            reason = invalid_reason
        elif not existed_at_since:
            if major_below_abi:
                assert cur_ver_tuple is not None and isinstance(cur_abi, int)
                status = "needs_bump"
                suggested = format_semver((cur_abi, 0, 0))
                reason = f"MAJOR={cur_ver_tuple[0]} < kpi_abi_version={cur_abi}"
            else:
                status = "new"
                reason = f"new kext since {since_ref}"
        elif major_below_abi:
            assert cur_ver_tuple is not None and isinstance(cur_abi, int)
            status = "needs_bump"
            base_old = old_ver_tuple or (0, 0, 0)
            suggested = format_semver(
                _compute_next_version(base_old, cur_ver_tuple, old_abi=old_abi, cur_abi=cur_abi)
            )
            reason = f"MAJOR={cur_ver_tuple[0]} < kpi_abi_version={cur_abi}"
        elif not changed:
            status = "unchanged"
            reason = "no changes"
        else:
            assert cur_ver_tuple is not None and isinstance(cur_abi, int)
            if old_ver_tuple is not None and cur_ver_tuple > old_ver_tuple:
                status = "bumped"
                reason = f"{old_ver_str} -> {cur_ver_str}"
            else:
                status = "needs_bump"
                base_old = old_ver_tuple or cur_ver_tuple
                suggested = format_semver(
                    _compute_next_version(base_old, cur_ver_tuple, old_abi=old_abi, cur_abi=cur_abi)
                )
                sample = ", ".join(changed_files[:3])
                if len(changed_files) > 3:
                    sample += f" (+{len(changed_files) - 3} more)"
                if abi_changed and not sample:
                    sample = f"kpi_abi_version {old_abi} -> {cur_abi}"
                reason = f"modified since {since_ref} ({sample}) without version bump (still {cur_ver_str})"

        items.append(
            {
                "name": name,
                "manifest": rel_mf,
                "manifest_path": str(mf),
                "old_version": old_ver_str,
                "version": cur_ver_str,
                "old_abi": old_abi,
                "kpi_abi_version": cur_abi,
                "changed": changed,
                "changed_files": changed_files,
                "status": status,
                "suggested_version": suggested,
                "reason": reason,
            }
        )

    return {
        "since": since_ref,
        "expected_kpi_abi": expected_kpi_abi,
        "total": len(items),
        "items": items,
    }


def check_kext_versions(
    repo_root: Path,
    *,
    since: str | None = None,
    expected_kpi_abi: int | None = None,
    kext_toml: Path | None = None,
    include_worktree: bool = True,
) -> dict:
    """Fail closed if any kext has invalid SemVer/ABI or changed since `<since>` without a version bump."""
    res = analyze_kext_versions(
        repo_root,
        since=since,
        expected_kpi_abi=expected_kpi_abi,
        kext_toml=kext_toml,
        include_worktree=include_worktree,
    )
    problems = [it for it in res["items"] if it["status"] in ("invalid", "needs_bump")]
    if problems:
        lines = [
            f"kext version check failed against {res['since']} ({len(problems)} kext(s) need attention):"
        ]
        for it in problems:
            sug = f" (suggested: {it['suggested_version']})" if it.get("suggested_version") else ""
            lines.append(f"  - {it['name']} ({it['manifest']}): {it['reason']}{sug}")
        if any(it["status"] == "needs_bump" for it in problems):
            if kext_toml is not None:
                lines.append(
                    f"Run: python3 tools/kext_version.py --bump-versions --since {res['since']} --kext-toml {kext_toml}"
                )
            else:
                lines.append(
                    f"Run: python3 tools/build-device-kexts.py --bump-versions --since {res['since']}"
                )
        raise KextVersionError("\n".join(lines))
    return res


def bump_kext_versions(
    repo_root: Path,
    *,
    since: str | None = None,
    expected_kpi_abi: int | None = None,
    kext_toml: Path | None = None,
    include_worktree: bool = True,
    dry_run: bool = False,
) -> dict:
    """Bump `version` in-place in `kext.toml` for every modified unbumped kext since `<since>`."""
    res = analyze_kext_versions(
        repo_root,
        since=since,
        expected_kpi_abi=expected_kpi_abi,
        kext_toml=kext_toml,
        include_worktree=include_worktree,
    )
    invalid = [it for it in res["items"] if it["status"] == "invalid"]
    if invalid:
        lines = [f"cannot bump kext versions ({len(invalid)} invalid manifest(s)):"]
        for it in invalid:
            lines.append(f"  - {it['name']} ({it['manifest']}): {it['reason']}")
        raise KextVersionError("\n".join(lines))

    bumped: list[dict] = []
    for it in res["items"]:
        if it["status"] != "needs_bump":
            continue
        new_ver = it["suggested_version"]
        assert isinstance(new_ver, str)
        if not dry_run:
            update_kext_toml_version(Path(it["manifest_path"]), new_ver)
        bumped.append(
            {
                "name": it["name"],
                "manifest": it["manifest"],
                "from": it["version"],
                "to": new_ver,
                "changed_files": it["changed_files"],
            }
        )
    res["bumped"] = bumped
    res["dry_run"] = dry_run
    return res


def format_bump_table(bumped: list[dict], *, since: str, dry_run: bool = False) -> str:
    if not bumped:
        return f"kext-version: 0 kexts need a version bump since {since}"
    tag = " (dry-run)" if dry_run else ""
    width = max(len(b["name"]) for b in bumped)
    lines = [f"kext-version: bumped {len(bumped)} kext(s) since {since}{tag}:"]
    for b in bumped:
        lines.append(f"  {b['name']:<{width}}  {b['from']} -> {b['to']}  ({b['manifest']})")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Check or auto-bump NamiOS kext SemVer versions since a git ref")
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument(
        "--check-versions",
        action="store_true",
        help="fail closed if any modified kext since --since did not increment its version",
    )
    mode.add_argument(
        "--bump-versions",
        action="store_true",
        help="bump version in-place in kext.toml for every modified unbumped kext since --since",
    )
    ap.add_argument("--since", default=None, help="base git tag or commit ref (default: latest v* tag)")
    ap.add_argument("--kext-toml", type=Path, default=None, help="check/bump a single kext.toml manifest")
    ap.add_argument("--repo-root", type=Path, default=None, help="git repository root (default: auto)")
    ap.add_argument("--head-only", action="store_true", help="compare <since>..HEAD only (ignore worktree edits)")
    ap.add_argument("--dry-run", action="store_true", help="preview --bump-versions without modifying files")
    ap.add_argument("--json", action="store_true", help="emit JSON output")
    args = ap.parse_args(argv)

    repo_root = args.repo_root.expanduser().resolve() if args.repo_root else None
    if repo_root is None:
        if args.kext_toml is not None:
            r = _git(args.kext_toml.expanduser().resolve().parent, "rev-parse", "--show-toplevel")
            repo_root = Path(r.stdout.strip()).resolve() if r.returncode == 0 and r.stdout.strip() else args.kext_toml.expanduser().resolve().parent
        else:
            cand = Path(__file__).resolve().parent.parent
            if (cand / "kexts").is_dir() and (cand / ".git").exists():
                repo_root = cand
            else:
                r = _git(Path.cwd(), "rev-parse", "--show-toplevel")
                repo_root = Path(r.stdout.strip()).resolve() if r.returncode == 0 and r.stdout.strip() else Path.cwd()

    try:
        if args.check_versions:
            res = check_kext_versions(
                repo_root,
                since=args.since,
                kext_toml=args.kext_toml,
                include_worktree=not args.head_only,
            )
            if args.json:
                print(json.dumps(res, indent=2))
            else:
                counts = {
                    s: sum(1 for it in res["items"] if it["status"] == s)
                    for s in ("unchanged", "bumped", "new")
                }
                print(
                    f"kext-version: ok since {res['since']} "
                    f"({res['total']} kexts: {counts['bumped']} bumped, {counts['new']} new, {counts['unchanged']} unchanged)"
                )
            return 0

        res = bump_kext_versions(
            repo_root,
            since=args.since,
            kext_toml=args.kext_toml,
            include_worktree=not args.head_only,
            dry_run=args.dry_run,
        )
        if args.json:
            print(json.dumps(res, indent=2))
        else:
            print(format_bump_table(res["bumped"], since=res["since"], dry_run=args.dry_run))
        return 0
    except (KextVersionError, FileNotFoundError, Exception) as exc:
        print(f"kext-version: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
