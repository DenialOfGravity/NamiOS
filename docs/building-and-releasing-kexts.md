# Building, Creating, and Releasing Kexts

NamiOS separates its generic XNU base kernel (`core/`, `osfmk/platform/nami/`, general `iokit/`) from hardware drivers
(`qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/`) using **strictly one-way calls**, **Apple kext-exported KPIs**, and
**versioned registration ABIs** (`SYS-12`, `SYS-23`).

This guide explains:
1. How to **write and build** a clean NamiOS hardware driver/kext.
2. How to **compile a standalone drop-in `.kext`** (`tools/mk-nami-kext.py`) and **prelink it onto a generic base kernel** (`tools/mkpayload.py --kext` / `tools/nami-kext-link.py`).
3. How to **assemble a complete bootable image + TWRP ZIP** in `installer/` using `--kexts DIR` (or the Web UI) without compiling XNU.

---

## 1. Driver / Kext Architecture Rules

Every hardware driver in `xnu/src/bsd/dev/nami/{qcom,periph}/` or `xnu/src/iokit/Kernel/arm/nami/qcom/` follows six
enforced rules (see [`AGENTS.md`](../AGENTS.md) and [`docs/namios-architecture.md`](namios-architecture.md)):

1. **Calls go strictly one way (`qcom/` / `periph/` → `core/`):** general code never calls a driver symbol by name.
   Drivers self-register via `NAMI_STARTUP_ENTRY`, `NAMI_IOKIT_PUBLISH_ENTRY`, `NAMI_FDT_RESOLVER_ENTRY`, or a
   `core/nami_*.h` ops registration function (`call: 0` enforced by `tools/layer-audit.py`).
2. **Versioned ABI header on every ops table:** every `core/nami_*.h` ops struct starts with `NAMI_ABI_HEADER`
   (`uint32_t abi_version; uint32_t struct_size;` from [`core/nami_abi.h`](../xnu/src/bsd/dev/nami/core/nami_abi.h)).
   Registrants initialize it with `NAMI_OPS_INIT(ver, type)` and core registrars fail closed (`EINVAL`) on mismatch
   (enforced across all ops structs by [`tools/check-nami-abi.py`](../tools/check-nami-abi.py)).
3. **Kext-exported KPIs only:** use symbols Apple exports to kexts (`xnu/src/config/*.exports`, public lists first).
   Anything unexported goes through a single real function in [`core/nami_kpi.{h,c}`](../xnu/src/bsd/dev/nami/core/nami_kpi.h)
   gated by `nami_kpi_abi_version()` (`kpi: 0` enforced by `tools/layer-audit.py`).
4. **Zero hardcoded board facts:** read MMIO bases, IRQs, and SMMU stream IDs via `nami_soc_{pa,irq,stream}()` or
   `core/nami_fdt.h` (live Linux FDT). Internal register offsets inside one IP block stay in the driver.
5. **Cope with missing hardware:** if your FDT node or board resource is absent, log one clean line and do not start —
   **never panic** (verified by `NAMI_NO_DRIVERS=1` on `tools/qemu-smoke.py`).
6. **Keep Apple files untouched:** driver logic lives exclusively in our own files.

### Multi-SoC v2-Ready KPI & Surface Standard (`SYS-43`)

All in-tree and future drivers target the consolidated, vendor-neutral multi-SoC KPI & surface standard while
`NAMI_KPI_ABI_VERSION` remains **`1u`** for backwards compatibility with existing v1 kexts:

- **Use Apple's exported kext KPIs first (`xnu/src/config/*.exports`):** call `vnode_getattr()`/`vnode_setattr()`
  (instead of `vnode_size`/`vnode_setsize`), `cpu_broadcast_xcall()` (instead of `cpu_broadcast_xcall_simple`),
  `kmem_alloc_external()`/`kmem_free_external()` (prototypes in `core/nami_kpi.h`), `flush_dcache*`, and
  `mach_absolute_time()`/`mach_continuous_time()`.
