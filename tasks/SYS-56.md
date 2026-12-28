# SYS-56: KPI ABI v2 cutover, kext 2.0.0 versioning, release auto-bump automation, and SDK update

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-56` |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (executes the clean `NAMI_KPI_ABI_VERSION = 2` cutover, stamps SemVer `2.0.0` into every kext & manifest, automates and enforces per-kext version increments on releases so the installer Kext Manager detects updates cleanly, and ships full KPI v2 + versioning tooling in `nami-kext-sdk`) / 3/5 |
| Phone use | light (host unit tests, SDK export & cross-compile check, full audits, plus 1 Pixel 5 `pa27 cycle` RAM-boot on `NAMI_NO_DRIVERS=1` KPI v2 kernel + 18/18 KPI v2 `@2.0.0` kexts) |
| Owner needed | no |
| Depends on | `SYS-55` (wait until `SYS-55` merges to `main` before branching/implementing so `nami_kpi.h`, `nami-core.exports`, and `kext.toml` changes stack cleanly) |
| Related | SYS-43, SYS-48, SYS-49, SYS-52, SYS-55, INS-06 |
| Learnings | `build`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | `xnu/src/bsd/dev/nami/core/{nami_kpi.{h,c},nami_kext.h}`, `xnu/src/osfmk/arm64/nami_gic_spi.h`, `xnu/src/osfmk/platform/nami/nami_gic_spi.c`, `xnu/src/iokit/Kernel/arm/nami/NamiVideoMMU.cpp`, `tools/nami-core.exports`, `kexts/**/kext.toml`, `devices/*/kexts.toml`, `tools/{build-device-kexts.py,mk-nami-kext.py,nami-kext-link.py,mk-release.py,layer-audit.py}`, `tools/kext-sdk/`, `tools/tests/`, `.github/workflows/ci.yml`, `AGENTS.md`, `docs/building-and-releasing-kexts.md`, `kexts/README.md` |

## Problem

1. `NAMI_KPI_ABI_VERSION` is still `1u` with 13 deprecated v1 compatibility shims under `#if NAMI_KPI_ABI_V1_COMPAT`, even though `SYS-52` already proved zero deprecated imports across all 20 registry kexts and the standalone SDK.
2. Every in-tree kext currently has `version = "1.0.0"` in `kexts/**/kext.toml` and never increments across releases, forcing `installer/kexts.py` to fall back to raw SHA-256 comparison instead of clean SemVer update detection (`_number(f.version) < _number(new["version"])`).
3. `tools/build-device-kexts.py` passes `(name, version)` to `mk-nami-kext.py` (which stamps `__DATA_CONST,__nami_kext_meta`), but does not store `"version"` or `"kpi_abi_version"` inside `kexts-manifest.json`'s `kext_entries`, does not enforce SemVer/ABI consistency, and has no automated check/bump workflow when kexts are updated for a release.
4. `tools/mk-release.py` does not verify that kexts modified since the previous release tag incremented their version numbers, and `nami-kext-sdk` does not yet ship KPI v2 headers, `--kext-toml` version stamping, or the 3 missing driver headers (`NamiSurface.h`, `NamiTrace.h`, `SweetMotion.h`).

## Scope & Design

### Part 1: Clean `NAMI_KPI_ABI_VERSION = 2u` cutover
- Follow the 1-step checklist in `docs/building-and-releasing-kexts.md`:
  - Remove `#if NAMI_KPI_ABI_V1_COMPAT` blocks in:
    - `xnu/src/bsd/dev/nami/core/nami_kpi.h` and `xnu/src/bsd/dev/nami/core/nami_kpi.c`
    - `xnu/src/osfmk/arm64/nami_gic_spi.h` and `xnu/src/osfmk/platform/nami/nami_gic_spi.c`
    - `xnu/src/iokit/Kernel/arm/nami/NamiVideoMMU.cpp`
  - Drop the removed v1 compatibility symbols from `tools/nami-core.exports`.
  - Bump `#define NAMI_KPI_ABI_VERSION 2u` in `xnu/src/bsd/dev/nami/core/nami_kpi.h` and fallback `#define NAMI_KPI_ABI_VERSION 2u` in `xnu/src/bsd/dev/nami/core/nami_kext.h`, plus `NAMI_KPI_ABI_VERSION_DEFAULT = 2` in `tools/nami-kext-link.py`.
  - Update every `kexts/**/kext.toml` (all 20 registry kexts) and every `devices/*/kexts.toml` to:
    - `kpi_abi_version = 2`
    - `version = "2.0.0"` (in every `kexts/**/kext.toml`)
  - Update `tools/layer-audit.py`, `tools/tests/test_nami_kext.py`, `tools/tests/test_sys52_sdk_v2_guard.py`, `tools/tests/sample_kext/*.c`, and `installer/tests/` to expect KPI ABI `2` and zero v1 shims.

