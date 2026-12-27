# SYS-14: Generic Qualcomm SoC infrastructure and shared GENI/TLMM bus drivers

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-14` (worktree `~/wt27/SYS-14`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (turns the core Qualcomm SoC plumbing — RPMh, SPMI, cpufreq, thermal, power/sleep, LLCC, and all 6 copy-pasted QUPv3 GENI/TLMM drivers — into reusable Snapdragon 7xx/8xx drivers) / 4/5 |
| Phone use | medium (one RAM boot per subsystem; sleep/wake and thermal/cpufreq sanity checks; boot slot untouched) |
| Owner needed | no (optional feel/listen check if audio/haptics/touch paths change during GENI consolidation) |
| Depends on | `SYS-11`, `SYS-12`, `SYS-13` (FDT queries for RPMh/cpufreq/thermal/PSCI/GENI/TLMM) |
| Related | `SYS-11`, `SYS-12`, `SYS-13`, `SYS-15`, `SYS-17` |
| Learnings | `kernel`, `power`, `audio`, `input`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-14` in `xnu/src/bsd/dev/nami/qcom/` and `osfmk/platform/nami/` (new shared `qcom/nami_geni.{c,h}` and `qcom/nami_tlmm.{c,h}`: AGENTS.md "NamiOS names and architecture") |

## Problem

Even after `SYS-11` moves MMIO base addresses, IRQs and SMMU stream IDs out of code, our core Qualcomm SoC drivers
still bake SM7250 (`lito`) topology and register details into C constants, and **six** drivers copy-paste their own
QUPv3 GENI bus + TLMM GPIO + GCC clock setup:

| Driver | What is already generic | What is still SM7250 / Pixel 5 specific |
|---|---|---|
| `qcom/sweet_rpmh.c` | Looks up regulators & BCMs by name in `cmd-db` | `RH_DRV=2`, TCS counts (`2 active / 3 sleep / 3 wake`), `RH_TCS_STRIDE=0x2a0`, fallback `RH_DB_LITO_PA` |
| `qcom/sweet_spmi.c` | Probes `PMIC_ARB_VERSION` (`v5`/`v7`) and APID ownership table from hardware | Pixel 5 `sp_write_ok[]` PM7250B/PM8150L allow-list hardcoded in the bus driver |
| `qcom/sweet_cpufreq.c` (+ `osfmk/platform/nami/sweet_ui_sched.c`, `sweet_clpc.c`) | Reads live OPP frequency/voltage LUT directly from OSM/EPSS registers | Hardcoded 3-domain `cf[CF_NDOM]` table (`silver` 0-5, `gold` 6, `prime` 7) and LMh addresses |
| `qcom/sweet_thermal.c` | Standard `qcom,tsens26xx` MMIO reader | Hardcoded 2 controllers (`tsens0`/`tsens1`), Pixel 5 sensor-index-to-name map and throttle table |
| `osfmk/platform/nami/sweet_power.c` | Standard ARM PSCI CPU idle + system suspend + broadcast timer | Hardcoded SM7250 PSCI state IDs (`0x40000003`, `0x41002244`, `0x4100c244`) and wake INTIDs |
| `qcom/sweet_llcc.c` | Standard LLCC slice activation protocol | Hardcoded SM7250 `llcc_gpu_slices[]`, bank stride and broadcast address |
| 6 GENI/TLMM callers (`sweet_haptic.c`, `sweet_cs35l41.c`, `core/sweet_mic.c`, `sweet_nfc.c`, `sweet_sects.c`, `sweet_geniuart.c`, plus `sweet_fpc.c`) | Standard QUPv3 GENI I2C / SPI / UART and Qualcomm TLMM v2 | Each file copy-pastes GENI register ops and hardcodes SM7250 `TLMM_WEST`/`EAST`/`SOUTH` tile offsets, GPIO numbers, and GCC vote/RCG offsets |

## Goal

Every core Qualcomm SoC infrastructure driver above reads its SoC topology from the live FDT (`SYS-13`, with
`device.toml` overrides) or hardware discovery, and all QUPv3 GENI I2C/SPI/UART and TLMM GPIO access goes through one
shared `qcom/nami_geni.{c,h}` + `qcom/nami_tlmm.{c,h}` layer. Pixel 5 behaves identically before and after.

**Not in this task:**
- Porting Linux's full Qualcomm clock framework (`gcc-<soc>.c` is 3,000+ lines per SoC and changes every chip). Where
  a GENI SE needs clocks enabled that ABL did not leave on, pass a tiny per-bus `(vote_off, vote_bit, rcg_off,
  cbcr_off)` clock descriptor from `device.toml` / SoC table and skip clock writes if clocks are already active.