- **Consolidated multi-SoC core KPIs (`core/nami_kpi.h`):**
  - **Cache maintenance:** `nami_kpi_dcache_op(addr, len, flags)` (`NAMI_DCACHE_{CLEAN,FLUSH,INVALIDATE,ICACHE_INV}`,
    `NAMI_DCACHE_{POC,POU,PHYS,DMA_COHERENT,FORCE}`) with bounded 256 MiB chunking and `DMB ISH`-only skip for
    ACE-Lite/CCI/CMN hardware-coherent DMA masters.
  - **MMIO & carveouts:** `nami_kpi_io_map(phys_addr, size, flags)` (`NAMI_IO_MAP_{DEVICE,WCOMB,POSTED,CACHED,GRE}`,
    `NAMI_IO_MAP_{READONLY,PERMANENT}`) + `nami_kpi_io_unmap()`.
  - **ARM SMCCC v1.1+:** `nami_kpi_smccc_call(a0..a7, flags, &res)` (`NAMI_SMCCC_CONDUIT_{AUTO,SMC,HVC}`, zero vendor
    retry loops; Qualcomm's `QCOM_SCM_INTERRUPTED` retry loop lives in `qcom/nami_qcom_scm.c`).
  - **Interrupts:** `nami_kpi_irq_{attach,detach,set_mask,set_affinity}` (`NAMI_IRQ_{LEVEL_HIGH,EDGE_RISING,ROUTE_ANY,WAKE_SOURCE,START_MASKED}`,
    `NAMI_IRQ_AFFINITY_ANY`).
  - **DMA pinning:** `nami_kpi_dma_{pin_user,pin_phys,pin_surface,alloc_kbuf,get_segment,unpin}` (including scatter-gather
    segment iteration via `nami_kpi_dma_get_segment(pin, off, &pa, &len)`).
- **Vendor-neutral surface ABI (`core/nami_surface.h`, `core/nami_display.h`):**
  - All display, GPU, video, and M2M drivers use `nami_surface_*` (`struct nami_surface_ops` with `NAMI_ABI_HEADER`,
    `struct nami_surface_mod_layout` covering `LINEAR`, `QCOM_UBWC`, `ARM_AFBC`, `NV_BLOCK`, `ARM_AFRC`, `AMD_DCC`,
    multi-queue `queue_id` + 64-bit `fence`, `NAMI_SURF_COH_HW_COHERENT`, and `nami_surface_cpu_*` views).
- **Never use `#if NAMI_KPI_ABI_V1_COMPAT` symbols in new or modified kexts:** legacy v1 wrappers are isolated under
  `#if NAMI_KPI_ABI_V1_COMPAT` with `__attribute__((deprecated(...)))` and grouped under
  `# --- DEPRECATED v1 compat` in `tools/nami-core.exports`. Both `tools/check-nami-abi.py` and `tools/layer-audit.py`
  enforce **0** deprecated-v1 imports across all in-tree drivers and `.kext` bundles.

#### Checklist for future `NAMI_KPI_ABI_VERSION = 2` cutover (2 steps, zero driver edits)

1. Remove the `#if NAMI_KPI_ABI_V1_COMPAT` blocks in `core/nami_kpi.{h,c}`, `osfmk/arm64/nami_gic_spi.h`,
   `osfmk/platform/nami/nami_gic_spi.c`, and `iokit/Kernel/arm/nami/NamiVideoMMU.cpp`, and delete everything below
   `# --- DEPRECATED v1 compat` in `tools/nami-core.exports`.
2. Bump `NAMI_KPI_ABI_VERSION` from `1u` to `2u` in `core/nami_kpi.h` and update `kpi_abi_version = 2` in
   `kexts/**/kext.toml` and `devices/*/kexts.toml`, then rebuild the base kernel and `.kext` packs.

---

## 2. Available Pluggable Core Interconnects

Pick the `core/nami_*.h` interface for your subsystem:

| Subsystem | Core Header | Example Backend |
|---|---|---|
| Southbound I²C, SPI (full-duplex), GPIO & regulators (`SYS-45`) | [`core/nami_bus.h`](../xnu/src/bsd/dev/nami/core/nami_bus.h) | `qcom/nami_geni.c`, `qcom/nami_tlmm.c`, `qcom/nami_rpmh.c` |
| Block storage / rootfs | [`core/nami_blkdev.h`](../xnu/src/bsd/dev/nami/core/nami_blkdev.h) | `qcom/sweet_ufs.c` |
| Display scanout & DPU | [`core/nami_display.h`](../xnu/src/bsd/dev/nami/core/nami_display.h) | `iokit/Kernel/arm/nami/qcom/SweetFramebuffer.cpp` |
| Display OLED/LCD panel | [`core/nami_panel.h`](../xnu/src/bsd/dev/nami/core/nami_panel.h) | `periph/nami_panel_s6e3hc2.c` |
| GPU & capability caps | [`core/nami_gpu.h`](../xnu/src/bsd/dev/nami/core/nami_gpu.h) | `qcom/sweet_gpu.c`, `qcom/sweet_a6xx.c` |
| Camera ISP & sensors | [`core/nami_camera.h`](../xnu/src/bsd/dev/nami/core/nami_camera.h) | `qcom/sweet_cam.c`, `qcom/sweet_icp.c` |
| Hardware video codecs | [`core/nami_video.h`](../xnu/src/bsd/dev/nami/core/nami_video.h) | `qcom/sweet_venus.c` |
| Wi-Fi | [`core/nami_wlan.h`](../xnu/src/bsd/dev/nami/core/nami_wlan.h) | `qcom/sweet_wlan.c` |
| Bluetooth | [`core/nami_bt.h`](../xnu/src/bsd/dev/nami/core/nami_bt.h) | `qcom/sweet_bt.c` |
| Cellular baseband / QMI | [`core/nami_baseband.h`](../xnu/src/bsd/dev/nami/core/nami_baseband.h) | `qcom/sweet_mpss.c`, `qcom/sweet_ipa.c` |
| Audio DSP & codecs | [`core/nami_audio.h`](../xnu/src/bsd/dev/nami/core/nami_audio.h) | `qcom/sweet_adsp.c`, `periph/sweet_cs35l41.c` |
| Haptics | [`core/nami_haptic.h`](../xnu/src/bsd/dev/nami/core/nami_haptic.h) | `periph/sweet_haptic.c` |
| Battery, PMIC, charger | [`core/nami_battery.h`](../xnu/src/bsd/dev/nami/core/nami_battery.h), [`core/nami_pmic.h`](../xnu/src/bsd/dev/nami/core/nami_pmic.h) | `periph/sweet_battery.c`, `periph/sweet_charger.c` |
| NFC / Touch ID / Sensors | `core/nami_nfc.h`, `core/nami_touchid.h`, `core/nami_sensors.h` | `periph/sweet_nfc.c`, `periph/sweet_fpc.c`, `qcom/sweet_sensors.c` |
| Vendor FDT resolvers | [`core/nami_fdt.h`](../xnu/src/bsd/dev/nami/core/nami_fdt.h) | `qcom/nami_qcom_fdt.c` |

---

## 3. Creating & Testing a New Driver Module Today

### Minimal standalone drop-in `.kext` skeleton (C)

```c
#include <stdint.h>
#include <sys/errno.h>
#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

NAMI_KEXT_META("my_panel", "1.0.0");

static int
my_panel_set_brightness(uint32_t level)
{
    /* ... send DCS / register write ... */
    return 0;
}

static const struct nami_panel_ops my_panel_ops = {
    NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
    .name           = "my-panel",
    .set_brightness = my_panel_set_brightness,
    /* fill remaining callbacks */
};

static void
my_panel_init(void)
{
    /* 1. Verify kernel KPI compatibility */
    if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
        return;
    }

    /* 2. Probe live FDT / board pack — bail cleanly if absent */
    if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "vendor,my-panel") < 0) {
        return;
    }

    /* 3. Register with versioned ABI check (fails closed on mismatch) */
    int rc = nami_panel_register_ops(&my_panel_ops);
    if (rc != 0) {
        /* log one line and return — never panic */
        return;
    }
}

NAMI_STARTUP_ENTRY(95, "my-panel", my_panel_init);
```

### Compiling, prelinking, and testing a standalone `.kext`

1. **Compile into a relocatable ARM64 `.kext` (`ld64 -arch arm64 -kext -r`)** with automatic `NAMI_KEXT_META` and
   strict KPI allowlist validation:
   ```bash
   python3 tools/mk-nami-kext.py -o out/my_panel.kext my_panel.c
   python3 tools/nami-kext-link.py inspect out/my_panel.kext
   ```
2. **Validate and prelink against a generic `NAMI_NO_DRIVERS=1` base kernel** and boot on QEMU `virt`:
   ```bash
   python3 tools/nami-kext-link.py check --kernel path/to/kernel.development.nami out/my_panel.kext
   python3 tools/qemu-smoke.py --kext out/my_panel.kext
   ```
3. **Bundle into a bootable payload (`tools/mkpayload.py --kext`)** — zero changes to `shim/loader.c`:
   ```bash
   python3 tools/mkpayload.py kernel.development.nami device.adt payload.bin \
       --kext out/my_panel.kext \
       --cmdline "debug=0x8 serial=3 -v keepsyms=1"
   ```
4. **Registering in-tree drivers & running audits** (when upstreaming into `xnu/src/bsd/conf/files` tagged
   `optional config_nami_drivers`):
   ```bash
   tools/agent/localbuild/build.sh xnu
   python3 tools/layer-audit.py --check          # verifies call: 0, kpi: 0, hw: 0 new
   python3 tools/check-nami-abi.py --check       # verifies NAMI_ABI_HEADER + registration check
   python3 tools/xnu-diff-audit.py --check       # verifies XNU rebase hygiene
   python3 tools/tests/test_nami_kext.py         # verifies host prelinker, ABI, KPI, and CRC32 checks
   python3 tools/qemu-smoke.py                   # proves base kernel still boots cleanly
   ```

---

## 4. Live Drop-In Kext Architecture & Installer Workflow (`SYS-29`)

NamiOS implements Apple's iOS prelinked kernelcollection model at image-pack time, giving zero boot-time overhead and
supporting early FDT / storage / display drivers before rootfs mount:

```
  Official NamiOS OSS Release           User / Community Inputs
  ┌─────────────────────────┐          ┌──────────────────────────────────┐
  │ • Generic shim/Image    │          │ • devices/<codename>/device.toml │
  │ • Generic base kernel   │          │ • Drop-in *.kext driver pack(s)  │
  │   (NAMI_NO_DRIVERS=1 +  │    +     │ • User-supplied Apple IPSW       │
  │    nami-kext-sdk)       │          │ • Device proprietary firmware    │
  └───────────┬─────────────┘          └────────────────┬─────────────────┘
              └───────────────────┬─────────────────────┘
                                  ▼
                ┌───────────────────────────────────┐
                │   installer/ (NamiOS Installer)   │
                │  1. Pre-validates kext KPI ABI    │
                │  2. Prelinks kexts (mkpayload.py) │
                │  3. Builds ADT + APFS rootfs      │
                └─────────────────┬─────────────────┘
                                  ▼
           namios-<codename>-boot.img  +  namios-<codename>-twrp.zip
```

### Central `kexts/` Registry & Thin Per-Device Manifests (`SYS-38`)

Every NamiOS drop-in kext is defined **once** under [`kexts/`](../kexts/README.md) by **platform / SoC family / peripheral IC category** — never by phone model:

```text
kexts/
├── base/           # NamiCoreCrypto, NamiAMFI (generic=true)
├── soc/qcom/       # QcomSoC, QcomAdrenoA6xx, QcomDisplayMDSS, QcomWCN399x,
│                   # QcomAudioADSP, QcomModemIPA, QcomCameraVenus
└── periph/         # panel/, touch/, audio/, haptic/, nfc/, bio/, pmic/
```

Each `kexts/<category>/<Name>/kext.toml` declares `name`, `version`, `kpi_abi_version`, `category`, `depends`, `sources`, `include_dirs`, and `extra_cflags` (supporting both repo-root-relative `xnu/src/...` paths and kext-dir-relative `src/...` paths for out-of-tree kexts). Individual phones select the kexts they need in a thin ~15-line `devices/<codename>/kexts.toml` (`[pack]` + `kexts = [...]`), eliminating copy-paste drift across devices.

**Versioning & ownership conventions:**
- **`NAMI_KPI_ABI_VERSION` (`kpi_abi_version`):** integer ABI contract with the `NAMI_NO_DRIVERS=1` base kernel (`core/nami_kpi.h`); bump only on breaking KPI or manifest layout changes.
- **Per-kext `version` (semver `MAJOR.MINOR.PATCH`):** evolves independently per driver.
- **`.github/CODEOWNERS` guidance:** because kexts live in vendor/IC folders (`kexts/periph/<type>/<Name>/`) and phones live in `devices/<codename>/`, subsystem and device maintainers can own their paths cleanly without PR conflicts.

### Live commands

- **Validate the central `kexts/` registry and every device pack (`--all-devices --check-sync`):**
  Enforces unique kext names, existing source/include paths, per-device dependency closure, and 100% sync with XNU's `config_nami_{drivers,corecrypto,amfi}` entries:
  ```bash
  python3 tools/build-device-kexts.py --all-devices --check-sync
  ```
- **Compile a device's drop-in `.kext` pack from `kexts/` + `devices/<device>/kexts.toml`:**
  On Pixel 5 (`redfin`), `devices/redfin/kexts.toml` selects all **17** modular drop-in kexts from `kexts/`: 2 generic OSS platform kexts
  (`NamiCoreCrypto`, `NamiAMFI`), 7 Qualcomm SM7250 IP subsystem kexts (`QcomSoC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS`,
  `QcomWCN399x`, `QcomAudioADSP`, `QcomModemIPA`, `QcomCameraVenus`), and 8 independently optional peripheral-IC kexts
  (`NamiPanelS6E3HC2`, `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC`,
  `NamiPMICQcom`, `NamiRT5514`) with **zero** `qcom -> periph` direct imports (`SYS-33`, `SYS-34`, `SYS-38`). Sibling
  experimental packs (`bramble`, `barbet`, `sunfish`, `flame`) select only the shared kexts matching their hardware.

  **Inter-kext dependency graph:**
  - `NamiCoreCrypto`, `NamiAMFI` → base kernel only (device-independent OSS CoreCrypto/PRNG & AMFI/Sandbox/Entitlements)
  - `QcomSoC` → base kernel only (minimal bootable SoC foundation)
  - `QcomAdrenoA6xx` ↔ `QcomDisplayMDSS` → `QcomSoC` (paired UI/GPU subset; `QcomSoC + QcomAdrenoA6xx + QcomDisplayMDSS + NamiPanelS6E3HC2` prelinks & boots standalone)
  - `QcomCameraVenus` → `QcomSoC`
  - `QcomAudioADSP` ↔ `QcomModemIPA` → `QcomSoC` (shared SMEM/IPCC/QRTR/voice transport)
  - `QcomWCN399x` → `QcomSoC`, `QcomModemIPA`
  - `NamiPanelS6E3HC2` → base kernel only
  - All other `Nami*` peripheral IC kexts → `QcomSoC` only

  ```bash
  # Build & strictly prelink-verify all granular kexts for redfin (or a sibling device pack):
  python3 tools/build-device-kexts.py --device redfin --out ./dist/redfin-kexts
  python3 tools/build-device-kexts.py --device sunfish --out ./dist/sunfish-kexts

  # Or build & verify a minimal or UI-only subset (e.g. bring-up bisecting / sibling phones):
  python3 tools/build-device-kexts.py --device redfin --only QcomSoC --out ./dist/redfin-soc
  python3 tools/build-device-kexts.py --device redfin \
      --only QcomSoC,QcomAdrenoA6xx,QcomDisplayMDSS,NamiPanelS6E3HC2 --out ./dist/redfin-ui

  python3 tools/nami-kext-link.py check \
      --kernel ~/redfin27-build/work/xnu-nodrivers/dst/System/Library/Kernels/kernel.development.nami \
      ./dist/redfin-kexts/*.kext
  ```
- **Build a complete, reproducible GitHub Release pack (generic `NAMI_NO_DRIVERS=1` kernel + `shim-Image.lz4` + `nami-kext-sdk.tar.gz` + prebuilt `.kext` pack + `NamiMetal.bundle` + OSS phone tools + `SHA256SUMS` + `release-manifest.json`):**
  ```bash
  python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 --build-kexts
  # Or via the installer CLI directly (with prebuilt kexts):
  ./installer/ios27-installer pack-oss --release-pack \
      --tag v27.3 \
      --device redfin \
      --generic-kernel path/to/kernel.development.nami \
      --kexts-dir ./dist/redfin-kexts \
      --output dist/release-v27.3
  ```
- **Package a single open-source tarball with generic kernel, kexts, and `nami-kext-sdk`:**
  ```bash
  ./installer/ios27-installer pack-oss \
      --generic-kernel path/to/kernel.development.nami \
      --kexts-dir ./dist/redfin-kexts \
      --include-kext-sdk \
      --output dist/namios-oss.tar.gz
  ```
- **Build a complete `boot.img` + TWRP ZIP with user-dropped `.kext`s or a `namios-kexts-*.tar.gz` pack (CLI):**
  ```bash
  ./installer/ios27-installer build \
      --inputs ~/ios27-redfin-installer/inputs \
      --kexts ./namios-kexts-redfin-v27.3.tar.gz \
      --output ~/ios27-redfin-installer/out
  ```
- **Or drag & drop `namios-kexts-*.tar.gz` / `*.kext` files directly into the Web UI** (`./installer/ios27-installer ui`) or set the
  **Drop-In Kexts Folder or Archive** under *Advanced options*.
- **At boot (`core/nami_kext.c`):** XNU validates the CRC32-protected `NAMIKEXT` manifest and each kext's
  `__nami_kext_meta` (`NAMI_KPI_ABI_VERSION`), applies strict 16 KiB W^X page permissions (`__TEXT` ROX,
  `__DATA_CONST`+GOT RNX, `__DATA` RWNX; rejected kexts are never executable), runs `__nami_fdt`, `__init_entry_set`,
  `__mod_init_func`, `__nami_iokit_pub`, `__nami_rootdev`, and merged/sorted `__nami_init` hooks, and reports loaded
  kexts via the read-only `nami.board.kexts` sysctl.

---

## 5. Checklist for Releasing a Community Driver / Kext Pack

When publishing a NamiOS driver pack or future `.kext` release:

- [ ] **Pin your ABI target:** state the exact `NAMI_KPI_ABI_VERSION` and subsystem `*_OPS_ABI_VERSION` your driver targets.
- [ ] **Bundle a declarative `device.toml`:** include `devices/<codename>/device.toml` (`[device]`, `[memory]`,
      `[display]`, `[boot]`, `[soc]`) and `pull-soc.sh` — never hardcode board addresses in C/C++.
- [ ] **Zero proprietary binaries in your repo/release:** never redistribute Apple IPSW files, dyld caches, FairPlay
      assets, or Qualcomm/OEM firmware blobs; document which files users pull from their own device/factory image.
- [ ] **State verification level clearly:** label each subsystem as `verified (driver)`, `verified (userland)`, or
      `human-verified`, and note which base NamiOS commit / release tag was tested.
- [ ] **Pass all NamiOS host audits:** `tools/layer-audit.py --check`, `tools/check-nami-abi.py --check`, and
      `tools/xnu-diff-audit.py --check` (if modifying `xnu/src/`).
- [ ] **Upstream reusable drivers & catalog entries:** if your driver targets a Qualcomm block, panel IC, PMIC, or
      generic ARM64 subsystem that other devices can reuse, open an upstream PR against `main` instead of maintaining a
      private fork — see **[CONTRIBUTING.md](../CONTRIBUTING.md)**.
