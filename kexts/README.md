# NamiOS Central Kext Registry (`kexts/`)

Every NamiOS drop-in `.kext` bundle is defined **once** under `kexts/`, organized by **platform / SoC family / peripheral IC category** — never by phone model. Individual devices then select the kexts they need via a thin ~15-line `devices/<codename>/kexts.toml` manifest (`SYS-38`).

## Directory layout

```text
kexts/
├── base/                           # Device-independent generic OSS platform kexts
│   ├── NamiCoreCrypto/kext.toml    # BearSSL AES/MD5/SHA-1 + SHA-256/384/512 + HMAC DRBG
│   └── NamiAMFI/kext.toml          # AMFI/Sandbox/Quarantine MACF + XML entitlements + IOService
├── soc/
│   └── qcom/                       # Reusable Qualcomm Snapdragon IP subsystem kexts
│       ├── QcomSoC/kext.toml       # RPMh, SPMI, TLMM, GENI, FDT, UFS, USB, CPUFreq, Thermal, QSEE, PMU, SMMU/VMMU
│       ├── QcomAdrenoA6xx/kext.toml
│       ├── QcomDisplayMDSS/kext.toml
│       ├── QcomWCN399x/kext.toml
│       ├── QcomAudioADSP/kext.toml
│       ├── QcomModemIPA/kext.toml
│       └── QcomCameraVenus/kext.toml
└── periph/                         # Independently optional / swappable board peripheral ICs
    ├── panel/NamiPanelS6E3HC2/kext.toml
    ├── touch/NamiTouchSecTS/kext.toml
    ├── audio/NamiAmpCS35L41/kext.toml
    ├── audio/NamiRT5514/kext.toml
    ├── haptic/NamiHapticDRV2624/kext.toml
    ├── nfc/NamiNFCST54J/kext.toml
    ├── bio/NamiFPC/kext.toml
    └── pmic/NamiPMICQcom/kext.toml
```

## Inter-kext dependency graph

Every peripheral IC kext registers through versioned `NAMI_ABI_HEADER` ops tables in `core/` (`qcom -> periph: 0`, enforced by `tools/check-nami-abi.py` and `tools/tests/test_nami_kext.py`), so any peripheral IC can be swapped or omitted cleanly per device:

- `NamiCoreCrypto`, `NamiAMFI` → base kernel only (`generic = true`)
- `QcomSoC` → base kernel only (0 peer imports)
- `QcomAdrenoA6xx` ↔ `QcomDisplayMDSS` → `QcomSoC`
- `QcomCameraVenus` → `QcomSoC`
- `QcomAudioADSP` ↔ `QcomModemIPA` → `QcomSoC`
- `QcomWCN399x` → `QcomSoC`, `QcomModemIPA`
- `NamiPanelS6E3HC2` → base kernel only
- All other `Nami*` peripheral ICs → `QcomSoC`

## `kext.toml` schema

```toml
[kext]
name = "NamiPanelMyIC"            # Globally unique kext bundle name (matches directory name)
version = "1.0.0"                 # Per-kext semver (independent of kernel KPI ABI)
kpi_abi_version = 1               # Must match core/nami_kpi.h NAMI_KPI_ABI_VERSION
category = "periph/panel"         # base | soc/<vendor> | periph/<subsystem>
status = "experimental"           # experimental | verified
verified_on = []                  # Device codenames (or "qemu-virt") where verified
in_tree = false                   # true for drivers under xnu/src/ built with XNU EXPORT_HDRS; false for standalone SDK kexts
generic = false                   # true only for hardware-independent platform kexts
depends = []                      # Names of other kexts required in the same device pack
description = "One-line summary"
include_dirs = []                 # Optional: repo-root-relative OR kext-dir-relative (e.g. "include")
extra_cflags = []                 # Optional: extra clang flags
sources = [                       # Repo-root-relative ("xnu/src/...") OR kext-dir-relative ("src/...")
  "src/nami_panel_myic.c",
]
```

**Path resolution:** `tools/build-device-kexts.py` resolves each entry in `sources` and `include_dirs` against the kext's own directory (`kexts/<category>/<Name>/`) first and falls back to the repository root (`xnu/src/...`). Existing in-tree XNU drivers keep their sources under `xnu/src/...`; new standalone or out-of-tree kexts can keep their `.c`/`.cpp` sources directly inside `kexts/<category>/<Name>/src/`.

## Versioning conventions

- **`NAMI_KPI_ABI_VERSION` (`kpi_abi_version`):** integer ABI contract between the generic `NAMI_NO_DRIVERS=1` base kernel (`core/nami_kpi.h`) and every `.kext`. Bump only on breaking changes to `core/nami_kpi` or `struct nami_kext_meta` / `NAMIKEXT` manifest layout.
- **Per-kext `version` (semver `MAJOR.MINOR.PATCH`):** tracks driver-level changes independently of the base kernel:
  - `PATCH`: bug fixes with no behavior or board-property changes
  - `MINOR`: new chip IDs, FDT bindings, or backward-compatible capabilities
  - `MAJOR`: breaking changes to a kext's own exported peer symbols or behavior

## Validating and building

```bash
# Validate the central registry and every device's kexts.toml (dependency closure, paths, XNU config_nami_* sync):
python3 tools/build-device-kexts.py --all-devices --check-sync

# Build & prelink-verify a device's drop-in .kext pack against NAMI_NO_DRIVERS=1:
python3 tools/build-device-kexts.py --device redfin --out ./dist/redfin-kexts
python3 tools/build-device-kexts.py --device sunfish --out ./dist/sunfish-kexts

# Incremental check of a single kext (1-3 s):
python3 tools/build-device-kexts.py --device redfin --only NamiPanelS6E3HC2 --out ./dist/redfin-panel
```

## Ownership & PR scope (`.github/CODEOWNERS` guidance)

Organizing kexts by vendor/IC lets contributors own their driver without touching other devices:
- Adding a new peripheral IC driver touches only `kexts/periph/<type>/<Name>/` (plus `devices/<your-phone>/kexts.toml`).
- Adding a new phone touches only `devices/<codename>/` (selecting existing kexts by name).
- Optional `.github/CODEOWNERS` entries can map `kexts/periph/<type>/<Name>/` and `devices/<codename>/` directly to subsystem or device maintainers.

See [docs/building-and-releasing-kexts.md](../docs/building-and-releasing-kexts.md) and [docs/porting-to-your-device.md](../docs/porting-to-your-device.md) for the full driver authoring and release guides.
