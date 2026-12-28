# NamiOS Architecture & Modularity Blueprint (`SYS-10`)

**NamiOS** (`namios`, code prefix `nami` / `Nami` / `NAMI`) is the clean, modular multi-device Darwin/iOS 27+ bring-up platform evolved from `ios27-redfin` (Pixel 5 / SM7250).

The repository reorganizes and renames `ios27-redfin` in place (preserving full commit history, `xnu-12377.121.6-base` rebaseability, and `CREDITS.md` attribution to `ios-sweet`, `ios-flame`, `ios-redfin`, `HakiOS`, `Project Relish`, and `Mesa`). `~/ios-redfin` (iOS 16.7.16) remains untouched and separate.

## 1. Canonical Identity & Naming

| Layer | Legacy (`ios-sweet` / `ios27-redfin`) | **NamiOS** |
|---|---|---|
| **Project / Repo** | `ios27-redfin` | `NamiOS` (`namios`) |
| **XNU machine config** | `MACHINE_CONFIG=SWEET`, `MASTER.arm64.sweet.MacOSX`, `ARM64_BOARD_CONFIG_SWEET` | `MACHINE_CONFIG=NAMI`, `MASTER.arm64.nami.MacOSX` + layered guards (`CONFIG_NAMI` core, `CONFIG_NAMI_QCOM` SoC, `CONFIG_BOARD_<DEV>` board) |
| **Kernel binary** | `kernel.development.sweet` | `kernel.release.nami` / `kernel.development.nami` (coordinated with `KRN-20`) |
| **XNU driver tree** | Flat `bsd/dev/sweet_*` + `flame_*` + `redwood_*` | `xnu/src/bsd/dev/nami/{core,qcom,periph}/`, `osfmk/platform/nami/`, `iokit/Kernel/arm/nami/` |
| **Sysctl namespace** | 469 flat `kern.sweet_*` | Structured top-level **`nami.*`** (`nami.gpu.*`, `nami.display.*`, `nami.power.*`, `nami.sched.*`, `nami.ufs.*`, `nami.net.*`, `nami.cam.*`, `nami.audio.*`, `nami.debug.*`) |
| **IOKit classes** | `SweetFramebuffer`, `SweetAccelerator`, `RedwoodWLAN`, … | `NamiFramebuffer`, `NamiAccelerator`, `NamiWLAN`, … *(stock Apple match names such as `IOAcceleratorES`, `IOMobileFramebuffer`, `AppleM2ScalerCSCDriver` stay untouched)* |
| **Adreno Metal driver** | `phone/hmetal/{upstream,bench/plugin,redfin,mesa}` | Top-level standalone **`metal/`** (`core/`, `plugin/`, `compiler/`, `transport/`, `tests/`, `bench/`, `tools/`) → **`NamiMetal.bundle`** *(MIT-attributed to HakiOS / OOSEX GANG & Mesa/Freedreno)* |
| **Userland CLI & shims** | `sweetctl`, `sweetfpcd`, `SweetFPS.dylib`, `SweetHaptics.dylib` | `namictl`, `namifpcd`, `NamiFPS.dylib`, `NamiHaptics.dylib`, `userland/shims/` |
| **Device packs** | Hardcoded across `SWEET.h`, `soc-args.py`, `installer/catalog.py`, `state/redfin.toml` | Self-contained `devices/<codename>/` (`device.toml`, board/FDT config, firmware & ADT manifests) |
| **Boot-args** | ~42 opt-in bitmask flags | Working subsystems default ON from board/DT config; boot-args reserved for overrides & debugging |

## 2. Four-Layer Portability Architecture

To allow porting NamiOS to additional Qualcomm Snapdragon / Adreno devices (`bramble`, `barbet`, `sunfish`, `flame`, `coral`, and non-Pixel SM7xxx/SM8xxx phones):

