# SYS-55: Base-kernel multi-SoC completion (generic tb24 timebase, fuel-gauge ABI, surface modifier callbacks, board/ADT/shim cleanup)

| | |
|---|---|
| State | done |
| Owner | SYS-55/gemini-4-neon |
| Branch | `task/SYS-55` |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (closes the last four real base-kernel/generic-layer portability gaps blocking non-Qualcomm SoCs — Tensor, Exynos, MediaTek — from running on an unmodified NamiOS base kernel) / 3/5 |
| Phone use | light (host unit tests, QEMU `virt` boot tests with non-19.2 MHz / no-Qcom configs, full audits, plus 1 Pixel 5 `pa27 cycle` RAM-boot confirming battery/display/UBWC/clock/UI parity) |
| Owner needed | no |
| Depends on | nothing (`SYS-50`–`SYS-53` and `INS-04` merged on `main`) |
| Related | SYS-43, SYS-44, SYS-45, SYS-50, SYS-51, SYS-52, SYS-53, KRN-22, INS-04 |
| Learnings | `kernel`, `boot`, `build`, `display`, `power`, `tooling` |
| Visual check | yes (1 UBWC-on/off `pa27 shot` sanity check on Pixel 5 after the `NamiSurface` modifier callback refactor) |
| Kernel changes | `xnu/src/pexpert/arm/pe_identify_machine.c`, `xnu/src/osfmk/arm64/{machine_routines.c,locore.s}`, `xnu/src/osfmk/platform/nami/{nami_emulate.c,nami_power.c}`, `xnu/src/bsd/dev/nami/core/{nami_battery.{h,c},nami_display.{h,c},nami_blkdev.{h,c},nami_kpi.{h,c}}`, `xnu/src/iokit/Kernel/arm/nami/{NamiBattery.cpp,NamiSurface.{h,cpp},NamiPlatformExpert.cpp,NamiConfigTables.inc}`, `xnu/src/bsd/dev/nami/periph/` (Qualcomm QG fuel-gauge backend in `NamiPMICQcom`), `xnu/src/iokit/Kernel/arm/nami/qcom/NamiFramebuffer.cpp`, `tools/mkadt.py`, `phone/ios27-shims/sweet_poster_shim.c`, `kexts/periph/pmic/NamiPMICQcom/kext.toml`, `devices/*/kexts.toml`, `tools/nami-core.exports` |

## Problem

After `SYS-50`–`SYS-53` and `INS-04`, NamiOS's base kernel and installer are nearly vendor-neutral, with four real portability gaps still left in the base kernel and generic glue:

1. **Timebase virtualization (`tb24`) is hardcoded to Qualcomm's 19.2 MHz QTimer (`× 5/4`).**
   - `xnu/src/pexpert/arm/pe_identify_machine.c` only activates `sweet_tb24` when `timebase_frequency_hz == 19200000`.
   - `xnu/src/osfmk/arm64/machine_routines.c` (`sweet_tb_up()` and decrementer scaling) and `xnu/src/osfmk/arm64/locore.s` (`Lsweet_fast_time_ok`) hardcode `hw + (hw >> 2)` (`× 5/4`) and `× 4/5`.
   - MediaTek (`13 MHz`), Exynos (`26 MHz`), Tensor (`24.576 MHz`), and QEMU (`62.5 MHz`) cannot virtualize to iOS 27's assumed 24 MHz timebase.
2. **Qualcomm fuel-gauge register code still lives in the base kernel (`NamiBattery.cpp`).**
   - `xnu/src/iokit/Kernel/arm/nami/NamiBattery.cpp` is compiled into the base kernel (`optional iokitcpp`), yet directly discovers `qcom,qpnp-qg` / `qcom,qpnp-smb5` from FDT and reads/writes Qualcomm PMIC QG & SDAM registers via `nami_pmic_read/write`.
   - Non-Qualcomm boards with I2C/SPMI fuel gauges (MAX17201 on Tensor, S2MU106 on Exynos, MT635x on MediaTek) cannot plug in cleanly without a vendor-neutral fuel-gauge ops interface.
