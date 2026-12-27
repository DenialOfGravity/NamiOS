# SYS-23: Versioned nami_*_ops and nami_kpi ABI for drop-in kexts

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-23` (worktree `~/wt27/SYS-23`) |
| Priority | tier 4 of 4 |
| Value / complexity | 3/5 (makes the kernel-to-driver ops and KPI contract self-checking so future separately-compiled drop-in kexts fail closed on ABI mismatch instead of silently corrupting memory) / 2/5 |
| Phone use | light (one RAM boot verifying every driver registers cleanly with valid ABI version/size; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-12`, `SYS-18`, `SYS-19`, `SYS-20`, `SYS-22`, `SYS-25`, `SYS-26`, `SYS-27` (run *after* ops interfaces settle so we version them once) |
| Related | `SYS-12`, `SYS-18`, `SYS-19`, `SYS-20`, `SYS-22`, `SYS-25`, `SYS-26`, `SYS-27` |
| Learnings | `kernel`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-23` in `xnu/src/bsd/dev/nami/core/nami_*.{h,c}`, registrants in `qcom/`/`periph/`/`iokit/.../qcom/`, and new `tools/check-nami-abi.py` (AGENTS.md "NamiOS names and architecture") |

## Problem

Today all `core/nami_*.h` driver registration interfaces (`nami_audio`, `nami_baseband`, `nami_battery`, `nami_blkdev`,
`nami_cpufreq`, `nami_display`, `nami_fdt`, `nami_fw`, `nami_gpu`, `nami_haptic`, `nami_nfc`, `nami_pmic`, `nami_pmu`,
`nami_poke`, `nami_sensors`, `nami_sleep`, `nami_touchid`) and `core/nami_kpi.{h,c}` are compiled in the same tree as
the drivers. If we later ship separately-compiled drop-in kexts (loaded from an EFI-like folder or bundled at image-pack
time), a mismatched ops struct size or version between a base kernel and a precompiled kext would silently read garbage
function pointers and panic.

## Goal

1. Define a tiny shared ABI header macro in `xnu/src/bsd/dev/nami/core/nami_abi.h`:
   - `NAMI_ABI_HEADER`: `uint32_t abi_version; uint32_t struct_size;` placed as the first two fields of every
     `nami_*_ops` registration struct, plus `NAMI_KPI_ABI_VERSION` + `nami_kpi_abi_version()` in `core/nami_kpi.{h,c}`.
   - Registration functions (`nami_*_register_ops(...)`) validate `ops != NULL`, `ops->abi_version == EXPECTED`, and
     `ops->struct_size == sizeof(*ops)`, logging a clear diagnostic line and returning `EINVAL` / failing closed on
     mismatch instead of registering a corrupt table.
2. Add a fast host script `tools/check-nami-abi.py` (and wire it into `tools/hooks/agent-check.py` only if approved;
   standalone first) that verifies every `core/nami_*.h` ops struct includes `NAMI_ABI_HEADER` and every `*_register*`
   implementation validates it.
3. Update all in-tree `qcom/`, `periph/`, and `iokit/Kernel/arm/nami/qcom/` registrants to initialize `NAMI_ABI_HEADER`
   via a clean helper macro (`NAMI_OPS_INIT(ver, type)`).

## Steps

1. **Add `core/nami_abi.h` & `nami_kpi_abi_version()`.** Keep the macro tiny, C and C++ compatible (`extern "C"` safe).
2. **Version all `core/nami_*.h` ops structs & registrants.** Add `NAMI_ABI_HEADER` and validation checks across all
   `core/nami_*.{h,c}` interfaces and update all callers in `qcom/`, `periph/`, and `iokit/Kernel/arm/nami/qcom/`.
3. **Add `tools/check-nami-abi.py` + negative test.** Verify a mismatched `abi_version` or `struct_size` is cleanly
   rejected; confirm `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`, and `NAMI_NO_DRIVERS=1`
   link all pass.
4. **Pixel 5 RAM-boot verification.** Pack with a post-`SYS-13` base (`NAMIFDT` preserved), RAM-boot on Pixel 5, confirm
   zero ABI registration rejections in `klog`, all subsystems up (display/touch/Wi-Fi/BT/cellular/audio/haptics/battery),
   and 0 panics / 0 CRASH in 5 min.

## Done when

- **Host:** `tools/check-nami-abi.py` passes with 100% coverage of `core/nami_*.h` ops structs; `layer-audit.py --check`
  (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`, and `NAMI_NO_DRIVERS=1` link pass.
- **verified (driver + userland):** Pixel 5 boots cleanly with 0 ABI rejections, all subsystems working, 0 panics / 0 CRASH.

## Stop and report if

- Any hot-path ops lookup (`nami_gpu`, `nami_display`) regresses latency: keep ABI checks strictly inside the one-time
  `*_register*()` call, never on the per-frame or per-interrupt hot path!

## Result log
- 2026-12-27 14:20 SYS-23/antigravity [r27-sys28-1 (A8628D51)]: Started SYS-23 in ~/wt27/SYS-23; read learnings kernel L10-L18 and build L1-L13 (notably build L9/L12/L13 and kernel L14/L17); auditing all core/nami_*.h ops structs and registrants.
- 2026-12-27 14:30 SYS-23/antigravity [r27-sys28-1 (A8628D51)]: Host Steps 1-3 complete (560343e0): core/nami_abi.h + nami_kpi_abi_version(), 31/31 ops/registration structs & 32 registrants versioned, check-nami-abi.py + test_nami_abi.py + all existing host tests pass, NAMI_NO_DRIVERS=1 + full XNU build ok (builds/xnu/task_SYS-23-560343e0d8), layer-audit call:0 kpi:0; packing r27-sys23-1 on base r27-sys28-1 and RAM-booting.
- 2026-12-27 14:36 SYS-23/antigravity [r27-sys23-1 (7DC08685)]: merged: task/SYS-23 (153cead3, impl 560343e0) — versioned 31/31 nami_*_ops & registration structs + nami_kpi_abi_version(); verified (driver + userland) on Pixel 5 RAM-boot r27-sys23-1 (7DC08685, base r27-sys28-1, 312s uptime, 0 ABI rejections, 0 panics, 0 CRASH, all subsystems & iOS daemons up; left RAM-running on phone, undo via pa27 to-fastboot && pa27 boot r27-sys28-1, boot slot untouched); host check-nami-abi.py + test_nami_abi.py + all core host tests + NAMI_NO_DRIVERS=1 + layer-audit (call:0, kpi:0) + xnu-diff-audit pass.
