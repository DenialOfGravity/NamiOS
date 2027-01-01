# Adreno 7xx Architecture & Enablement Plan (`SM8450` / `SM8550` / `SM8650`)

*SYS-77 Stage 3 scoping plan. All Adreno 7xx facts below are **host-only**, grounded in upstream Linux v6.14 (`drivers/gpu/drm/msm/adreno/a6xx_{catalog,gpu,gmu,hfi}.c`, `dpu_8_1_sm8450.h`), Mesa 25.0.7 (`src/freedreno/{ir3,fdl,common}`), and NamiOS `main` (`core/nami_gpu.h`, `NamiAccelerator.cpp`, `metal/`).*

---

## 1. Target Generation Matrix

| SoC | Codename | GPU | Linux `chip_id` | Family | GMEM | SQE FW | GMU FW | Zap FW | UBWC (Enc/Dec, HBB, Macrotile) | DPU |
|---|---|---|---|---|---|---|---|---|---|---|
| **SM8450** | `waipio` (SD 8 Gen 1) | Adreno 730 | `0x07030001` | `ADRENO_7XX_GEN1` | 2 MiB | `a730_sqe.fw` | `gmu_gen70000.bin` | `a730_zap.mdt` | 4.0 / 4.0, HBB 16, mode 1 | DPU 8.1 |
| **SM8550** | `kalama` (SD 8 Gen 2) | Adreno 740 | `0x43050a01` | `ADRENO_7XX_GEN2` | 3 MiB | `a740_sqe.fw` | `gmu_gen70200.bin` | `a740_zap.mdt` | 4.0 / 4.3, HBB 16, mode 1 | DPU 9.0 |
| **SM8650** | `pineapple` (SD 8 Gen 3) | Adreno 750 | `0x43051401` | `ADRENO_7XX_GEN3` | 3 MiB | `gen70900_sqe.fw` | `gmu_gen70900.bin` | `gen70900_zap.mbn` | 4.3 / 4.3, HBB 16, mode 1 | DPU 10.0 |

**Recommended first silicon target:** **SM8450 (Adreno 730 + DPU 8.1)**. DPU 8.1 already shares DPU 7.0's `INTF_0 = 0x34000` (stride `0x1000`, `INTF_1` DSI0 = `0x35000`, tear IRQ `INTF_n + 0x800`) layout parameterized in SYS-77 Stage 2, and Adreno 730 keeps the classic `0x0703xxxx` chip-ID format and 16 GiB per-process address space.

---

## 2. Kernel Side (`QcomAdrenoA7xx` + `QcomSM8450Profile`)

### 2.1 Zero Changes to Generic `NamiAccelerator.cpp`

Thanks to `SYS-67`, `xnu/src/iokit/Kernel/arm/nami/NamiAccelerator.cpp` (`IOAcceleratorES`, user-client type `0x4147`) is already vendor- and generation-neutral:
- It queries GPU hardware geometry (`chip_id`, `gmem_bytes`, `gmem_base`, `uche_trap_base`, `highest_bank_bit`, `ubwc_swizzle`, `macrotile_mode`, `ubwc_version`, `surface_mod`) through `core/nami_gpu.h`'s versioned `nami_gpu_accel_ops::get_device_info` and `nami_gpu_caps`.
- It reads `metal-bundle` and `metal-class` from `/chosen/nami-board` (populated from `devices/<codename>/device.toml` via `tools/mkadt.py`).
- Therefore, **`QcomAdrenoA7xx.kext` drops in cleanly alongside `QcomAdrenoA6xx.kext`** by registering the same four versioned `core/nami_gpu.h` tables:
  1. `nami_gpu_accel_ops` (`NAMI_GPU_ACCEL_OPS_ABI_VERSION`)
  2. `nami_gpu_caps` (`NAMI_GPU_CAPS_ABI_VERSION`, including `NAMI_GPU_CAP_COHERENT_DMA` where hardware ACE-Lite/cached-coherent DMA is enabled)
  3. `nami_gpu_surface_ops` & `nami_gpu_surface_mem_ops` (fence waits, GPU pool, IOSurface eviction/reback)
  4. `nami_gpu_scanout_ops` (optional GPU-composited scanout fallback; linear/direct scanout works without it)

