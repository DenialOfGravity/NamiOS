# Building, creating and releasing kexts

NamiOS splits its kernel in two: a generic base kernel that knows no hardware, and **drop-in `.kext` bundles** (18 on Pixel 5:
2 base, 1 pure-data SoC profile, 7 Qualcomm logic blocks, 8 board peripherals) that hold the drivers and chip data. A kext is compiled
on its own, then linked onto the base kernel when the boot image is packed, so adding or fixing a driver or chip table does not need a
new kernel build.

| You want to | Read |
|---|---|
| Write a driver for a chip NamiOS does not support yet | [1. Rules](#1-rules-every-driver-follows), [2. Interfaces](#2-pick-an-interface), [3. A new kext](#3-write-a-new-kext) |
| Rebuild or change one of the existing kexts | [4. Build kexts](#4-build-kexts), [5. The fast loop](#5-the-fast-loop-for-kext-only-changes) |
| Put kexts into a boot image without compiling anything | [6. Pack an image](#6-pack-kexts-into-a-boot-image) |
| Publish a kext or a full release | [7. Release](#7-release) |
| Work out why a kext does not load | [8. Pitfalls](#8-pitfalls) |

All kexts are defined once in [`kexts/`](../kexts/README.md), which also lists what depends on what. Layers and naming:
[namios-architecture.md](namios-architecture.md).

---

## 1. Rules every driver follows

They apply to `xnu/src/bsd/dev/nami/{qcom,periph}/`, `xnu/src/iokit/Kernel/arm/nami/qcom/` and every standalone kext.

1. **Calls go one way.** A driver may call `core/`. General code never calls a driver by name: the driver registers itself
   (`NAMI_STARTUP_ENTRY`, `NAMI_IOKIT_PUBLISH_ENTRY`, `NAMI_FDT_RESOLVER_ENTRY`, `NAMI_ROOTDEV_ENTRY`, or an ops table).
   `qcom/` never calls `periph/` directly either. Checked by [`tools/layer-audit.py`](../tools/layer-audit.py).
2. **Every ops table is versioned.** Its struct starts with `NAMI_ABI_HEADER`
   ([`core/nami_abi.h`](../xnu/src/bsd/dev/nami/core/nami_abi.h)), the driver fills it with `NAMI_OPS_INIT(VERSION, type)`, and
   the registration function takes it through `NAMI_ABI_ADOPT`. A table of the same version that is shorter (an older
   driver) is accepted as a zero-filled copy; a longer one or another version is refused. So a new member goes at the end,
   zero means "absent", every reader tests it, and the driver sets everything before registering. Checked by
   [`tools/check-nami-abi.py`](../tools/check-nami-abi.py).
3. **Kexts talk through `core/`.** The one exception: a kext may call a platform kext (`platform = true`, today `QcomSoC`)
   directly and one way, **only through that platform's versioned interface header** (for `QcomSoC`:
   [`qcom/nami_qcom_soc.h`](../xnu/src/bsd/dev/nami/qcom/nami_qcom_soc.h), never manual `extern` declarations). The platform
   kext sets `platform_abi_version = N` in `kext.toml` and stamps `NAMI_KEXT_PLATFORM_PROVIDE("QcomSoC", N)`; every consumer
   compiled against its header automatically stamps `NAMI_KEXT_PLATFORM_REQUIRE("QcomSoC", N)` into
   `__DATA_CONST,__nami_plat_abi` (leaving `struct nami_kext_meta` at 96 bytes unchanged). Both `build-device-kexts.py` and
   `nami-kext-link.py` refuse version mismatches and refuse any consumer that imports symbols from a versioned platform kext
   without a matching version stamp (so mixing an older unversioned consumer such as `v27.3-alpha5` with a newer versioned
   `QcomSoC` is refused at link time, while standalone peripheral/base/profile kexts with zero imports from `QcomSoC`, and
   complete unversioned packs, still link cleanly). No other direct links, no dependency loops, `depends` names every kext it
   imports from and no other. [`tools/nami_links.py`](../tools/nami_links.py), run by `layer-audit.py` and
   `build-device-kexts.py`, reads the built `.kext` files; the links that are left from before SYS-62 are listed in
   `tools/layer-audit.allow`.
4. **Only functions kexts may use (closed KPI export list, SYS-61).** Take what Apple exports (`xnu/src/config/*.exports`;
   `BSDKernel`, `IOKit`, `Libkern` and `Mach` before `Private` and `Unsupported`). For anything else there is
   [`core/nami_kpi.h`](../xnu/src/bsd/dev/nami/core/nami_kpi.h). Unlisted `_nami_*` and `_sysctl__nami_*` symbols are
   **refused**: every `core/` symbol callable by a kext must be listed explicitly in
   [`tools/nami-core.exports`](../tools/nami-core.exports).
5. **Two kext classes (SYS-61, KPI ABI stays `2`).** Every `kext.toml` declares `class = "portable"` or `class = "build-bound"`:
   - **`portable`** (default for third-party `nami-kext-sdk` kexts; used by all 3 data profiles and all 8 peripheral IC kexts,
     including `NamiPMICQcom`): compiled with public `Kernel.framework/Headers` + NamiOS `core/` headers only (zero
     `XNU_KERNEL_PRIVATE`, `KERNEL_PRIVATE`, `PRIVATE`, or `PrivateHeaders`), closed public Apple + `tools/nami-core.exports`
     allowlist (no `FROM_MACROS`, no `Private`/`Unsupported` exports), stamped with `NAMI_KEXT_F_PORTABLE`. Works on **every**
     KPI v2 kernel without rebuilding.
   - **`build-bound`** (used by the SoC/base kexts that need private XNU structs, C++ IOKit internals, or private headers):
     allowed `XNU_KERNEL_PRIVATE` + `EXPORT_HDRS` + `FROM_MACROS`, stamped with `NAMI_KEXT_F_BUILD_BOUND` + the kernel's
     `LC_UUID` in `__DATA_CONST,__nami_build_id` (keeping `struct nami_kext_meta` at 96 bytes). Checked by `nami-kext-link.py`,
     `mkimage.py`, and the installer; mismatches are refused with a clear message naming the release needed. When a user updates
     their kernel, the installer pairs the matching build-bound kext pack automatically while portable kexts stay unchanged.
   - **Pre-SYS-61 (`v27.3-alpha5`) transition:** unstamped alpha5 kexts remain linkable onto alpha5 kernels so existing alpha5
     boot images stay editable in the installer, and are refused on post-SYS-61 kernels.
6. **No board facts in code.** Addresses, interrupts and SMMU stream IDs come from `nami_soc_{pa,irq,stream}()` or the live
   Linux device tree (`core/nami_fdt.h`). Register offsets inside a block may stay in the driver.
7. **Missing hardware is normal.** Log one line, call `nami_iface_decline("nami_..._ops", "chip-absent")` (so
   `nami.debug.ifaces` shows `declined`, not an error), and do not start. Never panic.
8. **Apple's files stay as they are.** Driver logic lives in our own files.

### Kernel functions for drivers on any SoC

`core/nami_kpi.h` has one vendor-neutral, `portable`-safe function per job (all strictly additive in KPI ABI v2):

| Job | Function |
|---|---|
| Cache maintenance | `nami_kpi_dcache_op(addr, len, flags)`; skips the work for hardware-coherent DMA (`NAMI_DCACHE_DMA_COHERENT`) |
| Map registers or reserved memory | `nami_kpi_io_map(phys_addr, size, flags)`, `nami_kpi_io_unmap()` |
| Wired VM & contiguous DMA pages | `nami_kpi_kmem_alloc(&va, size, flags)`, `nami_kpi_alloc_contig(&va, size, align_mask, max_pa, flags)`, `nami_kpi_kmem_free(va, size)` |
| C heap allocation | `nami_kpi_alloc(size)`, `nami_kpi_alloc_nowait(size)`, `nami_kpi_free(ptr, size)` (avoids `kalloc_type`/`kalloc_data`/`IOMalloc` `FROM_MACROS`) |
| Locks (mutex, rw, spin) | `nami_kpi_mtx_*`, `nami_kpi_rw_*`, `nami_kpi_spin_*` (avoids `LCK_GRP_DECLARE`/`LCK_*_DECLARE` `FROM_MACROS`) |
| Dynamic sysctls | `nami_kpi_sysctl_add_{int,uint,quad,string,proc}(subsys, name, flags, ...)`, `nami_kpi_sysctl_remove(oid)`, `nami_kpi_sysctl_io_{number,string}` (avoids `_sysctl_register_oid_early` `FROM_MACROS`) |
| Thread affinity & cross-CPU calls | `nami_kpi_thread_bind_cpu(cpu)`, `nami_kpi_cpu_xcall(include_self, fn, arg)`, `nami_kpi_kernel_thread_start_priority(...)` |
| Sleep, spin & VFS kernel context | `nami_kpi_sleep_ms(ms)`, `nami_kpi_sleep_leeway_ms(ms, leeway_ms)`, `nami_kpi_delay_us(us)`, `nami_kpi_vfs_context_kernel()` |
| Secure monitor calls | `nami_kpi_smccc_call(a0..a7, flags, &res)`; the Qualcomm retry loop is in `qcom/nami_qcom_scm.c`, not here |
| Interrupts & ITS MSI-LPIs | `nami_kpi_irq_{attach,detach,set_mask,set_affinity}`, `nami_kpi_its_*` |
| Pin memory for DMA | `nami_kpi_dma_{pin_user,pin_phys,pin_surface,alloc_kbuf,get_segment,unpin}` |

From Apple's public kext exports (`BSDKernel`, `IOKit`, `Libkern`, `Mach`), use `vnode_open()`/`vn_rdwr()`/`vnode_getattr()`/`vnode_setattr()`
(paired with `nami_kpi_vfs_context_kernel()`), `PE_parse_boot_argn()` (instead of `TUNABLE`), and `kernel_thread_start()`/`assert_wait_deadline()`/`thread_block()`.
Do **not** call `kmem_alloc_external()` (`Unsupported.exports`), `cpu_broadcast_xcall()` (`Private.arm64.exports`),
`vfs_context_kernel()` (`Private.exports`), `ml_io_map()`/`delay()`/`delay_for_interval()` (`Unsupported.exports`), or
private XNU macros (`SYSCTL_*` under `XNU_KERNEL_PRIVATE`, `LCK_*_DECLARE`, `TUNABLE`, `kalloc_type`) in `portable` kexts:
`tools/nami-kext-link.py` rejects them. Display, GPU, video and camera drivers share buffers through `nami_surface_*`
([`core/nami_surface.h`](../xnu/src/bsd/dev/nami/core/nami_surface.h)), which describes linear, UBWC, AFBC, AFRC, DCC and
NVIDIA block layouts. All legacy v1 compatibility shims were removed in `NAMI_KPI_ABI_VERSION = 2` (`SYS-56`).

---

## 2. Pick an interface

Headers are in `xnu/src/bsd/dev/nami/core/`. Unless noted, the examples are next to it in `qcom/` and `periph/`.

| Subsystem | Header | Example driver |
|---|---|---|
| **I²C, SPI, GPIO and regulators** | `nami_bus.h` | `qcom/nami_geni.c`, `qcom/nami_tlmm.c`, `qcom/nami_rpmh.c` |
| PMIC registers, real-time clock, watchdog, restart | `nami_pmic.h`, `nami_rtc.h`, `nami_wdt.h`, `nami_reboot.h` | `qcom/nami_spmi.c`, `qcom/nami_qcom_platform.c` |
| CPU frequency, performance counters, sleep | `nami_cpufreq.h`, `nami_pmu.h`, `nami_sleep.h` | `qcom/nami_qcom_cpufreq.c`, `qcom/nami_qcom_pmu.c`, `qcom/nami_rpmh.c` |
| Storage and the root disk | `nami_blkdev.h` | `qcom/nami_ufs.c` |
| Display controller | `nami_display.h` | `iokit/Kernel/arm/nami/qcom/NamiFramebuffer.cpp` |
| Display panel | `nami_panel.h` | `periph/nami_panel_s6e3hc2.c` |
| GPU | `nami_gpu.h` | `qcom/nami_qcom_gpu.c`, `qcom/nami_a6xx.c` |
| Camera | `nami_camera.h` | `qcom/nami_cam.c`, `qcom/nami_icp.c`, `qcom/nami_ife.c` |
| Hardware video | `nami_video.h` | `qcom/nami_venus.c` |
| Wi-Fi, Bluetooth | `nami_wlan.h`, `nami_bt.h` | `qcom/nami_wlan.c`, `qcom/nami_bt.c` |
| Cellular | `nami_baseband.h` | `qcom/nami_mpss.c`, `qcom/nami_ipa.c` |
| Audio, amplifiers | `nami_audio.h` | `qcom/nami_adsp.c`, `periph/nami_cs35l41.c` |
| Haptics | `nami_haptic.h` | `periph/nami_periph_haptic.c` |
| Battery and charging | `nami_battery.h` | `periph/nami_charger.c` |
| NFC, fingerprint & trusted apps, motion sensors | `nami_nfc.h`, `nami_touchid.h`, `nami_sensors.h` | `periph/nami_periph_nfc.c`, `periph/nami_fpc.c` + `qcom/nami_qsee.c`, `qcom/nami_qcom_sensors.c` |
| Qualcomm platform interface (`QcomSoC`) | `qcom/nami_qcom_soc.h` (`NAMI_QCOM_SOC_ABI_VERSION`) | `qcom/nami_qcom_platform.c`, `qcom/nami_rpmh.c`, `qcom/nami_vmmu.c` |
| Reading a vendor's device tree | `nami_fdt.h` | `qcom/nami_qcom_fdt.c` |
| Hardware data-profile registry | `nami_profile.h` | `qcom/nami_qcom_sm7250_profile.c`, `kexts/data/qcom/QcomSM7150Profile` |

A driver for a chip on a bus talks to `nami_bus.h`, `nami_pmic.h`, `nami_thermal.h`, and `nami_touchid.h` (for trusted apps),
not to a Qualcomm function. It then works on any SoC whose kext provides that bus, PMIC, thermal, or trusted-app provider. All
8 peripheral IC kexts (panel, touch, amplifier, haptics, NFC, microphone-DSP, fingerprint, and Qualcomm PMIC charger/keys/torch)
now link as `portable` with `depends = []`.

---

## 3. Write a new kext

### 3.1 The code

This is a complete panel driver that compiles and links. It accepts only its own panel, and registers through a versioned table:

```c
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

NAMI_KEXT_META("NamiPanelMyPanel", "2.0.0");

static bool
mypanel_probe(const struct nami_panel_probe_info *info)
{
	return info->board_panel != NULL && strcmp(info->board_panel, "mypanel") == 0;
}

static bool
mypanel_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	/* send the panel's DCS brightness command through dsi */
	(void)dsi;
	(void)level;
	return true;
}

static const struct nami_panel_ops mypanel_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name           = "mypanel",
	.compatible     = "vendor,mypanel",
	.probe          = mypanel_probe,
	.set_brightness = mypanel_set_brightness,
	/* blank, unblank, set_refresh_hz, get_modes, get_backlight_caps, ... */
};

static void
mypanel_init(void)
{
	int rc = nami_panel_register_ops(&mypanel_ops);
	if (rc != 0) {
		printf("NAMI PANEL: mypanel not registered (%d)\n", rc);
	}
}
NAMI_STARTUP_ENTRY(20, "mypanel", mypanel_init);
```

- `NAMI_KEXT_META` is required, once per kext. The kernel compares its ABI number with its own before it runs any of the code.
- The first argument of `NAMI_STARTUP_ENTRY` is the rank: lower runs earlier. Register before whoever uses the interface runs
  (buses are 5 and 6, the GPU is 40).
- Leave out callbacks you do not have. The core treats an empty one as "not supported".
- Name source files uniquely across `core/`, `qcom/` and `periph/`: the kernel build puts all object files of a component in
  one folder.

[`tools/tests/sample_kext/nami_sample_kext.c`](../tools/tests/sample_kext/nami_sample_kext.c) shows every kind of entry point.

### 3.1.1 Pure-data profile kexts (`core/nami_profile`)

Keep **board config** (`devices/<codename>/device.toml`: physical addresses, IRQs, stream IDs), **data-profile kexts**
(`kexts/data/<vendor>/`: SoC-generation and IC-family register/sequence tables), and **logic driver kexts** (`kexts/soc/`,
`kexts/periph/`: state machines and IOKit services) separate.

A data-profile kext needs **zero** vendor kext dependencies (`depends = []`), compiles cleanly against the standalone
KPI ABI v2 `nami-kext-sdk`, and registers via `NAMI_PROFILE_INIT_ENTRY` so it always runs at
`STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND)` before `InitIOKit()` or any driver probe:

```c
#include "nami_abi.h"
#include "nami_kext.h"
#include "nami_profile.h"

NAMI_KEXT_META("NamiMySensorProfile", "2.0.0");

static const struct my_sensor_profile g_sensor_tbl = { /* ... */ };

static const struct nami_profile_desc g_sensor_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = "cam.sensor",
	.key              = "vendor,sensor-x1",   /* exact, "prefix*", or "*" */
	.owner            = "NamiMySensorProfile",
	.priority         = NAMI_PROFILE_PRIO_BOARD, /* overrides NAMI_PROFILE_PRIO_SOC */
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = 1u,
	.reserved         = 0u,
	.data             = &g_sensor_tbl,
	.data_size        = sizeof(g_sensor_tbl),
};

static void my_sensor_profile_init(void) {
	(void)nami_profile_register(&g_sensor_desc);
}
NAMI_PROFILE_INIT_ENTRY("my-sensor-profile", my_sensor_profile_init);
```

Logic drivers look up their profile with `nami_profile_find(domain, key, expected_abi, sizeof(struct ...))` (exact match beats
longest prefix wildcard beats `"*"`, higher priority wins) and log one clear line + refuse start cleanly if `NULL`. On a
running phone, `sysctl nami.board.profiles` lists every registered `domain/key@vABI:owner`. Complete standalone example:
[`tools/tests/sample_kext/nami_sample_profile_kext.c`](../tools/tests/sample_kext/nami_sample_profile_kext.c). Future
`QcomCameraVenus` sensor/CSIPHY/VCM tables, DSI panel init sequences, and Exynos/Tensor/MediaTek GPU/PMIC tables follow the
exact same pattern without changing `core/`.

### 3.2 Compile and check it

You need the toolchain from [`tools/agent/localbuild/`](../tools/agent/localbuild/README.md) (its patched clang and Apple's
linker) and XNU's kernel headers. The headers come from either of these:

- **one kernel build** in this repository, which installs them, or
- **the kext SDK**, `nami-kext-sdk-*.tar.gz` from a release, without any kernel build. Run the commands below in the unpacked
  folder. It gives the same `.kext`, byte for byte. In a repository, name it with `--sdk DIR`.

> The SDK in `v27.3-alpha3` and older lacks XNU's headers and cannot compile a kext. Use a newer one, or make one from a repository
> that has built a kernel: `python3 tools/mk-nami-kext.py --export-sdk DIR`.
>
> The SDK leaves out Apple's `corecrypto` headers, which must not be passed on. A kext that uses `libkern/crypto/*` or
> `sys/cprotect.h` needs the kernel build.

```bash
python3 tools/mk-nami-kext.py --kext-toml kext.toml -o out/NamiPanelMyPanel.kext
# or directly from source files (with NAMI_KEXT_META in the source, or --bundle-meta NAME:2.0.0):
python3 tools/mk-nami-kext.py -o out/NamiPanelMyPanel.kext nami_panel_mypanel.c
python3 tools/nami-kext-link.py inspect out/NamiPanelMyPanel.kext       # what it defines and imports

BASE=~/redfin27-build/work/xnu-nodrivers/dst/System/Library/Kernels/kernel.development.nami
python3 tools/nami-kext-link.py check --kernel $BASE out/NamiPanelMyPanel.kext
python3 tools/qemu-smoke.py --kext out/NamiPanelMyPanel.kext            # still boots with it in
```

`check` fails if the kext imports a function that the base kernel does not export. QEMU has no panel, so that boot proves only
that the kext loads and copes with missing hardware. If your kext uses another kext's functions, name that kext with `--dep-kext`.

### 3.3 Register it

Add `kexts/periph/panel/NamiPanelMyPanel/kext.toml` ([format](../kexts/README.md#kexttoml)) and the kext's name to each
`devices/<codename>/kexts.toml` that has the part. Then:

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync
```

Sources can live beside `kext.toml` in `src/`, or in `xnu/src/`. `kexts/**/kext.toml` is the single source of truth
(since SYS-75, driver sources are never added to `xnu/src/{bsd,iokit,libkern}/conf/files*`). `--check-sync` verifies
that every driver source under `xnu/src/bsd/dev/nami/{qcom,periph}/` and `xnu/src/iokit/Kernel/arm/nami/qcom/` is
claimed by a `kext.toml` and that `files*` contains zero monolithic driver entries.

### 3.4 Before you send it

```bash
python3 tools/check-nami-abi.py --check
python3 tools/layer-audit.py --check --kexts dist/redfin-kexts   # or --source-only before building kexts
python3 tools/xnu-diff-audit.py --check
python3 tools/tests/test_nami_kext.py
python3 tools/qemu-smoke.py
```

---

## 4. Build kexts

Kexts link against the generic driverless base kernel (the sole XNU build mode since SYS-75). Build it once (`REF` is
a branch or commit; only committed code is built):

```bash
tools/agent/localbuild/build.sh xnu REF
```

Then build a phone's kexts:

```bash
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts              # all 25
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts --only NamiTouchSecTS   # one, in 1-3 s
python3 tools/build-device-kexts.py --device sunfish --out dist/sunfish-kexts            # another phone
```

Each run links the result against the base kernel as a test and writes `kexts-manifest.json`, with the checksum, commit and
sources of every kext. `--only` takes a comma-separated list and leaves the other kexts in the folder alone. A useful minimum
for the first picture on a Pixel 5 is `QcomSoC,QcomAdrenoA6xx,QcomDisplayMDSS,NamiPanelS6E3HC2`.

The headers come from the last driverless build. Pass `--xnu-build-dir DIR` or `--kernel FILE` to use another one.

---

## 5. The fast loop for kext-only changes

If a branch changes only kext sources, there is no need to rebuild the kernel between tries:

1. Edit and **commit**. Kexts built from uncommitted files are marked `dirty`, and the merge check refuses them.
2. Rebuild that kext into the same folder: `build-device-kexts.py --device redfin --out DIR --only NAME`.
3. Pack it onto the driverless kernel you already have ([section 6](#6-pack-kexts-into-a-boot-image)) and boot it from RAM.
4. Audit the kexts themselves: `python3 tools/layer-audit.py --check --kexts DIR --base main`.

This holds only while the base kernel stays the same. A change in `core/`, in general `iokit/`, in Apple's files or in any
header under `xnu/src/` (also `qcom/*.h`) counts as a base-kernel change and needs a new driverless build.

On the maintainer's machine the same steps are `pa27 kexts --only NAME`, `MKIMAGE_KEXTS=DIR pa27 mkimage ...` and
`pa27 merge-check <ID>`.

---

## 6. Pack kexts into a boot image

```text
 base kernel (no drivers)  +  *.kext  +  device tree from devices/<codename>/
                  └──────────────┬──────────────┘
              tools/mkpayload.py checks ABI and imports, links
                                 ▼
                   boot.img: shim + kernel + kexts
```

**With the installer** (nothing to compile; takes a folder, a `.tar.gz`, or a `.zip`):

```bash
./installer/ios27-installer build --inputs ~/namios-inputs --kexts ./namios-kexts-redfin-v27.3.tar.gz --output ~/namios-out
```

`--kext FILE` adds a single kext and can be repeated. In the installer's window, add the files on its page.
To change the kexts of a boot image you already have, use the window's **Kexts** page: it links the kexts you choose to the kernel in that
image and saves a new one, which it can start from RAM or write to the phone. For a new phone, `build --bringup --kexts DIR` makes a boot image without any Apple or vendor file.

**By hand:**

```bash
python3 tools/mkadt.py device.adt --device redfin --highmem
python3 tools/mkpayload.py kernel.development.nami device.adt payload.bin \
    --kext-dir dist/redfin-kexts --cmdline "debug=0x8 serial=3 -v keepsyms=1"
NAMI_DEVICE=redfin bash shim/build.sh payload.bin boot.img
```

`shim/build.sh` needs AOSP's `mkbootimg` and `avbtool` (set `MKBOOTIMG` and `AVBTOOL` if they are not in your `PATH`).

**At boot** the kernel ([`core/nami_kext.c`](../xnu/src/bsd/dev/nami/core/nami_kext.c)) checks the CRC of the kext list, each
kext's ABI number, and the manifest's per-kext dependency bitmask (`NAMI_KEXT_MANIFEST_F_DEPS`). If a kext is refused at boot,
no kext that depends on it starts either (one `NAMI KEXT: skipped ...` line is logged per skipped dependent, and its pages stay
non-executable). Accepted kexts get strict W^X page protections, then run their entry points: device-tree resolvers, C++
constructors, IOKit classes, root disks, startup entries by rank. On the phone:
- `sysctl nami.board.kexts` lists what was loaded or skipped.
- `sysctl nami.debug.ifaces` lists every `core/` interface (`state=ok|declined|rejected|none`, owning `kext=...`, and any
  rejection detail). Compare it against `provides = [...]` in `kexts/**/kext.toml` with
  `python3 tools/check-kext-ifaces.py --device redfin --live`.

---

## 7. Release

**Version numbers**

| Number | Meaning | Raise it when |
|---|---|---|
| `NAMI_KPI_ABI_VERSION`, now `2` | Contract between the base kernel and all kexts | `core/nami_kpi` or the kext list format changes incompatibly |
| `*_OPS_ABI_VERSION` | Contract of one ops table | that table changes incompatibly (appending a member is compatible: rule 2 above) |
| `version` in `kext.toml` | One kext's own strict numeric SemVer `MAJOR.MINOR.PATCH` (max 23 chars, no git-SHA suffixes, `MAJOR >= kpi_abi_version`; `2.0.0` baseline on KPI v2) | that kext changes (mandatory before any release) |

**Mandatory release version-bump workflow (`SYS-56`)**

So the installer's Kext Manager detects updated kexts cleanly by SemVer, every kext whose `sources`, `kext.toml`, or `kpi_abi_version` changed since the previous `v*` release tag must increment its `version`:

```bash
python3 tools/build-device-kexts.py --check-versions            # verify against latest v* tag (or --since REF)
python3 tools/build-device-kexts.py --bump-versions             # bump X.Y.Z -> X.Y.(Z+1) (or <abi>.0.0 on ABI bump)
```

`tools/mk-release.py` enforces this check by default against the latest `v*` tag (override with `--since-tag TAG`, or `--no-version-check` for local dry-runs) and verifies every compiled `.kext` binary's embedded `version` and `kpi_abi_version` match `kext.toml` and the release's base kernel. Third-party kext repos receive the same `tools/kext_version.py` helper inside `nami-kext-sdk/tools/`.

**A full release pack:** the driverless kernel, shim, SDK, kexts, Metal driver, open-source phone tools, licence texts, manifest
and checksums. It uploads nothing.

```bash
python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 --device redfin --build-kexts
```

Commit first. The pack takes the newest builds whose sources are the same as in your commit. If a part has no such build, packing
stops and names the command that makes it. The SDK takes XNU's headers from your last kernel build.

**One archive** for the installer: `./installer/ios27-installer pack-oss --generic-kernel KERNEL --kexts-dir DIR
--include-kext-sdk --output dist/namios-oss.tar.gz`.

**Publishing your own kext or pack**

- [ ] State the `NAMI_KPI_ABI_VERSION` (currently `2`) and the NamiOS release or commit you built against.
- [ ] Use strict numeric SemVer `MAJOR.MINOR.PATCH` (`MAJOR >= kpi_abi_version`, max 23 chars) and bump `version` on every release.
- [ ] Include no Apple files, firmware or device dumps. Say which files users pull from their own phone.
- [ ] Say how each part was tested: `host-only`, `verified (driver)`, `verified (userland)` or `human-verified`, and on which phone.
- [ ] Keep addresses in `devices/<codename>/device.toml`, not in the code.
- [ ] Pass the checks in [3.4](#34-before-you-send-it).
- [ ] To show it on the project website, add an entry: [kexts/community/README.md](../kexts/community/README.md).
- [ ] Send reusable drivers upstream, so that other phones get them too: [CONTRIBUTING.md](../CONTRIBUTING.md).

---

## 8. Pitfalls

- **No weak stubs (SYS-58).** The base kernel is linked before the kexts, and each kext keeps calling its own copy of what it
  defines, so a weak default is never replaced. Use an ops table in `core/` that the real driver registers, and handle
  "nothing registered". `tools/nami-kext-link.py` refuses a symbol that both a kext and the base kernel define, and one that is
  weak in one kext and strong in another; this holds for any kext, third-party ones too. It cannot see a stub whose real
  function is in no kext of the set: `tools/layer-audit.py --check --source-only` finds explicit weak definitions, but only in
  this repository's `bsd/dev/nami`, `iokit/Kernel/arm/nami` and `osfmk/platform/nami`. For your own sources, check that
  yourself. A few pairs in released packs (v27.3-alpha1 to alpha5) still link, with a warning.

| What you see | Why |
|---|---|
| A kext compiles against headers you did not expect | All worktrees share `~/redfin27-build/work/xnu-nodrivers`. Its headers are from whichever commit was built there last. Rebuild the driverless kernel from your branch |
| `--xnu-build-dir` finds no headers | It wants the build slot itself (`.../xnu-nodrivers`), not the `build/` folder inside |
| Duplicate sysctl symbol between `core/` and a kext | `tools/nami-kext-link.py` refuses duplicate `_sysctl__*` OIDs across base kernel and kexts at prelink time |
| Debug "poke" commands do nothing | Kexts are built without `CONFIG_NAMI_BRINGUP_DEBUG` |
| Changing a `config/MASTER` file has no effect | Build once with `XNU_CLEAN=1` |
| The kernel log says the ABI does not match | Kext and base kernel come from different releases. Take both from the same one |