1. **Core Darwin / iOS Compat Layer (`core/`)** — SoC- and device-agnostic: non-PAC `arm64e` (`pacstrip`, `fips26`, `sleh.c` trap emulation, Slide Info v5), XNU-to-iOS-27 ABI bridge, R/W APFS, 24 MHz timebase virtualization, AMFI/KeyStore/ACM, Apple-facing IOKit facades backed by clean internal ops tables, and iOS 27 userland shims.
2. **Qualcomm SoC Family Drivers (`qcom/`)** — board-agnostic: compiled with `--generic` (`tools/gen-board.py` emits only the key schema in `nami_board_gen.h`, with zero board facts or fallback). At boot, `shim/loader.c` copies ABL's live Linux FDT into a page-aligned region below `topOfKernelData` (with a 32-byte `NAMIFDT` trailer immediately below `SWEETSHL` `shimlog`, leaving `boot_args` unchanged), and `nami_board_init_dt()` reads both `/chosen/nami-board` (ADT) and the live FDT (`core/nami_fdt.{c,h}`). **Precedence:** `/chosen/nami-board` (`devices/<codename>/device.toml`) always wins over live FDT, and live FDT fills every SoC address, GIC INTID, and SMMU stream ID not explicitly set in `/chosen/nami-board` (and cross-checks keys present in both via `nami.board.fdt_diff` / `nami.board.fdt_counts`). Drivers query `nami_soc_pa`, `nami_soc_irq`, `nami_soc_stream`, and `nami_fdt_*` at runtime; `tools/soc-args.py` mirrors the same FDT selector rules offline. Per-SoC clock/OPP/topology tables live in `soc/<soc>/`.
3. **Reusable Board Peripherals (`periph/`)** — independent board IC drivers (`cs35l41`, `drv2624`, `st54j`, `fpc`, `sec_ts`, `tcs3701`, `pm7250b`, OLED panels) bound declaratively by each board.
4. **Declarative Device Packs (`devices/<codename>/`)** — single source of truth for kernel board config, boot shim memory map, ADT generation, `installer/`, and device bench state.

### 2.1 Kernel Layer Separation & Adding an Interface (`SYS-12`)

The kernel splits cleanly into **general code** (`bsd/dev/nami/core/`, `osfmk/platform/nami/`, general `iokit/Kernel/arm/nami/`, and Apple's files) and **hardware drivers** (`bsd/dev/nami/qcom/`, `bsd/dev/nami/periph/`, and `iokit/Kernel/arm/nami/qcom/`).

#### Allowed call directions

| Caller | May call | Must NOT call |
|---|---|---|
| `core/`, `osfmk/platform/nami/`, general `iokit/`, Apple files | `core/`, `osfmk/platform/nami/`, general `iokit/`, XNU | `qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/` |
| `qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/` | `core/`, general `iokit/`, `osfmk/platform/nami/`, exported XNU KPIs (`config/*.exports`), `core/nami_kpi.{h,c}`, and each other | Unexported Apple internals directly (unless allow-listed with `# why` for a measured hot path) |

#### Self-registration sections (no central driver call lists)

- **`NAMI_STARTUP_ENTRY(rank, name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_init`): drivers declare their startup entry with a numeric rank; `nami_startup_run()` invokes all entries in ascending rank order once after root storage init.
- **`NAMI_IOKIT_PUBLISH_ENTRY(name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_iokit_pub`): IOKit hardware drivers register their publish callbacks so general `SweetKeyStore` starts them without naming them.
- **`NAMI_ROOTDEV_ENTRY(name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_rootdev`): storage drivers register root-device resolvers invoked by `IOFindBSDRoot`.

#### How to add an interface between general code and a driver

1. **Shape by caller need, not by driver:** add `bsd/dev/nami/core/nami_<area>.{h,c}` with a small `struct nami_<area>_ops` (aim for a handful of functions; never expose driver-private structs). Add `bsd/dev/nami/core/nami_<area>.c` to `xnu/src/bsd/conf/files` (`standard`).
2. **Publish once, default safely:** store the ops pointer with release semantics (`os_atomic_store` / `__atomic_store_n(..., __ATOMIC_RELEASE)`) and read with acquire. When no driver is registered, every helper must return a safe "not present" result (`0`, `ENODEV`, or no-op) and never panic.
3. **Hot, panic, and sleep paths:** hot paths (`pcb.c`, `sweet_clpc.c`, `SweetSurface{,Coh}.cpp`) must not lock or search — gate behind a plain volatile flag if normally off and do one acquire load of the ops pointer. Panic and sleep hooks (`nami_log`, `nami_sleep`) must not allocate or lock.
4. **Register from the driver:** call `nami_<area>_register(&my_ops)` from the driver's `NAMI_STARTUP_ENTRY` (at a rank earlier than any caller that runs during startup) or from its `IOService::start()`.
5. **XNU KPIs from drivers:** prefer Apple's public kext exports (`xnu/src/config/*.exports`, e.g. `IOSleep`, `crc32`, `IOMallocData`, `ether_frameout`). When no exported twin exists, add a real (non-inline) wrapper function to `core/nami_kpi.{h,c}` with a comment explaining why and export it in `tools/nami-core.exports`.
6. **Verify:** run `python3 tools/layer-audit.py --check`, `python3 tools/check-nami-abi.py --check`, and `pa27 kexts --check-sync` (plus `pa27 kexts` after driver edits).

### 2.2 Modular Drop-In Kext Architecture (`SYS-29`, `SYS-31`, `SYS-33`, `SYS-34`)

