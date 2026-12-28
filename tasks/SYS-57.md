# SYS-57: Post-SYS-55 portability verification fixes (14 surgical base/shim/tooling/installer gaps)

| | |
|---|---|
| State | done |
| Owner | SYS-57/gemini-4-neon |
| Branch | `task/SYS-57` |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (closes all 2 HIGH, 5 MEDIUM, and 7 LOW portability gaps surfaced by the post-`SYS-55` verification audit on `main`, completing 100% generic multi-SoC readiness across base kernel, shim, ADT tools, and installer) / 2/5 |
| Phone use | light (host unit tests, QEMU `virt` smoke, full audits, plus 1 Pixel 5 `pa27 cycle` RAM-boot; coordinate phone lock cleanly via `pa27` with parallel `SYS-56`) |
| Owner needed | no |
| Depends on | `SYS-55` (merged on `main` at `6114a36d`) |
| Related | SYS-55, SYS-56, KRN-22, INS-04 |
| Learnings | `kernel`, `boot`, `tooling` |
| Visual check | no |
| Kernel changes | `xnu/src/pexpert/arm/pe_identify_machine.c`, `xnu/src/bsd/dev/nami/core/{nami_blkdev.{h,c},nami_shimlog.c,nami_poke.c}`, `xnu/src/bsd/dev/nami/qcom/nami_ufs.c`, `xnu/src/osfmk/platform/nami/{nami_power.c,nami_power_asm.s,nami_stall.c}`, `xnu/src/iokit/Kernel/arm/nami/{NamiBattery.cpp,NamiAudio2.cpp}`, `shim/mmu.c`, `tools/{mkadt.py,fdt-to-device.py}`, `installer/{device.py,report.py}`, unit tests |

## Problem

The post-merge portability verification audit on `main` (`0848698d`, immediately after `SYS-55`) confirmed the core work landed cleanly, and identified 14 remaining surgical portability gaps (2 HIGH, 5 MEDIUM, 7 LOW) that should be closed without touching `SYS-56`'s KPI v2 / kext-versioning files.

## Scope & Fixes (All 14 Items)

### High (2)
1. **Read hardware `CNTFRQ_EL0` in `tb24` setup & remove 19.2 MHz non-Qcom ADT default:**
   - `xnu/src/pexpert/arm/pe_identify_machine.c:69-82,157-166`: read `CNTFRQ_EL0` and prefer it when non-zero for `timebase_frequency_hz` and `dec_clock_rate_hz` before calling `nami_tb24_configure()` (so a board never silently boots in the wrong scaling mode if static ADT omits or misstates `timebase-frequency`). Keep exact Pixel 5 (`19200000` -> `mode=1`, `24000000`) and QEMU (`62500000` -> `mode=2`, `24000000`) behavior.
   - `tools/mkadt.py:46,1120`: default omitted `timebase_hz` to `24000000` for non-Qualcomm / declarative packs (preserving `19200000` for Qualcomm packs).
   - `tools/fdt-to-device.py`: emit `timebase_hz` when present in FDT `/timer` or `/cpus` (and test in `tools/tests/`).
2. **Fix `android_misc` BCB write vs `write_gpt_block` ABI contract:**
   - `xnu/src/bsd/dev/nami/core/nami_blkdev.{h,c}` + `xnu/src/bsd/dev/nami/qcom/nami_ufs.c`: `nami_blkdev.c:1077-1082` currently writes `out->bcb_lba` (inside the usable `misc` partition) through `ops->write_gpt_block`, contradicting `nami_blkdev.h:107-113` ("must independently refuse LBA 0 and all usable partition blocks") and `nami_ufs.c:2424-2448` (which returns `EPERM`).
   - Add a dedicated narrow `write_misc_block` callback on `struct nami_blkdev_ops` (additive, keeping `NAMI_KPI_ABI_VERSION = 1u` and checking `NAMI_ABI_HEADER` cleanly; `nami_ufs.c` keeps `write_misc_block = NULL` since `redfin` uses `qcom_gpt` and never writes `misc`), wire `nami_blkdev_mark_android_misc_successful()` to require `ops->write_misc_block != NULL`, and update `tools/test_nami_blkdev.c` so the test mock enforces the GPT-vs-usable-partition range guard on `write_gpt_block` and verifies `write_misc_block` strictly targets only the verified `misc` BCB LBA.

