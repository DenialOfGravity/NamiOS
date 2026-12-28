# SYS-61: Two-class kext policy, 20-kext audit, and build-binding analysis

*Prepared 2026-12-28 for [SYS-61](../tasks/SYS-61.md) step 1. Audited directly against `main` (`613d9de9`), `task/SYS-62` (`44a85648`, read-only), `task/SYS-64` (`d4d2b643`, read-only), and the 20 built `.kext` binaries (`task_SYS-62-636735829d`, `task_SYS-60-sunfish`, `task_SYS-60-flame`). **Host-only**.*

---

## 1. Two proposed kext classes

| Property | **Portable** (`class = "portable"`) | **Build-bound** (`class = "build-bound"`) |
|---|---|---|
| **Headers allowed** | Public XNU `Kernel.framework/Headers` + NamiOS `core/` headers (`nami_kpi.h`, `nami_bus.h`, `nami_fdt.h`, `nami_profile.h`, `nami_abi.h`, ops headers) | Full in-tree `EXPORT_HDRS` / `PrivateHeaders` + private kernel headers (`vnode_internal.h`, `pmap.h`, `NamiSurface.h`, `mac_policy.h`, `corecrypto/`) |
| **Compiler defines** | **No** `XNU_KERNEL_PRIVATE`, **no** `BSD_KERNEL_PRIVATE`, **no** `KERNEL_PRIVATE` / `PRIVATE` | `-DXNU_KERNEL_PRIVATE=1` (and `BSD_KERNEL_PRIVATE` / `KERNEL_PRIVATE`) |
| **Imports allowed** | Closed allowlist: Apple public `BSDKernel`/`IOKit`/`Libkern`/`Mach` exports + explicitly listed `tools/nami-core.exports` (no wildcard `_nami_*`, no `Private`/`Unsupported`) | Same closed KPI list + approved Apple `Private`/`Unsupported` exports + `FROM_MACROS` (`lck_*_startup_init`, `kalloc_ext`, etc.) + versioned `QcomSoC` platform ABI (`SYS-64`) |
| **Kernel compatibility check** | `kpi_abi_version == 2` only (no kernel-build stamp required) | `kpi_abi_version == 2` **AND** matching kernel build stamp (kernel `LC_UUID` or private-header hash) |
| **Binary metadata** | Keeps `struct nami_kext_meta` at **96 bytes** (`NAMI_KPI_ABI_VERSION` stays `2`). Class flag in `nami_kext_meta.flags` (host-checked) + optional separate `__DATA_CONST,__nami_build_id` section (same pattern as `SYS-64`'s `__nami_plat_abi`) | Same: `NAMI_KEXT_F_BUILD_BOUND` in `flags` + `__DATA_CONST,__nami_build_id` record carrying the kernel build ID |
| **Stability promise** | Guaranteed to keep linking and working across **all** NamiOS releases on `NAMI_KPI_ABI_VERSION = 2` without rebuilding | Valid only for the matching kernel build (or matching private-header set); refused with a clear message on mismatch |

---

## 2. Real audit of all 20 registry kexts (`XNU_KERNEL_PRIVATE` and imports)

Today `tools/mk-nami-kext.py` sets `-DXNU_KERNEL_PRIVATE=1` for every kext with `in_tree = true` (**18 of 20**), and still sets `-DKERNEL_PRIVATE=1 -DPRIVATE=1` and `-I Kernel.framework/PrivateHeaders` even for the 2 `in_tree = false` profile kexts (`QcomSM7150Profile`, `QcomSM8150Profile`).

Imports below were measured by `tools/nami-kext-link.py` on built `.kext` binaries (`task_SYS-62-636735829d` + `task_SYS-60-{sunfish,flame}`), cross-checked against `task/SYS-62` (`QcomDisplayMDSS`/`QcomAdrenoA6xx`) and `task/SYS-64` (`NamiFPC` -> `depends = []`).

### Group A — Portable today (5 kexts: zero `XNU_KERNEL_PRIVATE` needed)

| # | Kext | `in_tree` today | Built imports (total / Apple priv / macro / unlisted `_nami_*`) | Why `XNU_KERNEL_PRIVATE` is NOT needed | Class |
|---|---|---|---|---|---|
| 1 | `QcomSM7150Profile` | `false` | 1 / 0 / 0 / 0 (`_nami_profile_register`) | Pure data table; already builds without `XNU_KERNEL_PRIVATE` | **Portable** |
| 2 | `QcomSM8150Profile` | `false` | 1 / 0 / 0 / 0 (`_nami_profile_register`) | Pure data table; already builds without `XNU_KERNEL_PRIVATE` | **Portable** |
| 3 | `QcomSM7250Profile` | `true` | 1 / 0 / 0 / 0 (`_nami_profile_register`) | Pure data table; `in_tree=true` only because its `.c` sits in `xnu/src/bsd/dev/nami/qcom/` | **Portable** |
| 4 | `NamiPanelS6E3HC2` | `true` | 15 / 1 (`_delay_for_interval`) / 0 / 11 | Zero locks, zero sysctls, zero private structs; swap `delay_for_interval` for `IOSleep`/`nami_kpi` and list its `core/` exports | **Portable** |
| 5 | `NamiRT5514` | `true` | 19 / 1 (`_delay_for_interval`) / 0 / 11 | Zero locks, zero sysctls, zero private structs; swap `delay_for_interval` for `IOSleep`/`nami_kpi` and list its `core/` exports | **Portable** |

### Group B — Convertible to Portable with small cleanup (5 peripheral kexts)

These 5 kexts touch **zero** private XNU struct fields (`vnode_internal`, `pmap`, `proc_private`, `NamiSurface`, IOKit C++). They only use `XNU_KERNEL_PRIVATE` today for static lock/sysctl macros (`LCK_MTX_DECLARE`, `SYSCTL_*`), `kern/sched_prim.h`/`kern/thread.h`, `PE_parse_boot_argn`, or `kalloc_type` — all replaceable with public KPI (`lck_mtx_alloc_init`, `IOMallocData`) and small `core/nami_kpi` wrappers.

| # | Kext | Built imports (total / Apple priv / macro / unlisted `_nami_*` / peer) | What keeps it build-bound today | Class (now → target) |
|---|---|---|---|---|
| 6 | `NamiTouchSecTS` | 42 / 1 (`_delay`) / 0 / 14 / 0 | `kern/thread.h` + `kern/sched_prim.h` (`assert_wait`/`thread_block`/`kernel_thread_start`), `PE_parse_boot_argn`, `delay` | Build-bound → **Portable** (small cleanup) |
| 7 | `NamiAmpCS35L41` | 47 / 1 (`_delay_for_interval`) / 3 / 24 / 0 | `LCK_MTX_DECLARE`, `SYSCTL_*`, `PE_parse_boot_argn`, `delay_for_interval` | Build-bound → **Portable** (small cleanup) |
| 8 | `NamiHapticDRV2624` | 41 / 0 / 3 / 18 / 0 | `LCK_MTX_DECLARE`, `SYSCTL_*`, `kern/sched_prim.h`/`thread.h`, `PE_parse_boot_argn` | Build-bound → **Portable** (small cleanup) |
| 9 | `NamiNFCST54J` | 63 / 1 (`_delay_for_interval`) / 3 / 12 / 0 | `LCK_MTX_DECLARE`, `SYSCTL_*`, `kern/sched_prim.h`/`thread.h`, `PE_parse_boot_argn` (`kern_control`/`kpi_mbuf` are public KPI) | Build-bound → **Portable** (small cleanup) |
| 10 | `NamiFPC` | 79 / 2 (`_delay`, `_vfs_context_kernel`) / 7 / 9 / 0 *(after SYS-64)* | `LCK_MTX_DECLARE`, `SYSCTL_*`, `kalloc_type`, `kern/sched_prim.h`/`thread.h`, `vfs_context_kernel` (`depends=[]` after SYS-64!) | Build-bound → **Portable** (small cleanup) |

### Group C — Genuinely Build-bound (10 kexts: require private XNU internals)

| # | Kext | Built imports (total / Apple priv / macro / unlisted `_nami_*` / peer) | Why `XNU_KERNEL_PRIVATE` / private headers are genuinely needed | Class |
|---|---|---|---|---|
| 11 | `NamiCoreCrypto` | 35 / 6 / 2 / 0 / 0 | Private Apple `corecrypto/*.h` and `libkern/crypto/register_crypto.h` (`struct crypto_functions`); licence forbids exporting these headers into the SDK | **Build-bound** |
| 12 | `NamiAMFI` | 279 / 19 (+ `_mac_policy_register`) / 8 / 4 / 0 | Private `security/mac_policy.h` (`struct mac_policy_ops` ABI), `sys/proc_private.h`, `cs_blobs`, C++ `IOUserClient` vtable | **Build-bound** |
| 13 | `NamiPMICQcom` | 87 / 4 / 3 / 38 / 12 (`QcomSoC`) | Direct `QcomSoC` SPMI/platform calls, `ml_io_map`, `LCK_MTX_DECLARE`, `SYSCTL_*`, `sched_prim`/`thread` *(could migrate later if `ml_io_map`/locks cleaned up)* | **Build-bound** |
| 14 | `QcomSoC` | 311 / 21 / 8 / 105 / 0 (`platform=true`) | `sys/vnode_internal.h`, `vm/pmap.h`, `vm/vm_kern_xnu.h`, `arm/caches_internal.h`, `arm/cpu_number.h`, `cdevsw`/`devfs`, `sock_socket_internal`, `ifnet_allocate_extended`, `SecureDT*`, `cpu_broadcast_xcall` | **Build-bound** |
| 15 | `QcomAdrenoA6xx` | 376 / 8 / 7 / 64 / 4 (`QcomSoC` after SYS-62) | `vm/pmap.h`, `vm/vm_kern_xnu.h`, `arm/caches_internal.h`, `SecureDT*`, `kalloc_type`, C++ `IOAcceleratorES` + direct `NamiSurface` C++ object layout | **Build-bound** |
| 16 | `QcomDisplayMDSS` | 431 / 2 / 3 / 48 / 12 (`QcomSoC` after SYS-62) | C++ `AppleCLCD`/`NamiM2Scaler` vtables + direct `NamiSurface` C++ field access (`ubwcLive`, `bytesPerRow`, etc.), `cpu_to_processor`, `ml_io_map`, `kern/task.h` | **Build-bound** |
| 17 | `QcomAudioADSP` | 156 / 5 / 7 / 33 / 5 (`QcomSoC` after SYS-62) | `sys/vnode_internal.h` (direct `vp->v_type` deref at `nami_adsp.c:5351`), `vm/pmap.h`, `vm/vm_kern_xnu.h`, `arm/caches_internal.h`, `cdevsw`/`devfs`, `kalloc_type` | **Build-bound** |
| 18 | `QcomCameraVenus` | 332 / 9 / 7 / 40 / 18 (`QcomSoC`) | `sys/vnode_internal.h`, `vm/pmap.h`, `vm/vm_kern_xnu.h`, `arm/caches_internal.h`, `kalloc_type`, C++ `NamiVenus`/`IOUserClient` vtables | **Build-bound** |
| 19 | `QcomModemIPA` | 113 / 7 / 7 / 16 / 4 (`QcomSoC` after SYS-62) | `sys/vnode_internal.h`, `vm/pmap.h`, `vm/vm_kern_xnu.h`, `arm/caches_internal.h`, `kalloc_type`, `LCK_*_DECLARE` | **Build-bound** |
| 20 | `QcomWCN399x` | 119 / 8 / 7 / 22 / 4 (`QcomSoC` after SYS-62) | `sys/vnode_internal.h`, `vm/pmap.h`, `vm/vm_kern_xnu.h`, `libkern/crypto/{aes,sha1}.h`, `cdevsw`/`devfs`, `kalloc_type`, `LCK_*_DECLARE` | **Build-bound** |

**Summary:** Out of 20 registry kexts, **5 are portable right away**, **5 more peripheral kexts can become portable with small cleanups** (10/20 portable, covering every pure-data profile and every standalone peripheral IC!), and **10 are genuinely build-bound** (2 base OSS + 1 Qcom PMIC + 7 Qcom SoC blocks).

---

## 3. Kernel `LC_UUID` vs. Private-headers hash

| Aspect | **Kernel `LC_UUID`** | **Private-headers content hash** |
|---|---|---|
| **Invalidation** | Changes on **every** kernel rebuild (even a `.c`-only bugfix in `core/` or APFS). | Changes **only** when private headers, `meta_features.h`, `NamiSurface.h`, or `in_tree` compiler flags change. |
| **Correctness guarantee** | **Exact** — impossible for a kext compiled against build A to link onto build B. | **High**, provided every included private header and compiler define is hashed; a missed header could slip through. |
| **Impact on users updating kernel** | Must download matching build-bound kexts with **every** kernel update (portable kexts are never re-downloaded). Release packs already ship kernel + kexts together (~1–2 MB for the kext tarball). | Only re-downloads build-bound kexts when private kernel headers changed; `.c`-only kernel hotfixes reuse existing build-bound kexts. |
| **Impact on `SYS-39` fast loop** | Works cleanly: `pa27 kexts --only Foo` stamps the cached `xnu-nodrivers` kernel's UUID; unchanged siblings in that directory already carry the same UUID. | Works cleanly (and even survives a `.c`-only `xnu-nodrivers` rebuild without rebuilding kexts). |
| **Implementation complexity** | **Simple**: `LC_UUID` already exists in every Mach-O kernel (`bootimg.py` and `phonelog.py` already parse it); no new kernel section needed to identify the kernel. | **Moderate**: requires a deterministic canonical hash tool over `EXPORT_HDRS` + `NamiSurface.h` + build flags, plus embedding that hash into a new kernel symbol/section and into `nami-kext-sdk.json`. |

---

## 4. Impact on users, installer, third-party authors, SYS-39, and `v27.3-alpha5` kexts

- **Users:** Portable kexts (profiles, standalone peripheral ICs, community kexts) never need re-downloading across KPI v2 kernel updates. Build-bound kexts (the 10–15 SoC/base kexts) match their kernel release (every kernel update under UUID; only header-changing updates under header hash). Because `installer/releases.py` already distributes `namios-oss-*.tar.gz` and `namios-kexts-<device>-*.tar.gz` per release (~1–2 MB), the installer can fetch the matching kext pack automatically whenever the user updates their kernel.
- **Installer (`installer/kexts.py`, `installer/bootimg.py`):** Reads the kext class and build stamp from each `.kext`. Allows any portable KPI v2 kext onto any KPI v2 image; checks build-bound kexts against `img.kernel_uuid` (or kernel header hash) and refuses mismatches before linking with a plain-English message naming which release is needed.
- **Third-party kext authors (`nami-kext-sdk`):** Standalone SDK builds default to **portable** (no `XNU_KERNEL_PRIVATE`, no `KERNEL_PRIVATE`/`PRIVATE`, public `Kernel.framework/Headers` + `core/` only, closed KPI export list). In return, third-party kexts get a **checked guarantee** that they keep working across all KPI v2 NamiOS updates without recompiling.
- **Fast kext-only loop (`SYS-39`):** Unchanged in speed (1–3 s per `--only` rebuild). `build-device-kexts.py` stamps the cached `xnu-nodrivers` kernel's UUID (or header hash) into newly built build-bound kexts and `kexts-manifest.json`, and `mkimage.py` / `nami-kext-link.py` checks it against the packed kernel.
- **Already-released `v27.3-alpha5` kexts (18 kexts, no build stamp):**
  - Several alpha5 SoC kexts (`QcomDisplayMDSS`, `QcomAdrenoA6xx`, `QcomModemIPA`, `QcomAudioADSP`, `QcomWCN399x`, `NamiFPC`) already stop linking against post-SYS-62/SYS-64 kernels because inter-kext symbols moved into `QcomSoC` and `core/`.
  - **Recommended transition rule (keeps KPI v2 and avoids breaking alpha5 images):**
    - On an **alpha5 (or earlier) kernel** (which has no SYS-61 enforcement marker): unstamped alpha5 kexts continue to link in the installer so users can still edit their existing alpha5 boot images.
    - On a **new post-SYS-61 kernel** (alpha6+): unstamped kexts are refused with a clear message (*"built before SYS-61; download the matching kext pack for this kernel"*), while stamped **portable** kexts work across every KPI v2 kernel and stamped **build-bound** kexts must match the kernel's UUID (or header hash).