On top of the zero-driver `NAMI_NO_DRIVERS=1` base kernel (which compiles 0 crypto, AMFI, or hardware drivers), NamiOS
packages all non-base subsystems as **17 independently swappable ARM64 Mach-O `.kext` bundles** declared in
`devices/<codename>/kexts.toml`, prelinked at image-pack time (`tools/nami-kext-link.py` / `tools/mkpayload.py --kext`),
and activated in-kernel with strict 16 KiB W^X page permissions (`core/nami_kext.c`, `NAMI_KPI_ABI_VERSION`):

- **2 generic OSS platform kexts (`SYS-33`):** `NamiCoreCrypto.kext` (BearSSL/PRNG via stock `register_crypto_functions()`
  and `register_and_init_prng()`, erasing all 6 Apple `crypto` file diffs to 0) and `NamiAMFI.kext` (`AppleMobileFileIntegrity`
  IOService + `NamiEntitlements` + MACF policy).
- **7 Qualcomm IP-block kexts (`SYS-34`):** `QcomSoC.kext` (0 peer imports), `QcomAdrenoA6xx.kext`, `QcomDisplayMDSS.kext`,
  `QcomWCN399x.kext`, `QcomAudioADSP.kext`, `QcomModemIPA.kext`, `QcomCameraVenus.kext`.
- **8 independently optional peripheral-IC kexts (`SYS-34`):** `NamiPanelS6E3HC2.kext` (0 peer imports), `NamiTouchSecTS.kext`,
  `NamiAmpCS35L41.kext`, `NamiHapticDRV2624.kext`, `NamiNFCST54J.kext`, `NamiFPC.kext`, `NamiPMICQcom.kext`, `NamiRT5514.kext`.
- **Zero `qcom -> periph` direct calls (`SYS-34`) and vendor-neutral southbound buses (`SYS-45`):** northbound
  peripheral callbacks go through versioned `NAMI_ABI_HEADER` ops tables in `core/`, and southbound I²C, SPI
  (half-duplex + full-duplex `TX+RX`), single/multi-controller GPIO (+ IRQ attach/detach/mask), and named voltage
  regulators go through [`core/nami_bus.h`](../xnu/src/bsd/dev/nami/core/nami_bus.h) (`nami_i2c_ops`, `nami_spi_ops`,
  `nami_gpio_ops`, `nami_vreg_ops`) plus [`core/nami_pmic.h`](../xnu/src/bsd/dev/nami/core/nami_pmic.h). Peripheral IC
  kexts (`NamiPanelS6E3HC2`, `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiRT5514`)
  carry **zero** `QcomSoC` dependency and work across Qualcomm, Exynos, Tensor, and MediaTek SoC kexts (`NamiFPC`'s
  GPIO driver `nami_fpc.c` also has 0 `QcomSoC` bus imports; `NamiFPC` retains `QcomSoC` solely for `nami_fpcd.c`'s
  Qualcomm QSEECOM TrustZone TA bridge).
- **Agent & release commands:** `pa27 kexts --check-sync` (instant manifest sync check), `pa27 kexts [--only NAME]`
  (compile & prelink-verify kexts from the current worktree), `MKIMAGE_KEXTS=DIR pa27 mkimage ...` (bundle into a RAM-boot
  image), and `python3 tools/mk-release.py --out DIR --tag TAG --build-kexts` (reproducible zero-proprietary GitHub Release pack).

### 2.2 iOS Build Profiles (`SYS-35`)

A few features need a function in iOS userland to answer differently (radio type, GNSS, battery health). The kernel does
that in memory, one process at a time. **What** to change is code (`core/nami_abp.c`, through `core/nami_ios_profile.c`);
**where** is data for one iOS build, in [`profiles/`](../profiles/README.md), packed into `/chosen/nami-ios` when the boot
image is made. These patches never take an address from the kernel source, and a build or cache without a profile entry
leaves the feature off (`sysctl nami.board.ios_profile`, klog `NAMI IOS:`).

Still tied to `24C69` in code: the FairPlayIOKit layout (`NamiFPKext.cpp`, `nami_fp_{imports,fixups}.h`) and the struct
sizes of a few user clients.

## 3. Cutover Policy

The cutover is finished: the boot slot has held a NamiOS image since 26 December 2026 and the repository is `NamiOS`.
The transitional fallbacks are gone (SYS-10 cleanup): the kernel answers only to `nami.*`, publishes only
`NamiMetal.bundle` and injects only the `Nami*.dylib` libraries, and `pa27` and the installer know only those names.

A few old names stay in the kernel until SYS-04 merges, because its VideoToolbox plug-ins on the phone read them and turn
hardware video off without them: the sysctls `kern.sweet_venus_{on,kernel,hevc,hevc10}` and the `SweetVenus` base class
of `NamiVenus`. Source file names, log tags and many comments still say `sweet` / `Sweet`; they are not an interface.