3. **Compressed scanout modifier math is hardcoded to Qualcomm UBWC in generic `NamiSurface` / `nami_display`.**
   - `xnu/src/iokit/Kernel/arm/nami/NamiSurface.{h,cpp}` and `xnu/src/bsd/dev/nami/core/nami_display.c` hardcode Qualcomm UBWC block/meta layout math (`sweet_ubwc_layout`, `SWEET_UBWC_VERSION`, `SWEET_UBWC_HBB`) and `sweet_ubwc_disp` directly in generic code, even though `nami_display_caps` already models `NAMI_DISP_MOD_{LINEAR,QCOM_UBWC,ARM_AFBC,ARM_AFRC,AMD_DCC,NV_BLOCK}`.
4. **Residual Pixel 5 / Qualcomm defaults in generic base, ADT builder, A/B slot backend, and userland shim:**
   - `xnu/src/iokit/Kernel/arm/nami/NamiPlatformExpert.cpp`: fallback `19200000ULL`, `"F2L0000SWEET"` serial/MLB, and `D421AP` defaults should read from `/chosen/nami-board` / ADT cleanly with generic fallbacks.
   - `tools/mkadt.py`: still synthesizes `qcom,kryo470`, Pixel 5's `1.8 / 2.2 / 2.4 GHz` CPU `clock-frequency`, and `flame,wcn3990` when a device pack omits those fields.
   - `phone/ios27-shims/sweet_poster_shim.c`: checks specifically for `/System/Library/Extensions/NamiMetal.bundle/NamiMetal` (or `ArcturusEngine.bundle`) instead of checking the active `MetalPluginName` published on `IOAcceleratorES`.
   - `xnu/src/bsd/dev/nami/core/nami_blkdev.c`: `ab_backend` supports `qcom_gpt` and fail-closed `none`; adding standard AOSP `misc` BCB (`android_misc`) lets Tensor/Pixel 6+, MediaTek, and other non-Qcom A/B devices mark boot slots cleanly too.

## Scope & Design

### Part 1: Generic ARM64 timebase scaling (`tb24`) for arbitrary `CNTFRQ`
- Keep `NAMI_KPI_ABI_VERSION = 1u` intact (no breaking ABI bump in this task).
- In `pe_identify_machine.c`:
  - If `timebase_frequency_hz == 24000000` (or `0`): `sweet_tb24 = 0` (native 24 MHz, no EL0 trap, zero overhead).
  - If `timebase_frequency_hz != 24000000` and boot-arg `tb24` / `sweettb24` is not `0`: virtualize at `24000000 Hz`.
    - `sweet_tb24 = 1` for `19200000 Hz` (keeps the exact existing `hw + (hw >> 2)` / `4/5` fast path on Snapdragon with zero performance regression).
    - `sweet_tb24 = 2` for any other `hw_hz` (`13 MHz`, `24.576 MHz`, `26 MHz`, `62.5 MHz`, etc.): precompute exact fixed-point `(up_mult, up_shift)` for `floor(hw * 24000000 / hw_hz)` and `(dn_mult, dn_shift)` for decrementer scaling `ceil(abs * hw_hz / 24000000)` (avoiding overflow for >100 years of uptime and guaranteeing monotonicity).
- Update `osfmk/arm64/machine_routines.c` (`sweet_tb_up()`, decrementer conversion), `osfmk/arm64/locore.s` (`Lsweet_fast_time_ok` handles `sweet_tb24 == 1` fast path and `sweet_tb24 == 2` using the exact same `mul`/`umulh` + shift math so EL0 fast traps match `sweet_tb_up()` bit-for-bit), and verify `nami_emulate.c` (`sweet_tb24_mrs`) and `nami_power.c` (`sweet_compute_ratio`) work seamlessly for `sweet_tb24 == 1` and `2`.
- Keep stock Apple-file edits small (follow `xnu-diff-audit.py` budgets; put scaling parameter setup helper in `osfmk/platform/nami/` if needed).
- Add a host unit test verifying exactness, monotonicity, round-trip decrementer accuracy, and multi-decade no-overflow across `13 MHz`, `19.2 MHz`, `24 MHz`, `24.576 MHz`, `26 MHz`, `38.4 MHz`, `62.5 MHz`, and `100 MHz`.

