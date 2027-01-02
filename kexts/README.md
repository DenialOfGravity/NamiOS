# Kext registry

Every drop-in NamiOS `.kext` is defined here **once**, sorted by SoC family or chip type and never by phone. A phone picks the
kexts it needs by name in a short `devices/<codename>/kexts.toml`.

How to write, build, pack and release kexts: [docs/building-and-releasing-kexts.md](../docs/building-and-releasing-kexts.md).

Kexts that other people build and host are listed in [community/](community/README.md) and on the project website.

## The kexts

18 kexts are `verified` on the Pixel 5 (`redfin`) (17 logic drivers + `QcomSM7250Profile`). `NamiCoreCrypto`, `NamiAMFI` and `QcomSoC` have also run in QEMU. Two out-of-tree data-profile kexts (`QcomSM7150Profile`, `QcomSM8150Profile`) carry experimental sibling Snapdragon tables.

| Kext | What it drives | Needs |
|---|---|---|
| **`base/`: any phone** | | |
| `NamiCoreCrypto` | AES, SHA, HMAC and random numbers for the kernel (BearSSL) | – |
| `NamiAMFI` | Code-signing, sandbox and entitlement policies | – |
| **`data/qcom/`: pure-data SoC hardware profiles (`core/nami_profile`)** | | |
| `QcomSM7250Profile` | SM7250 Adreno 620 (`gpu.a6xx`) & PM8150/PM7250B/PM8150L (`pmic.qcom`) tables | – |
| `QcomSM7150Profile` | SM7150 Adreno 618 (`gpu.a6xx`) & PM6150/PM6150L (`pmic.qcom`) tables (`!in_tree`, experimental) | – |
| `QcomSM8150Profile` | SM8150 Adreno 640 (`gpu.a6xx`) & PM8150/PM8150B/PM8150L (`pmic.qcom`) tables (`!in_tree`, experimental) | – |
| **`soc/qcom/`: Qualcomm Snapdragon** | | |
| `QcomSoC` | The foundation: power, clocks, pins, I²C/SPI, UFS, USB, CPU frequency, thermal, TrustZone, SMMU, the modem processor's bring-up and link | – |
| `QcomAdrenoA6xx` | Adreno 6xx GPU | `QcomSoC` |
| `QcomDisplayMDSS` | Display controller and scaler | `QcomSoC` |
| `QcomAudioADSP` | Audio DSP, microphone, motion sensors, call audio | `QcomSoC` |
| `QcomModemIPA` | Modem services: mobile data, SIM, calls, GNSS | `QcomSoC` |
| `QcomWCN399x` | Wi-Fi and Bluetooth | `QcomSoC` |
| `QcomVenus` | Hardware video codec (profile-driven `"video.venus"`) | `QcomSoC` |
| `QcomCamera` | Camera ISP/ICP (SM7250-only) | `QcomSoC` |
| **`soc/exynos/`: Samsung Exynos / Google Tensor (GS201)** | | |
| `ExynosSoC` | Tensor G2 / Exynos foundation: ACPM IPC & S2MPG12 regulators, PMU reboot, S3C WDT, UFSHCI, USI/S3C SPI, multi-bank pinctrl GPIO & physical keys (`!in_tree`, experimental) | – |
| `ExynosSysMMU` | SysMMU v8 multi-domain IOMMU with 36-bit PA 2-level page tables & LRU display-surface slot cache (`!in_tree`, experimental) | – |
| `ExynosDisplayDECON` | DECON0 / DPP0 / DSIM0 display controller & MIPI DSI host (`!in_tree`, experimental) | – |
| `ExynosPCIeDWC` | Synopsys DesignWare PCIe Gen3 Root Complex (ELBI + DBI + iATU v2) for BCM4389 Wi-Fi 6E & Modem 5300 (`!in_tree`, experimental) | – |
| `ExynosUSB` | Synopsys DWC3 USB Ethernet gadget (CDC-ECM/CDC-NCM 1.0, `ue0`, UDP netlog; `!in_tree`, experimental) | – |
| `ExynosThermalTMU` | GS201 TMU_TOP/TMU_SUB thermal sensors, TRIMINFO 1/2-pt calibration, ACPM TMU ch9 telemetry & cooling policy (`!in_tree`, experimental) | – |
| `ExynosCPUFreq` | GS201 tri-cluster ACPM DVFS CPU frequency scaling (4× A55 + 2× A78 + 2× X1, `FREQ_REQ`/`FREQ_GET`, FVMAP; `!in_tree`, experimental) | – |
| **`periph/`: separate chips on the board** | | |
| `NamiPanelS6E3HC2` | Samsung 90 Hz OLED panel | – |
| `NamiPanelS6E3HC4` | Samsung 120 Hz LTPO OLED panel (`!in_tree`, experimental) | – |
| `NamiTouchSecTS` | Samsung touchscreen | – |
| `NamiTouchSynapticsTCM` | Synaptics TCM v1 (S3908) SPI touchscreen (`!in_tree`, experimental) | – |
| `NamiAmpCS35L41` | Cirrus speaker amplifiers | – |
| `NamiHapticDRV2624` | TI haptics driver | – |
| `NamiHapticCS40L26` | Cirrus Logic CS40L26A/B smart LRA haptics driver (`!in_tree`, experimental) | – |
| `NamiNFCST54J` | ST NFC controller | – |
| `NamiRT5514` | Realtek microphone DSP | – |
| `NamiFPC` | FPC fingerprint sensor | – |
| `NamiPMICQcom` | Qualcomm charger, buttons, torch | `QcomSoC` |
| `NamiPMICMax77759` | Maxim MAX77759 fuel gauge & charger (`!in_tree`, experimental) | – |

