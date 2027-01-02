# NamiOS KPI ABI v3 Design Specification

*Status: **Stage 1 (v2-compatible prep) complete on `main`; Stage 2 (breaking v3 cutover) draft for owner review** ([SYS-79](../tasks/SYS-79.md)).*
*Originally grounded against `main` (`2ef551ea`, post-`SYS-69`..`SYS-74`); status tables synced to `main` (`e6b32321`, post-`SYS-79a..e` / `SYS-80` / `SYS-82` / `SYS-83` / `SYS-78` Phase 4). The v3 design specification itself is unchanged.*

---

## 1. Executive Summary & What KPI ABI v2 Already Solved

### 1.1 Post-`SYS-69`..`SYS-83` Baseline (`main` `e6b32321`)

KPI ABI v2 (`NAMI_KPI_ABI_VERSION = 2u`, introduced in `SYS-56`), its non-breaking Tier A (`SYS-69`..`SYS-71`) and Tier B (`SYS-72`..`SYS-74`) hardening, and the completed Stage-1 portability milestones (`SYS-79a..e`, `SYS-80`, `SYS-82`, `SYS-83`, and `SYS-78` Phases 1–4) brought **100% of Qualcomm, Exynos, and peripheral driver/profile kexts to `class = "portable"` KPI ABI v2 with `xnu_init = 0 B`, `0` `.cpp` files in kexts, and `0` `layer-audit` violations** — leaving only the 2 generic OSS base kexts (`NamiCoreCrypto` and `NamiAMFI`) as pure-C `build-bound`:

| Milestone | What landed compatibly in KPI ABI v2 | Verified current codebase state (`e6b32321`) |
|---|---|---|
| **SYS-61 / SYS-64** | Two-class kext policy (`portable` vs `build-bound`), closed KPI allowlist, versioned platform ABI (`__DATA_CONST,__nami_plat_abi`), boot dependency bitmask (`dep_mask`) | `NAMI_KEXT_F_{PLATFORM,BUILD_BOUND,PORTABLE}` in 96 B `nami_kext_meta`; transitive boot dependency refusal in `core/nami_kext.c` |
| **SYS-67** | Extracted `NamiAccelerator.cpp` (`IOAcceleratorES`) into generic `iokit/Kernel/arm/nami/` behind `struct nami_gpu_accel_ops` (`core/nami_gpu.h`) | `QcomAdrenoA6xx` is 100% pure C (5 `.c` files, 0 `.cpp` files) |
| **SYS-69** | Portable KPI wrappers (`nami_kpi_alloc*`, `nami_kpi_{mtx,rw,spin}_*`, `nami_kpi_sysctl_add_*`, `nami_kpi_kmem_*`, `nami_kpi_alloc_contig`, `nami_kpi_cpu_xcall`, `nami_kpi_thread_bind_cpu`, `nami_kpi_vfs_context_kernel`, `nami_kpi_sleep_leeway_ms`) and panic-safe kext address attribution (`nami_kext_addr_info`) | All 3 original SoC profiles + 8 board peripheral kexts promoted first; later expanded to **44 of 46** registry kexts |
| **SYS-70** | Vendor-neutral brokers (`nami_iommu.h`, `nami_clk.h`, `nami_pd.h`, `nami_mbox.h`, `nami_phy.h`, `nami_uart_ops` in `nami_bus.h`) and 3-layer DMA boundary documentation | 6 `void *ctx` brokers in `core/` (plus `nami_regmap.h` and `nami_adc.h` added in `SYS-79e`) |
| **SYS-71** | Semantic startup phases (`NAMI_PHASE_PROFILE`..`NAMI_PHASE_LATE`) and opt-in deferred probe (`NAMI_STARTUP_PROBABLE_ENTRY`, `NAMI_PROBE_DEFER = 517`) | Reuses frozen 32 B `struct nami_startup_entry` (`flags` field) |
| **SYS-72** | Split monolithic `QcomSoC` into granular IP blocks and cleared all legacy `layer-audit.allow` entries | **0** `layer-audit.allow` exemptions; **0** `layer-audit` violations (`hw`/`weak`/`link`) |
| **SYS-73** | Closed & soft-deprecated `tools/nami-core.exports`, added `nami-kext-link.py --strict`, marked `nami.*` sysctl parents `SYSCTL_EXTENSIBLE_NODE`, added vendor-neutral `nami_bio_*` / `nami_tee_fs_ops` aliases | **842** total exports = **643 active** + **199 `[deprecated]`** (after `SYS-79a..e` additions & deprecations); zero in-tree kexts import `[deprecated]` symbols |
| **SYS-74** | Multi-instance phandle-routed providers (`NAMI_ABI_COPY_SLOTS` raised to 32, +34 provider exports) and DWARF type-layout ABI hashing (`NAMI_BUILD_ID_KIND_ABI_HASH = 2`, 8,192-entry / 192 KiB `__DATA_CONST,__nami_kabi` table + early-boot FIPS 180-4 SHA-256 in `nami_kext_build_id.h`) | `NamiCoreCrypto` and `NamiAMFI` (`build-bound`) survive `.c`-only kernel rebuilds even when `LC_UUID` changes |
| **SYS-79a / SYS-79b / SYS-79c** | Retired last caller of `nami_kpi_thread_bind()` (soft-deprecated); extracted all 5 remaining `.cpp` shells (`NamiVenus.cpp`, `NamiM2Scaler.cpp`, `NamiAMFI.cpp`, `NamiEntitlements.cpp`, `NamiFramebuffer.cpp`) into base `iokit/Kernel/arm/nami/` behind `core/` ops tables | **0 `.cpp` files** across all 46 kexts (**100% pure C**); `QcomCamera`, `QcomVenus`, `QcomDisplayMDSS`, and `NamiAMFI` decoupled from C++ `OSMetaClass` vtables |
| **SYS-79e** | Added bus-agnostic `core/nami_regmap.h` and `core/nami_adc.h` (+27 active exports); migrated all 7 `nami_pmic_*` consumers; soft-deprecated all 26 SPMI-shaped `_nami_pmic_*` exports | **0 active** `_nami_pmic_*` exports; all 26 moved to `[deprecated]` |
| **SYS-79d / SYS-80 / SYS-82 / SYS-83 / SYS-78** | Migrated every Qualcomm IP kext off `FROM_MACROS` (`SYSCTL_*`/`LCK_*_DECLARE`/`kalloc_*`) and private XNU headers to `SYS-69` portable wrappers; added portable pure-C Exynos/Tensor (`GS201`) & Adreno 7xx/SM8450–SM8650 kexts | **46** registry kexts (**26** verified on Pixel 5 `redfin`, 6 device packs total): **44/46 `class = "portable"`** (**100% of Qualcomm, Exynos, and peripheral driver/profile kexts**: 8 `data/qcom`, 18 `soc/qcom`, 7 `soc/exynos`, 11 `periph/`, all `xnu_init = 0 B`, **3** platform kexts `QcomSoC`/`QcomIPC`/`ExynosSoC`); only **2** generic OSS base kexts (`NamiCoreCrypto`, `NamiAMFI`) remain pure-C `build-bound` |

### 1.2 Triage: Completed v2 Stage-1 Prep vs. What Genuinely Requires v3

Per the `SYS-79` **"Stop and report if"** rule, the original audit of `main` (`2ef551ea`) identified **four items that could execute compatibly in KPI ABI v2** without waiting for a breaking bump. **All four are now complete and merged on `main` (`e6b32321`):**

| Work item | v2 status (`e6b32321`) | What landed in v2 vs. what waits for Stage 2 (v3) |
|---|---|---|
| **Retire last caller of `nami_kpi_thread_bind()`** | **Done in v2 (`SYS-79a`, `bd8e985e`)** | Migrated `NamiFramebuffer.cpp` to `nami_kpi_thread_bind_cpu()` and moved `_nami_kpi_thread_bind` to `[deprecated]`. Only **hard deletion** waits for v3. |
| **Extract remaining C++ `OSMetaClass` shells out of driver kexts** | **Done in v2 (`SYS-79a..c`, `bd8e985e`, `d164c7af`)** | All 5 `.cpp` files (`NamiVenus`, `NamiM2Scaler`, `NamiAMFI`/`NamiEntitlements`, `NamiFramebuffer`) extracted into base `iokit/Kernel/arm/nami/`; **0 `.cpp` files remain in any kext**. Only **dropping `sec_mod_init` and forbidding C++ kexts in the toolchain** waits for v3. |
| **Convert all driver kexts off `SYSCTL_*` / `LCK_*_DECLARE` / `kalloc_type`** | **Done in v2 (`SYS-79d`, `SYS-80`, `SYS-82`, `SYS-83`: `01841f3d`, `7f8430e1`, `02793f03`, `b4cef967`)** | **100% of Qualcomm, Exynos, and peripheral driver/profile kexts (44/46)** are now `class = "portable"` with `xnu_init = 0 B` and zero `FROM_MACROS`. Only **hard-removing the 10 `_sysctl__nami_*_children` exports and `FROM_MACROS`** waits for v3. |
| **Add bus-agnostic PMIC/regmap interface** | **Done in v2 (`SYS-79e`, `f26db3c8`)** | Added `core/nami_regmap.h` and `core/nami_adc.h`, migrated all 7 consumers, and soft-deprecated all 26 `_nami_pmic_*` exports. Only **hard deletion** of `_nami_pmic_*` and `nami_pmic_ops` waits for v3. |

The **seven items that genuinely require a breaking `NAMI_KPI_ABI_VERSION = 3` bump** are:

1. **Binary container & manifest redesign (`core/nami_kext.h`):** Lifting `NAMI_KEXT_MAX_BUNDLED = 64` (hard-capped by `uint64_t dep_mask[count]`), reshaping frozen `nami_kext_meta` (96 B) / `nami_kext_manifest` (64 B) / `nami_kext_entry` (240 B), unifying build-ID / ABI-hash / platform-ABI metadata natively (eliminating `O(ro_size)` linear `__DATA_CONST` magic scans), and upgrading manifest integrity from CRC32 to SHA-256.
2. **In-place unified error sign convention (`0` / `-errno`):** Flipping `core/` registration, bus, broker, runtime, PMIC, RTC, and DMA APIs from mixed `+errno` / `-errno` / `-1` / `*err` to one consistent convention.
3. **In-place `void *ctx` standardization & removal of dual ops tables:** Adding `void *ctx` as the first parameter across the **41** remaining stateless ops structs and deleting the **8** redundant legacy/vendor-named ops structs (`nami_{i2c,spi,uart,vreg,pmic}_ops`, `nami_{fpcd,qsee_fs,fpc_irq}_ops`).
4. **In-place unified `nami_dev_t` + IOMMU-integrated `nami_kpi_dma_*`:** Collapsing Layer 2 (`NamiVideoMMU.cpp` physical pinning) and Layer 3 (`core/nami_iommu.h` IOVA mapping) into one coherent device-scoped DMA API without carrying two parallel DMA APIs.
5. **Retiring Qualcomm-SPMI-shaped `nami_pmic_ops` / `nami_pmic_provider_ops`:** Deleting `(unsigned sid, unsigned addr, uint8_t val)` from `core/` in favor of bus-agnostic `nami_regmap_t` + functional sub-interfaces.
6. **Hard purge of `tools/nami-core.exports` and `RELEASED_COLLISIONS`:** Deleting all **172 `[deprecated]`** symbols, **10 active `_sysctl__nami_*_children`**, **13 active legacy singleton/superseded exports**, **26 SPMI-shaped `_nami_pmic_*`** exports, and **6 `RELEASED_COLLISIONS`** weak-stub exemptions in `tools/nami-kext-link.py`.
7. **Binary-level C-only kext enforcement & optional PIC/KASLR relocation hook:** Dropping `sec_mod_init` from `nami_kext_entry_v3`, forbidding C++ / `OSMetaClass` in v3 kexts, and reserving `sec_reloc` + `NAMI_KEXT_MANIFEST_F_PIC` for phased KASLR / PIC support.