### Part 2: Vendor-neutral fuel-gauge ABI (`nami_fuelgauge_ops`) — remove Qcom QG from base kernel
- Define a versioned `struct nami_fuelgauge_ops` (with `NAMI_ABI_HEADER`, `NAMI_FUELGAUGE_OPS_ABI_VERSION = 1u`, checked by `tools/check-nami-abi.py`) in `core/nami_battery.h` + `core/nami_battery.c` (and export registration symbol in `tools/nami-core.exports` + `core/nami_kpi.h` if needed).
- Move the Qualcomm `qcom,qpnp-qg` / `qcom,qpnp-smb5` FDT discovery, SPMI reads, QG running-sum/FIFO sampling, and SDAM persistence out of `iokit/Kernel/arm/nami/NamiBattery.cpp` into a new peripheral source (e.g. `bsd/dev/nami/periph/nami_qcom_qg.c`) packaged inside `NamiPMICQcom.kext` (updating `xnu/src/bsd/conf/files*`, `kexts/periph/pmic/NamiPMICQcom/kext.toml`, and `devices/*/kexts.toml` in lockstep).
- Keep `NamiBattery.cpp`, `NamiBatteryModel.h`, and `NamiBatteryPack.cpp` in the base kernel with **zero** `qcom,*` or `nami_pmic_*` references — calling only `nami_fuelgauge_*()` and `nami_charger_*()`. When no fuel-gauge kext is loaded, `NamiBattery` cleanly reports the static/fallback battery state without panicking or logging spam.
- Preserve exact Pixel 5 (`redfin`) live battery behavior (SoC %, voltage, current, temperature, cycle count, SDAM persistence across reboots, `NamiBatteryPack` properties, and `battery_model_test.cpp`).

### Part 3: Generic surface-modifier layout callbacks in `NamiSurface` / `nami_display`
- Extend `nami_display` (`core/nami_display.{h,c}`) with a clean, versioned modifier-layout callback (e.g. on `nami_dpu_ops` or a dedicated `nami_surface_mod_ops` with `NAMI_ABI_HEADER`) that computes compressed surface plane/meta offsets, pitches, and total size for the active modifier (`NAMI_DISP_MOD_*`), plus optional capability metadata (`mod_version`, `highest_bank_bit` / opaque modifier params).
- Move Qualcomm UBWC layout arithmetic (`sweet_ubwc_layout`, UBWC tile/meta formulas) out of generic `NamiSurface.cpp` into the Qualcomm display/GPU kext (`QcomDisplayMDSS` / `NamiFramebuffer.cpp`), registering it when `NAMI_DISP_MOD_QCOM_UBWC` is advertised.
- Keep `NamiSurface` generic (`modMeta`, `modMetaPitch`, `modMetaSize`, `modData`, `modDataPitch`, `modReady`, `modLive`, or thin compatibility aliases where `NamiAccelerator` / `NamiFramebuffer` read them) so linear scanout works universally with zero modifiers and AFBC/AFRC/DCC can plug in identically.
- Preserve existing `sweetubwc` boot-arg and `nami.display.ubwc_disp` / `kern.sweet_ubwc_disp` behavior on `redfin` (zero regression in UBWC scanout or `NamiMetal` display surfaces).

### Part 4: Small base-kernel, ADT, A/B backend, and userland shim cleanups
- **`NamiPlatformExpert.cpp`**:
  - Panic-hold timer fallback: use `gPEClockFrequencyInfo.dec_clock_rate_hz` or `24000000ULL` instead of hardcoded `19200000ULL` when `cntfrq_el0 == 0`.
  - Serial/MLB and board-id defaults: read optional overrides from `/chosen/nami-board` (or ADT) with generic NamiOS fallbacks (retaining compatibility with existing `redfin` behavior).