Working rules (what to call new things, where new code goes, which old names stay): AGENTS.md "NamiOS names and
architecture". Every rename is in `tools/agent/nami-names.tsv`; `pa27 names NAME` looks one up.

## 4. Phased Execution Roadmap

### Phase 1 — Dead-Code Cleanup & Standalone `metal/` Breakout *(done — `508cb480`)*
- Strip genuinely dead legacy code:
  - Remove `xnu/src/bsd/sweet_hfs/` (78 files) and `options SWEET_HFS` (iOS 27 runs natively on in-kernel R/W APFS; brings `bsd/conf/files` back under the 100-line hygiene target).
  - Remove dead `SweetMetal` (`sweetmtl=1`) / `SweetMetal2` (`sweetmtl=2`) / `m2shim` dispatcher (`m2shim.m`, `m2shim.plist`, `m2shim_test.c`), dead `build_metal2()` in `tools/agent/localbuild/build.sh`, and dead HakiOS upstream stubs (`upstream/src/iokit_transport.cpp`, `upstream/plugin/`).
  - Keep `bsd/dev/flame_wlan.c` + `bsd/dev/flame_sta.c` (confirmed **live** — driven directly by `sweet_wlan.c` for `en0`); rename cleanly in Phase 3.
- Promote `phone/hmetal/` → top-level **`metal/`** (`core/`, `include/`, `plugin/`, `transport/`, `compiler/`, `tests/`, `bench/`, `tools/`) via pure `git mv` so `git log --follow` and active `GPU-47..55` branches rebase cleanly with zero unnecessary churn.
- Update `tools/agent/` (`localbuild/build.sh`, `track.py`, `ctx.py`, `subsystems.toml`, `prof/`, `re/`), `tools/mkios27root-wsl.sh`, `CREDITS.md`, and `README.md`.
- Verify: `tools/xnu-diff-audit.py --check`, `metal/` host tests (`a620` core + transport + e2e + env), `hmetal-mesa` / `metal-mesa` cross-build, `installer/` tests, and RAM-booted kernel verification on device.

### Phase 2 — Portability Scaffolding & Device Packs *(done — `2106ad9a`)*
- Introduce `devices/redfin/device.toml` (board descriptor, memory map, ADT/firmware manifest) and decouple `installer/catalog.py` / `installer/builder.py` from hardcoded `redfin` / `d421ap` constants.
- Graduate `tools/soc-args.py` FDT discovery into structured SoC/board config so Qualcomm drivers stop hardcoding SM7250 MMIO bases and IRQs.
- Graduate working hardware subsystems to board defaults, shrinking the canonical boot cmdline from ~42 flags to ~6 override/debug flags.
- Gate bring-up debug servers (`sweet_files.c`, `sweet_poke.c`, `sweet_pmem.c`, `sweet_mem.c`) behind `CONFIG_NAMI_BRINGUP_DEBUG`.

### Phase 3 — Namespace, XNU Layout, `nami.*` Sysctls & `NamiMetal.bundle` Cutover *(done — 3A `dee6301b`, 3B `45871e9a`, 3C `497b7f51`)*
- Reorganize `xnu/src/` into `bsd/dev/nami/{core,qcom,periph,soc}/`, `osfmk/platform/nami/`, and `iokit/Kernel/arm/nami/`, preserving `xnu-12377.121.6-base` rebaseability.
- Switch to `MACHINE_CONFIG=NAMI` / `MASTER.arm64.nami.MacOSX` (coordinated with `KRN-20` `RELEASE` switch) and update `tools/xnu-diff-audit.py` guard classifiers.
- Migrate sysctls to structured top-level **`nami.*`** (`nami.gpu.*`, `nami.display.*`, `nami.power.*`, …) with brief read-only fallback in `pa27`.
- Rename IOKit classes (`Nami*`), Metal bundle (`NamiMetal.bundle`, `NamiMetalDevice`), userland daemons/tools/shims (`namictl`, `namifpcd`, `NamiFPS.dylib`, `NamiHaptics.dylib`), and installer manifests in lockstep.

### Phase 4 — Polish, Owner Boot-Slot Flash & GitHub Rename *(done: flashed, repository renamed, fallbacks removed)*
- Separate bench/lab harness files cleanly, archive closed tasks under `tasks/archive/`.
- Full end-to-end verification + owner flashes first NamiOS boot-slot image; drop transitional `pa27` fallback.
- Tag `ios27-redfin-pre-namios` and rename GitHub repository `DenialOfGravity/ios27-redfin` → `DenialOfGravity/NamiOS`.
