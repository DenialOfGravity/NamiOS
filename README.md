<div align="center">

<img src="docs/assets/logo.svg" alt="NamiOS" width="440">

<h3>NamiOS — Native iOS 27.3 on Qualcomm Snapdragon (Pixel 5 reference device)</h3>

[Status](#status) · [Modular design](#modular-design) · [Porting to your device](#porting-to-your-device) · [Building & releasing kexts](#building-creating-and-releasing-kexts) · [How it works](#how-it-works) · [Architecture](docs/namios-architecture.md) · [Tasks](tasks/INDEX.md) · [Layout](#layout)

<img src="docs/assets/hero.webp" alt="NamiOS (iOS 27.3) on a Pixel 5: App Library, Home Screen and Control Centre" width="900">

</div>

**NamiOS** is a modular, multi-device native port of iOS 27.3 (`24C69`) to ARM64 Android hardware, using the
Google Pixel 5 (`redfin`, Qualcomm Snapdragon 765G) as its primary reference device. It boots a single **board-agnostic
ARM64 boot shim and device-agnostic XNU kernel** (`MACHINE_CONFIG=NAMI`, zero hardcoded board facts, proven booting
with `0/52` hardware drivers on QEMU `virt`) — discovering hardware from the bootloader's live Linux FDT and
declarative per-device packs (`devices/<codename>/device.toml`) across versioned, strictly one-way
`core/` ← `qcom/` / `periph/` driver interconnects and a standalone Adreno Metal driver (`NamiMetal.bundle`).

| | |
|---|---|
| **Reference device** | Google Pixel 5 (`redfin`) — Snapdragon 765G (SM7250), Adreno 620, 8 GB RAM |
| **iOS build** | iOS 27.3 (`24C69`), declarative iOS persona & ADT overrides (Pixel 5 default: `iPhone12,3` / `D421AP`) |
| **Kernel** | Generic XNU `xnu-12377.121.6` + NamiOS (`MACHINE_CONFIG=NAMI`, live FDT + `/chosen/nami-board`, 31/31 versioned `nami_*_ops` ABIs, `nami.*` sysctls, `Nami*` IOKit) |
| **GPU** | **NamiMetal** (`metal/` → `NamiMetal.bundle`, standalone Adreno Metal driver on Mesa 25.0.7) + runtime Adreno A6xx catalog & dynamic `NamiGPUCaps` handshake |

> [!WARNING]
> Work in progress, not a daily driver. No prebuilt images are provided; flashing the wrong partition can brick the
> phone or wipe your data.

<div align="center">
<img src="docs/assets/gallery.webp" alt="Settings, Clock and Touch ID settings on a Pixel 5" width="900">
</div>

## Status

As of 27 December 2026. Live work and priorities live in [tasks/INDEX.md](tasks/INDEX.md) and
[docs/devices/redfin.md](docs/devices/redfin.md).

### Working

| Subsystem | Details |
|---|---|
| **Boot & storage** | Boots from the Pixel's boot slot (and RAM-boot via `fastboot`), all 8 cores (AMP), R/W APFS rootfs, USB Ethernet |
| **UI & system apps** | Lock Screen, Home Screen, Control Centre, widgets, Settings, Safari, Photos, Maps, Notes, Clock, Calendar |
| **Display & touch** | 90 Hz OLED scanout, touchscreen, brightness slider, Auto-Brightness |
| **Graphics** | Hardware-accelerated Metal on Adreno 620, Liquid Glass, 3D wallpapers |
| **Wi-Fi** | WPA2 networks with automatic reconnect after reboot |
| **Cellular** | Physical SIM + PIN unlock, VoLTE and 3G voice calls, SMS, MMS, LTE mobile data |
| **Touch ID** | Rear fingerprint sensor enrollment/unlock and passcode |
| **Audio & haptics** | Stereo speakers, microphone, system haptics |
| **Sensors & flashlight** | Accelerometer, gyroscope, compass, barometer, proximity, ALS, Control Centre torch |
| **Location** | Hardware GNSS/GPS (GPS, Galileo, GLONASS, BeiDou) and Wi-Fi positioning |
| **Power** | Charging, battery fuel gauge, auto-lock, CPU idle and AOSS system sleep |
| **HEIC images** | Single-tile and multi-tile (`>512 px`) HEIC decoding via software VideoToolbox and `AppleM2ScalerCSCDriver` |

### Partial

| Subsystem | Working | Missing / broken |
|---|---|---|
| **Apple Account & App Store** | Apple Account in Settings (with device list), App Store sign-in, search, downloading/installing apps (`STDRDL` redownloads and free `STDQ` Get), and running downloaded App Store apps (auto-decrypted and CodeDirectory re-hashed on-device) via `sapd` + exec-time shim (no modified Apple binaries on disk) | iCloud sync/menus (requires FairPlay Absinthe/SEP) |
| **Bluetooth** | Pairing and A2DP audio playback | Audio was glitchy in the last hands-on test |
| **Camera** | Camera ISP/clocks/torch come up; test build detected sensors | Working preview and photo capture ([SYS-04](tasks/SYS-04.md)) |
| **Hardware video** | Venus driver up; H.264/HEVC hardware decode verified in test builds | Decoder plugin source in this repo; encoder verification ([SYS-04](tasks/SYS-04.md)) |
| **NFC** | ST54J controller probes and initializes over I2C | `nfcd` / CoreNFC tag reading in iOS ([SYS-06](tasks/SYS-06.md)) |

### Open work

- **Camera capture & Venus video decode userland packaging/polish** ([SYS-04](tasks/SYS-04.md))
- **NFC userland (`nfcd` / CoreNFC)** ([SYS-06](tasks/SYS-06.md))
- **Bluetooth A2DP glitch fixes & HFP/BLE polish** ([SYS-07](tasks/SYS-07.md))
- **Wi-Fi calling** ([TEL-07](tasks/TEL-07.md)) and **cellular IPv6 / Dual-SIM** ([TEL-09](tasks/TEL-09.md))
- **Standby battery life** — cutting Wi-Fi wakeups during AOSS sleep ([PWR-03](tasks/PWR-03.md), [PWR-24](tasks/PWR-24.md))
- **GPU stability, 4x MSAA, and Metal 3/4 gaps** ([GPU-47](tasks/GPU-47.md)–[GPU-55](tasks/GPU-55.md))
- **CoreAnimation frame pacing** with hardware presentation timestamps ([DSP-18](tasks/DSP-18.md))

## Modular design

NamiOS is engineered so one generic boot shim, one generic XNU kernel binary, and pluggable driver families can target
multiple ARM64 devices without forking XNU or hardcoding per-phone constants (`SYS-11`–`SYS-28`):

- **Device-agnostic kernel & declarative board packs (`SYS-11`, `SYS-18`, `SYS-21`):** The default `--generic` build
  compiles **zero** Pixel 5 / SM7250 facts into the kernel (`tools/gen-board.py` emits only the key schema in
  `nami_board_gen.h`). SoC addresses, GIC INTIDs, SMMU stream IDs, 1/2/3-tier CPU topology (`core/nami_cpu_topo`),
  runtime `ID_AA64ISAR1_EL1` PAC detection, declarative iOS persona & ADT hardware overrides (`devices/<codename>/device.toml`
  → `tools/mkadt.py`), and GPU → Metal capability negotiation (`NamiGPUCaps` / `nami.gpu.caps`) are all resolved at boot.
- **Boot-time live Linux FDT discovery (`SYS-13`, `SYS-19`):** The generic boot shim hands the Android bootloader's live
  Linux FDT (`NAMIFDT`) to XNU alongside the Apple Device Tree (ADT). Vendor-neutral `core/nami_fdt` parses standard
  FDT properties while Qualcomm-specific resolvers (`qcom/nami_qcom_fdt.c`) self-register via `__DATA_CONST,__nami_fdt`
  (zero Qualcomm strings in `core/`), resolving 122/135 Pixel 5 hardware resources (`diff=0`) directly from the phone's FDT.
- **Strict one-way layering, kext-KPI hygiene & versioned ABIs (`SYS-12`, `SYS-23`):** Kernel code is split into `core/`
  (generic Darwin/iOS compat, ranked `__nami_init` startup, `nami_log`, `nami_fdt`, ops registries), `qcom/` (Qualcomm
  SoC blocks), and `periph/` (discrete board ICs). Calls go strictly one way (`qcom/`/`periph/` → `core/`, **`call: 0`,
  `kpi: 0`** enforced by [`tools/layer-audit.py`](tools/layer-audit.py) in Stop and `pre-merge-commit` hooks). All
  **31/31** `core/nami_*.h` ops/registration structs embed `NAMI_ABI_HEADER` (`abi_version` + `struct_size`, plus
  `nami_kpi_abi_version()`), verified by [`tools/check-nami-abi.py`](tools/check-nami-abi.py) so future drop-in kexts
  fail closed on ABI mismatch.
- **Pluggable subsystem interconnects & reusable driver families (`SYS-14`–`SYS-17`, `SYS-20`, `SYS-22`, `SYS-25`–`SYS-27`):**
  Vendor-neutral core boundaries decouple iOS services from hardware backends — block storage (`core/nami_blkdev`),
  display scanout modifiers & OLED panel/DPU ops (`core/nami_display`, `core/nami_panel`), camera (`core/nami_camera`),
  hardware video codecs (`core/nami_video`), Wi-Fi (`core/nami_wlan`), Bluetooth (`core/nami_bt`), and baseband
  (`core/nami_baseband`) — paired with runtime-catalog / FDT-bound drivers for Qualcomm SoC infra (`rpmh`, SPMI v5/v7,
  `nami_geni`, `nami_tlmm`, `tsens`, `cpufreq`), Adreno A6xx (`qcom/nami_a6xx_catalog.h`), DWC3 USB, version-keyed
  IPA/MPSS, WCN399x Wi-Fi/BT, ADSP audio, and 9 peripheral ICs/PMICs.
- **Board-agnostic ARM64 boot shim & per-device bootfish (`SYS-28`):** One compiled `shim/out/Image` binary (zero
  `R_AARCH64_ABS64` relocations) discovers RAM, `simple-framebuffer` / `cont_splash_region`, and optional Qualcomm
  peripherals from live FDT with `cntfrq_el0` timing. A shared bootfish catalog
  ([`nami_bootfish_art.h`](xnu/src/bsd/dev/nami/core/nami_bootfish_art.h)) drives both the shim splash and XNU's
  swimming animation scaled to any resolution — preserving Pixel 5's `redfin` fish pixel-identical, giving sibling
  NamiOS models their own species, and falling back to a wave-blue `default` NamiOS fish on unrecognized devices.
- **Proven zero-driver ARM64 boot on QEMU (`SYS-24`):** [`tools/qemu-smoke.py`](tools/qemu-smoke.py) boots a real
  `NAMI_NO_DRIVERS=1` (`0/52` hardware drivers) kernel + generic shim on `qemu-system-aarch64 -M virt,gic-version=3`
  through SMP `CPU_ON`, `IOKit`, `AMFI`, `APFS`, and BSD root-wait in ~2.2 s with **0 panics**.
- **Clean XNU rebaseability & untouched iOS userland:** Changes to Apple's kernel files are kept to minimal hooks
  audited by [`tools/xnu-diff-audit.py`](tools/xnu-diff-audit.py) against `xnu-12377.121.6-base`, while stock iOS
  userland binaries stay unmodified on disk.

## Porting to your device

NamiOS ships with the Pixel 5 (`redfin`) reference pack plus FDT-first experimental starter packs for sibling Pixels
([`devices/bramble`](devices/bramble/), [`devices/barbet`](devices/barbet/), [`devices/sunfish`](devices/sunfish/),
[`devices/flame`](devices/flame/)). Any unrecognized ARM64 device automatically gets the default wave-blue NamiOS
bootfish and live FDT discovery.

1. Pull your device's live Linux FDT (`/sys/firmware/fdt`) with `./devices/<codename>/pull-soc.sh --emit-toml`
   (or `python3 -I tools/soc-args.py <dtb> --emit-toml`).
2. Create `devices/<codename>/device.toml` (`[device]`, `[memory]`, `[display]`, `[ios]`, `[boot]`, `[soc]` with
   `fdt_first = true`), and optionally add a custom fish species to
   [`nami_bootfish_art.h`](xnu/src/bsd/dev/nami/core/nami_bootfish_art.h).
3. Test your generic base kernel on QEMU (`python3 tools/qemu-smoke.py`), then pack a RAM-only `fastboot boot` image
   with `NAMI_DEVICE=<codename> bash shim/build.sh ...` or `NAMI_DEVICE=<codename> ./installer/ios27-installer ...`.

Full guide: **[docs/porting-to-your-device.md](docs/porting-to-your-device.md)**.

## Building, creating, and releasing kexts

Every NamiOS hardware driver sits cleanly behind a versioned `core/nami_*.h` ops table (`NAMI_ABI_HEADER`, `31/31`
checked by [`tools/check-nami-abi.py`](tools/check-nami-abi.py)), sticks to Apple kext-exported KPIs + `core/nami_kpi`
(`call: 0, kpi: 0` checked by [`tools/layer-audit.py`](tools/layer-audit.py)), and degrades gracefully if its hardware is
absent.

- **Today:** author drivers under `xnu/src/bsd/dev/nami/{qcom,periph}/` with `NAMI_OPS_INIT` + `NAMI_STARTUP_ENTRY`
  (compiled into `kernel.development.nami`, or verified as standalone `ld64 -kext` Mach-O objects).
- **Planned drop-in kext installer pipeline:** let users assemble a ready-to-boot image and TWRP ZIP directly inside
  [`installer/`](installer/README.md) from an official **NamiOS generic shim + generic base kernel release**,
  **user-dropped `.kext` driver packs**, a `device.toml`, and their own **Apple IPSW + device firmware** — without
  compiling XNU.

Full guide & ABI/release checklist: **[docs/building-and-releasing-kexts.md](docs/building-and-releasing-kexts.md)**.

## How it works

- **Boot shim (`shim/`):** Board-agnostic ARM64 loader run by Android's bootloader in place of a Linux kernel; discovers
  hardware from live FDT, renders the device's bootfish splash, and hands ABL's live FDT (`NAMIFDT`), the Apple Device
  Tree (ADT), `boot_args.Video`, and shim log (`SWEETSHL`) to XNU. Development builds boot from RAM so the flashed boot
  slot stays as a fallback.
- **Kernel (`xnu/src/`):** Generic Apple XNU (`MACHINE_CONFIG=NAMI`) organized into `bsd/dev/nami/{core,qcom,periph}/`,
  `osfmk/platform/nami/`, and `iokit/Kernel/arm/nami/`, configured at boot from live FDT + `/chosen/nami-board`
  (`devices/<dev>/device.toml`) with a structured top-level `nami.*` sysctl tree. Diff against stock Apple source via
  `git diff xnu-12377.121.6-base -- xnu/src/`.
- **PAC stripping (`tools/`):** Snapdragon 765G (Cortex-A76/A55) has no ARMv8.3 Pointer Authentication, so `pacstrip`
  rewrites `arm64e` PAC instructions to `arm64` ahead of time and updates code signatures/HMACs.
- **Metal (`metal/`):** Standalone Adreno Metal driver (`NamiMetal.bundle`, forked from HakiOS, MIT) translating Apple
  AIR shaders to Adreno `ir3` through Mesa 25.0.7.

More technical detail is in [docs/namios-architecture.md](docs/namios-architecture.md) and
[docs/ios27-bringup.md](docs/ios27-bringup.md).

## Layout

| Path | Contents |
|---|---|
| [`xnu/`](xnu/README.md) | Generic XNU kernel source (`MACHINE_CONFIG=NAMI`) and strictly layered `nami/{core,qcom,periph}` drivers |
| [`shim/`](shim) | Board-agnostic FDT-driven ARM64 boot shim, live FDT hand-off, and per-device bootfish splash |
| [`metal/`](metal/README.md) | Standalone Adreno Metal driver (`NamiMetal.bundle`: `core/`, `plugin/`, `compiler/`, `transport/`, `tests/`, `bench/`) |
| [`phone/`](phone) | Audio HAL, Bluetooth, `NamiHaptics.dylib`, `NamiFPS.dylib`, `namictl`, `namifpcd`, iOS 27 shims, on-device tools |
| [`devices/`](devices) | Declarative device packs: Pixel 5 reference ([`redfin`](devices/redfin)) + experimental FDT-first starters ([`bramble`](devices/bramble), [`barbet`](devices/barbet), [`sunfish`](devices/sunfish), [`flame`](devices/flame)) |
| [`installer/`](installer/README.md) | Device-pack-driven local installer (Web UI + CLI) to package TWRP-flashable ZIPs from your own IPSW/firmware |
| [`tools/`](tools) | Board schema generator (`gen-board.py`), `layer-audit.py`, `check-nami-abi.py`, `qemu-smoke.py`, `xnu-diff-audit.py`, `soc-args.py`, `pacstrip`, `pa27` |
| [`state/`](state/README.md) | Tracked device manifest (`redfin.toml`) |
| [`tasks/`](tasks/INDEX.md) | Active tasks (`tasks/`) and archived completed tasks (`tasks/archive/`) |
| [`docs/`](docs/README.md) | [NamiOS architecture](docs/namios-architecture.md), bring-up notes, [device status](docs/devices/redfin.md), [learnings](docs/learnings/INDEX.md) |

## What is not in this repo

No Apple files (IPSWs, shared caches, kernelcaches, CoreFP assets), no Google/Qualcomm firmware, and no device data.
You must supply your own iOS 27.3 `iPhone12,3` IPSW and firmware pulled from your own Pixel 5.

## Credits and licence

Built on [ios-redfin](https://github.com/DenialOfGravity/ios-redfin) (the iOS 16 Pixel 5 port), plus work from
HakiOS, ios-sweet, Project Relish and others — see [CREDITS.md](CREDITS.md).

Original code is [MIT](LICENSE). `xnu/src/` remains under APSL-2.0, and third-party components keep their own licences.

<sub>Not affiliated with Apple, Google or Qualcomm. iOS, iPhone, Liquid Glass and Touch ID are trademarks of Apple Inc.
Pixel is a trademark of Google LLC.</sub>