- **`tools/mkadt.py`**:
  - Do not hardcode Pixel 5's `1.8 / 2.2 / 2.4 GHz` `clock-frequency`, `qcom,kryo470`, or `flame,wcn3990` for non-Qualcomm / declarative device packs; use generic ARMv8 / `nami,wlan` / board-config-driven values (leaving `redfin` output byte-for-byte / functionally identical).
- **`phone/ios27-shims/sweet_poster_shim.c`**:
  - In `metal_is_active()`, inspect `MetalPluginName` on the matched `IOAcceleratorES` service (via `IORegistryEntryCreateCFProperty`) and check `/System/Library/Extensions/<name>.bundle/<name>` before falling back to `NamiMetal.bundle` / `ArcturusEngine.bundle`, so third-party Metal bundles (`MaliMetal.bundle`, `ExynosMetal.bundle`) work automatically.
- **`core/nami_blkdev.{h,c}` (`android_misc` A/B backend)**:
  - Add `NAMI_AB_BACKEND_ANDROID_MISC` (`"android_misc"`) alongside `qcom_gpt` and fail-closed `none`, implementing standard AOSP `bootloader_control` (`misc` partition BCB at offset 2048, magic `0x42414342`, CRC32-verified read/inspect/mark-successful) behind the exact same `slot_mark` safety gates (never writing on RAM boot, verifying partition name `misc` and magic/CRC before write, read-back verification). Keep `redfin`/`bramble`/`barbet`/`sunfish`/`flame` on `qcom_gpt`.
  - Add thorough host unit tests for `android_misc` (inspect, mark successful, CRC mismatch rejection, magic mismatch rejection, RAM-boot refusal, fail-closed `none`).

## Verification

1. **Host-only checks (mandatory):**
   - New host unit tests: generic `tb24` scaling across 13/19.2/24/24.576/26/38.4/62.5/100 MHz; `android_misc` BCB inspect/mark/reject tests; `battery_model_test.cpp`; `mkadt.py` non-Qcom ADT test.
   - Existing suites: `python3 -m unittest discover -s tools/tests`, `pytest installer/tests/`.
   - All audits:
     - `python3 tools/layer-audit.py --check` (both monolithic XNU and `--kexts`, expecting `0` violations and `0` allow-list entries)
     - `python3 tools/check-nami-abi.py --check`
     - `python3 tools/build-device-kexts.py --all-devices --check-sync`
     - `python3 tools/build-device-kexts.py --device redfin` (including `-DNAMI_KPI_ABI_V1_COMPAT=0` check)
     - `python3 tools/xnu-diff-audit.py --check`
   - QEMU `virt` smoke test (`tools/qemu-smoke.py`) confirming generic non-Qcom boot (no fuel-gauge kext, no UBWC modifier callback, and non-24 MHz QEMU `CNTFRQ` 62.5 MHz scaling if applicable).
2. **Real-phone verification on Pixel 5 (`redfin`, RAM boot only via `pa27 cycle`):**
   - Full `NAMI_NO_DRIVERS=1` + 18/18 drop-in kexts RAM boot (`verified (userland)`).
   - Confirm:
     - `tb24=1` active at 24 MHz (`mach_absolute_time` + fast trap path working, no drift/stalls).
     - Live `NamiBattery` via `NamiPMICQcom.kext` (`nami_fuelgauge_ops`): real battery %, voltage, current, temp, charging state, `NamiBatteryPack` populated.
     - UBWC display scanout via `NamiSurface` modifier callback: `nami.display.ubwc_disp=1`, clean `pa27 shot` (UBWC-off and panel sanity check), 90 Hz UI smooth.
     - `ab_backend=qcom_gpt` unchanged and fail-closed on RAM boot.
     - `0` panics, `0` new klog errors, clean SpringBoard + apps.
   - Note: Do NOT flash `boot_a`, do NOT push to GitHub, do NOT modify iOS userland without explicit owner approval (for `sweet_poster_shim.c`, verify clean compilation/host build; do not deploy to phone rootfs unless needed/safe and clearly noted).