---

## 2. Binary Container & Metadata Layouts (KPI ABI v3)

### 2.1 Problems in the Current v2 Layout

In `xnu/src/bsd/dev/nami/core/nami_kext.h` (v2):

- `struct nami_kext_meta` is frozen at **96 bytes** (`_Static_assert == 96`). Because it could not grow, `SYS-61`, `SYS-64`, and `SYS-74` added three separate `__DATA_CONST` sidecar sections with distinct 8-byte magics:
  - `__DATA_CONST,__nami_build_id` (`"NAMIBLD1"`, 48 B)
  - `__DATA_CONST,__nami_abi_deps` (`"NAMIABID"`, 16 B header + `8 * K` B)
  - `__DATA_CONST,__nami_plat_abi` (`"NAMIPLAT"`, 64 B per record)
- `struct nami_kext_entry` (frozen at **240 bytes**) carries no section ranges for `__nami_build_id`, `__nami_abi_deps`, or `__nami_plat_abi`. Consequently, `core/nami_kext.c` calls `nami_kext_find_build_id_in_ro()` and `nami_kext_find_abi_deps_in_ro()` (`core/nami_kext_build_id.h`), performing **8-byte-stepped linear scans over the entire `data_const_ro` segment** of every build-bound kext at early boot.
- `NAMI_KEXT_MAX_BUNDLED = 64u` is structurally locked to 64 by `uint64_t dep_mask[count]` trailing `entries[count]` in the manifest (`NAMI_KEXT_MANIFEST_F_DEPS`). The registry already holds **27** kexts (25 active on Pixel 5); adding multi-SoC packs, Wi-Fi/BT/camera/sensor modules, and third-party kexts will breach 64.
- `struct nami_kext_manifest` (frozen at **64 bytes**) stores a 32-bit IEEE CRC32 in a `uint64_t` slot (`manifest_crc32`), even though `nami_kext_build_id.h` already compiles a zero-dependency FIPS 180-4 SHA-256 implementation into early boot.

### 2.2 Lifting the 64-Kext Ceiling: Dependency Representation Trade-off

Two wire representations were evaluated for `NAMI_KEXT_MAX_BUNDLED > 64`:

| Criterion | Option A: Fixed 256-bit bitset (`uint64_t dep_mask[4]` per kext) | **Option B (Recommended): Variable-length `uint16_t dep_indices[]` table** |
|---|---|---|
| **Wire format ceiling** | Hard-capped at **256** kexts (another ABI break if exceeded) | **65,535** kexts (`uint16_t` index); `NAMI_KEXT_MAX_BUNDLED = 256u` is purely a kernel BSS cap raised without an ABI bump |
| **Manifest bytes (27 kexts, ~15 edges)** | `27 * 32 = 864 B` | `15 * 2 = 30 B` (~29× smaller; graph is very sparse because all peripheral/profile/base kexts have degree 0) |
| **Manifest bytes (256 kexts, avg deg 2)** | `256 * 32 = 8,192 B` | `512 * 2 = 1,024 B` (8× smaller) |
| **Transitive boot closure complexity** | `O(N² / 64)` per pass | `O(N + E)` per pass |
| **Validation simplicity** | Check out-of-range bits + self-bit | Check `dep_offset + dep_count <= dep_index_count`, every `idx < count && idx != i` |

**Decision:** Adopt **Option B (`uint16_t dep_indices[]`)** in the v3 manifest wire format, paired with `NAMI_KEXT_MAX_BUNDLED = 256u` as the kernel's static-array cap in `core/nami_kext.c`.

### 2.3 Exact v3 C Struct Layouts

All v3 structs are little-endian, naturally aligned (8-byte alignment, zero implicit compiler padding), and shared between `core/nami_kext.h`, `tools/nami-kext-link.py`, and host C11/Python tests.

#### `struct nami_kext_meta_v3` — 144 bytes (`__DATA_CONST,__nami_kext_meta`)

Embeds the build-ID / ABI-hash stamp and platform-provider version directly inside the kext metadata record, **eliminating `__DATA_CONST,__nami_build_id` (`NAMIBLD1`) and `NAMI_PLAT_ABI_PROVIDES` (`NAMIPLAT`)**.

```c
#define NAMI_KEXT_MAGIC             "NAMIKEXT"
#define NAMI_KEXT_META_VERSION_V3   3u
#define NAMI_KPI_ABI_VERSION        3u
#define NAMI_KEXT_NAME_MAX          48u
#define NAMI_KEXT_VERSION_MAX       24u

#define NAMI_KEXT_F_PLATFORM        (1u << 0) /* Chip/platform kext callable by dependents */
#define NAMI_KEXT_F_BUILD_BOUND     (1u << 1) /* Uses private XNU headers; validated by build_id */
#define NAMI_KEXT_F_PORTABLE        (1u << 2) /* Public XNU + core/ only; works across all v3 kernels */
#define NAMI_KEXT_F_PIC             (1u << 3) /* Carries __nami_reloc fixup table for KASLR slide */

#define NAMI_BUILD_ID_KIND_NONE     0u        /* Required for NAMI_KEXT_F_PORTABLE */
#define NAMI_BUILD_ID_KIND_UUID     1u        /* 16-byte kernel LC_UUID in build_id[0..15] */
#define NAMI_BUILD_ID_KIND_ABI_HASH 2u        /* 32-byte SHA-256 DWARF type-layout hash in build_id[0..31] */

struct nami_kext_meta_v3 {
	char     magic[8];                       /* +0x00: "NAMIKEXT" */
	uint32_t meta_version;                   /* +0x08: NAMI_KEXT_META_VERSION_V3 (3) */
	uint32_t kpi_abi_version;                /* +0x0C: NAMI_KPI_ABI_VERSION (3) */
	uint32_t flags;                          /* +0x10: NAMI_KEXT_F_* */
	uint32_t platform_abi_version;           /* +0x14: >= 1 iff NAMI_KEXT_F_PLATFORM, else 0 */
	uint8_t  build_id_kind;                  /* +0x18: NAMI_BUILD_ID_KIND_{NONE,UUID,ABI_HASH} */
	uint8_t  build_id_len;                   /* +0x19: 0, 16, or 32 */
	uint16_t abi_dep_count;                  /* +0x1A: # of sorted uint64_t type_ids in sec_abi_deps */
	uint32_t reserved0;                      /* +0x1C: 0 */
	uint8_t  build_id[32];                   /* +0x20: inline LC_UUID (zero-padded) or 32 B ABI hash */
	char     name[NAMI_KEXT_NAME_MAX];       /* +0x40: NUL-terminated kext identifier */
	char     version[NAMI_KEXT_VERSION_MAX]; /* +0x70: NUL-terminated SemVer ("3.x.y") */
	uint64_t reserved1;                      /* +0x88: 0 (pads cleanly to 144 B / 16 B multiple) */
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct nami_kext_meta_v3) == 144, "nami_kext_meta_v3 must be 144 bytes");
```

Python `struct` format: `META_V3_FMT = "<8sIIIIBBHI32s48s24sQ"` (`struct.calcsize == 144`).

#### Companion Variable-Length Sections (Zero Magic Headers, Zero Scanning)

1. **`__DATA_CONST,__nami_abi_deps`** (`build-bound` with `build_id_kind == 2` only):
   - Packed array of `meta->abi_dep_count` strictly ascending `uint64_t` type IDs.
   - No 16-byte `"NAMIABID"` header: `entry->sec_abi_deps` points directly to the array, and the kernel checks `entry->sec_abi_deps.vmsize == (uint64_t)meta->abi_dep_count * sizeof(uint64_t)`.
   - The base kernel's `__DATA_CONST,__nami_kabi` (`struct nami_kernel_abi_table`, 32 B header + 8,192 × 24 B = 192 KiB) and FIPS 180-4 SHA-256 verification algorithm (`nami_kext_build_id.h`) are preserved unchanged.
2. **`__DATA_CONST,__nami_plat_req`** (optional, for kexts importing from a `platform = true` kext):
   - Array of compact 56-byte `struct nami_plat_req_v3` records (no `"NAMIPLAT"` magic or `role` field because `PROVIDES` lives inline in `meta->platform_abi_version`):

```c
struct nami_plat_req_v3 {
	uint32_t abi_version;                    /* +0x00: required platform interface version (>= 1) */
	uint32_t reserved;                       /* +0x04: 0 */
	char     platform[NAMI_KEXT_NAME_MAX];   /* +0x08: NUL-terminated platform kext name */
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct nami_plat_req_v3) == 56, "nami_plat_req_v3 must be 56 bytes");
```

Python `struct` format: `PLAT_REQ_V3_FMT = "<II48s"` (`struct.calcsize == 56`).

#### `struct nami_kext_entry_v3` — 288 bytes (Manifest Entry Table)

Replaces v2's 240-byte `nami_kext_entry`. **Drops `sec_mod_init`** (no C++ `OSMetaClass` ctors in v3), retains `sec_xnu_init` strictly for `build-bound` base kexts (`NamiCoreCrypto`/`NamiAMFI`), adds `(dep_offset, dep_count)` for the variable-length dependency list, and adds O(1) direct ranges `sec_abi_deps`, `sec_plat_req`, and `sec_reloc`.