### 2.2 Kext Packaging & Class

- **Kext:** `kexts/soc/qcom/QcomAdrenoA7xx/` (`kpi_abi_version = 2`, `depends = ["QcomSoC"]`, `in_tree = true` or `false` during initial bring-up).
- **Class:** prefer **`portable`** (using `core/nami_kpi.h` wrappers for locks, sysctls, MMIO, contiguous/pool allocation, and IRQs), falling back to `build-bound` only if a hot path requires a non-KPI XNU primitive.
- **Data separation:** keep per-chip register tables (`hwcg`, `protect`, `pwrup_reglist`, `gpucc`/`gcc` clock offsets, OPPs, BCMs) in standalone pure-data `QcomSM8450Profile` / `QcomSM8550Profile` / `QcomSM8650Profile` kexts (`class = "portable"`, `depends = []`) under a new `"gpu.a7xx"` profile domain (or a clearly versioned schema separate from `"gpu.a6xx"`).

### 2.3 Concrete Kernel Deltas vs `QcomAdrenoA6xx`

1. **GMU v3 / `a7xx_gmu` bring-up:**
   - **Firmware & VMA:** loads `gmu_gen70000.bin` (A730) / `gmu_gen70200.bin` (A740) / `gmu_gen70900.bin` (A750); requires A660/A7xx prealloc regions (`debug` 28 KiB at `0x60400000`, `dummy` at `0x60000000`, `icache` 16 MiB - 16 KiB at `0x04000`) plus `A7XX_CX_MISC_TCM_RET_CNTL` (`1`) in `cx_misc` instead of `GMU_GENERAL_7` for TCM retention.
   - **HFI v2 + GMU chip ID:** A740+ (`0x4305xxxx`) report a distinct `gmu_chipid` (e.g. `0x7020100` for A740, `0x7090100` for A750) in HFI init, and use updated `HFI_H2F_MSG_FEATURE_CTRL` / `HFI_H2F_MSG_GX_BW_PERF_VOTE` / `HFI_H2F_MSG_TABLE` payloads (especially `A7XX_HFI_BW_TABLE` with `SH0`/`MC0`/`ACV` BCMs).
   - **Dynamic power-up register list (`a7xx_pwrup_reglist`):** unlike A6xx's static register restoration, A7xx GMU reads a shared GPU-memory register list (`pwrup_reglist`) to restore `UCHE`, `RB`, `SP`, `TPL1`, `GRAS`, and `RBBM` state across IFPC (Inter-Frame Power Collapse) wake-ups. Must be populated with the chip's `CP_PROTECT` and non-cached UBWC registers before enabling IFPC.
   - **Clock gating & global control:** A7xx adds `REG_A7XX_RBBM_CLOCK_CNTL_GLOBAL` (`1`/`0`), `REG_A7XX_GRAS_NC_MODE_CNTL` (`hbb_lo << 5`), `REG_A6XX_UCHE_CMDQ_CONFIG` (GEN7 field layout), `RBBM_INTERFACE_HANG_INT_CNTL = (1 << 30) | 0xcfffff`, and the 48-slot `a730_protect` table.
   - **RSC / PDC:** `pdc_in_aop = true` (AOP owns PDC sequencer uCode, matching A650/A660).
2. **SQE microcode & ring submission:**
   - Loads `a730_sqe.fw` / `a740_sqe.fw` / `gen70900_sqe.fw` and initializes `CP_BV_ME_CNTL` / `CP_SQE_INSTR_BASE` (A7xx splits the command processor into **BR** [Binning/Rendering] and **BV** [Binning Visibility] concurrent pipes).
   - Kernel ringbuffer submission can begin in **single-thread BR-only mode** (`CP_THREAD_CONTROL` BR-only) for initial bring-up, then enable concurrent BR+BV once `metal/` emits `CP_SET_MARKER` / `CP_SET_AMBLE`.
   - Zap shader (`a730_zap.mdt` / `a740_zap.mdt` / `gen70900_zap.mbn`) authenticates via the same TZ PAS SCM interface (`qcom,pil-tz-generic`) for CP APRIV / preemption.