### Part 2: Version stamping & validation in `tools/build-device-kexts.py`
- Enforce strict numeric SemVer `MAJOR.MINOR.PATCH` (e.g. `2.0.0`, `2.0.1`, max 23 chars) on every `kext.toml` — keeping embedded `NAMI_KEXT_META.version` clean `X.Y.Z` so `installer/kexts.py`'s `_number()` comparison stays unambiguous (never appending hex git SHAs into `NAMI_KEXT_META.version`).
- Enforce `kpi_abi_version == NAMI_KPI_ABI_VERSION` (read from `core/nami_kpi.h`) and `MAJOR >= kpi_abi_version` (so KPI v2 kexts are `2.x.y`).
- Always stamp `(name, version)` from `kext.toml` into `__DATA_CONST,__nami_kext_meta`, verify via `nami-kext-link.py` that the built `.kext` binary's embedded `name`, `version`, and `kpi_abi_version` match `kext.toml`, and record `"version"` and `"kpi_abi_version"` inside every entry of `kexts-manifest.json` (`kext_entries`, including `--only` preserved entries).

### Part 3: Automated release kext version increment & enforcement
- Implement a clean, reusable version checker & bumper (e.g. `tools/kext-version.py` or flags on `tools/build-device-kexts.py` — `--check-versions [--since REF]` and `--bump-versions [--since REF]`):
  - Default `--since` auto-detects the latest `v*` git tag (`git describe --tags --abbrev=0 --match 'v*'`), or accepts an explicit tag/commit ref.
  - For each registry kext (`kexts/**/kext.toml`):
    - Inspects `git diff <since>..HEAD` over the kext's declared `sources` and its `kext.toml` (and detects if `kpi_abi_version` changed vs `<since>`).
    - Compares current `version` in `HEAD` against `<since>`'s `version` in `kext.toml` (or treats newly added kexts as already versioned at their initial `MAJOR.MINOR.PATCH`).
    - **`--check-versions`**: exits non-zero listing every kext whose sources/manifest changed since `<since>` without an incremented `version` (strictly greater SemVer tuple than `<since>`), or whose `MAJOR < kpi_abi_version`.
    - **`--bump-versions`**: updates `version = "..."` in-place in `kexts/**/kext.toml` for every modified kext that has not already been bumped since `<since>` (`X.Y.Z -> X.Y.(Z+1)`, or `<abi>.0.0` if `kpi_abi_version` increased) and prints a concise summary table (`KextName: 2.0.0 -> 2.0.1`).
- Wire into **`tools/mk-release.py`**:
  - Before packaging a release, run the version check against the previous `v*` release tag (overridable via `--since-tag TAG` or `--no-version-check` for local dry-runs), failing closed with the exact bump command if any updated kext still carries its previous release's version.
  - Verify each compiled `.kext` binary's embedded `version` and `kpi_abi_version` match `kext.toml` and the release's base kernel KPI ABI.
- Wire into **CI, hooks, and project rules**:
  - `.github/workflows/ci.yml`: run SemVer + `kpi_abi_version == NAMI_KPI_ABI_VERSION` check on every push/PR (`build-device-kexts.py --all-devices --check-sync` already runs in CI and Stop hooks — include the SemVer + ABI validation there so every agent gets instant feedback).
  - `AGENTS.md`, `docs/building-and-releasing-kexts.md`, `kexts/README.md`, `kexts/community/README.md`: document KPI v2 (`2.0.0` baseline), strict SemVer, and the mandatory release version-bump rule + command.

### Part 4: Full KPI v2 & versioning support in `nami-kext-sdk`
- Update `tools/mk-nami-kext.py`:
  - `export_nami_kext_sdk()`: export KPI v2 headers + `kpi-exports.txt`, `kpi_abi_version: 2` in `nami-kext-sdk.json`, and also export the missing public driver headers (`NamiSurface.h`, `NamiTrace.h`, `SweetMotion.h` — filtered through `_copy_headers` so zero private emails or proprietary files enter).
  - Add `--kext-toml PATH` support to `mk-nami-kext.py` (shipped inside `nami-kext-sdk/tools/`) so out-of-tree kext authors can build directly from their `kext.toml` with automatic SemVer validation, `kpi_abi_version` matching against `nami-kext-sdk.json`, and `NAMI_KEXT_META(name, version)` stamping.
  - Ship the version bump/check utility (or `--bump-version` / `--check-version` helper in `mk-nami-kext.py` / `kext-version.py`) inside `nami-kext-sdk/tools/` so third-party kext repos have the exact same release version-increment workflow.
- Update `tools/kext-sdk/README.md` with KPI v2 (`2.0.0`), `--kext-toml` / `--bundle-meta` stamping, and release version-bump usage.

## Verification