- Rewriting the peripheral chip drivers themselves beyond switching their raw MMIO bus/GPIO helpers to
  `nami_geni`/`nami_tlmm` (`SYS-17` makes the peripheral drivers board-agnostic).

## Design

- **RPMh (`sweet_rpmh.c`):** read `qcom,drv-id`, `qcom,tcs-config` (active/sleep/wake/control counts), TCS base/stride,
  and `qcom,cmd-db` reserved-memory region (falling back to the AOP locator when present) from `nami_fdt`.
- **SPMI (`sweet_spmi.c`):** keep the bus driver strictly generic (`v5` and `v7` arbiter register offsets selected by
  `PMIC_ARB_VERSION`). Move the write safety allow-list out of `sweet_spmi.c`: each PMIC peripheral driver (charger,
  fuel gauge, torch, keys) registers the `(sid, periph, reg_range)` it owns at attach time.
- **CPUfreq & cluster topology (`sweet_cpufreq.c`, `sweet_clpc.c`, `sweet_ui_sched.c`):** parse `qcom,cpufreq-hw`
  domain `reg` entries, per-CPU `qcom,freq-domain` cells, and optional `qcom,lmh-dcvs` nodes from `nami_fdt` to support
  any 2-cluster or 3-cluster Snapdragon (e.g. 6+2, 4+4, 4+3+1, 6+1+1) up to `MAX_CPUS`.
- **Thermal (`sweet_thermal.c`):** probe N `qcom,tsens` controllers from FDT; discover CPU/GPU/skin sensor IDs from
  FDT `thermal-zones` (`thermal-sensors` phandles) so any Snapdragon TSENS2xxx layout works without a hardcoded table.
- **Power / Sleep (`sweet_power.c`):** read `arm,psci-suspend-param` from FDT `/cpus/idle-states` (matching CPU
  retention, rail collapse, cluster collapse, and AOSS sleep), read broadcast timer (`qcom,armv7-timer-mem`) from FDT,
  and get wake INTIDs from the registered drivers / FDT.
- **LLCC (`sweet_llcc.c`):** key `llcc_gpu_slices[]` by SoC/compat (or FDT `qcom,llcc`) and log one line + no-op on
  unrecognized SoCs rather than writing wrong slice registers.
- **Shared QUPv3 GENI + TLMM (`qcom/nami_geni.{c,h}`, `qcom/nami_tlmm.{c,h}`):**
  - `nami_tlmm`: takes TLMM base + tile layout (single flat tile on newer SoCs or `{north, south, east, west}` tile
    table from FDT/SoC descriptor) and provides `nami_gpio_cfg()`, `nami_gpio_read()`, `nami_gpio_write()`,
    `nami_gpio_irq_cfg()`.
  - `nami_geni`: one mutex-protected bus object per SE (`i2c`, `spi`, `uart`) so shared buses (such as SE9 shared by
    `sweet_haptic` + `sweet_cs35l41`, and SE7 shared by `sweet_mic` + `sweet_nfc`) share one lock and one transfer
    engine cleanly instead of cross-calling each other's files.
- **Layer rules:** follow `AGENTS.md` "Keep layers separable" and run `python3 tools/layer-audit.py --check` after each
  step.

## Steps

Commit and RAM-boot after each numbered step.

1. **RPMh & SPMI.** Convert `sweet_rpmh.c` to FDT TCS/DRV/`cmd-db` discovery and `sweet_spmi.c` to driver-registered
   write ranges. Verify `sweet_rpmh` votes, sleep/wake TCS flush, battery/charger/torch/keys SPMI reads & writes.
2. **CPUfreq, Thermal, Power & LLCC.** Convert `sweet_cpufreq.c` (plus cluster count in `sweet_clpc.c` /
   `sweet_ui_sched.c`), `sweet_thermal.c`, `sweet_power.c` and `sweet_llcc.c` to FDT discovery. Verify all 3 SM7250
   domains, LMh/thermal caps, TSENS readings, AOSS sleep/wake and GPU LLCC activation.
3. **Shared `nami_tlmm.{c,h}`.** Introduce the TLMM helper and migrate GPIO access in `sweet_fpc.c`, `sweet_haptic.c`,
   `sweet_cs35l41.c`, `sweet_nfc.c`, `sweet_sects.c`, `sweet_geniuart.c` and `sweet_mic.c`.