### Medium (5)
3. **Fix inverted PSCI 0.2 `PSCI_FEATURES` fallback (`xnu/src/osfmk/platform/nami/nami_power.c:643-644`):**
   - Change `bool psci_ext_stateid = (psci_susp_feat < 0) || ((psci_susp_feat & 2LL) != 0);` to `bool psci_ext_stateid = (psci_susp_feat >= 0) && ((psci_susp_feat & 2LL) != 0);` per ARM DEN0022D §5.4.2 (PSCI 0.2 `NOT_SUPPORTED` `< 0` means Original StateID, NOT Extended StateID). Keep Pixel 5 (PSCI 1.x Extended StateID) behavior unchanged.
4. **Align `dc cvac` start address down to `DminLine` (`xnu/src/osfmk/platform/nami/nami_power_asm.s:35-46` + `nami_power.c:115`):**
   - Round `x9` down to the `DminLine` cache-line boundary (`sub x12, x10, #1; bic x9, x3, x12`) before looping to `x3 + 112` (and align `sweet_syssleep_ctx` to 128 bytes in `nami_power.c`) so 128B-line CPUs never miss cleaning the second cache line.
5. **Add missing 42-bit PA (`PARange == 3`) tier in `shim/mmu.c:119-125`:**
   - Insert `else if (max_pa <= (1ULL << 42)) { if (hw_bits < 42U) return -3; t0sz = 22U; ips_enc = 3U; pa_bits = 42U; }` and add host unit test coverage.
6. **Remove hardcoded 19.2 MHz in `core/nami_shimlog.c:20,66,81-82` + `installer/report.py:412-419`:**
   - Derive ticks/ms dynamically from `gPEClockFrequencyInfo.dec_clock_rate_hz / 1000ULL` (fallback `24000ULL`) in `nami_shimlog.c` (raw `cntpct_el0` ticks match `dec_clock_rate_hz`), and make `installer/report.py:_shim_times()` handle non-19.2 MHz ticks cleanly.
7. **Fix 4 remaining A-only / v0–v1 call sites in `installer/device.py`:**
   - `boot_checksum` (`device.py:303`): support `st.slot == ""` on A-only devices.
   - `pack_from_phone` (`device.py:335`): accept `header_version in (0, 1, 2, 3, 4)`.
   - `pull_firmware_from_phone` (`device.py:412`): use `_effective_slot_suffix(st, prof)` instead of `st.slot or "_a"`.
   - `flash_device` fastboot path (`device.py:856`): only call `_slot_note(prof, log)` when the device is A/B (`slot_letter != ""`).
   - Add unit tests in `installer/tests/` covering all 4 call sites.

### Low (7)
8. `xnu/src/bsd/dev/nami/core/nami_poke.c:101,302-306`: replace `#define POKE_TICKS_S 19200000ULL` with `gPEClockFrequencyInfo.timebase_frequency_hz` (fallback `24000000ULL`).
9. `xnu/src/osfmk/platform/nami/nami_stall.c:831`: only print `"wdt bark 20 s"` when a WDT bark driver is actually registered/armed (not merely when boot-arg `sweetstallbark != 0`).
10. `installer/report.py:245`: check `/dev/rnamiroot0` (or active root block device) as well as `/dev/rufsroot0`.
11. `xnu/src/iokit/Kernel/arm/nami/NamiBattery.cpp:297`: raise `learned_cap_mah` sanity upper bound from `4500u` to `15000u` mAh so 5000–6500+ mAh Android phones aren't rejected.
12. `tools/mkadt.py` + `tools/fdt-to-device.py:598-599`: emit `panel_width_mm` / `panel_height_mm` in `device.toml` (when known) and pack `panel-width-mm` / `panel-height-mm` into `/chosen/nami-board` in `mkadt.py` so `SweetHID.cpp:506-507` actually receives them (with unit test).
13. `tools/fdt-to-device.py:349-356`: handle 4-cell GICv3 tuples and EPPIs (`type == 3`) in `_detect_timer_intid` (with unit test).
14. `xnu/src/iokit/Kernel/arm/nami/NamiAudio2.cpp:1924`: change fallback `gTicksPerSec = 19200000ULL` to `24000000ULL`.

