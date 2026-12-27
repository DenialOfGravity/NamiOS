# SYS-38: Central kexts/ registry and thin per-device kexts.toml manifests

| | |
|---|---|
| State | done |
| Owner | SYS-38/antigravity |
| Branch | `task/SYS-38` (worktree `~/wt27/SYS-38`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (replaces duplicated per-device source lists with a single canonical `kexts/` registry organized by base / SoC family / peripheral IC category plus thin ~15-line `devices/<codename>/kexts.toml` selection manifests for `redfin`, `bramble`, `barbet`, `sunfish`, and `flame`, eliminating copy-paste drift and cross-device PR conflicts before external device ports arrive) / 2/5 |
| Phone use | none (100% host-only: `kexts/` manifests, `devices/*/kexts.toml`, `tools/build-device-kexts.py`, `tools/tests/test_nami_kext.py`, CI, and docs; zero kernel source edits) |
| Owner needed | no |
| Depends on | `SYS-34` (done — 17 modular drop-in kexts and `build-device-kexts.py --check-sync`) |
| Related | `SYS-29`, `SYS-31`, `SYS-33`, `SYS-34`, `SYS-37` |
| Learnings | `tooling`, `build` |
| Visual check | no |
| Kernel changes | none (zero changes to `xnu/src/`) |

## Problem

Today [devices/redfin/kexts.toml](../devices/redfin/kexts.toml) defines all 17 kexts inline — including every `.c`/`.cpp`
source path, `include_dirs`, `extra_cflags`, `version`, and `depends` (~220 lines). The four experimental sibling device
packs (`devices/{bramble,barbet,sunfish,flame}/`) do not yet have a `kexts.toml` at all.

If each new device copies 220 lines of `[[kext]]` definitions into `devices/<codename>/kexts.toml`:
- Every time a shared kext (`QcomSoC`, `QcomAdrenoA6xx`, `NamiAmpCS35L41`, `NamiCoreCrypto`, etc.) adds or renames a
  source file or bumps its version, every device manifest drifts out of sync.
- External contributors adding a new phone or a new peripheral IC collide on shared files instead of touching only
  `devices/<codename>/` and their new IC folder.

## Goal

1. **Central `kexts/` registry (each kext defined once, by vendor/IP/IC — never by phone):**
   Create a clean top-level `kexts/` catalog where each kext has its own `kext.toml` (defining `name`, `version`,
   `kpi_abi_version`, `category`, `description`, `in_tree`, `generic`, `depends`, `sources`, `include_dirs`,
   `extra_cflags`, and optional `verified_on` / `status` metadata):
   ```text
   kexts/
   ├── README.md
   ├── base/
   │   ├── NamiCoreCrypto/kext.toml
   │   └── NamiAMFI/kext.toml
   ├── soc/
   │   └── qcom/
   │       ├── QcomSoC/kext.toml
   │       ├── QcomAdrenoA6xx/kext.toml
   │       ├── QcomDisplayMDSS/kext.toml
   │       ├── QcomWCN399x/kext.toml
   │       ├── QcomAudioADSP/kext.toml
   │       ├── QcomModemIPA/kext.toml
   │       └── QcomCameraVenus/kext.toml
   └── periph/
       ├── panel/NamiPanelS6E3HC2/kext.toml
       ├── touch/NamiTouchSecTS/kext.toml
       ├── audio/NamiAmpCS35L41/kext.toml
       ├── audio/NamiRT5514/kext.toml
       ├── haptic/NamiHapticDRV2624/kext.toml
       ├── nfc/NamiNFCST54J/kext.toml
       ├── bio/NamiFPC/kext.toml
       └── pmic/NamiPMICQcom/kext.toml
   ```
   *(Keep existing `.c`/`.cpp` driver sources at their current `xnu/src/...` paths in this task so zero kernel files move
   and open branches such as `SYS-04`, `SYS-06`, `SYS-07`, `PWR-03`, `PWR-26`, and `TEL-09` have zero merge conflicts.
   Out-of-tree or future kexts may also place sources relative to their own `kexts/.../<Name>/` directory.)*

2. **Thin per-device selection manifests (`devices/<codename>/kexts.toml`):**
   - Convert `devices/redfin/kexts.toml` to a thin selection manifest referencing kext names from `kexts/`:
     ```toml
     [pack]
     device = "redfin"
     soc = "sm7250"
     kpi_abi_version = 1

     kexts = [
       "NamiCoreCrypto", "NamiAMFI",
       "QcomSoC", "QcomAdrenoA6xx", "QcomDisplayMDSS", "QcomWCN399x",
       "QcomAudioADSP", "QcomModemIPA", "QcomCameraVenus",
       "NamiPanelS6E3HC2", "NamiTouchSecTS", "NamiAmpCS35L41",
       "NamiHapticDRV2624", "NamiNFCST54J", "NamiFPC", "NamiPMICQcom", "NamiRT5514",
     ]
     ```
   - Add thin experimental `kexts.toml` manifests for `devices/bramble/`, `devices/barbet/`, `devices/sunfish/`, and
     `devices/flame/` selecting the appropriate shared kexts (omitting Pixel 5–only ICs like `NamiRT5514` and
     `NamiPanelS6E3HC2` where panels differ, documented clearly as experimental).
   - Support backward-compatible optional inline `[[kext]]` overrides in a device's `kexts.toml` only if needed, while
     making the catalog `kexts = [...]` list the canonical format.

3. **Multi-device validation in `tools/build-device-kexts.py` & CI:**
   - Update `tools/build-device-kexts.py` to discover all `kexts/**/kext.toml` definitions (rejecting duplicate kext
     names, missing source/include paths, or unknown `depends`) and resolve each `devices/<codename>/kexts.toml`
     against the registry.
   - Add `--all-devices` (and keep `--device redfin` working identically) to `--check-sync`, verifying for **every**
     device pack that:
     - every listed kext exists in `kexts/`,
     - every `depends` target of every selected kext is also present in the device's `kexts = [...]` list (catching
       missing dependency mistakes before compile time!),
     - `redfin` (or the union of in-tree `kexts/`) stays 100% in sync with XNU's `config_nami_{drivers,corecrypto,amfi}`
       entries in `xnu/src/{bsd,iokit,libkern}/conf/files*`.
   - Update `.github/workflows/ci.yml` to run `python3 tools/build-device-kexts.py --all-devices --check-sync`.
   - Update `docs/building-and-releasing-kexts.md`, `docs/porting-to-your-device.md`, `CONTRIBUTING.md`, `README.md`, and
     `kexts/README.md` with the registry layout, versioning conventions (`NAMI_KPI_ABI_VERSION` vs per-kext semver),
     and `.github/CODEOWNERS` guidance (do NOT edit guarded `tools/hooks/*` files).