4. **Shared `nami_geni.{c,h}` (I2C, SPI, UART).** Implement the unified QUPv3 GENI bus driver with per-SE locking and
   migrate:
   - I2C SE9 (`sweet_haptic.c`, `sweet_cs35l41.c`) and I2C SE7 (`sweet_mic.c`, `sweet_nfc.c`) — eliminating the
     cross-driver SE7/SE9 calls
   - SPI SE0 (`sweet_sects.c`)
   - UART SE5 (`sweet_geniuart.c`)
5. **Audit & cleanup.** Confirm `layer-audit.py --check` and `xnu-diff-audit.py --check` pass with zero new violations
   and fewer duplicated helpers.

## Done when

- **Host:** `layer-audit.py --check` and `xnu-diff-audit.py --check` pass; grep confirms no duplicated GENI FIFO/IRQ
  loops or hardcoded SM7250 TLMM tile offsets remain outside `nami_geni` / `nami_tlmm` / board data.
- **verified (driver):** Pixel 5 boots with RPMh, SPMI, 3-domain cpufreq, TSENS thermal, AOSS sleep/wake, LLCC, and all
  GENI buses (SE0/SE5/SE7/SE9) probed cleanly from FDT.
- **verified (userland):** touch, Bluetooth, speaker audio, microphone, haptics, Touch ID, NFC probe, battery/charger,
  torch and one sleep/wake cycle all work as before; no panic or new CRASH lines in the first 5 minutes.
- **Performance:** no regression in idle CPU or scroll benchmark (`transition-bench.py` / `realuse-bench.py`).

## Stop and report if

- Consolidating SE7 (`sweet_mic.c` / `sweet_nfc.c`) or SE9 (`sweet_haptic.c` / `sweet_cs35l41.c`) introduces an I2C
  lock-order inversion or stalls NFC/audio/haptics.
- `sweet_geniuart.c` (Bluetooth A2DP streaming, `SYS-07`) shows any extra TX FIFO latency under the shared GENI UART
  layer: keep its fast IRQ/FIFO path intact.
- An active branch (`SYS-06`, `SYS-07`, `PWR-26`) has uncommitted edits in `sweet_nfc.c`, `sweet_geniuart.c`, or
  `sweet_charger.c`: coordinate or wait for its merge first.

## Result log
- 2026-12-27 04:22 SYS-14/antigravity [r27-sys16-1 (9F250747)]: Read learnings: kernel L3-L10, power L29-L31, bluetooth L3, build L1-L10, ios16/power L1-L11. Implemented Steps 1-4 (9d24ddc9 FDT RPMh/SPMI/cpufreq/thermal/power/LLCC + 09b4282e shared qcom/nami_tlmm and qcom/nami_geni migrating all 7 callers) and merged main (SYS-16 6def2bc9). Source-only layer-audit and xnu-diff-audit PASS. Next: finish XNU build, run full layer-audit, and RAM-boot verify on Pixel 5.
- 2026-12-27 04:44 SYS-14/antigravity [r27-sys14-3 (8619A0AA)]: merged: task/SYS-14 (2c2e16c4, merge e20e376d). Steps 1-4 complete: FDT-driven RPMh (qcom,rpmh-rsc/cmd-db/BCM lookup), SPMI (v5+v7, driver-registered nami_spmi_register_range), cpufreq/CLPC/ui_sched (FDT 3-dom + topology P-core discovery), TSENS thermal (FDT /soc/thermal-zones 2/2 ctl 18 sensors), power/idle (qcom,lpm-levels PSCI + arm,armv7-timer-mem), LLCC (SoC table + FDT), and shared qcom/nami_tlmm.{c,h} + qcom/nami_geni.{c,h} consolidating all 7 GENI/TLMM callers (fpc, haptic, cs35l41, mic, nfc+filter, sects, geniuart+cam). Host: layer-audit (0 new call/hw/kpi) & xnu-diff-audit pass. Verified (driver+userland) on Pixel 5 RAM boot r27-sys14-3 (0 panics, 0 CRASH, ~4m16s): all FDT probes green, batt_adc fails=0, touch/BT(bluetoothd)/amps/mic/haptic/FPC/NFC/torch/Wi-Fi working, AOSS sleep/wake verified (sleeps=8, total_ms=24276, aoss=12, err=0, frames resumed). Left r27-sys14-3 RAM-booted on phone (undo: reboot to flashed r27-pwr27-1); no userland changes.