```c
struct nami_kext_entry_v3 {
	char     name[NAMI_KEXT_NAME_MAX];       /* +0x00: NUL-terminated kext name */
	char     version[NAMI_KEXT_VERSION_MAX]; /* +0x30: NUL-terminated SemVer string */
	uint32_t kpi_abi_version;                /* +0x48: NAMI_KPI_ABI_VERSION (3) */
	uint32_t flags;                          /* +0x4C: NAMI_KEXT_F_* (mirrors meta->flags) */
	uint32_t dep_offset;                     /* +0x50: starting index in manifest dep_indices[] */
	uint32_t dep_count;                      /* +0x54: number of direct dependencies */
	uint32_t plat_req_count;                 /* +0x58: # of nami_plat_req_v3 records in sec_plat_req */
	uint32_t reserved0;                      /* +0x5C: 0 */
	struct nami_kext_range text_rx;          /* +0x60: __TEXT (ROX, 16 KiB aligned) */
	struct nami_kext_range data_const_ro;    /* +0x70: __DATA_CONST + GOT (RNX, 16 KiB aligned) */
	struct nami_kext_range data_rw;          /* +0x80: __DATA + __BOOTDATA + __bss (RWNX, 16 KiB aligned) */
	struct nami_kext_range sec_fdt;          /* +0x90: __DATA_CONST,__nami_fdt */
	struct nami_kext_range sec_rootdev;      /* +0xA0: __DATA_CONST,__nami_rootdev */
	struct nami_kext_range sec_iokit_pub;    /* +0xB0: __DATA_CONST,__nami_iokit_pub */
	struct nami_kext_range sec_startup;      /* +0xC0: __DATA_CONST,__nami_init */
	struct nami_kext_range sec_xnu_init;     /* +0xD0: __init_entry_set (build-bound only; 0 for portable) */
	struct nami_kext_range sec_meta;         /* +0xE0: __DATA_CONST,__nami_kext_meta (144 B) */
	struct nami_kext_range sec_abi_deps;     /* +0xF0: __DATA_CONST,__nami_abi_deps (sorted uint64_t[]) */
	struct nami_kext_range sec_plat_req;     /* +0x100: __DATA_CONST,__nami_plat_req (56 B records) */
	struct nami_kext_range sec_reloc;        /* +0x110: __DATA_CONST,__nami_reloc (optional PIC fixups) */
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct nami_kext_entry_v3) == 288, "nami_kext_entry_v3 must be 288 bytes");
```

Python `struct` format: `ENTRY_V3_FMT = "<48s24sIIIIII" + "QQ" * 12` (`struct.calcsize == 288`).

#### `struct nami_kext_manifest_v3` — 96 bytes (Start of ADT `/chosen/memory-map/NamiKexts`)

```c
#define NAMI_KEXT_MANIFEST_VERSION_V3 3u
#define NAMI_KEXT_MAX_BUNDLED_V3      256u

#define NAMI_KEXT_MANIFEST_F_DEPS     (1u << 0) /* uint16_t dep_indices[] present at dep_table_offset */
#define NAMI_KEXT_MANIFEST_F_PIC      (1u << 1) /* Entries carry slide-fixup tables in sec_reloc */

struct nami_kext_manifest_v3 {
	char     magic[8];            /* +0x00: "NAMIKEXT" */
	uint32_t version;             /* +0x08: NAMI_KEXT_MANIFEST_VERSION_V3 (3) */
	uint32_t kpi_abi_version;     /* +0x0C: expected NAMI_KPI_ABI_VERSION (3) */
	uint32_t count;               /* +0x10: number of nami_kext_entry_v3 records */
	uint32_t header_size;         /* +0x14: sizeof(struct nami_kext_manifest_v3) == 96 */
	uint32_t entry_size;          /* +0x18: sizeof(struct nami_kext_entry_v3) == 288 */
	uint32_t flags;               /* +0x1C: NAMI_KEXT_MANIFEST_F_* */
	uint32_t dep_table_offset;    /* +0x20: byte offset from manifest start to dep_indices[] (8 B aligned) */
	uint32_t dep_index_count;     /* +0x24: total uint16_t entries in dep_indices[] */
	uint64_t region_vmaddr;       /* +0x28: linked start VA of manifest + segments (16 KiB aligned) */
	uint64_t region_vmsize;       /* +0x30: total VA length of manifest + segments (16 KiB aligned) */
	uint64_t manifest_size;       /* +0x38: exact bytes hashed by manifest_sha256 (header+entries+deps) */
	uint8_t  manifest_sha256[32]; /* +0x40: FIPS 180-4 SHA-256 over [0..manifest_size) with this field 0 */
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct nami_kext_manifest_v3) == 96, "nami_kext_manifest_v3 must be 96 bytes");
```

Python `struct` format: `MANIFEST_V3_FMT = "<8sIIIIIIIIQQQ32s"` (`struct.calcsize == 96`).

**Manifest memory footprint:** For Pixel 5's 25 kexts (`96 + 25*288 + 30 = 7,326 B`), the entire manifest still fits comfortably inside **one 16 KiB page** (single page holds up to 55 kexts; 256 kexts with ~512 edges occupy 5 pages = 80 KiB).

---

## 3. Breaking API & Signature Cleanup (KPI ABI v3)

### 3.1 Unified Error Return Convention (`0` on Success, `-errno` on Failure)

#### Current Mismatches Audited on `main` (`2ef551ea`)

A full audit of `xnu/src/bsd/dev/nami/core/*.c` and `xnu/src/osfmk/platform/nami/nami_gic_*.c` found **five conflicting error conventions** in KPI ABI v2:

| Convention | Where it occurs today on `main` (`2ef551ea`) |
|---|---|
| **`+errno` (BSD positive)** | All `nami_*_register*()` functions; `nami_bus.c` (`nami_i2c_*`, `nami_spi_*`, `nami_uart_*`, `nami_vreg_*`, `nami_gpio_ctrl_{config,write,irq_*}`); `nami_iommu.c`; `nami_clk.c`; `nami_pd.c`; `nami_mbox.c`; `nami_phy.c`; `nami_blkdev.c`; `nami_pcie.c`; `nami_display.c`; `nami_gpu.c`; `nami_touchid.c` (`nami_ta_*`); `nami_runtime.c` (`nami_rt_param{,64}_set`, `nami_vfs_op`, `nami_pm_event`, `nami_bio_kbackend_io`, `nami_abp_ctl`, `nami_btbridge_xfer`, `nami_nub_ctl`) |
| **`-errno` (POSIX/Linux negative)** | `nami_kpi_irq_{attach,detach,set_affinity}` (`nami_gic_spi.c`: `-ENODEV`, `-EINVAL`, `-ENOTSUP`, `-ETIMEDOUT`); `nami_kpi_its_{alloc_msi,msi_attach,msi_detach}` (`nami_gic_its.c`: `-ENOMEM`, `-EBUSY`, `-ENOSPC`, `-ETIMEDOUT`); `nami_bus.c:958` (`nami_gpio_ctrl_read()` returns `-ENODEV`, while `config`/`write` in the same file return `+ENODEV`!); `nami_runtime.c` (`nami_syssleep_ctl`, `nami_clpc_ctl`, `nami_sched_ui_ctl`, `nami_hid_sensor_ctl`, `nami_motion_ctl`, `nami_pdp_ctl`, `nami_guard_ctl`, `nami_wlan_net_ctl`, `nami_wlan_80211_ctl` return `-EINVAL` in the same file where sibling functions return `+EINVAL`!) |
| **Raw `-1` sentinel** | `nami_pmic.c` (all 7 operational `nami_pmic_dev_*` helpers return `-1`, while `nami_pmic_register*` returns `+EINVAL`/`+ENOSPC`); `nami_rtc.c` (7 operational returns of `-1`); `nami_cpu_topo.c` (6 returns of `-1`); `nami_cpufreq.h`; `nami_gpu_scanout_ops.{present,composite,wait_fence_soft}`; `nami_battery.c` |
| **Pointer + positive `*err` out-param** | `nami_kpi_dma_{pin_user,pin_phys,pin_surface,alloc_kbuf}` (`NamiVideoMMU.cpp` writes positive literals `2`/`12`/`14`/`22` to `*err`) |
| **Mach `kern_return_t`** | `nami_kpi_clear_wait`, `nami_kpi_kernel_thread_start_priority`, `nami_kpi_thread_bind_cpu`, `nami_kpi_kmem_alloc`, `nami_kpi_alloc_contig`, `nami_kpi_task_shared_region_start` |
| **Dual-sign workaround** | `nami_startup.c:154` accepts **both** `-NAMI_PROBE_DEFER` and `+NAMI_PROBE_DEFER` (and `-EAGAIN` / `+EAGAIN`) solely to cope with v2 sign ambiguity |

#### v3 Rule

- **Every `int`-returning `nami_*` function and ops callback in `core/` returns `0` (or a non-negative value such as pin level `0`/`1` or byte count) on success, and `-errno` (`-EINVAL`, `-ENODEV`, `-ENOMEM`, `-ENOSPC`, `-ENOTSUP`, `-EBUSY`, `-ETIMEDOUT`, `-EIO`, `-EPROBE_DEFER`) on failure.**
  - Why `-errno` over `+errno`: functions that legitimately return non-negative values (`nami_gpio_read` → `0`/`1`, `nami_uart_read` / `nami_i2c_xfer` / `nami_adc_read` / `nami_gpu_surface_find`) cannot collide with negative error codes, eliminating the `nami_gpio_ctrl_read` vs `nami_gpio_ctrl_write` split and all ambiguous `-1` sentinels.
- **Pointer-returning constructors** (e.g. `nami_i2c_open()`, `nami_clk_get()`, `nami_dma_alloc()`) either return `int` with `handle_t *out` (preferred for fallible I/O and DMA calls so callers distinguish `-ENODEV` vs `-ENOMEM` vs `-EPROBE_DEFER`) or return `NULL` when lookup absence is the only failure (`nami_iommu_find()`).
- **Mach `kern_return_t` functions** in `nami_kpi.h`: convert NamiOS-owned wrappers (`nami_kpi_thread_bind_cpu`, `nami_kpi_kmem_alloc`, `nami_kpi_alloc_contig`, `nami_kpi_task_shared_region_start`) to `int` (`0` / `-errno`), leaving `kern_return_t` **only** on the two thin Mach scheduler shims (`nami_kpi_clear_wait`, `nami_kpi_kernel_thread_start_priority`) that directly pair with Mach `assert_wait*`/`thread_block` return enums (`THREAD_AWAKENED`, etc.).
- **BSD syscall/VFS/sysctl boundary adapters** (`nami_kpi_sysctl_io_*`, `nami_sysctl_handler_t`, `nami_rootdev_entry.open`) explicitly remain BSD `+errno` where XNU itself inspects the return code, documented with a `/* BSD +errno */` annotation in the header.

### 3.2 Unified `nami_dev_t` + IOMMU-Integrated `nami_kpi_dma_*`

#### Current 3-Layer Split (`SYS-70`)

Today `core/nami_iommu.h` documents a three-layer split:
- **Layer 1 (`core/nami_surface.h`):** IOSurface lifetime, pixel/modifier geometry (`LINEAR`/`UBWC`/`AFBC`/`AFRC`/`DCC`), multi-queue GPU holds, CPU-view locks.
- **Layer 2 (`core/nami_kpi.h` `nami_kpi_dma_*`, implemented in `NamiVideoMMU.cpp`):** Pins user VA / physical carveout / IOSurface / kernel buffer into `nami_dma_pin_t` and yields raw physical segments (`nami_kpi_dma_get_segment`), with **no device handle and no IOMMU awareness**.
- **Layer 3 (`core/nami_iommu.h`):** Maps pins/surfaces/phys into `nami_iommu_domain_t` IOVA spaces.