## Steps

1. **Create the central `kexts/` registry (17 `kext.toml` files + `kexts/README.md`):**
   - Extract the 17 existing `[[kext]]` definitions from `devices/redfin/kexts.toml` verbatim into
     `kexts/{base,soc/qcom,periph/*}/<Name>/kext.toml`, preserving exact `sources`, `include_dirs`, `extra_cflags`,
     `depends`, `version`, and `in_tree` fields.
   - Support both repo-root-relative paths (`xnu/src/...`) and kext-dir-relative paths (`src/...`) in the loader so
     future out-of-XNU kexts work seamlessly too.

2. **Convert `devices/redfin/kexts.toml` and add thin manifests for `bramble`, `barbet`, `sunfish`, `flame`:**
   - Replace `devices/redfin/kexts.toml`'s inline blocks with `[pack]` + `kexts = [...]`.
   - Add clean experimental `kexts.toml` files for `bramble`, `barbet`, `sunfish`, and `flame`, accurately reflecting
     each device's shared Qualcomm IP blocks and peripheral ICs (never fabricating unverified panel/IC bindings — omit
     unknown panel ICs with a clear comment so FDT/simple-fb or a future panel kext can plug in).

3. **Update `tools/build-device-kexts.py`, `tools/mk-release.py` (if needed), and `.github/workflows/ci.yml`:**
   - Implement `load_kext_registry()` and `--all-devices --check-sync` (enforcing dependency closure per device, zero
     duplicate kext names, all source/include paths present, and `config_nami_*` sync).
   - Verify `python3 tools/build-device-kexts.py --device redfin --out /tmp/sys38-kexts` compiles and prelink-verifies
     all 17 `redfin` kexts identically to before (`NAMI_NO_DRIVERS=1`, 0 unresolved, 0 disallowed private symbols), and
     also verify `sunfish` and `flame` thin packs compile and prelink-verify cleanly against `NAMI_NO_DRIVERS=1`!

