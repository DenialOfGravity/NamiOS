#!/usr/bin/env python3
"""Compare `nami.debug.ifaces` from a booted phone against what each kext declares in `kext.toml` (SYS-61 step 5).

Usage:
  python3 tools/check-kext-ifaces.py --device redfin --input ifaces.txt
  python3 tools/check-kext-ifaces.py --device redfin --live
  pa27 sh "/var/local/bin/sctl nami.debug.ifaces" | python3 tools/check-kext-ifaces.py --device redfin --input -

Checks:
  - Every `(kext, iface)` declared under `provides = [...]` in the device's selected kexts:
      * `state=ok` from that kext (or `"kernel"` when `--allow-builtin` is passed) -> OK
      * `state=declined` from that kext -> DECLINED (chip absent; reported, NOT an error)
      * `state=rejected` -> ERROR (names interface, kext, and rejection detail)
      * `state=none` or absent from that kext -> ERROR (names missing interface AND kext)
  - Any `state=rejected` interface anywhere on the phone -> ERROR.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent


def _load_bdk():
    name = "build_device_kexts_iface_check"
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, TOOLS_DIR / "build-device-kexts.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def parse_ifaces_text(text: str) -> list[dict[str, str]]:
    """Parse `nami.debug.ifaces` output (tolerates optional `nami.debug.ifaces:` sysctl prefix)."""
    records: list[dict[str, str]] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("nami.debug.ifaces:"):
            line = line.split(":", 1)[1].strip()
            if not line:
                continue
        if not line.startswith("iface="):
            continue
        rec: dict[str, str] = {}
        for tok in line.split():
            if "=" not in tok:
                continue
            k, v = tok.split("=", 1)
            rec[k] = v
        if "iface" in rec and "state" in rec:
            records.append(rec)
    return records


def compare_ifaces(
    expected_by_kext: dict[str, list[str]],
    records: list[dict[str, str]],
    *,
    allow_builtin: bool = False,
) -> dict:
    """Compare declared `{kext_name: [iface, ...]}` against parsed phone `nami.debug.ifaces` records."""
    by_iface: dict[str, list[dict[str, str]]] = {}
    for rec in records:
        by_iface.setdefault(rec["iface"], []).append(rec)

    ok_items: list[dict[str, str]] = []
    declined_items: list[dict[str, str]] = []
    rejected_items: list[dict[str, str]] = []
    missing_items: list[dict[str, str]] = []

    seen_rejected: set[tuple[str, str, str]] = set()
    for rec in records:
        if rec.get("state") == "rejected":
            key = (rec["iface"], rec.get("kext", "unknown"), rec.get("detail", ""))
            if key not in seen_rejected:
                seen_rejected.add(key)
                rejected_items.append({
                    "iface": rec["iface"],
                    "kext": rec.get("kext", "unknown"),
                    "detail": rec.get("detail", ""),
                })

    for kext_name in sorted(expected_by_kext):
        for iface in sorted(set(expected_by_kext[kext_name])):
            recs = by_iface.get(iface, [])
            matched = [
                r for r in recs
                if r.get("kext") == kext_name
                or (allow_builtin and r.get("kext") == "kernel")
            ]
            ok_match = next((r for r in matched if r.get("state") == "ok"), None)
            if ok_match is not None:
                ok_items.append({"kext": kext_name, "iface": iface, "owner": ok_match.get("kext", "")})
                continue
            dec_match = next((r for r in matched if r.get("state") == "declined"), None)
            if dec_match is not None:
                declined_items.append({
                    "kext": kext_name,
                    "iface": iface,
                    "detail": dec_match.get("detail", "chip-absent"),
                })
                continue
            rej_match = next((r for r in matched if r.get("state") == "rejected"), None)
            if rej_match is not None:
                # Already recorded in rejected_items; do not double-count as missing.
                continue
            other_owners = sorted({
                f"{r.get('kext', '?')}:{r.get('state', '?')}"
                for r in recs
                if r.get("state") != "none"
            })
            missing_items.append({
                "kext": kext_name,
                "iface": iface,
                "observed": ", ".join(other_owners) if other_owners else "none",
            })

    return {
        "ok": ok_items,
        "declined": declined_items,
        "rejected": rejected_items,
        "missing": missing_items,
        "passed": not rejected_items and not missing_items,
    }


def load_expected_provides(
    *,
    device: str = "redfin",
    kext_names: list[str] | None = None,
    repo_root: Path = REPO_ROOT,
) -> dict[str, list[str]]:
    bdk = _load_bdk()
    if kext_names is not None:
        reg = bdk.load_kext_registry(repo_root)
        out: dict[str, list[str]] = {}
        for name in kext_names:
            if name not in reg:
                raise RuntimeError(f"unknown kext '{name}' in kexts/ registry")
            out[name] = list(reg[name].get("provides", []))
        return out
    _, kext_defs = bdk.resolve_device_kexts(device, repo_root=repo_root)
    return {kd["name"]: list(kd.get("provides", [])) for kd in kext_defs}


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare phone nami.debug.ifaces against kext.toml provides")
    ap.add_argument("--device", default="redfin", help="device codename under devices/ (default: redfin)")
    ap.add_argument("--kext", action="append", default=[], help="check only named kext(s) instead of full device pack")
    ap.add_argument("--input", "-i", default=None, help="file with `nami.debug.ifaces` output, or '-' for stdin")
    ap.add_argument("--live", action="store_true", help="query live phone via `pa27 sh '/var/local/bin/sctl nami.debug.ifaces'`")
    ap.add_argument("--allow-builtin", action="store_true", help="accept owner 'kernel' (for monolithic non-kext builds)")
    ap.add_argument("--json", action="store_true", help="emit JSON result")
    args = ap.parse_args()

    if bool(args.input) == bool(args.live):
        ap.error("pass exactly one of --input FILE|- or --live")

    if args.live:
        r = subprocess.run(
            ["pa27", "sh", "/var/local/bin/sctl nami.debug.ifaces"],
            capture_output=True,
            text=True,
        )
        if r.returncode != 0:
            print(f"check-kext-ifaces: ERROR: pa27 sh sctl failed: {r.stderr or r.stdout}", file=sys.stderr)
            return 2
        raw_text = r.stdout
    elif args.input == "-":
        raw_text = sys.stdin.read()
    else:
        raw_text = Path(args.input).read_text(encoding="utf-8", errors="replace")

    records = parse_ifaces_text(raw_text)
    if not records:
        print("check-kext-ifaces: ERROR: no `iface=... state=...` lines found in input", file=sys.stderr)
        return 2

    expected = load_expected_provides(
        device=args.device,
        kext_names=args.kext or None,
        repo_root=REPO_ROOT,
    )
    res = compare_ifaces(expected, records, allow_builtin=args.allow_builtin)

    if args.json:
        print(json.dumps(res, indent=2))
        return 0 if res["passed"] else 1

    print(
        f"check-kext-ifaces: {len(res['ok'])} ok, {len(res['declined'])} declined, "
        f"{len(res['rejected'])} rejected, {len(res['missing'])} missing"
    )
    for item in res["declined"]:
        print(f"  DECLINED (ok): {item['iface']} <- {item['kext']} ({item['detail']})")
    for item in res["rejected"]:
        print(f"  REJECTED:      {item['iface']} <- {item['kext']} ({item['detail']})")
    for item in res["missing"]:
        print(f"  MISSING:       {item['iface']} (expected from {item['kext']}; observed={item['observed']})")

    return 0 if res["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