As a result, every DMA caller (`qcom/nami_vmmu.c` has 25 `nami_kpi_dma_*` call sites) manually orchestrates pin → segment walk → IOMMU map → cache sync → unmap → unpin, and `NamiVideoMMU.cpp` returns positive integer literals in `int *err`.

#### v3 Unified Device & DMA Model

Keep **Layer 1 (`core/nami_surface.h`)** separate (surface semantics are graphics/video-specific), and **collapse Layer 2 + Layer 3 into a single device-scoped DMA/IOVA KPI (`core/nami_dma.h`, surfaced via `core/nami_kpi.h`)** backed by opaque `nami_dev_t`:

```c
/* Opaque device identity encapsulating FDT node, IOMMU domain, stream IDs, DMA mask, and coherency. */
typedef struct nami_dev nami_dev_t;

struct nami_dev_desc {
	uint32_t fdt_phandle;       /* 0 if synthesized (e.g. PCIe/platform) */
	uint32_t iommu_domain_kind; /* NAMI_IOMMU_DOMAIN_* (0 = none/direct-PA or FDT iommus=) */
	uint64_t dma_mask;          /* Max addressable DMA/IOVA address (e.g. (1ULL << 32) - 1 or ~0ULL) */
	uint32_t flags;             /* NAMI_DEV_F_DMA_COHERENT | NAMI_DEV_F_BYPASS_IOMMU */
	uint32_t reserved;
	const char *name;           /* Diagnostic owner label */
};

int  nami_dev_create(const struct nami_dev_desc *desc, nami_dev_t **dev_out);
void nami_dev_destroy(nami_dev_t *dev);
bool nami_dev_is_dma_coherent(const nami_dev_t *dev);

/* Unified DMA mapping handle owning both backing pin and device IOVA (or direct PA if bypass). */
typedef struct nami_dma_buf nami_dma_buf_t;

#define NAMI_DMA_DIR_TO_DEVICE    (1u << 0)
#define NAMI_DMA_DIR_FROM_DEVICE  (1u << 1)
#define NAMI_DMA_DIR_BIDIR        (NAMI_DMA_DIR_TO_DEVICE | NAMI_DMA_DIR_FROM_DEVICE)
#define NAMI_DMA_F_ZERO           (1u << 2)
#define NAMI_DMA_F_CONTIG         (1u << 3) /* Require physically contiguous backing */
#define NAMI_DMA_F_NO_SYNC        (1u << 4) /* Caller handles cache sync explicitly */
#define NAMI_DMA_F_FIXED_IOVA     (1u << 5) /* Map at caller-requested iova in map_out->iova */

struct nami_dma_mapping {
	uint64_t iova;              /* Device address (IOMMU IOVA, or PA when bypass/no-IOMMU) */
	uint64_t size;              /* Mapped byte length */
	void    *kva;               /* Kernel VA if allocated/mapped, else NULL */
	uint32_t nsegs;             /* 1 when IOMMU-contiguous or physically contiguous */
	uint32_t flags;             /* Effective NAMI_DMA_F_* */
};

struct nami_dma_sg_seg {
	uint64_t addr;              /* IOVA (if IOMMU) or PA (if bypass) */
	uint64_t len;
};

/* Allocate/pin + map into dev's IOMMU domain (or direct PA if bypass) + initial PoC sync in one call. */
int  nami_kpi_dma_alloc(nami_dev_t *dev, size_t size, uint32_t flags,
         struct nami_dma_mapping *map_out, nami_dma_buf_t **buf_out);
int  nami_kpi_dma_map_user(nami_dev_t *dev, task_t task, uint64_t uaddr, size_t len, uint32_t flags,
         struct nami_dma_mapping *map_out, nami_dma_buf_t **buf_out);
int  nami_kpi_dma_map_phys(nami_dev_t *dev, uint64_t pa, size_t len, uint32_t flags,
         struct nami_dma_mapping *map_out, nami_dma_buf_t **buf_out);
int  nami_kpi_dma_map_surface(nami_dev_t *dev, uint32_t surface_id, uint32_t flags,
         struct nami_dma_mapping *map_out, struct nami_dma_surface_info *info_out,
         nami_dma_buf_t **buf_out);

/* Scatter-gather iteration (for bypass/non-IOMMU devices or custom page-table builders like Adreno). */
int  nami_kpi_dma_sg_iter(nami_dma_buf_t *buf, uint64_t offset, struct nami_dma_sg_seg *seg_out);

/* Coherency sync: automatically elides PoC flush (issues DMB OSH only) when dev is DMA-coherent. */
int  nami_kpi_dma_sync(nami_dma_buf_t *buf, uint64_t offset, size_t len, uint32_t dir);

/* Unmaps IOVA, completes IOMemoryDescriptor, releases IOSurface/kbuf atomically. */
void nami_kpi_dma_unmap(nami_dma_buf_t *buf);
```

