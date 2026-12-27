# SYS-16: Generic Adreno A6xx kernel GPU driver: runtime chip catalog, FDT OPPs, and memory discovery

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-16` (worktree `~/wt27/SYS-16`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (replaces compile-time `#if A6_GPU_ID` and hardcoded A620 tables with a single runtime Adreno A6xx kernel driver covering A618/A619/A620/A640/A650-class Snapdragon GPUs) / 3/5 |
| Phone use | medium (one RAM boot per step + GPU slumber/wake, dual-ring preemption, UBWC-off `pa27 shot --panel`, and short scroll bench; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-11`, `SYS-13` (FDT for `qcom,chipid`, `qcom,gpu-pwrlevels`, `/memory` and `/reserved-memory`) |
| Related | `SYS-11`, `SYS-12`, `GPU-48`, `GPU-51`, `GPU-54` |
| Learnings | `gpu`, `perf`, `kernel`, `memory` |
| Visual check | yes (UBWC-off `pa27 shot --panel` after GPU memory/catalog changes) |
| Kernel changes | commits on `task/SYS-16` in `xnu/src/bsd/dev/nami/qcom/` (`sweet_a6xx.{c,h}`, `sweet_gpu.c`, `sweet_gpu_perf.c`, `sweet_gpool.c`: AGENTS.md "NamiOS names and architecture") |

## Problem

`SYS-11` explicitly deferred making the Adreno GPU driver generic across GPUs. Today `sweet_a6xx.{c,h}`, `sweet_gpu.c`
and `sweet_gpool.c` compile for one GPU (`#define A6_GPU_ID 620`) and hardcode A620/SM7250 specifics in six places:

1. **Compile-time GPU selection (`sweet_a6xx.h:82-104, 306-326`):** `#if A6_GPU_ID == 620 / 618 / else` selects
   `A6_CHIP_ID`, `A6_FB_PA`/`SIZE`/`BUF_OFF`, and `A6_GMU_LOG_VA` at build time.
2. **Firmware filenames (`sweet_a6xx.c:424, 576, 998-999, 2083`):** `"a650_gmu.bin"`, `"a650_sqe.fw"`,
   `"a620_zap.mdt"`, `"a620_zap.b02"` are hardcoded string literals instead of coming from a chip catalog / `device.toml`.
3. **OPP frequency tables (`sweet_a6xx.c:698-701`):** `gpu_khz[] = {0, 275000, 400000, 500000, 625000}` and
   `gmu_khz[] = {0, 200000}` are SM7250/A620 constants instead of being read from FDT `qcom,gpu-pwrlevels` /
   `operating-points-v2`.
4. **Per-GPU hardware quirk tables (`sweet_a6xx.c:78-83, 1948-2060`, `sweet_gpu.c:403`):** `GPUCC_*` offsets,
   `a620_hwcg_regs[]`, `a650_protect_regs[]`, HFI v2 vs v1 flag, `PC_DBG_ECO_CNTL`, bicubic filter table, `OOB_GPU_SET`
   bit, and RPMh BCM names (`{"MC0", "SH0"}`) are inline A620/A650-family code.
5. **GPU pool & debug trail RAM (`sweet_gpool.c`, `sweet_gpu.c:64`):** `gpool_ranges` hardcodes Pixel 5 HLOS RAM ranges
   outside XNU, and `GPU_TRAIL_PA = 0xE2000000` is a hardcoded Pixel 5/sunfish physical address.
6. **Framebuffer mapping (`sweet_a6xx.h:87-92`):** GPU framebuffer alias uses `A6_FB_PA` instead of `boot_args.Video`.

## Goal

One kernel binary detects the Adreno A6xx chip at boot (from FDT `qcom,chipid` / `RBBM_CHIP_ID`), selects its catalog
entry (firmware, HWCG, CP_PROTECT, HFI version, GPUCC offsets, BCM names), reads its GPU/GMU OPP frequencies from FDT,
and derives its GPU pool / framebuffer addresses from FDT `/memory` + `boot_args.Video`. Pixel 5 A620 performance,
preemption, slumber/wake and visual output are unchanged.

**Not in this task (and explicitly out of scope):**
- **Adreno A7xx** (Snapdragon 8 Gen 1+): different BV/BR split architecture, GMU protocol and register map — needs its
  own driver/catalog family later.
- **Userspace `NamiMetal.bundle` (`metal/`):** Mesa `ir3` chip limits, GMEM size, UBWC version and shader cache keying
  are userspace and tracked separately (the kernel already exposes `chip_id` to `NamiMetal` via `SweetGPUABI.h`).
- **Adding untested non-A620 entries as "verified":** keep the catalog structure ready for A618/A640/A650 (using the
  upstream Linux `a6xx_catalog.c` layout), clearly marking only A620 as silicon-verified on NamiOS.

## Design

- **`struct a6xx_chip_desc` catalog (`qcom/nami_a6xx_catalog.h` or inside `sweet_a6xx.c`):** keyed by `chip_id`
  (`0x06020000` A620, with clean slots for A618 `0x06010800`, A640 `0x06040001`, A650 `0x06050002`, etc.). Holds:
  - `gmu_fw`, `sqe_fw`, `zap_mdt`, `zap_b02` (overridable from `/chosen/nami-board` `[firmware].gpu_boot_files`)
  - `hfi_version` (v1 vs v2), `gmu_log_va`, `preempt_rec_size`, `gmem_size`, `has_apriv`, `has_bicubic`, `oob_gpu_bit`
  - `gpucc` register offsets (`cx_gdscr`, `gx_gdscr`, `gmu_rcg`, `ahb`, `cxo`, `cx_gmu`)
  - pointers to `hwcg_regs[]` and `protect_regs[]` tables + counts
  - RPMh BCM names (`mc`, `sh`)
- **Unknown `chip_id` behaviour:** log one clear line (`SWEET GPU: unsupported Adreno chip_id 0x...`) and leave the GPU
  uninitialized so the phone still boots on linear framebuffer without panicking.
- **OPP discovery:** parse `qcom,gpu-pwrlevels` (or `operating-points-v2`) from FDT `qcom,kgsl-3d0` (and GMU node) via
  `nami_fdt` (`SYS-13`), sorted ascending with level 0 = off, matching `gpu_khz[]` on Pixel 5.
- **Memory discovery:** derive `sweet_gpool.c` candidate RAM ranges from FDT `/memory` minus XNU's `physBase..physBase+memSize`,
  FDT `/reserved-memory`, `kregistry_mem`, and the framebuffer; drop hardcoded `GPU_TRAIL_PA = 0xE2000000` (allocate
  inside the GPU pool or gate behind a debug boot-arg).
- **Framebuffer:** read `fb_pa` and `fb_size` from `boot_args.Video` / board data instead of `A6_FB_PA`.

## Steps

Commit and RAM-boot after each step. Check active GPU branches (`GPU-51`, `GPU-54`) before touching `sweet_gpu.c`.

1. **Runtime `chip_id` + `a6xx_chip_desc` catalog.** Remove all `#if A6_GPU_ID` preprocessor branches from
   `sweet_a6xx.{c,h}`; populate the A620 catalog entry (and structural entries for A618/A640/A650) selected at boot
   from FDT `qcom,chipid` / `RBBM_CHIP_ID`. Wire firmware filenames to catalog + `/chosen/nami-board`.
2. **FDT OPP table discovery.** Replace hardcoded `gpu_khz[]` / `gmu_khz[]` with FDT `qcom,gpu-pwrlevels` parsing via
   `nami_fdt`, logging the discovered table and verifying an exact match to `{0, 275, 400, 500, 625}` MHz on Pixel 5.
3. **Dynamic GPU pool, trail & framebuffer.** Replace hardcoded `gpool_ranges`, `GPU_TRAIL_PA` and `A6_FB_PA` with FDT
   `/memory` - `/reserved-memory` subtraction and `boot_args.Video`. Verify pool size, `kregistry` exclusion, and
   zero SMMU faults.
4. **Verify & benchmark.** Run slumber/wake cycles, dual-ring preemption, UBWC-off `pa27 shot --panel`, `layer-audit.py`,
   and a short scroll benchmark (`transition-bench.py` / `realuse-bench.py`) to confirm zero regression.

## Done when

- **Host:** zero `#if A6_GPU_ID` conditionals remain; `layer-audit.py --check` and `xnu-diff-audit.py --check` pass.
- **verified (driver):** Pixel 5 logs detected `chip_id 0x06020000`, FDT OPP levels matching baseline, dynamic GPU pool
  ranges excluding `kregistry` and reserved regions, clean GMU slumber/wake and dual-ring preemption.
- **verified (userland):** SpringBoard, Control Center, Maps and Safari render cleanly; UBWC-off `pa27 shot --panel`
  matches baseline with zero visual corruption; no panic or new CRASH lines in 5 minutes.
- **Performance:** no measurable regression in GPU frame time or scroll hitches.

## Stop and report if

- Pixel 5's FDT `qcom,gpu-pwrlevels` frequencies or ordering differ from the `{275, 400, 500, 625}` MHz table currently
  used with `a650_gmu.bin`: report the exact FDT values before changing GMU votes.
- FDT `/memory` minus `/reserved-memory` exposes a region owned by TrustZone/hypervisor that causes an SError when
  touched by `sweet_gpool`: cross-check against `tools/soc-args.py` and keep an explicit exclusion check.
- `GPU-51` or `GPU-54` is actively modifying `sweet_gpu.c` / `sweet_a6xx.c`: coordinate or wait for its merge first.

## Result log
- 2026-12-27 03:59 SYS-16/antigravity [r27-sys12-s5 (340F44EF)]: Read learnings: kernel L7-L9, perf L2/L5/L6/L18/L19/L27/L49/L55-L57/L65-L67, display L4/L5/L11/L21, hmetal L5/L25/L30/L58/L68-L70/L72/L83/L85/L92, power L1, tooling L32, ios16/boot L4, ios16/gpu L3/L7/L24/L34/L38. Steps 1-3 implemented & host-verified on task/SYS-16 (db76ef08): removed all #if A6_GPU_ID, added runtime a6xx_chip_desc catalog (nami_a6xx_catalog.h: A620 silicon-verified + A618/A619/A640/A650 slots) keyed by FDT qcom,chipid/compatible/ADT with /chosen/nami-board firmware overrides; FDT OPP discovery (qcom,gpu-pwrlevels-bins + operating-points-v2 verified 275@64 400@128 500@192 625@256 exact match on Pixel 5 PVT DTB); dynamic gpool ranges from FDT /memory minus /reserved-memory/XNU/kregistry+ZAP/FB/board carve-outs, dropped hardcoded GPU_TRAIL_PA (gated behind sweetgputrail), FB alias from boot_args.Video via nami_board_boot_video/dram. Built task_SYS-16-db76ef08c6 (0 warnings, layer-audit 0 new across call/hw/kpi, xnu-diff-audit pass). Next: check phone state and RAM-boot r27-sys16-1 for driver/userland/visual/bench verification.
- 2026-12-27 04:09 SYS-16/antigravity [r27-sys16-1 (9F250747)]: merged: task/SYS-16 (3666c407, merge 6def2bc9). Host-verified: zero #if A6_GPU_ID conditionals remain; PVT DTB host test passed (chip_id=0x06020000, OPPs 275@64 400@128 500@192 625@256); layer-audit.py --check (0 new across call/hw/kpi) and xnu-diff-audit.py --check pass. Verified (driver + userland) on RAM-booted r27-sys16-1 (UUID 9F250747, 415 s uptime, 0 panics, 0 CRASH, 0 SMMU faults, 0 GPU hangs): nami.gpu.chip_info reports Adreno 620 0x06020000 (fdt:qcom,chipid, hfi=v2, gmem=512KB, opp fdt:pwrlevels=275@64,400@128,500@192,625@256, gmu catalog=200@48, fb=0xa0000000+0x1400000/0xa00000 from boot_args.Video); nami.gpu.pool_ranges reports 3 FDT ranges totaling 936 MB (0xc4000000+64M 0xc8400000+380M 0xe1400000+492M, 6842 allocs, peak 855 MB, 0 refusals); GMU slumber/wake 4/4 (errs=0, last_wake_ms=28 ms); dual-ring preemption mode=3 ready=1 (sw_irqs=1777, avg=265 us); UBWC-off pa27 shot --panel verified clean on SpringBoard, Control Center, Safari, plus Maps verified clean (nami.display.ubwc_disp restored to 1); transition-bench --rounds 1 median-p50 11.2 ms (key->display 102 ms, key->GPU 0 ms). Left r27-sys16-1 RAM-booted on phone (undo: pa27 to-fastboot && pa27 boot r27-sys12-s5), lease released.