A dash means that the kext needs only the base kernel. GPU, display, audio, modem, Wi-Fi/Bluetooth and camera do not need one
another: they meet through `core/` and `QcomSoC` (through its versioned interface header `qcom/nami_qcom_soc.h`), and each can
be left out. Chips with a dash reach their bus through `core/nami_bus.h` and trusted apps through `core/nami_touchid.h`, so
they are not tied to Qualcomm. Leaving out or swapping a `periph/` kext does not affect the others.

## Which phone uses which

| Phone | Kexts | Status |
|---|---:|---|
| Pixel 5 (`redfin`) | 18 | verified |
| Pixel 4a 5G (`bramble`) | 16 | experimental, never booted |
| Pixel 5a (`barbet`) | 15 | experimental, never booted |
| Pixel 4a (`sunfish`) | 15 | experimental, never booted |
| Pixel 4 (`flame`) | 11 | experimental, never booted |
| Pixel 7 Pro (`cheetah`) | 13 | experimental, never booted |

The other phones have a different panel (`sofef01` or `nt37280`) and STMicro FTM5 touch. **Neither has a kext yet**, which makes
them good first contributions. Each `kexts.toml` says what it leaves out and why.

## `kext.toml`

```toml
[kext]
name = "NamiPanelMyIC"            # unique, and the same as the folder's name
version = "2.0.0"                 # strict numeric MAJOR.MINOR.PATCH (<= 23 chars, MAJOR >= kpi_abi_version)
kpi_abi_version = 2               # NAMI_KPI_ABI_VERSION in core/nami_kpi.h
category = "periph/panel"         # base | soc/<vendor> | periph/<type>
status = "experimental"           # experimental | verified
verified_on = []                  # phones (or "qemu-virt") it has run on
in_tree = false                   # true if the sources are in xnu/src/
generic = false                   # true only if it needs no particular hardware
depends = []                      # other kexts that must be in the same pack: only platform kexts (below), each one used
platform = false                  # true only for a chip layer other kexts may call directly (today QcomSoC)
# platform_abi_version = 1        # optional, only with platform = true; verified against NAMI_KEXT_PLATFORM_PROVIDE
description = "One-line summary"
feature = "screen"                # what stops working without it; the installer shows this in its "Missing kexts" warning
include_dirs = []                 # optional
extra_cflags = []                 # optional
sources = [
  "src/nami_panel_myic.c",
]
```

Paths in `sources` and `include_dirs` are looked up in the kext's own folder first, then from the root of the repository.

**Version numbers:** use strict numeric SemVer `MAJOR.MINOR.PATCH` (max 23 chars, no git-SHA suffixes) with `MAJOR >= kpi_abi_version` (`2.0.0` baseline for KPI ABI v2). Raise `PATCH` for a fix, `MINOR` for a new chip ID, device-tree binding or capability, and `MAJOR` when something that other kexts or packs rely on changes (or when `kpi_abi_version` increases). Before any release, run `--bump-versions` so every modified kext increments its version above the previous `v*` tag (`tools/mk-release.py` enforces this).

## Check and build

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync                        # names, paths, SemVer/ABI, deps; no compiler
python3 tools/build-device-kexts.py --check-versions                                  # verify modified kexts bumped version since latest v* tag
python3 tools/build-device-kexts.py --bump-versions                                   # auto-bump modified kext versions in-place
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts           # build a phone's kexts
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts --only NamiPanelS6E3HC2
```

## What a pull request touches

- **A new chip:** `kexts/periph/<type>/<Name>/`, its sources, and the `kexts.toml` of phones that have the chip.
- **A new phone:** `devices/<codename>/` only.