- **Display / M2M zero-lock scanout fast path preserved:** `nami_iommu_acquire_surface()` / `nami_iommu_release_slot()` / `nami_iommu_reap()` stay on `core/nami_iommu.h` (as the IOMMU backend broker's cached-slot fast path) with zero core locks, while general drivers (`QcomStorageUFS`, `QcomUSB`, `QcomWCN399x`, `QcomModemIPA`, `QcomCameraVenus`, `QcomAudioADSP`, PCIe drivers) call `nami_kpi_dma_*` directly and automatically respect `NAMI_DEV_F_DMA_COHERENT` and `dma_mask`.
- **Internal IOMMU providers** (e.g. `QcomSMMU`) still register `struct nami_iommu_ops` into `core/nami_iommu.c`, which `nami_kpi_dma_*` dispatches to under the hood; `nami_iommu_map_pin()` is retired because `core/` owns the pin-to-IOVA transition directly.

### 3.3 Uniform `void *ctx` Across All Ops Tables

#### Current State Audited on `main` (`2ef551ea`)

`core/nami_*.h` currently defines **74** structs carrying `NAMI_ABI_HEADER`:
- **5** pure data/descriptor structs (0 function pointers: `nami_bt_driver_info`, `nami_display_caps`, `nami_gpu_caps`, `nami_profile_desc`, `nami_wlan_info`).
- **19** ops/callback structs that **already** take `void *ctx` as first parameter (`nami_blkdev_ops`, `nami_i2c_provider_ops`, `nami_spi_provider_ops`, `nami_gpio_ops`, `nami_uart_provider_ops`, `nami_vreg_provider_ops`, `nami_camera_ops`, `nami_camera_isp_ops`, `nami_clk_ops`, `nami_dpu_ops`, `nami_surface_mod_ops`, `nami_iommu_ops`, `nami_mbox_ops`, `nami_pcie_rc_ops`, `nami_pd_ops`, `nami_phy_ops`, `nami_pmic_provider_ops`, `nami_ta_fs_cb`, `nami_video_ops`).
- **50** ops structs **without** `void *ctx`:
  - **5 legacy stateless duplicates** of existing `*_provider_ops`: `nami_i2c_ops`, `nami_spi_ops`, `nami_uart_ops`, `nami_vreg_ops`, `nami_pmic_ops` → **delete in v3** (rename `*_provider_ops` back to canonical `nami_{i2c,spi,uart,vreg}_ops`, and replace PMIC per §3.4).
  - **3 legacy vendor-named duplicates** (`SYS-73`): `nami_fpcd_ops`, `nami_qsee_fs_ops`, `nami_fpc_irq_ops` → **delete in v3** (replaced by `nami_bio_daemon_ops`, `nami_tee_fs_ops`, `nami_bio_irq_ops`).
  - **1 device-instance driver struct**: `nami_pcie_driver` (callbacks take `nami_pcie_dev_t *dev`, which already carries `nami_pcie_dev_get_drvdata(dev)` — retain `nami_pcie_dev_t *dev` as first parameter; optionally add `void *driver_ctx` to `struct nami_pcie_driver`).
  - **41 remaining stateless ops structs** (`nami_audio.h` ×5, `nami_baseband.h` ×1, `nami_battery.h` ×2, `nami_blkdev.h` `nami_rpmb_ops`, `nami_camera.h` `nami_torch_ops`, `nami_cpufreq.h` ×1, `nami_display.h` ×2, `nami_fdt.h` `nami_fdt_soc_resolver`, `nami_fw.h` ×1, `nami_gpu.h` ×5, `nami_haptic.h` ×1, `nami_log.h` ×2, `nami_nfc.h` ×1, `nami_panel.h` ×1, `nami_pmem.h` `nami_scm_ops`, `nami_pmu.h` ×1, `nami_reboot.h` ×1, `nami_rtc.h` ×1, `nami_sensors.h` ×1, `nami_sleep.h` ×4, `nami_surface.h` ×1, `nami_thermal.h` ×1, `nami_touchid.h` ×4, `nami_wdt.h` ×1).

#### v3 Rule

- **Every ops table callback takes `void *ctx` as its first parameter** (exception: `nami_pcie_driver` callbacks take `nami_pcie_dev_t *dev`).
- **Every registration function takes `(const struct nami_<subsys>_ops *ops, void *ctx)`** (plus `uint32_t fdt_phandle` / `uint64_t ctrl_pa` for multi-instance brokers).
- **Zero-lock hot-path dispatch** (for `nami_gpu_surface_ops`, `nami_gpu_accel_ops`, `nami_gpu_scanout_ops`, `nami_display_gpu_ops`, `nami_cpufreq_ops`): `core/` stores a single pointer to an immutable `{ const struct ops *ops; void *ctx; }` pair published with one atomic release store and read with one acquire load (`ldar`), so passing `ctx` in `x0` adds **zero locks and one load** on per-frame paths.

### 3.4 Bus-Agnostic PMIC Architecture (Replacing SPMI-Shaped `nami_pmic_ops`)

#### Why Current `nami_pmic.h` Breaks Multi-SoC Portability

`core/nami_pmic.h` hardcodes Qualcomm's SPMI addressing model `(unsigned sid, unsigned addr, uint8_t val)` and Qualcomm PON primitives (`set_ps_hold_shutdown`, `write_enabled`, `write_runtime`, `register_range`) directly in `core/`:
- Samsung Exynos/Tensor PMICs (S2MPG10/S2MPG11/S2MPG14) sit on **ACPM mailbox** or **I2C/SPMI with 8-bit/16-bit bank addressing**.
- MediaTek PMICs (MT6359/MT6363/MT6368) sit on **PMIC-Wrap / SPMI-PMIF** with 16-bit register offsets and 16-bit values.
- Apple / generic board peripherals (chargers, fuel gauges, LEDs, keys) sit on **I2C**, **SPI**, or **SPMI** depending on the phone.

Auditing all 7 in-tree consumers of `nami_pmic_*` on `main` (`2ef551ea`) shows two completely distinct needs conflated into one header:
1. **Low-level PMIC register access** (`periph/nami_charger.c` 38 refs, `periph/nami_qcom_qg.c` 28 refs, `periph/nami_keys.c` 8 refs, `periph/nami_periph_haptic.c` 8 refs, `periph/nami_torch.c` 6 refs, `periph/nami_cs35l41.c` 5 refs): read/write registers of a PMIC sub-device (e.g. `pm7250b` charger/QG/flash or `pm6150` PON/GPIO).
2. **SoC power/reboot policy** (`qcom/nami_qcom_platform.c` 8 refs): `set_reboot_reason`, `set_ps_hold_shutdown`.

#### v3 Bus-Agnostic Split

Replace `core/nami_pmic.h`'s SPMI-specific `nami_pmic_ops` and `nami_pmic_provider_ops` (26 exports) with:

1. **`core/nami_regmap.h` — Generic bus-agnostic register map** (backed by SPMI, I2C, SPI, PMIC-Wrap, ACPM, or MMIO providers registered per FDT phandle):
   ```c
   typedef struct nami_regmap nami_regmap_t;

   #define NAMI_REGMAP_F_QUIET     (1u << 0) /* Suppress diagnostic write logging */
   #define NAMI_REGMAP_F_RAW_LOCK  (1u << 1) /* Caller holds bus_lock() */

   struct nami_regmap_ops {
   	NAMI_ABI_HEADER;
   	const char *name;
   	uint32_t    reg_bits;  /* Address width: 8, 16, or 32 */
   	uint32_t    val_bits;  /* Value width: 8, 16, or 32 */
   	int  (*read)(void *ctx, uint32_t reg, uint32_t *val_out, uint32_t flags);
   	int  (*write)(void *ctx, uint32_t reg, uint32_t val, uint32_t flags);
   	int  (*bulk_read)(void *ctx, uint32_t reg, void *buf, size_t len, uint32_t flags);   /* optional */
   	int  (*bulk_write)(void *ctx, uint32_t reg, const void *buf, size_t len, uint32_t flags); /* optional */
   	int  (*update_bits)(void *ctx, uint32_t reg, uint32_t mask, uint32_t val, uint32_t flags); /* optional */
   	int  (*lock)(void *ctx);   /* optional: serialize multi-reg sequences */
   	void (*unlock)(void *ctx); /* optional */
   };

   int            nami_regmap_register(const struct nami_regmap_ops *ops, void *ctx, uint32_t fdt_phandle);
   nami_regmap_t *nami_regmap_find_by_phandle(uint32_t fdt_phandle);
   int            nami_regmap_read(nami_regmap_t *rm, uint32_t reg, uint32_t *val_out);
   int            nami_regmap_write(nami_regmap_t *rm, uint32_t reg, uint32_t val);
   int            nami_regmap_write_flags(nami_regmap_t *rm, uint32_t reg, uint32_t val, uint32_t flags);
   int            nami_regmap_update_bits(nami_regmap_t *rm, uint32_t reg, uint32_t mask, uint32_t val);
   int            nami_regmap_bulk_read(nami_regmap_t *rm, uint32_t reg, void *buf, size_t len);
   int            nami_regmap_bulk_write(nami_regmap_t *rm, uint32_t reg, const void *buf, size_t len);
   int            nami_regmap_lock(nami_regmap_t *rm);
   void           nami_regmap_unlock(nami_regmap_t *rm);
   ```
   - On Qualcomm SPMI, `QcomSoC` (`nami_spmi.c`) registers one `nami_regmap_t` **per SPMI slave/PMIC phandle** (binding `sid` inside `ctx` and encoding `(periph_base + reg_off)` in `uint32_t reg`), and enforces Qualcomm's write-range whitelist internally inside `QcomSoC` (no `register_range` / `write_enabled` / `write_runtime` leaking into `core/`).
   - On Exynos/Tensor/MediaTek, the SoC PMIC bus driver registers one `nami_regmap_t` per PMIC phandle with identical consumer code.
2. **Functional sub-interfaces (already mostly in `core/`):**
   - **Rails / regulators:** `core/nami_bus.h` `nami_vreg_ops` (already phandle-routed).
   - **Power / reboot / shutdown:** `core/nami_reboot.h` `nami_reboot_ops` absorbs `set_reboot_reason()` and `shutdown()` (retiring `set_ps_hold_shutdown()` from `core/nami_pmic.h`).
   - **Charger & fuel gauge:** `core/nami_battery.h` (`nami_charger_ops`, `nami_fuelgauge_ops`).
   - **Hardware keys & RTC:** `core/nami_sleep.h` (`nami_wake_keys_ops`) and `core/nami_rtc.h` (`nami_rtc_ops`).
   - **Flash / torch LED:** `core/nami_camera.h` (`nami_torch_ops`).
   - **PMIC ADC (new, minimal):** `core/nami_adc.h` (`nami_adc_ops`: `read_mv(ctx, chan, &mv)`, `read_temp_mc(ctx, chan, &mc)`) so battery/thermal/charger kexts don't poke raw SPMI VADC/RRADC registers across vendors.

### 3.5 Clean Removal of `nami_kpi_thread_bind(struct processor *)`

- In v2 (`SYS-69`), `nami_kpi_thread_bind_cpu(int cpu)` was added alongside legacy `nami_kpi_thread_bind(struct processor *)`.
- Only **1 caller** remains (`xnu/src/iokit/Kernel/arm/nami/qcom/NamiFramebuffer.cpp:3194`, which also manually forward-declares private `cpu_to_processor(int cpu)` at line 74).
- **Pre-v3 (v2-compatible):** Migrate `NamiFramebuffer.cpp:3194` to `nami_kpi_thread_bind_cpu(cpu)` and move `_nami_kpi_thread_bind` to `[deprecated]` in `tools/nami-core.exports`.
- **In v3:** Delete `nami_kpi_thread_bind` and `struct processor;` forward declaration from `core/nami_kpi.h`, delete `_nami_kpi_thread_bind` from `tools/nami-core.exports`, and change `nami_kpi_thread_bind_cpu(int cpu)` to return `int` (`0` on success, `-EINVAL` on invalid/offline CPU).

---

## 4. Hard Purge of `tools/nami-core.exports` & `RELEASED_COLLISIONS`

### 4.1 Exact Post-`SYS-73`/`SYS-74` Export Inventory (`main` `2ef551ea`)

`tools/nami-core.exports` currently contains **781** symbols (**609 active** + **172 `[deprecated]`**):

| Bucket | Count | Status on `main` (`2ef551ea`) | v3 Action |
|---|---|---|---|
| `[deprecated]` `_sweet_*` globals & legacy helpers | **125** | Refused under `--strict`; kept for v2 compat | **Hard delete** |
| `[deprecated]` `_redwood_*` audio/WLAN/guard hooks | **20** | Refused under `--strict`; kept for v2 compat | **Hard delete** |
| `[deprecated]` `_nami_*` old vendor/raw-ptr exports (`_nami_fpc_*`, `_nami_fpcd_register`, `_nami_qsee_fs_register`, `_nami_board_soc_*`, `_nami_*_ops_ptr`, `_nami_gpu_hw_flags`, `_nami_pmu_active`) | **17** | Refused under `--strict`; kept for v2 compat | **Hard delete** |
| `[deprecated]` `_Sweet*` / `_MiniIO*` C++ IOKit hooks | **6** | Refused under `--strict`; kept for v2 compat | **Hard delete** |
| `[deprecated]` `_sysctl__nami_{board,debug,sec,}_children` | **4** | Refused under `--strict`; kept for v2 compat | **Hard delete** |
| **Subtotal: `[deprecated]` section** | **172** | Zero in-tree callers | **Delete entire `[deprecated]` section** |
| Active `_sysctl__nami_*_children` (`audio`, `cam`, `display`, `gpu`, `input`, `net`, `power`, `sched`, `ufs`, `usb`) | **10** | Still used by 15 `build-bound` kexts with static `SYSCTL_*` | **Hard delete** (after migrating kexts to `nami_kpi_sysctl_add_*`) |
| Active legacy singleton registrations (`_nami_{i2c,spi,uart,vreg,pmic,gpio,clk,pd,phy,mbox,iommu}_register`) | **11** | Dual-kept alongside `*_register_provider` / `*_register_controller` | **Hard delete** (unify on single `*_register(ops, ctx, ...)` per broker) |
| Active superseded KPI helpers (`_nami_kpi_thread_bind`, `_nami_kpi_kmem_alloc_contig`) | **2** | Replaced by `nami_kpi_thread_bind_cpu` / `nami_kpi_alloc_contig` (`SYS-69`) | **Hard delete** |
| Active SPMI-shaped `_nami_pmic_*` / `_nami_pmic_dev_*` | **25** *(excl. `_nami_pmic_register` counted above)* | Qualcomm SPMI `(sid, addr, val)` | **Replace** with ~10 `nami_regmap_*` + ~3 `nami_adc_*` exports (net **−12**) |
| Active Layer-2 `_nami_kpi_dma_*` + redundant `_nami_iommu_map_pin` | **7** | Superseded by unified `nami_dev_t` + `nami_kpi_dma_*` (§3.2) | **Replace** in-place with ~10 unified `nami_dev_*`/`nami_kpi_dma_*` exports (net **+3**) |
| Active `NAMI_KEXT_LINK` `RELEASED_COLLISIONS` table (`tools/nami-kext-link.py:165–176`) | **6 entries** | Weak-stub exemptions for `v27.3-alpha1` / `1.0.0` / `2.0.0` (`NamiPMICQcom`, `QcomAdrenoA6xx`, `periph-redfin`, `qcom-sm7250`) | **Hard delete** |

### 4.2 Target Steady-State v3 Closed Export Surface

- **Before v3 (`main` `2ef551ea`):** **781** total exports (609 active + 172 `[deprecated]`).
- **Removed in v3:** **−172** (`[deprecated]`) **−10** (`_sysctl__*`) **−11** (singleton regs) **−2** (superseded KPIs) **−12** (net PMIC → regmap/ADC) **+3** (net unified DMA) = **−204 symbols** (plus any `[active]` consolidation as remaining legacy C++ kext hooks move to ops tables).
- **Target v3 steady state:** **~575 active symbols** (down **26%** from 781), with:
  - **0** `[deprecated]` entries (re-introduce `[deprecated]` only when future v3.x deprecations occur),
  - **0** `_sweet_*`, `_redwood_*`, `_Sweet*`, `_MiniIO*`, or `_sysctl__*` symbols,
  - **0** raw exported globals (`_nami_*_ops_ptr`, `_nami_gpu_hw_flags`, etc. — accessor functions only),
  - **0** `RELEASED_COLLISIONS` weak-stub exemptions,
  - Every single exported symbol starting with `_nami_`.

---

## 5. Eliminating C++ `OSMetaClass` Coupling in Driver Kexts

### 5.1 Complete Inventory of C++ in Kexts (`2ef551ea` Baseline → `e6b32321`: **0 `.cpp` Files Remaining**)

> **Stage-1 completion update (`e6b32321`):** All **5 `.cpp` files** below were extracted into generic base `iokit/Kernel/arm/nami/` in `SYS-79a` (`NamiVenus.cpp`), `SYS-79b` (`NamiM2Scaler.cpp`, `NamiAMFI.cpp`, `NamiEntitlements.cpp`, merged at `bd8e985e`), and `SYS-79c` (`NamiFramebuffer.cpp`, merged at `d164c7af`). **All 46 registry kexts are now 100% pure C with 0 `OSMetaClass` classes.** The historical `2ef551ea` inventory table below is preserved for traceability.

At the original `2ef551ea` baseline, out of **27** kexts in `kexts/`, only **3** contained C++ sources (**5 `.cpp` files**, **16,947 LOC**, **12 `OSDefineMetaClassAndStructors` classes**):

| Kext | Class today | `.cpp` files (LOC) | `OSMetaClass` classes defined | Why it is currently `build-bound` |
|---|---|---|---|---|
| **`QcomCameraVenus`** | `build-bound` | `iokit/Kernel/arm/nami/qcom/NamiVenus.cpp` (443 L) | `SweetVenus` (`IOService`), `NamiVenus` (`SweetVenus`), `NamiVenusUserClient` (`IOUserClient`) | C++ `OSMetaClass` vtables (`IOService`/`IOUserClient`), plus 30 static `SYSCTL_*`, 10 `LCK_*_DECLARE`, 34 `kalloc_*` in its 4 `.c` files |
| **`QcomDisplayMDSS`** | `build-bound` | `iokit/Kernel/arm/nami/qcom/NamiM2Scaler.cpp` (2,279 L)<br>`iokit/Kernel/arm/nami/qcom/NamiFramebuffer.cpp` (13,939 L) | `AppleM2ScalerCSCDriver` (`IOService`), `AppleM2ScalerCSCUserClient` (`IOUserClient`), `IOMobileFramebuffer` (`IOService`), `AppleCLCD` (`IOMobileFramebuffer`), `IOMobileFramebufferUserClient` (`IOUserClient`), `AppleARMBacklight` (`IOService`) | C++ `OSMetaClass` vtables, direct `NamiSurface` C++ member access, `IOSharedDataQueue`, `cpu_to_processor` + `nami_kpi_thread_bind`, 49 static `SYSCTL_*` |
| **`NamiAMFI`** | `build-bound` | `iokit/Kernel/arm/nami/NamiAMFI.cpp` (93 L)<br>`iokit/Kernel/arm/nami/NamiEntitlements.cpp` (193 L) | `AppleMobileFileIntegrity` (`IOService`), `AppleMobileFileIntegrityUserClient` (`IOUserClient`), `NamiEntitlements` (`OSObject`) | C++ `OSMetaClass` + `OSDictionary`/`OSUnserializeXML` + private `security/mac_policy.h` (`struct mac_policy_ops`), `sys/proc_private.h`, `kern/cs_blobs.h`, 5 `TUNABLE`, 8 `kalloc_*` |

*Note:* All other **24** kexts (including `QcomAdrenoA6xx`, `QcomSoC`, `QcomIPC`, `QcomAudioADSP`, `QcomModemIPA`, `QcomWCN399x`, `QcomStorageUFS`, `QcomUSB`, `QcomSMMU`, `QcomThermal`, `QcomPMU`, `QcomQSEE`, `NamiCoreCrypto`, all 3 data profiles, and all 8 peripheral IC kexts) are **already 100% pure C**.

### 5.2 Why `OSMetaClass` / C++ Vtables Force `build-bound` Status

Compiling an `IOService` / `IOUserClient` / `OSObject` subclass inside a drop-in `.kext` creates five brittle binary couplings to the exact XNU build:

1. **Vtable slot layout & `APPLE_KEXT_VTABLE_PADDING`:** Every virtual override in a kext emits a fixed slot index into the superclass vtable (`IOService`, `IOUserClient`, `OSObject`). Any upstream XNU change to virtual method order or padding (`mk-nami-kext.py:582` already hacks `-target arm64-apple-ios26.0` vs `macos26.0` to match `APPLE_KEXT_VTABLE_PADDING=0`) silently corrupts indirect calls.
2. **Object size & `ExpansionData` offsets:** Subclasses embed the superclass's exact `sizeof(IOService)` / `sizeof(IOUserClient)` into their own object layout and `OSDefineMetaClassAndStructors(..., sizeof(Subclass))`. Even a single field added to `IOService` under a different `CONFIG_DEFINES` flag breaks object allocation.
3. **Static C++ constructors (`__DATA,__mod_init_func`):** Every `OSDefineMetaClassAndStructors` emits a global constructor registering the metaclass with `OSMetaClass::OSMetaClass()` during `nami_kext_run_mod_init()`. This requires a dedicated `sec_mod_init` boot phase and prevents cleanly rejecting or deferring individual services without leaking metaclass registry entries.
4. **C++ mangled symbol exports & RTTI/dynamic cast:** `OSDynamicCast` and C++ headers pull mangled `_ZN...` symbols (e.g. `NamiSurface`, `OSDictionary`, `IOSharedDataQueue`) that cannot be versioned by `NAMI_ABI_HEADER`.
5. **No unload safety:** XNU's `OSMetaClass` global registry retains live pointers to kext `.rodata` class names and vtables across the lifetime of the kernel.

### 5.3 Pure-C Opaque Handle / Ops-Table Extraction Pattern (Mirroring `SYS-67`)

`SYS-67` already proved the exact pattern on `QcomAdrenoA6xx`: move the Apple-named `IOService` / `IOUserClient` C++ facade into the **base kernel** (`xnu/src/iokit/Kernel/arm/nami/`), where it compiles once against the exact XNU headers, and let the hardware driver kext be **100% pure C**, registering a versioned `NAMI_ABI_HEADER` ops table into `core/`.

| Kext | Extraction plan (all steps v2-compatible; enforced as mandatory in v3) | Complexity |
|---|---|---|
| **`QcomCameraVenus`** (`NamiVenus.cpp`, 443 L) | **Trivial:** `NamiVenus.cpp` *already* dispatches exclusively through `core/nami_video.h` (`nami_video_session_{open,close}`, `nami_video_{configure,submit_bitstream,wait_output,flush,set_rate,query_status}`). Move `NamiVenus.cpp` into base `iokit/Kernel/arm/nami/` (guard publication on `nami_video_ops` registration) and remove it from `QcomCameraVenus/kext.toml`. **Zero new `core/` ABI needed.** | **Low (1–2 h)** |
| **`QcomDisplayMDSS`** (`NamiM2Scaler.cpp`, 2,279 L) | **Medium:** Split into (a) generic `iokit/Kernel/arm/nami/NamiM2Scaler.cpp` (~600 L: `AppleM2ScalerCSCDriver` + `AppleM2ScalerCSCUserClient` + CPU fallback + IOSurface validation) and (b) pure-C `bsd/dev/nami/qcom/nami_dpu_m2scaler.c` (~1,600 L: DPU 6.2 VIG1/LM2/PP2/CDM0/WB2 register programming) registering `struct nami_m2scaler_ops` in a new `core/nami_m2scaler.h`. | **Medium (1–2 d)** |
| **`QcomDisplayMDSS`** (`NamiFramebuffer.cpp`, 13,939 L) | **Large (highest value):** Split into (a) generic `iokit/Kernel/arm/nami/NamiFramebuffer.cpp` (`IOMobileFramebuffer`, `AppleCLCD`, `IOMobileFramebufferUserClient`, `AppleARMBacklight`, CoreAnimation `SwapBegin`/`SwapEnd` queue, vsync notification port, CPU fallback, UBWC/AFBC modifier negotiation via `nami_surface_mod_ops`) and (b) pure-C `bsd/dev/nami/qcom/nami_dpu_mdss.c` (SM7250 DPU 6.2 SSPP/LM/CTL/INTF/DSI/vsync-IRQ/flush registers) registering an expanded `struct nami_dpu_ops` (`core/nami_display.h`). Immediately makes display-driver bring-up on Exynos/Tensor/MediaTek reuse 100% of the Apple `AppleCLCD` / `IOMobileFramebuffer` userclient without duplicating 10,000+ lines of iOS protocol code. | **High (1–2 wk)** |
| **`NamiAMFI`** (`NamiAMFI.cpp` 93 L + `NamiEntitlements.cpp` 193 L) | **Low (with caveat):** Move the 93-line `AppleMobileFileIntegrity` IOService stand-in and 193-line `NamiEntitlements` `OSObject` XML wrapper into base `iokit/Kernel/arm/nami/` behind a small `core/nami_amfi.h` registration hook (gating `AppleMobileFileIntegrity` publication on `nami_amfi_policy_init`). *Caveat:* `nami_amfi.c` itself still uses Apple-private `security/mac_policy.h` (`struct mac_policy_ops`) and `kern/cs_blobs.h`, so `NamiAMFI` remains a **pure-C `build-bound` base kext** (validated via `kind=2` ABI_HASH) — just without C++ or `sec_mod_init`. | **Low (0.5 d)** |

### 5.4 Toolchain & Loader Enforcement in v3

Once those 5 `.cpp` files are extracted:
1. **`core/nami_kext.h` / `nami_kext.c`:** Remove `sec_mod_init` and `nami_kext_run_mod_init()` from v3 manifests/loader (zero kext C++ constructors at boot).
2. **`tools/mk-nami-kext.py`:** For `kpi_abi_version >= 3`, reject `.cpp`/`.cc`/`.cxx`/`.mm` source files and remove `-fapple-kext` / `-std=gnu++20` kext compilation paths.
3. **`tools/nami-kext-link.py`:** For v3 kexts, forbid `_ZN*` / `__Z*` C++-mangled imports (excluding nothing) so no kext can silently re-introduce `OSMetaClass` / `OSObject` ABI coupling.

### 5.5 Bonus: Remaining Pure-C `build-bound` Kexts After Stage-1 Portability Milestones (`e6b32321`)

> **Stage-1 completion update (`e6b32321`):** Following `SYS-79d` (`01841f3d`), `SYS-80` (`7f8430e1`), `SYS-82` (`02793f03`), `SYS-83` (`b4cef967`), and `SYS-78` Phases 1–4 (`009f9d16`), **all 44 Qualcomm, Exynos, and peripheral driver/profile kexts (100% of driver/profile kexts across 46 registry kexts) are now `class = "portable"` KPI ABI v2 with `xnu_init = 0 B` and `0` `layer-audit` violations**. Only the **2 generic OSS base kexts** (`NamiCoreCrypto` and `NamiAMFI`, both pure C) remain `class = "build-bound"`, validated via `NAMI_BUILD_ID_KIND_ABI_HASH = 2`.

At the original `2ef551ea` baseline, the **16** `build-bound` kexts broke down as follows (all driver rows now **Done — promoted to `portable`**):

| Group | Kexts | Primary remaining blockers | Can become `portable`? |
|---|---|---|---|
| **Macros-only / near-portable** | `QcomPMU` (2 `SYSCTL`, 6 `kalloc`), `QcomSMMU` (1 `SYSCTL`, 3 `LCK_DECL`), `QcomThermal` (12 `SYSCTL`, 2 `LCK_DECL`), `QcomUSB` (26 `SYSCTL`, 6 `kalloc`), `QcomStorageUFS` (12 `SYSCTL`, 2 `LCK_DECL`, 7 `kalloc`), `QcomQSEE` (2 `LCK_DECL`, 19 `kalloc`) | Static `SYSCTL_*` / `LCK_*_DECLARE` / `kalloc_*` (all replaceable with `SYS-69` wrappers) + a handful of private VM/VFS/ifnet helpers | **Yes** (most in v2, remainder in v3) |
| **Heavy SoC IP blocks** | `QcomSoC`, `QcomIPC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS` *(post-C++ split)*, `QcomCameraVenus` *(post-C++ split)*, `QcomAudioADSP`, `QcomModemIPA`, `QcomWCN399x` | 280+ static `SYSCTL_*`, 80+ `LCK_*_DECLARE`, 190+ `kalloc_*`, plus small set of private `cdevsw`/`devfs`/`ifnet_allocate_extended`/`vnode_internal` uses | **Mostly yes** (gradual migration; `QcomSoC` may stay `build-bound` if `cdevsw`/`SecureDT` aren't wrapped, validated via `kind=2` ABI_HASH) |
| **Apple-private subsystem kexts** | `NamiCoreCrypto` (`corecrypto/*.h`, `struct crypto_functions`), `NamiAMFI` (`security/mac_policy.h`, `struct mac_policy_ops`) | Must implement Apple's internal XNU kernel-private struct layouts (licence forbids exporting `corecrypto/` headers into SDK) | **Stay pure-C `build-bound`** (protected by `kind=2` DWARF ABI_HASH) |

---

## 6. PIC `MH_KEXT_BUNDLE` vs. Static Host Prelinking Trade-off Analysis

### 6.1 How Static Host Prelinking Works Today (`tools/nami-kext-link.py`)

Today, `mk-nami-kext.py` compiles each kext with `ld -arch arm64 -kext -r` into a relocatable `MH_OBJECT` `.kext` binary. At boot-image pack time (`mkimage.py` / installer), `tools/nami-kext-link.py`:
1. Extracts the base kernel's `LC_SYMTAB`, `LC_UUID`, `nami_kext_kernel_kpi_abi_version`, and `__DATA_CONST,__nami_kabi` table.
2. Enforces KPI allowlists, `check_kernel_collisions()`, `check_build_id()` (`kind=1` UUID or `kind=2` ABI_HASH), and `check_platform_abi()`.
3. Packs each kext into 16 KiB-aligned `text_rx` / `data_const_ro` (with RO GOT) / `data_rw` buckets directly above `kernel_end`, synthesizes 16-byte ARM64 `LDR X16, #8; BR X16` branch veneers if any `BRANCH26` exceeds ±128 MiB, and resolves all 11 ARM64 Mach-O relocation types offline on the host.
4. Writes a flat, ready-to-execute blob into the ADT `/chosen/memory-map/NamiKexts` region.

At boot, `core/nami_kext.c` performs **zero relocation work**: `nami_kext_early_init()` validates the manifest, verifies build IDs, computes code CRC32s, runs transitive dependency closure, and `arm_vm_init()` applies strict W^X page protections (`RX` / `RO` / `RW`; rejected kexts mapped `RO`, never executable) before any kext instruction executes.

### 6.2 Quantitative Comparison of Linking Models

| Dimension | Model 1: Fixed-VA Host Prelink (`MH_OBJECT`, current v2) | Model 2: Host-Prelinked + Compact Slide-Fixup Table (`__nami_reloc`) | Model 3: Full Runtime-Linked PIC `MH_KEXT_BUNDLE` (+ Unload) |
|---|---|---|---|
| **Boot-time linker code in XNU** | **0 lines** (validation + W^X only, ~350 LOC) | **~150 LOC** (apply `+= kaslr_slide` to absolute pointers & GOT slots in `nami_kext_early_init()` before W^X) | **~2,500+ LOC** (Mach-O parser, symbol hash table over kernel + peer kexts, GOT/veneer synthesis, ARM64 reloc engine in early boot) |
| **KASLR compatibility** | **None** (fixed `region_vmaddr` must equal `ba->virtBase + offset`; fails closed with `va-mismatch` if slid) | **Full contiguous KASLR** (kernel + kext region slide together by one uniform `slide`; PC-relative `ADRP`/`BRANCH26` between kernel and kexts remain **invariant**, only absolute 64-bit data pointers & GOT entries need `+= slide`!) | **Full independent KASLR** (each kext can be placed at an arbitrary VA; requires veneers/GOT for every cross-module call) |
| **Runtime load from filesystem** | No (must repack boot image; `pa27 kext-cycle` takes ~15 s) | No (still boot-packed; supports KASLR) | Yes (can load a `.kext` after rootfs mount, e.g. via `namictl`) |
| **Runtime unload / hot-reload** | No | No | **High risk / very costly:** requires refcounted teardown + RCU/quiescence across **all ~60 `core/` ops registries**, IRQ handlers, threads, timers, DMA mappings, and IOKit clients. Even Apple deprecated third-party kext unload on modern iOS/macOS. |
| **Early-boot W^X & security** | **Optimal:** kext code is never writable at runtime; `data_const_ro` + GOT are mapped `RO` before any kext runs | **Optimal:** slide fixups run once during `PE_init_platform` (before `arm_vm_init` locks `RX`/`RO`) — identical post-init W^X to Model 1 | **Weaker:** runtime load requires allocating temporary `RW` pages, applying relocations, flipping `RW → RX` (requires JIT/W^X exception in PPL/pmap), and exposes an in-kernel Mach-O parser attack surface |
| **Boot latency (25 kexts)** | **< 1 ms** (CRC32 + SHA-256) | **< 1.5 ms** (~20–40K pointer adds at 64-bit store speed = < 0.2 ms) | **~15–50 ms** (symbol lookup + Mach-O parse + relocation on-device) |
| **Cross-kernel `LC_UUID` independence** | **Already solved** for `portable` kexts (and `build-bound` via `kind=2` ABI_HASH): kexts are relinked onto any base kernel on the host in < 0.3 s | Same as Model 1 | Same, without host repack |
| **Panic backtraces & DWARF debugging** | **Simple & deterministic:** fixed VAs match host prelink map; `nami_kext_panic_format_addr()` prints `<Kext>+0x<off>` | **Simple:** subtract `kaslr_slide` to match prelink map; `<Kext>+0x<off>` unchanged | Requires dynamic slide table per loaded kext |
| **Toolchain complexity** | Uses existing `ld -arch arm64 -kext -r` (`MH_OBJECT`) + `tools/nami-kext-link.py` | Adds one ~80-line emitter pass in `tools/nami-kext-link.py` recording every absolute `ARM64_RELOC_UNSIGNED` (64-bit) & GOT slot into `__nami_reloc` | Requires replacing `ld -r` with `MH_KEXT_BUNDLE` (`ld -kext` / `-bundle` / custom dyld chained fixups) + shipping kernel symbol table inside the booted kernel image (~4–8 MiB RAM!) |

### 6.3 Critical Insight on Model 3's Hidden Cost

Full runtime symbol linking (Model 3) carries two major hidden costs on NamiOS:
1. **Shipping `LC_SYMTAB` in kernel RAM:** XNU strips or discards non-exported symbol tables on device; keeping a runtime symbol resolver for 600+ `nami_*` + ~6,000 Apple KPI exports requires embedding a persistent kernel export trie/table in wired memory.
2. **Safe unload is an OS-wide concurrency problem, not a linker problem:** Even with a perfect PIC `MH_KEXT_BUNDLE` loader, unloading `QcomDisplayMDSS`, `QcomAdrenoA6xx`, or `QcomSoC` safely requires lock-free epoch/RCU reclamation on every `nami_*_ops` pointer (including hot-path `nami_gpu_surface_ops`, `nami_iommu_acquire_surface`, and GICv3 IRQ dispatch). Without that, "unload" is an instant UAF/panic.

### 6.4 Phased Recommendation

- **KPI ABI v3.0 (Baseline): Keep Model 1 (Host-Prelinked `MH_OBJECT`), with the `sec_reloc` hook reserved.**
  - Preserves zero runtime linker complexity, strict pre-execution W^X, `< 1 ms` boot time, and full `SYS-39` `pa27 kext-cycle` ergonomics.
  - Reserves `entry->sec_reloc` and `NAMI_KEXT_MANIFEST_F_PIC` in the v3.0 manifest header (`(0, 0)` when `F_PIC == 0`).
- **KPI ABI v3.1 (If/when NamiOS enables KASLR): Activate Model 2 (Host-Prelinked + Compact Slide-Fixup Table).**
  - Host prelinker resolves all symbols offline as today, plus emits a compact array of 8-byte `(uint32_t offset_in_region, uint32_t kind)` fixup records in `sec_reloc` for every absolute 64-bit pointer (`ARM64_RELOC_UNSIGNED` 8 B, GOT slot, `LDR X16; BR X16; .quad target` veneer literal) and every `entry` range VA.
  - At boot, if `actual_va != m->region_vmaddr` (uniform kernel+kext KASLR slide `delta = actual_va - m->region_vmaddr`), `nami_kext_early_init()` adds `delta` to each recorded slot **before** `arm_vm_init()` applies W^X protections. Zero symbol table in kernel RAM, zero `ADRP`/`BRANCH26` patching, zero runtime W^X relaxation!
- **Model 3 (Runtime `MH_KEXT_BUNDLE` load/unload): Explicit Non-Goal for v3.** Revisit only if a concrete user-facing requirement emerges for post-boot filesystem kext loading (e.g. USB gadget/dongle drivers loaded on plug-in) after `core/` brokers gain explicit lifecycle refcounting.

---

## 7. Migration & Cutover Strategy (v2 → v3)

### 7.1 Dual-Version Loader (`v2 + v3` Side-by-Side) vs. Clean Flag-Day Cutover

| Aspect | Option 1: Dual-Version Loader (`v2 + v3` Side-by-Side) | **Option 2 (Recommended): Pre-Staged v2 Cleanup + Clean Flag-Day v3 Cutover** |
|---|---|---|
| **Manifest / loader (`nami_kext.c`)** | Moderate (~300 extra LOC to parse both `v1` and `v3` manifests) | Clean (~100 LOC smaller than v2 once linear magic scans & `sec_mod_init` are deleted) |
| **`core/` API & ops tables** | **Prohibitive:** Cannot run both `+errno` and `-errno`, both stateless and `void *ctx` ops tables, both SPMI `nami_pmic_ops` and `nami_regmap_ops`, and both old and new `nami_kpi_dma_*` simultaneously without duplicating ~500 symbols and keeping all 172 `[deprecated]` shims — defeating the entire purpose of v3 | **Clean & minimal:** Every `core/` header has one signature, one error sign (`-errno`), one `void *ctx` convention, zero legacy shims |
| **User / installer impact** | Installer must track mixed v2+v3 packs and warn when a v2 kext interacts with a v3 provider | Installer already pairs release kernel + kext packs atomically (`namios-oss-*.tar.gz` + `namios-kexts-<device>-*.tar.gz`). Existing v2 images remain editable with v2 kexts; upgrading to a v3 kernel upgrades the device kext pack cleanly to `3.0.0` (refusing v2 kexts with a clear version message) |
| **Third-party SDK kexts** | Still have to port eventually; dual support drags out deprecation indefinitely | Clear SemVer contract: `v2.x.y` targets KPI v2 releases; `v3.0.0` targets KPI v3 releases with a mechanical migration guide |
| **Risk / bisectability** | High complexity during long coexistence window | **Low risk** if all v2-compatible prep slices (C++ extraction, macro migration, `nami_regmap` addition) land and boot-verify on `main` *before* the flag-day v3 cutover |

**Recommendation:** **Option 2 — Pre-Staged v2 Prep + Clean Flag-Day v3 Cutover.**
- Do **not** build a dual v2+v3 runtime in `core/`.
- Keep the host tool `tools/nami-kext-link.py inspect` able to *read* v2 `.kext` metadata so the installer can produce a clear diagnostic (*"kext Foo@2.0.3 targets KPI ABI v2; this kernel requires KPI ABI v3 — install Foo 3.x"*), rather than an opaque parse failure.
- Coordinate the flag-day cutover with a natural release boundary (e.g., `v27.3-beta1` or the next upstream XNU base bump), bumping all **27** `kexts/**/kext.toml` files and all `devices/*/kexts.toml` packs to `kpi_abi_version = 3` and `version = "3.0.0"` atomically.

### 7.2 Ordered Implementation Roadmap (Follow-Up Slices)

Splitting into **Stage 1 (v2-compatible prep — zero ABI break, can start immediately)** and **Stage 2 (v3 breaking cutover — gated on owner go-ahead)** minimizes flag-day diff size and risk:

#### Stage 1 — v2-Compatible Prep Slices (**Complete & Merged on `main` `e6b32321`**, No `NAMI_KPI_ABI_VERSION` Bump)

All Stage-1 prep slices (`SYS-79a..e`) plus the follow-on portability promotions (`SYS-80`, `SYS-82`, `SYS-83`) are **complete and merged on `main`**: **44/46** registry kexts (**100% of Qualcomm, Exynos, and peripheral driver/profile kexts**) are now `class = "portable"` KPI ABI v2 with `xnu_init = 0 B`, **0** `.cpp` files in kexts, and **0** `layer-audit` violations (leaving only `NamiCoreCrypto` and `NamiAMFI` as pure-C `build-bound`).

| Slice | Status (`e6b32321`) | Scope | Effort | Risk | Verification target |
|---|---|---|---|---|---|
| **SYS-79a** | **Done** (`bd8e985e`) | Migrated `NamiFramebuffer.cpp:3194` off `nami_kpi_thread_bind()` → `nami_kpi_thread_bind_cpu()`, soft-deprecated `_nami_kpi_thread_bind`; moved `NamiVenus.cpp` (443 L) into base `iokit/Kernel/arm/nami/` (`QcomVenus` pure C) | S (0.5 d) | Low | `verified (userland)` (display + VideoToolbox decode on Pixel 5) |
| **SYS-79b** | **Done** (`bd8e985e`) | Extracted `NamiM2Scaler.cpp` C++ shell into base `iokit/Kernel/arm/nami/` behind additive `core/nami_m2scaler.h` and moved `NamiAMFI.cpp`/`NamiEntitlements.cpp` C++ shells behind `core/nami_amfi.h` | M (2–3 d) | Medium | `verified (userland)` (M2Scaler + AMFI/entitlements/SpringBoard boot) |
| **SYS-79c** | **Done** (`d164c7af`) | Extracted `NamiFramebuffer.cpp` (13,939 L) Apple `IOMobileFramebuffer`/`AppleCLCD`/`AppleARMBacklight` shell into base `iokit/Kernel/arm/nami/` behind expanded `core/nami_display.h` (`QcomDisplayMDSS` pure C — **0 `.cpp` files left in any kext**) | XL (1–2 wk) | High | `verified (userland)` + visual check (`pa27 shot --panel`, 90 Hz UBWC scanout + sleep/wake) |
| **SYS-79d + SYS-80 + SYS-82 + SYS-83** | **Done** (`01841f3d`, `7f8430e1`, `02793f03`, `b4cef967`) | Migrated all `Qcom*` IP kexts off static `SYSCTL_*`, `LCK_*_DECLARE`, `TUNABLE`, and `kalloc_*` to `SYS-69` portable wrappers; promoted **100% of Qualcomm IP kexts** (`QcomThermal`, `QcomSMMU`, `QcomQSEE`, `QcomPMU`, `QcomStorageUFS`, `QcomUSB`, `QcomDisplayMDSS`, `QcomSoC`, `QcomVenus`, `QcomCamera`, `QcomAdrenoA6xx`, `QcomIPC`, `QcomWCN399x`, `QcomAudioADSP`, `QcomModemIPA`, plus `QcomAdrenoA7xx`/`QcomMHI`/`QcomPCIeDWC`) alongside Exynos (`SYS-78`) and peripheral kexts to `class = "portable"` (`xnu_init = 0 B`, **44/46** portable; only `NamiCoreCrypto`/`NamiAMFI` remain `build-bound`) | L (4–5 d) | Low–Med | `verified (userland)` on Pixel 5 + host-only multi-SoC builds |
| **SYS-79e** | **Done** (`f26db3c8`) | Added `core/nami_regmap.h` and `core/nami_adc.h` additively in v2 (+27 exports); registered per-PMIC SPMI regmaps in `QcomSoC` and migrated all 7 `nami_pmic_*` consumers (`nami_charger`, `nami_qcom_qg`, `nami_keys`, `nami_periph_haptic`, `nami_torch`, `nami_cs35l41`, `nami_qcom_platform`); soft-deprecated all 26 `_nami_pmic_*` exports (`tools/nami-core.exports` now 842 total: 643 active + 199 `[deprecated]`) | M (2–3 d) | Medium | `verified (userland)` (charging, battery SOC, power/vol keys, torch, haptics, reboot) |

#### Stage 2 — KPI ABI v3 Breaking Cutover Slices (Remaining — Gated on Owner Approval)

| Slice | Scope | Effort | Risk | Verification target |
|---|---|---|---|---|
| **SYS-79f** | **v3 Binary Container & Linker Cutover:** Implement `nami_kext_meta_v3` (144 B), `nami_kext_entry_v3` (288 B), `nami_kext_manifest_v3` (96 B), `uint16_t dep_indices[]` (`NAMI_KEXT_MAX_BUNDLED = 256u`), SHA-256 manifest integrity, drop `sec_mod_init` & linear `__DATA_CONST` magic scans, enforce pure-C kexts in `mk-nami-kext.py` & `nami-kext-link.py`, keep v2-only `inspect` error messaging in installer | M (3–4 d) | Medium | Host tests (`pytest` + `qemu-smoke.py`) + `verified (userland)` RAM boot on Pixel 5 |
| **SYS-79g** | **v3 Core API Cleanup & Export Purge:** Flip `core/` to unified `-errno`, add `void *ctx` across all remaining stateless ops tables, delete legacy duplicate ops structs, cut over `nami_dev_t` + unified `nami_kpi_dma_*`, hard-purge all 199 `[deprecated]` + 10 `_sysctl__*` + legacy singleton/superseded exports and `RELEASED_COLLISIONS`, bump `NAMI_KPI_ABI_VERSION = 3u` and all 46 registry kexts to `3.0.0` | L (5–7 d) | High (broad mechanical churn) | Full `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `pa27 selftest` on Pixel 5 |
| **SYS-79h** *(Optional, v3.1)* | **Compact KASLR Slide-Fixup Table (`__nami_reloc`):** Emit slide-only fixups in `nami-kext-link.py` and apply `+= kaslr_slide` in `nami_kext_early_init()` when `NAMI_KEXT_MANIFEST_F_PIC` is set | S–M (2 d) | Low | Host unit tests + slid-VA `qemu-smoke.py` + Pixel 5 boot |

---

## 8. Open Decisions for Owner Review

1. **Stage 1 (v2-compatible prep) — Completed (`e6b32321`):**
   - `SYS-79a` (`NamiVenus` + `nami_kpi_thread_bind`), `SYS-79b` (`NamiM2Scaler` + `NamiAMFI`), `SYS-79c` (`NamiFramebuffer`), `SYS-79d` + `SYS-80`/`SYS-82`/`SYS-83` (100% of Qualcomm/Exynos/peripheral driver & profile kexts → `class = "portable"`, `xnu_init = 0 B`, 44/46 portable), and `SYS-79e` (`nami_regmap` / `nami_adc`) are all merged on `main`. Only **Stage 2** (breaking `NAMI_KPI_ABI_VERSION = 3` cutover, Decisions #2–#5 below) remains open for a future owner-approved release boundary.
2. **Confirm flag-day v3 cutover policy (no dual v2+v3 runtime in `core/`):**
   - Confirm that the kernel loader only accepts v3 manifests on v3 kernels (while `nami-kext-link.py` / installer detect v2 `.kext` files and print a clear upgrade message).
3. **Confirm target window for Stage 2 (`NAMI_KPI_ABI_VERSION = 3`):**
   - Recommended: align with either the first post-alpha milestone (`v27.3-beta1`), the next upstream XNU rebase, or immediately after `SYS-79a`–`SYS-79e` finish so the breaking diff is small and mechanical.
4. **Confirm PIC / KASLR scoping (`Model 1` in v3.0 + `Model 2` slide-fixups in v3.1, deferring runtime `MH_KEXT_BUNDLE` unload indefinitely):**
   - Confirm whether runtime post-boot kext loading/unloading is a non-goal for v3.
5. **Confirm `NamiCoreCrypto` and `NamiAMFI` build-bound status in v3:**
   - Both become 100% pure C (after `SYS-79b`), but stay `class = "build-bound"` (validated by `NAMI_BUILD_ID_KIND_ABI_HASH = 2`) with `sec_xnu_init` retained for early `g_crypto_funcs` / MACF registration, rather than wrapping Apple's proprietary `corecrypto` / `mac_policy_ops` structs.