4. **Host tests & docs:**
   - Add unit tests in `tools/tests/test_nami_kext.py` verifying registry loading, duplicate-name rejection, missing
     dependency rejection in a device's `kexts.toml`, `--all-devices --check-sync`, and building both `redfin` (17
     kexts) and a sibling subset pack (`sunfish`).
   - Run full host checks: `python3 tools/build-device-kexts.py --all-devices --check-sync`, `python3 tools/validate-repo.py`,
     `python3 tools/check-nami-abi.py --check`, `python3 tools/layer-audit.py --check --source-only`,
     `python3 -m unittest discover -s tools/tests -p 'test_*.py'`, `python3 -m pytest -q installer/tests`, and
     `python3 tools/mk-release.py` dry build into `/tmp/`.
   - Update docs (`kexts/README.md`, `docs/building-and-releasing-kexts.md`, `docs/porting-to-your-device.md`,
     `CONTRIBUTING.md`, `README.md`) and `.github/workflows/ci.yml`.

## Done when

- Central `kexts/` registry holds all 17 canonical `kext.toml` definitions (`base/`, `soc/qcom/`, `periph/*/`), and all
  5 device packs (`redfin`, `bramble`, `barbet`, `sunfish`, `flame`) use thin name-only `devices/<codename>/kexts.toml`
  manifests.
- `python3 tools/build-device-kexts.py --all-devices --check-sync` passes across all 5 devices (verifying dependency
  closure, file existence, and `config_nami_*` sync).
- `redfin` (17 kexts), `sunfish`, and `flame` packs all compile and prelink-verify cleanly against `NAMI_NO_DRIVERS=1`
  with 0 unresolved symbols, and `tools/mk-release.py` builds a clean OSS release pack.
- All host tests & audits pass (`tools/tests`, `installer/tests`, `validate-repo.py`, `check-nami-abi.py`,
  `xnu-diff-audit.py`), with zero edits to `xnu/src/` or guarded `tools/hooks/*`.

## Stop and report if

- A `pa27` or hook test assumes the old inline `[[kext]]` schema in `devices/redfin/kexts.toml` outside this task's
  file list: update every non-guarded caller in this task, and report clearly if a guarded file needs an owner patch.
- Never move `xnu/src/` files in this task, never flash the phone, and never push to GitHub without owner approval.

## Result log
- 2026-12-27 22:21 SYS-38/antigravity [r27-sys04-6 (1E01442F)]: started host-only work in ~/wt27/SYS-38 (SYS-04 holds exclusive phone lease, so worktree created without phone lease); read learnings tooling L73/L74/L75 and build L9; auditing all kexts.toml callers and docs next
- 2026-12-27 22:30 SYS-38/antigravity [r27-sys04-6 (1E01442F)]: merged: task/SYS-38 (f22e7e54, merge c921b1e8); host-only verified: central kexts/ registry (17 canonical kext.toml files across base/, soc/qcom/, periph/*/), thin name-only devices/{redfin,bramble,barbet,sunfish,flame}/kexts.toml manifests, build-device-kexts.py load_kext_registry() + --all-devices --check-sync (dep closure + XNU config_nami_* sync), CI & docs updated; passed --all-devices --check-sync, validate-repo.py, check-nami-abi.py, layer-audit.py --source-only, xnu-diff-audit.py, pa27 names --check, installer/tests (24/24), tools/tests (50/50 incl. redfin 17 / sunfish 13 / flame 12 prelink against NAMI_NO_DRIVERS=1), and mk-release.py dry build into /tmp/ (6 artifacts, excluding pre-existing UNLICENSED_BINS)