3. **SMMU & per-process pagetables:**
   - `adreno_smmu` uses ARM SMMUv2 (SM8450/SM8550) or QCOM MMU-500 with `16 GiB` (A730/A740) or `256 GiB` (A750) IOVA windows and `TTBR0` per-context switching via `CP_SMMU_TABLE_UPDATE`.
   - Initial bring-up can mirror `QcomAdrenoA6xx`'s shared-TTBR0 per-client 4 GiB sub-window model (`window_alloc` / `map_at_prot` / `unmap_at`) to reuse the entire `NamiAccelerator` + `NativeAdrenoTransport` ABI unchanged, then graduate to true per-process `TTBR0` switching for full isolation.
   - Hardware cache coherency (`ADRENO_QUIRK_HAS_CACHED_COHERENT`): once validated on silicon, advertise `NAMI_GPU_CAP_COHERENT_DMA` in `nami_gpu_caps` so `NamiSurfaceCoh` can bypass software `dc cvac`/`dc civac` maintenance on coherent buffers.
4. **Companion SoC Profile (`QcomSM8450Profile`):**
   - `display.mdss`: DPU 8.1 (`dpu_major = 8, dpu_minor = 1`, `intf_base_off = 0x34000`, `intf_stride = 0x1000`, `dsc_base_off = 0x80000`, `dsc_stride = 0x1000`, `intf_tear_in_intf = true`, UBWC 4.0 dec/enc, HBB 16, macrotile 1). Consumed directly by `QcomDisplayMDSS` after SYS-77 Stage 2.
   - `gpu.a7xx`: Adreno 730 (`0x07030001`, 2 MiB GMEM, `a730_sqe.fw`, `gmu_gen70000.bin`, `a730_hwcg`, `a730_protect`, `a7xx_pwrup_reglist`, `gpucc-sm8450` / `gcc-sm8450` offsets).
   - `pmic.qcom`: PMK8350 / PM8350 / PM8450 (`arb_gen = 7` — note SM8450 moves to **SPMI PMIC Arbiter v7** with dual buses `spmi0_bus`/`spmi1_bus`, requiring a v7 arbiter mode in `QcomSoC`/`nami_spmi.c`).

---

## 3. Metal Userland Side (`metal/`)

### 3.1 What Already Reuses Directly

`metal/compiler/build-mesa.sh` already builds **Mesa 25.0.7** static archives (`libfreedreno_ir3.a`, `libir3encode.a`, `libir3decode.a`, `libfreedreno_layout.a`, `libfreedreno_common.a`, `libnir.a`, `libair.a`):
- **`metal/compiler/air/` (AIR -> NIR frontend):** 100% GPU-generation-independent. Zero changes required for A7xx.
- **Mesa 25.0.7 `ir3` compiler (`libfreedreno_ir3.a` + `libir3encode.a`):** Upstream Mesa 25.0.7 **already contains full `a7xx` (`gen >= 7`, A730/A740/A750) ISA lowering, scheduling, register allocation, and encoding**!
  - Only `metal/compiler/ir3-*.patch` need a rebase/check against `compiler->gen >= 7` paths, and `metal/core/compiler.cpp` needs to pass the real `fd_dev_id` (from `Gpu::chipId()`) into `ir3_compiler_create()` instead of forcing an A6xx `dev_id`.
- **Mesa 25.0.7 `fdl` (`libfreedreno_layout.a`):** Already implements UBWC 4.0 and UBWC 4.3 tiling/layout math (`fdl6_layout` with `a7xx` tile/bank parameters).
- **`metal/plugin/` (`NamiMetal.bundle`) & `metal/transport/` (`NativeAdrenoTransport`):** Unchanged; `HMPlugin*` talks to `hakios::metal` C API, and `Transport` uses the existing `0x4147` `IOAcceleratorES` ABI (`GetDeviceInfo` already returns `chip_id`, `gmem_bytes`, `highest_bank_bit`, `ubwc_swizzle`, `macrotile_mode`, `ubwc_version`).

### 3.2 Concrete A7xx Deltas in `metal/core/` & `metal/include/`

Adreno 7xx is **not** register-compatible with Adreno 6xx in the 3D/compute command stream. Concrete changes required:

1. **Chip catalog & dispatch (`metal/include/hakios-metal/` + `metal/core/gpu.cpp`):**
   - Introduce `kChipA730` (`0x07030000` / mask `0xffffff00`, 2 MiB GMEM, 4 CCUs / 4 SPs, UBWC 4.0, HBB 16, macrotile 1) and `kChipA740` (`0x43050a00` / mask `0xffffff00`, 3 MiB GMEM, UBWC 4.0/4.3, HBB 16, macrotile 1) with an explicit `uint32_t gen` (`6` vs `7`) discriminator.
   - Bump `HAKIOS_METAL_CACHE_FORMAT` (or include `chipId`/`gen` in the stage cache key in `metal/core/compiler_cache.cpp`) so A6xx and A7xx compiled binaries never collide in shared caches.
   - Device selection: either keep `NamiMetal.bundle` (`NamiMetalDevice`) dispatching internally on `chip().gen == 7`, or build a separate `NamiMetalA7xx.bundle` selected via `devices/<codename>/device.toml` `[device].metal_bundle` (`SYS-67`). Internal dispatch inside `NamiMetal.bundle` avoids duplicating `plugin/` and `compiler/air/`.
2. **PM4 packet & pipe-control changes (`metal/core/pm4.cpp`, `command.cpp`, `render.cpp`, `render_encode.cpp`):**
   - **Type-4 / Type-7 PM4 framing:** unchanged! Same odd-parity Type-4 register writes and Type-7 command packets.
   - **New mandatory packets:**
     - `CP_SET_MARKER` (`0x65`) — required at every render-mode transition (`RM6_BYPASS`, `RM6_BIN_VISIBILITY`, `RM6_BIN_RENDER_START`, `RM6_BIN_RESOLVE`, `RM6_COMPUTE`, `RM6_BLIT2DSCALE`) and paired with `CP_SET_MODE` (`0x63`).
     - `CP_SET_AMBLE` (`0x55`) — replaces A6xx's `CP_SET_DRAW_STATE` preambles for cluster/pipe-specific init sequences (pre-amble / post-amble / bin-preamble).
     - `CP_THREAD_CONTROL` (`0x17`) — selects BR vs BV vs concurrent execution (start with BR-only sync mode, matching Turnip `tu7` debugbring-up, before enabling BV overlap).
     - `CP_EVENT_WRITE7` (`0x6c`) — A7xx replaces many `CP_EVENT_WRITE` usages (cache flush/invalidate, CCU resolve, timestamps) with the 4-dword `CP_EVENT_WRITE7` packet encoding cache-invalidate flags directly.
