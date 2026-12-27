# SYS-18: Declarative iOS persona/ADT overrides and dynamic GPU/Metal capability reporting

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-18` (worktree `~/wt27/SYS-18`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (makes what we present to iOS userland — ADT hardware persona, panel/button/feature flags, and Metal GPU limits/capabilities — data-driven across Android phones and GPUs instead of hardcoded to Pixel 5 / Adreno 620) / 3/5 |
| Phone use | medium (one RAM boot for ADT parity + one `NamiMetal.bundle` deploy/test; boot slot untouched) |
| Owner needed | no (optional visual sanity check of Home/Settings/Maps/Control Center if desired) |
| Depends on | `SYS-11`, `SYS-13`, `SYS-16` (all done); coordinate `tools/mkadt.py` / `devices/redfin/device.toml` after `SYS-15` and `SYS-17` merge |
| Related | `SYS-11`, `SYS-13`, `SYS-15`, `SYS-16`, `SYS-17`, `GPU-44`, `DSP-21` |
| Learnings | `kernel`, `display`, `metal`, `gpu`, `build` |
| Visual check | yes (verify UI layout, bezel button animations, and Metal rendering match Pixel 5 baseline; use `pa27 shot --panel` with UBWC scanout off for display/GPU checks, then turn UBWC back on) |
| Kernel changes | commits on `task/SYS-18` in `tools/mkadt.py`, `devices/*/device.toml`, `xnu/src/iokit/Kernel/arm/nami/qcom/SweetAccelerator.cpp`, `metal/plugin/HMPluginDevice.m` (AGENTS.md "NamiOS names and architecture") |

## Problem

Even after `SYS-11`..`SYS-17` make the kernel drivers generic across Qualcomm phones, **what we tell iOS userland about the device** still has two sets of Pixel 5 / Adreno 620 hardcodings:

1. **Apple Device Tree (ADT) identity & hardware-shape presentation (`tools/mkadt.py`, `installer/`):**
   - `devices/redfin/device.toml` already declares `[ios]` (`product_main = "iPhone12,3"`, `device_class_main = "d421ap"`, `product_touchid = "iPhone14,6"`, `device_class_touchid = "d49ap"`), yet `tools/mkadt.py` hardcodes `D421AP` / `iPhone12,3` / `D421`, Pixel 5's `500`-nit backlight cap, Pixel 5's button coordinates (`--pixel5-buttons`), and manual CLI flags (`--camera`, `--flash`, `--backlight`, `--gamut`, `--mesa`) instead of deriving them from `device.toml` (and optionally the phone's Linux DTB).
   - Hardcoded `D421AP` constants also remain in `NamiPlatformExpert` (`SweetPlatformExpert.cpp` `0x06`) and `SweetFramebuffer.cpp` (500-nit backlight scaling).
2. **Metal / GPU capability reporting (`SweetAccelerator.cpp`, `metal/plugin/HMPluginDevice.m`):**
   - `iOS` userland does *not* decide Metal capabilities from the iPhone model — it queries `NamiMetalDevice` loaded via `IOAcceleratorES`'s `MetalPluginName = "NamiMetal"`.
   - Right now `NamiMetalDevice` (`HMPluginDevice.m`) hardcodes Adreno 620 / A6xx constants (`featureProfile = 1`, `maxThreadsPerThreadgroup = 1024`, `maxThreadgroupMemoryLength = 32 KiB`, `minimumLinearTextureAlignmentForPixelFormat = 64`, `supportsSampleCount: 1|2|4`, `maxBufferLength = 256 MiB`, and `"Adreno ..."` naming) rather than reading hardware capabilities from `IOAcceleratorES` and intersecting them with what `NamiMetal` + our AIR compiler actually implement.

## Goal

Make both the **ADT hardware presentation** and **Metal GPU capability reporting** declarative and portable across phones and GPUs without changing Pixel 5 behaviour:

1. **Curated iOS persona + declarative ADT hardware overrides:**
   - Support a small curated table of verified iOS persona profiles (starting with the `24C69` `iPhone12,3` / `D421AP` main + optional `iPhone14,6` / `D49AP` Touch ID cache profile) selected from `device.toml` `[ios]` (with optional auto-recommendation in `tools/soc-args.py --emit-toml` from a device's DTB features such as Touch ID sensor presence, panel refresh rate, and button layout).
   - Drive ADT hardware-shape overrides (`/product`, `/buttons` layout & `opposed-power-vol-buttons`, `/backlight` max nits, `/arm-io/isp` camera presence, `/product/camera` flash, `/product/haptics`, `/arm-io/mesa` Touch ID, `artwork-display-gamut`, `baseband-chipset`) declaratively from `device.toml` (`[ios]`, `[display]`, `[buttons]`, `[features]`) so porting a new phone requires zero `mkadt.py` code edits.
2. **Dynamic GPU -> Metal capability handshake:**
   - Have `NamiAccelerator` (`SweetAccelerator.cpp`, backed by `SYS-16`'s runtime `a6xx_chip_desc` catalog or any future GPU driver via `core/nami_gpu.h`) publish a clean IORegistry GPU capability dictionary on `IOAcceleratorES` (e.g., `NamiGPUCaps`: `chip-id`, `gpu-name`, `max-threads-per-threadgroup`, `max-threadgroup-memory`, `min-linear-texture-alignment`, `sample-count-mask`, `max-buffer-length`, `hw-feature-flags` for UBWC / XR10 / ASTC / non-uniform TG / 3D caps).
   - Have `NamiMetalDevice` (`HMPluginDevice.m`) read `NamiGPUCaps` from its `_acceleratorService` at init and compute `effective_caps = kernel_hw_caps & metal_driver_caps`, falling back cleanly to conservative safe defaults if a property is absent.
   - Keep the feature-profile ceiling (`featureProfile`, `supportsFamily:`) gated by what `NamiMetal` and the AIR->NIR->IR3 compiler actually implement — never blindly claim a higher `MTLGPUFamily` purely because silicon is faster.

**Honest scope boundary (not in this task):**
- Do *not* attempt to support arbitrary untested IPSW models dynamically: MobileGestalt tables, SpringBoard expectations, and `sweet_abp.c` dyld-cache hooks are tied to the installed IPSW, so persona selection stays within a curated, tested profile catalog.
- Do *not* raise `featureProfile` above `1` or enable unimplemented Apple GPU family features on Pixel 5 — Pixel 5's effective reported Metal capabilities must remain identical to baseline.
- Do *not* modify stock iOS userland plists/caches/binaries (keep everything in ADT, kernel IORegistry, and `NamiMetal.bundle`).

## Design

### Part A — Declarative iOS persona & ADT overrides (`device.toml`, `tools/mkadt.py`, `tools/soc-args.py`)
- Extend `devices/redfin/device.toml` with explicit, self-documenting sections (preserving byte-exact Pixel 5 ADT output):
  - `[ios]`: `profile` (or `product_main` / `device_class_main` / `target_type` / `baseband_chipset`), `product_touchid`, `device_class_touchid`.
  - `[display]`: add `max_nits = 500`, `gamut = "P3"`.
  - `[buttons]`: `home_button_type = 2`, `opposed_power_vol = false`, screen physical/coordinate mapping (`power`, `volup`, `voldown`) replacing the Pixel-5-only `--pixel5-buttons` defaults.
  - `[features]`: `camera_rear`, `camera_front`, `flash`, `haptics`, `touchid` (`mesa_type`), `backlight_node`.
- Update `tools/mkadt.py` to read `[ios]`, `[display]`, `[buttons]`, `[features]` from the selected `device.toml` while keeping existing CLI flags (`--camera`, `--flash`, `--mesa`, `--gamut`, `--pixel5-buttons`, etc.) as explicit overrides for backwards compatibility.
- Add a small curated profile validator in `tools/mkadt.py` (and `tools/soc-args.py --emit-toml` hint generator) that recommends a matching `[ios]` profile + `[features]` from a Linux DTB (`fpc,fpc1020` -> Touch ID, `qcom,qpnp-flash-led-v2` -> flash, `ti,drv2624` -> haptics, panel refresh/size -> display).
- Add a host regression test verifying that generating Pixel 5's ADT from `devices/redfin/device.toml` matches the previous ADT's `/product`, `/buttons`, `/backlight`, `/arm-io/mesa`, `/arm-io/isp`, and root identity properties byte-for-byte.

### Part B — Dynamic GPU -> Metal capability handshake (`core/nami_gpu.h`, `SweetAccelerator.cpp`, `HMPluginDevice.m`)
- Define a small, vendor-neutral `struct nami_gpu_caps` in `xnu/src/bsd/dev/nami/core/nami_gpu.h` populated by the active GPU driver (`qcom/sweet_a6xx.c` from `SYS-16`'s `a6xx_chip_desc` — keeping one-way layer calls intact!).
- Publish `NamiGPUCaps` properties on `IOAcceleratorES` in `SweetAccelerator.cpp` (`NamiAccelerator::start()`), and expose a compact read-only summary sysctl `nami.gpu.caps` for easy diagnostics.
- Update `NamiMetalDevice` (`metal/plugin/HMPluginDevice.m`) to query `NamiGPUCaps` from `_acceleratorService` during init, intersect every hardware capability bit and limit (`maxThreadsPerThreadgroup`, `maxThreadgroupMemoryLength`, `maxBufferLength`, `minimumLinearTextureAlignment`, `sampleCountMask`, `supportsNonUniformThreadgroupSize`, `supportsExtendedXR`, 3D caps) with `NamiMetal`'s own compiled-in driver capability ceiling (`kNamiMetalDriverCaps`), and log a single `HM_ONCE` line showing `hw_caps & drv_caps -> effective` (plus `name` derived from the published GPU model).
- Keep all existing `HM_*` / `HAKIOS_METAL_*` env overrides working on top of the intersected caps for A/B testing.

## Steps

1. **ADT schema & `mkadt.py` refactor (host).** Add `[buttons]`, `[features]`, `display.max_nits`/`gamut`, and `[ios]` persona fields to `devices/redfin/device.toml`; wire `tools/mkadt.py` and `tools/soc-args.py --emit-toml`; add a host test proving byte-exact parity for Pixel 5's ADT and testing a synthetic non-Pixel-5 config (e.g. opposed buttons, no Touch ID, sRGB, 60 Hz, 400 nits).
2. **Kernel GPU capability publication (`core/nami_gpu.{h,c}`, `qcom/sweet_a6xx.c`, `SweetAccelerator.cpp`).** Populate `struct nami_gpu_caps` from `a6xx_chip_desc`, publish `NamiGPUCaps` on `IOAcceleratorES` and `nami.gpu.caps` sysctl; confirm `layer-audit.py --check` stays `call: 0, kpi: 0` and `NAMI_NO_DRIVERS=1` still links cleanly.
3. **`NamiMetalDevice` dynamic cap intersection (`metal/plugin/HMPluginDevice.m`).** Read `NamiGPUCaps` from `_acceleratorService`, intersect with `NamiMetal`'s driver ceiling, preserve all `HM_*` overrides, and add a host/unit check verifying safe fallback when `NamiGPUCaps` is absent or advertises lower/higher limits.
4. **Pixel 5 verification.** RAM-boot the updated image (packed with a post-`SYS-13` base so `NAMIFDT` stays intact), deploy the updated `NamiMetal.bundle` via `pa27`, verify `nami.gpu.caps`, `ioreg` `NamiGPUCaps`, `NamiMetalDevice` startup log (`effective` caps match Pixel 5 baseline), Control Center / Camera / Touch ID / button bezel animations, UBWC-off `pa27 shot --panel` check (then turn UBWC back on), and zero panics/CRASH in 5 min.
5. **Audit.** Run `layer-audit.py --check`, `xnu-diff-audit.py --check`, and `tools/hooks/agent-check.py --all`.

## Done when

- **Host:** `mkadt.py` parity test, `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`, and `NamiMetal` build/tests pass; `mkadt.py` reads iOS persona and hardware-shape presentation from `device.toml` instead of hardcoded `D421AP`/Pixel 5 defaults.
- **verified (driver):** `IOAcceleratorES` publishes `NamiGPUCaps` and `nami.gpu.caps` populated from `a6xx_chip_desc` (and `NAMI_NO_DRIVERS=1` still links cleanly); Pixel 5 ADT generated from `device.toml` boots with zero panics or new CRASH lines.
- **verified (userland):** `NamiMetalDevice` logs its intersected `hw_caps & drv_caps` matching Pixel 5 baseline; SpringBoard, Maps, Control Center (flashlight), Camera, Touch ID, and physical button bezel animations all work identically; UBWC-off `pa27 shot --panel` clean.

## Stop and report if

- `SYS-15` or `SYS-17` is still actively editing `devices/redfin/device.toml` or `tools/mkadt.py`: wait for them to merge before starting Step 1 to avoid merge conflicts.
- Any MobileGestalt key changes unexpectedly on Pixel 5 (e.g. flashlight disappears, Touch ID stops matching, or SpringBoard falls back to Home-button layout): diff the generated ADT against baseline immediately before continuing.
- `NamiMetalDevice` reports a different `featureProfile`, `supportsFamily:`, or limit on Pixel 5 than baseline: fix before deploying or merging.

## Result log
- 2026-12-27 11:37 SYS-18/antigravity [r27-sys15-final (59092565)]: Part B (Steps 2-3) implemented, compiled, and host-audited on task/SYS-18 (commits 25c3121f..20cf1373; read learnings: kernel L1-L16, gpu L1-L2, display L1-L40, build L1-L12, ios16/metal L1-L5; host-only, Pixel 5 untouched, zero SYS-17 files edited). Step 2: vendor-neutral struct nami_gpu_caps + observer registry + read-only nami.gpu.caps sysctl in core/nami_gpu.{h,c}, populated from a6xx_chip_desc in qcom/sweet_a6xx.c, published as NamiGPUCaps on IOAcceleratorES in SweetAccelerator.cpp. Step 3: NamiMetalDevice (metal/plugin/hm_gpu_caps.h + HMPluginDevice.m + HMPluginEncoders.m) reads NamiGPUCaps and intersects effective = hw & drv ceiling (featureProfile locked at 1, Pixel 5 baseline identical, all HM_* overrides preserved) with host unit test metal/tests/hm_caps_test.c. Checks: builds/xnu/task_SYS-18-bceb0e152b ok (full 16s + NAMI_NO_DRIVERS=1 19s, ISA ok), layer-audit --check call:0 kpi:0 hw:5(0 new), xnu-diff-audit --check PASS, agent-check --all 17/17 pass, builds/hmetal-mesa/task_SYS-18-20cf13731c ok (502+22+252 tests + hm_env_test + hm_caps_test 0 failures). Next: waiting for SYS-17 to merge to main before merging main into task/SYS-18, implementing Step 1 (device.toml/mkadt.py/soc-args.py), and running Step 4 Pixel 5 verification.
- 2026-12-27 12:01 SYS-18/antigravity [r27-sys18-1 (904585AB)]: merged: task/SYS-18 (1bc30acc, commits 25c3121f..cd9364f8). Part A: declarative [ios] curated persona validator, [display] max_nits/gamut, [buttons], and [features] in devices/redfin/device.toml + tools/mkadt.py + tools/soc-args.py --emit-toml hints + SweetPlatformExpert BORD + SweetFramebuffer /backlight/max-nit-value; byte-exact Pixel 5 ADT parity + synthetic non-Pixel-5 host test (tools/tests/test_sys18_persona_adt.py, 4/4 pass). Part B: vendor-neutral struct nami_gpu_caps + observer registry + nami.gpu.caps sysctl in core/nami_gpu.{h,c}, populated from a6xx_chip_desc in qcom/sweet_a6xx.c, published as NamiGPUCaps on IOAcceleratorES in SweetAccelerator.cpp, and intersected with driver ceiling in NamiMetalDevice (hm_gpu_caps.h + HMPluginDevice.m + hm_caps_test.c, featureProfile locked at 1). Verified (driver + userland) on Pixel 5 RAM-boot r27-sys18-1 (UUID 904585AB, base r27-sys17-1, 371.7s uptime, panic 0, CRASH 0) + NamiMetal.bundle (builds/hmetal-mesa/task_SYS-18-20cf13731c): nami.gpu.caps + ioreg NamiGPUCaps + NamiMetalDevice effective caps match Pixel 5 baseline in backboardd/SpringBoard/MercuryPosterExtension/Maps; Volume HUD, Control Center flashlight, Camera icon, Touch ID (biometrickitd, nami.input.mesa=3), and UBWC-off pa27 shot --panel (sys18-panel-1227-115939.png) all clean; nami.display.ubwc_disp restored to 1; r27-sys18-1 + verified NamiMetal.bundle left on phone (undo bundle via state revert or .st-prev; boot slot untouched); lease released. Audits: layer-audit --check call:0 kpi:0 hw:5(0 new), xnu-diff-audit --check PASS, NAMI_NO_DRIVERS=1 ok (6.25 MB gz), agent-check --all 18/18 pass, pa27 merge-check SYS-18 ok.