## Acceptance Criteria

- [ ] Generic `tb24` timebase scaling works for any non-24 MHz `CNTFRQ` (preserving exact `19.2 MHz` fast path) and passes host tests + QEMU smoke.
- [ ] `NamiBattery.cpp` has zero Qualcomm/SPMI references; QG fuel-gauge backend runs from `NamiPMICQcom.kext` via versioned `nami_fuelgauge_ops`, and Pixel 5 live battery reporting is verified.
- [ ] `NamiSurface.cpp` / `nami_display.c` have zero hardcoded UBWC layout arithmetic; UBWC layout callback lives in `QcomDisplayMDSS`, and Pixel 5 UBWC scanout is visually verified.
- [ ] `NamiPlatformExpert.cpp`, `tools/mkadt.py`, `sweet_poster_shim.c`, and `nami_blkdev.c` (`android_misc` BCB backend) cleanups landed and host-tested.
- [ ] All audits (`layer-audit`, `check-nami-abi`, `build-device-kexts --all-devices --check-sync`, `xnu-diff-audit`, `tools/tests`, `installer/tests`, `-DNAMI_KPI_ABI_V1_COMPAT=0`) pass with `0` allow-list entries.
- [ ] Pixel 5 RAM-boot reaches `verified (userland)` on `NAMI_NO_DRIVERS=1` + 18/18 kexts.

## Result log
- 2026-12-28 18:09 SYS-55/gemini-4-neon [r27-sys55-1 (2745FDFC)]: task/SYS-55 (7202181f) ready for coordinator review/merge (not merged). Implemented all 4 SYS-55 parts (generic tb24 mul/umulh+shift, nami_fuelgauge_ops in NamiPMICQcom.kext, nami_surface_mod_ops in QcomDisplayMDSS, PE/mkadt/poster-shim/android_misc BCB) + all 21 multi-SoC portability audit items (#1-#21). Host-only: tools/tests 136/136 OK (incl. 18 redfin kexts + standalone SDK with -DNAMI_KPI_ABI_V1_COMPAT=0), installer/tests 170/170 OK, layer-audit monolithic & --kexts 0 violations / 0 allow-list, check-nami-abi PASS (51/51 structs, 18 kexts 0 deprecated), build-device-kexts --all-devices --check-sync OK, xnu-diff-audit PASS, sweet_poster_shim cross-compile OK; QEMU virt EL1 (2.59s), EL2 cortex-a76 (3.18s), EL2 cpu=max hw_pac=1 (3.64s) all PASS with NAMI TB24 mode=2 62.5->24 MHz and 0 panics. Verified (userland) on Pixel 5 RAM boot r27-sys55-1 (NAMI_NO_DRIVERS=1 + 18/18 drop-in kexts + SYS-55 shim, pa27 merge-check SYS-55 OK): NAMI TB24 mode=1 (hw.tbfrequency=24000000), live NamiBattery+AppleSmartBatteryPack via NamiPMICQcom.kext (4445mV/31.3C/100%/817 cycles), UBWC display scanout (nami.display.ubwc_disp=1, qcom_ubwc, visual shot + UBWC-off --panel check clean, restored to 1), ab_backend=qcom_gpt fail-closed on ram-boot, Wi-Fi en0 up, 16218 klog lines 0 panics / 0 CRASH. Learnings read: kernel L14/L19/L32, boot L8, build L9/L11/L14/L20/L21, display L3, perf L11/L35/L46/L47, power L5/L6/L8/L13/L15/L32/L33, storage L1/L2, tooling L72-L80. Left Pixel 5 running RAM-booted r27-sys55-1 with UBWC scanout on; zero userland modifications made.
- 2026-12-28 18:11 coordinator/antigravity [r27-sys55-1 (2745FDFC)]: merged: task/SYS-55 (7202181f) into main; Pixel 5 r27-sys55-1 verified (userland), QEMU EL1/EL2/hw_pac=1 pass, 136/136 tools/tests + 170/170 installer/tests, 0 layer-audit violations/allow-list