1. **Host-only checks (mandatory):**
   - Unit tests for SemVer validation, `--check-versions`, `--bump-versions` (on synthetic temporary git repos with tags, modified kext, unmodified kext, newly added kext, ABI bump), `mk-release.py` version-check gate, and `mk-nami-kext.py --kext-toml` inside an exported `nami-kext-sdk`.
   - `python3 -m unittest discover -s tools/tests` and `pytest installer/tests/`.
   - All audits:
     - `python3 tools/layer-audit.py --check` (monolithic + `--kexts`, `0` violations, `0` allow-list entries)
     - `python3 tools/check-nami-abi.py --check`
     - `python3 tools/build-device-kexts.py --all-devices --check-sync`
     - `python3 tools/build-device-kexts.py --device redfin` (verifies all 18 kexts build with `abi=2` and `version=2.0.0` and prelink cleanly against the new KPI v2 `NAMI_NO_DRIVERS=1` kernel; also verify an intentionally v1-tagged kext is rejected by both `nami-kext-link.py` and in-kernel `nami_kext.c`).
     - `python3 tools/mk-nami-kext.py --export-sdk /tmp/test-sdk` + build a standalone `!in_tree` kext from that SDK using `--kext-toml`, confirming `abi=2` and stamped version.
     - `python3 tools/xnu-diff-audit.py --check`
2. **Real-phone verification on Pixel 5 (`redfin`, RAM boot only via `pa27 cycle`):**
   - Build fresh KPI v2 `NAMI_NO_DRIVERS=1` kernel + 18/18 KPI v2 `@2.0.0` kexts and RAM-boot (`verified (userland)`).
   - Confirm `sysctl nami.board.kexts` reports all 18 kexts loaded at `@2.0.0` (`abi=2`), zero rejections, zero panics, and full iOS 27.3 UI/driver health.
   - Confirm `pa27 merge-check SYS-56` passes. Do NOT flash `boot_a`, do NOT push to GitHub, do NOT publish a release.

## Acceptance Criteria

- [ ] `NAMI_KPI_ABI_VERSION == 2u`, all `#if NAMI_KPI_ABI_V1_COMPAT` shims removed, and all 20 registry kexts + all device manifests updated to `kpi_abi_version = 2` and `version = "2.0.0"`.
- [ ] `tools/build-device-kexts.py` enforces SemVer + ABI match, stamps `version` into every `.kext` binary (`__DATA_CONST,__nami_kext_meta`), verifies the built binary, and records `version` + `kpi_abi_version` in `kexts-manifest.json`.
- [ ] Automated `--check-versions` / `--bump-versions` tooling exists, is wired into `tools/mk-release.py` and CI, is covered by unit tests, and is documented in `AGENTS.md`, `docs/building-and-releasing-kexts.md`, and `kexts/README.md`.
- [ ] `nami-kext-sdk` exports KPI v2 headers (including `NamiSurface.h`, `NamiTrace.h`, `SweetMotion.h`), `kpi_abi_version = 2`, `--kext-toml` stamping, and version-bump tooling + README docs.
- [ ] All audits and host tests pass, and Pixel 5 RAM-boot reaches `verified (userland)` with 18/18 KPI v2 `@2.0.0` kexts.

## Result log
- 2026-12-28 18:26 SYS-56/gemini-neon [r27-sys55-1 (2745FDFC)]: cdda1dec: implemented KPI ABI v2 cutover, kext 2.0.0 SemVer stamping/validation, tools/kext_version.py + mk-release.py gate, and SDK v2 --kext-toml; host tests (185 installer + 142 tools) & audits pass (host-only). Learnings read: build L14-L18/L20-L25, kernel L32, tooling L69, boot L8-L9. Next: build KPI v2 NAMI_NO_DRIVERS=1 + full XNU kernels, build 18/18 @2.0.0 kexts, re-run full tests & audits, and RAM-boot Pixel 5.
- 2026-12-28 18:34 SYS-56/gemini-neon [r27-sys56-1 (0EC03491)]: task/SYS-56 (cdda1dec) ready for coordinator review/merge (not merged, not pushed, not flashed): KPI ABI v2 cutover (NAMI_KPI_ABI_VERSION=2u, 0 v1 compat shims/exports), all 20 registry kexts @2.0.0 & 5 device packs at abi=2, strict SemVer + binary verification in build-device-kexts.py & mk-release.py, tools/kext_version.py (--check-versions/--bump-versions), and KPI v2 nami-kext-sdk (--kext-toml + kext_version.py + SYS-55 IOKit headers). Verified (userland): Pixel 5 RAM-booted r27-sys56-1 (kern.uuid 0EC03491-D245-39A8-B1FF-139DE44C7B0D, 18/18 @2.0.0 abi=2 kexts loaded, rejected=0, 0 panics, 0 CRASH, SpringBoard uiprobe 20 targets, Wi-Fi en0 UP, 90 Hz display). Host: 185/185 installer/tests, 142/142 tools/tests (incl. full live KPI v2 kext/SDK/v1-rejection tests), check-nami-abi, layer-audit (monolithic + --kexts), build-device-kexts --all-devices --check-sync & --check-versions, xnu-diff-audit, validate-repo, build-site, secret-scan, and pa27 merge-check SYS-56 all PASS.
- 2026-12-28 18:46 coordinator/antigravity [r27-sys57-1 (56A51525)]: merged: task/SYS-56 (cdda1dec) into main; Pixel 5 r27-sys56-1 verified (userland) with 18/18 @2.0.0 abi=2 kexts, 142/142 tools/tests + 185/185 installer/tests, 0 layer-audit violations/allow-list