## Verification

1. **Host-only checks:**
   - New unit tests for: `android_misc` strict `write_gpt_block` refusal + `write_misc_block` success; `shim/mmu.c` 42-bit PA tier; `mkadt.py` non-Qcom `timebase_hz` + `panel-{width,height}-mm`; `fdt-to-device.py` `timebase_hz` + 4-cell/EPPI vtimer; `installer/device.py` 4 A-only/v0–v1 call sites + `installer/report.py`.
   - `python3 -m unittest discover -s tools/tests` and `pytest installer/tests/`.
   - All audits: `layer-audit.py --check` (monolithic + `--kexts`, 0 violations, 0 allow-list), `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `xnu-diff-audit.py --check`, `secret-scan`.
   - `tools/qemu-smoke.py` (EL1 + EL2, confirming `CNTFRQ_EL0` 62.5 MHz detected directly even when ADT has no `timebase-frequency` override).
2. **Real-phone verification on Pixel 5 (`redfin`, RAM boot only via `pa27 cycle`):**
   - Respect `pa27` phone locks cleanly (parallel `SYS-56` may also use the phone).
   - Boot `NAMI_NO_DRIVERS=1` + 18/18 drop-in kexts reaching `verified (userland)` (`hw.tbfrequency=24000000`, `tb24=1`, live `NamiBattery`, `ab_backend=qcom_gpt`, `0` panics).
   - Confirm `pa27 merge-check SYS-57` passes and leave `task/SYS-57` clean for coordinator review/merge (no push, no flash, no release, no live userland edits).

## Acceptance Criteria

- [ ] All 14 items (2 HIGH, 5 MEDIUM, 7 LOW) implemented cleanly with unit test coverage and zero overlap with `SYS-56`'s KPI v2 / kext-versioning files.
- [ ] All audits and host test suites + QEMU smoke pass.
- [ ] Pixel 5 RAM-boot reaches `verified (userland)` and `pa27 merge-check SYS-57` passes.

## Result log
- 2026-12-28 18:42 SYS-57/gemini-4-neon [r27-sys57-1 (56A51525)]: implemented and verified all 14 SYS-57 portability fixes on task/SYS-57 (670cadf1); read learnings kernel L33, boot L10-L11, storage L1-L2, tooling L54/L85; host tests (139/139 tools/tests, 194/194 installer/tests), all audits (layer-audit monolithic + --kexts, check-nami-abi, build-device-kexts --all-devices --check-sync, xnu-diff-audit, secret-scan), QEMU virt EL1+EL2 smoke (CNTFRQ_EL0 62.5MHz -> tb24 mode=2), and Pixel 5 RAM-boot r27-sys57-1 (NAMI_NO_DRIVERS=1 + 18/18 kexts, verified userland, 0 panics, pa27 merge-check SYS-57 ok) all passed; left r27-sys57-1 running on Pixel 5 (RAM-only boot, undo by rebooting); branch clean and ready for coordinator review/merge
- 2026-12-28 18:43 coordinator/antigravity [r27-sys57-1 (56A51525)]: merged: task/SYS-57 (670cadf1) into main; Pixel 5 r27-sys57-1 verified (userland), QEMU EL1/EL2 pass, 139/139 tools/tests + 194/194 installer/tests, 0 layer-audit violations/allow-list