3. **Register & state-block layout (`a7xx.xml.h` vs `a6xx.xml.h`):**
   - **HLSQ merged into SP:** on A7xx, the `HLSQ` block (`0xbe00..`) is eliminated; shader constant loads, CS dispatch (`SP_CS_NDRANGE_0..6`, `SP_CS_CNTL_0..1`), FS/VS control, and `LOAD_STATE6` targets move into **`SP_*`** registers (at new offsets from Mesa's `a6xx.xml` `variants="A7XX"`).
   - **Block renumbering across `GRAS`, `RB`, `SP`, `TPL1`, `VPC`, `VFD`, `PC`:** while conceptual state mirrors A6xx (so `metal/core/render.cpp` pass/tiling/binning architecture transfers directly), register addresses and several bitfield positions shifted between A6xx and A7xx. The cleanest architecture is a templated/dispatched emitter pair (`emit_a6xx` vs `emit_a7xx` or `template <int Gen>`, mirroring Mesa Turnip's `tu_cmd_buffer.cc` `CHIP` templates) so A6xx Pixel 5 codegen stays bit-for-bit untouched while A7xx gets clean, verified register writes.
   - **Descriptors & bindless:** A7xx `TPL1_TEX_CONST` and `TPL1_SAMPLER` descriptor formats add A7xx-specific bits (e.g. UBWC 4.0/4.3 lossy/tile flags, `SINGLE_PLANE_MODE`) and `SP_BINDLESS_BASE` offsets move to the new `SP` range.
   - **2D blitter & GMEM resolve:** `RB_2D_BLIT_CNTL` / `GRAS_2D_BLIT_CNTL` / `RB_RESOLVE_OPERATION` keep the same 2D blit + GMEM store/load model (including `CP_BLIT`), updated for A7xx register offsets and `CP_EVENT_WRITE7` CCU flushes.
   - **UBWC 4.0 / 4.3:** `highest_bank_bit = 16`, `macrotile_mode = 1` (8-channel), `ubwc_swizzle = 6`, `ubwc_enc_version = 4` (with `ubwc_dec_version = 4` / `4.3` on SM8550/SM8650). Note `metal/core/gpu.cpp` already honors kernel-reported `highest_bank_bit` / `ubwc_swizzle` / `macrotile_mode` via `GetParam`!

---

## 4. Phased Implementation Milestones & Hardware Prerequisites

| Milestone | Scope | Verification Target |
|---|---|---|
| **M0 — Target Hardware & Dumps** | Select SM8450 reference phone (unlockable bootloader, mainline DTS/firmware available); collect live FDT (`pull-soc.sh`), `cmd-db`, `/vendor/firmware/{a730_sqe.fw,gmu_gen70000.bin,a730_zap.*}`, and SPMI v7 bus map. | Live FDT + firmware hashes archived outside git |
| **M1 — `QcomSM8450Profile` + DPU 8.1 Display** | Add `QcomSM8450Profile` (`display.mdss` DPU 8.1 + `pmic.qcom` SPMI v7) and SPMI v7 support in `QcomSoC`; bring up `QcomDisplayMDSS` linear scanout + RD_PTR vsync IRQ (`MDSS + 0x36800`) on SM8450. | `verified (driver)` + `pa27 shot --panel` with UBWC off |
| **M2 — `QcomAdrenoA7xx` Bring-Up (GMU + Ring + Compute)** | Implement `QcomAdrenoA7xx.kext` (`a7xx_gmu` HFI v2, `a7xx_pwrup_reglist`, `a730_sqe.fw`, BR-only ring, `CP_NOP` + fence IRQ + `nami_gpu_accel_ops` registration). Verify via kernel probe and `IOAcceleratorES` `GetDeviceInfo`. | `verified (driver)`: GMU boot, ring fence completion, zero SMMU faults |
| **M3 — `metal/` A7xx Compute & Fake-GPU Tests** | Wire `fd_dev_id` for A730/A740 into `ir3_compiler_create()`, add `kChipA730`/`kChipA740` + A7xx `SP_CS_*` compute emitter (`CP_EVENT_WRITE7`, `CP_SET_MARKER`), and add A7xx host test fixtures (`tests/fixtures/a730/`). | `host-only` `make -C metal test` + on-device compute probe |
| **M4 — `metal/` A7xx 3D Render (Sysmem -> GMEM -> UBWC 4.0)** | Implement A7xx 3D state emitters (`GRAS`/`RB`/`SP`/`TPL1`/`VPC`/`VFD`, `CP_SET_AMBLE`, BR-only first) starting with sysmem rendering (`HM_SYSMEM=1`), then tiled GMEM (2 MiB), then UBWC 4.0 (`HBB=16`, `macrotile=1`). Validate with `hm3dtest` and `hmbench`. | `verified (userland)`: `hm3dtest` pass, SpringBoard/backboardd rendering |
| **M5 — Performance & SM8550/SM8650 Follow-On** | Enable concurrent BR+BV binning, IFPC power collapse, per-process `TTBR0` pagetables, `NAMI_GPU_CAP_COHERENT_DMA`, and add `QcomSM8550Profile` (Adreno 740 / DPU 9.0) + `QcomSM8650Profile` (Adreno 750 / DPU 10.0). | `verified (userland)` + `human-verified` interactive UI & benchmarks |

### Hardware Prerequisites Before Starting M1–M2

1. **Unlocked SM8450 (or SM8550) test device** with fastboot RAM boot (`fastboot boot`) working and UART/pstore or USB console access.
2. **Stock vendor firmware blobs** extracted from the target phone (kept strictly outside git): `a730_sqe.fw`, `gmu_gen70000.bin`, `a730_zap.{mdt,b*}` (or `a740_*` / `gen70900_*`).
3. **Host Mesa 25.0.7 header generation:** export generated `a6xx.xml.h` (which includes `A7XX` variant registers) from `metal/compiler/build-mesa.sh` so `metal/core/` A7xx emitters can be cross-checked against upstream XML definitions cleanly.
