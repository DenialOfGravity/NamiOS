# Building, Creating, and Releasing Kexts

NamiOS separates its generic XNU base kernel (`core/`, `osfmk/platform/nami/`, general `iokit/`) from hardware drivers
(`qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/`) using **strictly one-way calls**, **Apple kext-exported KPIs**, and
**versioned registration ABIs** (`SYS-12`, `SYS-23`).

This guide explains:
1. How to **write and build** a clean NamiOS hardware driver/kext today.
2. What is **already proven** vs. **what is still needed** for true drop-in `.kext` loading.
3. The planned **installer kext-bundle workflow** (combining a NamiOS generic shim + base kernel release with
   user-dropped kexts, `device.toml`, and an Apple IPSW — without compiling XNU).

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
   (`31/31` ops structs enforced by [`tools/check-nami-abi.py`](../tools/check-nami-abi.py)).
3. **Kext-exported KPIs only:** use symbols Apple exports to kexts (`xnu/src/config/*.exports`, public lists first).
   Anything unexported goes through a single real function in [`core/nami_kpi.{h,c}`](../xnu/src/bsd/dev/nami/core/nami_kpi.h)
   gated by `nami_kpi_abi_version()` (`kpi: 0` enforced by `tools/layer-audit.py`).
4. **Zero hardcoded board facts:** read MMIO bases, IRQs, and SMMU stream IDs via `nami_soc_{pa,irq,stream}()` or
   `core/nami_fdt.h` (live Linux FDT). Internal register offsets inside one IP block stay in the driver.
5. **Cope with missing hardware:** if your FDT node or board resource is absent, log one clean line and do not start —
   **never panic** (verified by `NAMI_NO_DRIVERS=1` on `tools/qemu-smoke.py`).
6. **Keep Apple files untouched:** driver logic lives exclusively in our own files.

---

## 2. Available Pluggable Core Interconnects

Pick the `core/nami_*.h` interface for your subsystem:

| Subsystem | Core Header | Example Backend |
|---|---|---|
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

### Minimal driver skeleton (C)

```c
#include <stdint.h>
#include <sys/errno.h>
#include "../core/nami_abi.h"
#include "../core/nami_fdt.h"
#include "../core/nami_kpi.h"
#include "../core/nami_panel.h"
#include "../core/nami_startup.h"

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
    if (!nami_fdt_has_compatible("vendor,my-panel")) {
        return;
    }

    /* 3. Register with versioned ABI check (fails closed on mismatch) */
    int rc = nami_panel_register(&my_panel_ops);
    if (rc != 0) {
        /* log one line and return — never panic */
        return;
    }
}

NAMI_STARTUP_ENTRY(my_panel, NAMI_STARTUP_RANK_PERIPH, my_panel_init);
```

### Registering in the build & running audits

1. Add your `.c` file to `xnu/src/bsd/conf/files` tagged `optional config_nami_drivers` (so `NAMI_NO_DRIVERS=1`
   continues to compile a clean driverless kernel).
2. Build and audit:
   ```bash
   tools/agent/localbuild/build.sh xnu
   python3 tools/layer-audit.py --check          # verifies call: 0, kpi: 0, hw: 0 new
   python3 tools/check-nami-abi.py --check       # verifies NAMI_ABI_HEADER + registration check
   python3 tools/xnu-diff-audit.py --check       # verifies XNU rebase hygiene
   python3 tools/qemu-smoke.py                   # proves base kernel still boots cleanly without your driver
   ```
3. **Standalone `-kext` Mach-O link test:** our cross-toolchain's `ld64` supports `-kext`, so you can verify a
   driver object links cleanly against the kext KPI surface with zero unresolved base-kernel internals:
   ```bash
   # Example: linking a driver object as a standalone relocatable kext Mach-O
   ld64 -arch arm64 -kext -r my_panel.o -o my_panel.kext
   ```

---

## 4. What Exists Today vs. Roadmap for Drop-In Kext Releases

### What is ready today
- **Zero-driver generic base kernel:** `NAMI_NO_DRIVERS=1` links and boots cleanly on QEMU `virt` (`SYS-12`, `SYS-24`).
- **Zero reverse-direction coupling & kext KPIs:** `call: 0`, `kpi: 0` (`SYS-12`).
- **Self-checking versioned ABIs:** `31/31` ops structs carry `NAMI_ABI_HEADER` (`abi_version` + `struct_size`), plus
  `nami_kpi_abi_version()` (`SYS-23`).
- **Board-agnostic ARM64 boot shim:** one `shim/out/Image` boots across devices (`SYS-28`).
- **Precedent in-kernel kext loader:** `SweetFPKext` already relocates and runs a separately compiled kext (`fairplay27.bin`)
  inside this kernel.

### What is still needed for true drop-in `.kext` packs (Next Milestone)
Today, in-tree drivers are still statically linked into `kernel.development.nami` at XNU build time — there is **not yet**
a general drop-in kext linker/loader wired into `installer/`. The planned architecture to let users assemble a device
image **without compiling XNU** is:

```
  Official NamiOS Release               User / Community Inputs
  ┌─────────────────────────┐          ┌──────────────────────────────────┐
  │ • Generic shim/Image    │          │ • devices/<codename>/device.toml │
  │ • Generic base kernel   │          │ • Drop-in *.kext driver pack(s)  │
  │   (NAMI_NO_DRIVERS=1 +  │    +     │ • User-supplied Apple IPSW       │
  │    KPI symbol table)    │          │ • Device proprietary firmware    │
  └───────────┬─────────────┘          └────────────────┬─────────────────┘
              └───────────────────┬─────────────────────┘
                                  ▼
                ┌───────────────────────────────────┐
                │   installer/ (NamiOS Installer)   │
                │  1. Validates kext ABI vs kernel  │
                │  2. Bundles kexts into boot image │
                │  3. Builds ADT + APFS rootfs      │
                └─────────────────┬─────────────────┘
                                  ▼
           namios-<codename>-boot.img  +  namios-<codename>-twrp.zip
```

Two complementary loading mechanisms fit cleanly onto our existing `SYS-11`–`SYS-28` foundation:

1. **Image-pack kext bundling (Apple iOS kernelcollection model — zero boot-time slowdown, recommended):**
   - `tools/mkpayload.py` (invoked by `installer/`) accepts `--kext path/to/foo.kext ...`, validates each kext's
     `NAMI_KPI_ABI_VERSION` metadata, and appends the kext Mach-O segments into the `SWEETXNU` payload right alongside
     the base kernel (or prelinks them against the base kernel's exported KPI symbol table on the PC).
   - At boot, XNU maps the bundled kexts before `NAMI STARTUP`, runs their `NAMI_FDT_RESOLVER_ENTRY` /
     `NAMI_STARTUP_ENTRY` / `NAMI_IOKIT_PUBLISH_ENTRY` hooks, and lets even **early storage drivers** (UFS/NVMe) come up
     before rootfs mount with virtually zero added boot time (~tens of milliseconds).
2. **Boot-folder drop-in kexts (Hackintosh EFI-style UX):**
   - Users drop `.kext` binaries into an input folder (`--kexts ./my-device-kexts/`) in the installer (or on a small boot
     partition/ramdisk), and a generalized in-kernel NamiOS kext loader (evolving from `SweetFPKext`'s Mach-O loader)
     relocates, verifies `NAMI_ABI_HEADER` + `nami_kpi_abi_version()`, and initializes them cleanly — failing closed
     with a single log line if a kext was built against an incompatible ABI.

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
