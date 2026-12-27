# SYS-17: Generic reusable peripheral IC and PMIC drivers bound by FDT and device.toml

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-17` (worktree `~/wt27/SYS-17`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (decouples every discrete IC and Qualcomm PMIC driver from Pixel 5's buses, GPIOs, SPMI SIDs, panel dimensions and battery curves so any phone sharing those chips reuses the exact same kext) / 3/5 |
| Phone use | medium (one RAM boot per group; touch, keys, haptics, speakers, NFC, torch, battery/charger checks; boot slot untouched) |
| Owner needed | yes, once at the end: feel haptics, hear speakers, check flashlight, and (if NFC userland is up) tag tap |
| Depends on | `SYS-11`, `SYS-13` (FDT), `SYS-14` (`nami_geni`, `nami_tlmm`, driver-registered SPMI allow-list) |
| Related | `SYS-06` (`sweet_nfc.c`), `PWR-26` (`sweet_charger.c`), `SYS-12`, `SYS-14` |
| Learnings | `input`, `audio`, `power`, `camera`, `kernel` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-17` in `xnu/src/bsd/dev/nami/periph/` and `iokit/Kernel/arm/nami/SweetBattery*` (AGENTS.md "NamiOS names and architecture") |

## Problem

Our `periph/` drivers (and `SweetBattery.cpp`) drive widely used discrete chips and Qualcomm PMIC blocks (found across
Pixel 4a/4a 5G/5/5a and many Snapdragon phones), yet every one of them hardcodes Pixel 5's board wiring and tuning:

| Driver | Chip / compatible | Hardcoded Pixel 5 wiring & board data |
|---|---|---|
| `periph/sweet_haptic.c` | TI `ti,drv2624` LRA | I2C SE9, slave `0x5a`, enable/reset GPIOs, LRA open-loop drive/resonance params |
| `periph/sweet_cs35l41.c` | Cirrus `cirrus,cs35l41` amps | I2C SE9, two amps `0x40`/`0x41`, reset GPIOs, top/bottom gain (`CS_PCM_GAIN_TOP_BYPASS`), slot map |
| `periph/sweet_nfc.c` | ST `st,st21nfc` (ST54J) | I2C SE7, slave `0x08`, VEN/IRQ/CLKREQ GPIOs (`12`, `58`, etc.) |
| `periph/sweet_sects.c` | Samsung `sec,sec_ts` (S6SY79x) | SPI SE0, switch/reset/IRQ GPIOs (`35`, `8`, `9`), panel size `ST_PANEL_W 1080` / `ST_PANEL_H 2340` |
| `periph/sweet_fpc.c` | Fingerprint `fpc,fpc1020` | Reset GPIO `16` (EAST), IRQ GPIO `112` (WEST) |
| `periph/sweet_torch.c` | `qcom,qpnp-flash-led-v2` | SPMI `FL_SID=5`, peripheral `0xd3`, temp-alarm SID `4` / `0x2400`, channel mask `0x3` |
| `periph/sweet_keys.c` | `qcom,pm8916-pon` + PMIC GPIO | PON SID `0` (`0x0810`), Vol-Up PMIC GPIO SID `4` / `0xc400`, active-low polarity |
| `periph/sweet_charger.c` + `sweet_charge_model.h` | `qcom,pm7250b` SMB5 + ADC5 + BCL | `CHG_SID=2`, `ADC_BASE=0x3100`, `ADC_BAT_THERM=0x4a`, `CHG_FCC_MA=2000`, `CHG_FV_MAX=4450 mV`, Pixel 5 JEITA & thermistor tables |
| `iokit/.../SweetBattery.cpp` + `SweetBatteryModel.h` | `qcom,qgauge` (PM7250B QG) | `BATT_SID=2`, `kCapacityMah=4000`, QG base `0x4800`, SDAM save base `0xb1a5`, Pixel 5 56x5 OCV lookup tables |

## Goal

Every chip driver above probes its presence and wiring from the live FDT (`SYS-13`, by standard Linux `compatible`
string) and board data (`device.toml`), uses `nami_geni` / `nami_tlmm` (`SYS-14`), registers its own SPMI write ranges,
and cleanly declines to attach (one log line, no panic) when that chip is not present in the FDT.

**Honest scope boundary (what this does and does not do):**
- This makes each driver **generic for its IC family**: any phone with a `drv2624`, `cs35l41`, `st21nfc`, `sec_ts`,
  `fpc1020`, `qpnp-flash-led-v2`, `pm8916-pon`, or `pm7250b` SMB5/QG reuses the driver untouched.
- A phone using a **different IC** (e.g., Goodix/Synaptics touch, NXP SN110 NFC, TFA9874 amp, different PMIC/fuel
  gauge, or optical under-display fingerprint) still needs a driver for that IC.

## Design

- **I2C/SPI peripherals (`sweet_haptic`, `sweet_cs35l41`, `sweet_nfc`, `sweet_sects`, `sweet_fpc`):**
  - Match by FDT `compatible` (`ti,drv2624`, `cirrus,cs35l41`, `st,st21nfc`, `sec,sec_ts`, `fpc,fpc1020`).
  - Read parent GENI SE bus handle + `reg` (I2C slave address or SPI chip-select) and `*-gpios` from FDT.
  - `sweet_sects.c`: read panel width/height from `boot_args.Video` / board config instead of `ST_PANEL_W`/`ST_PANEL_H`.
  - `sweet_cs35l41.c`: support 1 or 2 amps dynamically from matching FDT nodes; keep speaker gain / channel-slot
    mapping in `device.toml` `[audio]` with safe defaults.
  - `sweet_haptic.c`: keep optional LRA resonance/drive tuning in `device.toml` `[haptics]`.
- **PMIC peripherals (`sweet_torch`, `sweet_keys`, `sweet_charger`, `NamiBattery`):**
  - Match by FDT `compatible` under the SPMI bus node to obtain `(spmi_sid, periph_base)` and register only those
    ranges with `sweet_spmi`'s write allow-list (`SYS-14`).
  - `sweet_keys.c`: parse `qcom,pm8916-pon` (power + resin) and `gpio-keys` (volume-up on PMIC GPIO or TLMM GPIO) so
    both PMIC-wired and TLMM-wired volume buttons work.
  - **Battery & charge chemistry (`SweetBatteryModel.h`, `sweet_charge_model.h`):** keep the pure math functions
    (and `battery_model_test.cpp`) unchanged, but move the Pixel 5 cell tables (design capacity mAh, OCV charge/discharge
    curves, ESR, thermistor curve, JEITA step table, max FCC/FV) into `devices/redfin/device.toml` (packed into a
    compact binary property under `/chosen/nami-board/battery-profile`), with safe conservative charging defaults if a
    board omits a profile (never over-volt or fast-charge an unknown cell!).
- **Missing hardware safety:** if a `compatible` node is absent from FDT (or disabled with `status = "disabled"`), log
  one line and return without touching any bus, GPIO or SPMI register.

## Steps

Commit and RAM-boot after each step. Check active branches (`SYS-06` in `sweet_nfc.c`, `PWR-26` in `sweet_charger.c`)
before editing those files.

1. **Simple GPIO/I2C/SPI chips:** convert `sweet_fpc.c`, `sweet_haptic.c`, `sweet_sects.c`, `sweet_cs35l41.c` and
   `sweet_nfc.c` to FDT `compatible` + `nami_geni`/`nami_tlmm` binding (and dynamic screen dimensions for `sweet_sects`).
   Verify Touch ID, haptics, touch input, stereo speakers and NFC probe.
2. **Simple PMIC chips:** convert `sweet_torch.c` and `sweet_keys.c` to FDT SPMI SID/base + `gpio-keys` discovery and
   driver-registered SPMI write ranges. Verify flashlight brightness levels and power / vol+ / vol- keys.
3. **Battery & charger (`SweetBattery.cpp`, `sweet_charger.c`):** bind SPMI SIDs/bases/ADC channels from FDT; move the
   Pixel 5 cell capacity, OCV, thermistor and JEITA tables into `devices/redfin/device.toml` -> `/chosen/nami-board`
   with a host test (`battery_model_test.cpp`) verifying byte-exact table parity and safe fallback on missing profile.
4. **Negative test (missing chip):** verify that marking a node absent/disabled in a host test or override logs one
   line and skips init cleanly without panic.

## Done when

- **Host:** `battery_model_test.cpp`, `layer-audit.py --check` and `xnu-diff-audit.py --check` pass; none of the
  listed drivers hardcodes Pixel 5 GPIO numbers, I2C/SPI addresses, SPMI SIDs, `1080x2340`, or cell tables.
- **verified (driver):** all 9 drivers probe their exact Pixel 5 buses, GPIOs, SIDs and cell tables from FDT +
  `device.toml`; zero panics or new CRASH lines in 5 minutes.
- **verified (userland):** touch, keys, Touch ID, battery percentage/charging UI, flashlight toggle, media playback,
  and haptics work as before.
- **human-verified:** owner confirms haptics feel, stereo speaker sound, and flashlight behaviour match baseline.

## Stop and report if

- `NamiBattery` or `sweet_charger` computes a different SOC, temperature, FCC or FV limit after moving the cell tables
  out of headers: stop immediately and fix before charging on the phone.
- `SYS-06` (`sweet_nfc.c`) or `PWR-26` (`sweet_charger.c`) is active: coordinate or wait for its merge before editing
  those files.

## Result log
- 2026-12-27 11:24 SYS-17/antigravity [r27-sys15-final (59092565)]: Read learnings: audio L1-L4, power L21-L32, camera L2-L4, kernel L7-L14, build L1-L10 (none on input). Host-side implementation of Steps 1-2 + conflict-free Step 3 FDT bindings + Step 4 negative host tests complete on task/SYS-17 (25535eea..c1deb265), 0 phone touches (SYS-15 active): (1) Added nami_geni_{i2c,spi}_open_pa + nami_geni_i2c_require_filter_pa in qcom/nami_geni.{c,h}; converted periph/sweet_{fpc,haptic,sects,cs35l41,nfc}.c to live FDT binding (compatible + parent SE PA + GPIOs + dynamic PE_Video/sec,max_coords panel size + dynamic 1-2 CS35L41 amps with pinctrl-0 reset override + shared sweet_spmi for DRV2624/CS35L41 PMIC GPIOs); (2) converted periph/sweet_{torch,keys}.c to live FDT SPMI SID/base + gpio-keys (PMIC or TLMM) + driver-registered SPMI ranges, replacing raw SPMI MMIO in sweet_torch.c with sweet_spmi; (3) converted periph/sweet_charger.c and iokit/.../SweetBattery.cpp to live FDT SMB5/PDPHY/BCL/ADC5/QG/SDAM SID/base/channel binding with fail-closed missing/disabled handling (deferred device.toml + mkadt.py battery-profile packing until SYS-15 merges). Host verification: tools/tests/test_periph_fdt.py 4/4 PASS (all 9 Pixel 5 bindings + mono amp + TLMM vol-up + disabled node/bus negative tests), tools/test_nami_fdt.py 2/2 PASS, battery_model_test.cpp PASS, xnu build builds/xnu/task_SYS-17-c1deb26530/kernel.development.nami.gz ok (23 s, ISA check ok, 0 warnings on changed files), layer-audit.py --check 0 new call/kpi/hw on SYS-17 objects (only 6 pre-existing stale nami_rt5514.o symbols from SYS-15's slot-0 build), xnu-diff-audit.py --check PASS. Next once SYS-15 merges: rebase onto main, move Pixel 5 battery/charger tables into devices/redfin/device.toml -> /chosen/nami-board/battery-profile with byte-exact parity + safe-default fallback tests, then RAM-boot verify on Pixel 5.
- 2026-12-27 11:42 SYS-17/antigravity [r27-sys17-1 (5C2A3C8F)]: Steps 1-4 complete and verified (driver + userland) on Pixel 5 RAM-booted r27-sys17-1 (kern.uuid 5C2A3C8F, task/SYS-17 8a16a807, merged main 6ec4a992). Host checks: test_battery_profile.py 2/2 PASS (byte-exact parity + conservative 500mA/4.20V fallback + malformed rejection), test_periph_fdt.py 4/4 PASS, test_nami_fdt.py 2/2 PASS, gen-board.py --check ok, layer-audit.py --check ok (call:0, kpi:0, hw:0 new), xnu-diff-audit.py --check PASS, NAMI_NO_DRIVERS=1 linked cleanly (6.0M gz, ISA check ok), merge-check SYS-17 ok. Live Pixel 5 r27-sys17-1 (~4+ min uptime, panic 0, CRASH 0, Wi-Fi en0 up, SpringBoard/backboardd/namifpcd/biometrickitd/nfcd up): all 9 drivers FDT-bound (SweetBattery 4000mAh/56 OCV/4450mV board profile loaded, exact parity 100%/4148mAh/4449mV/30.6-31.2C vs r27-sys15-final; sweet_charger step 2/5 FV 4450mV FCC 100mA, ADC reads=34 fails=0, BCL ok; sweet_keys PON+PMIC volup+PDC irq 513, keys_test=-1 fired=1 kpdpwr=1; sweet_fpc gpio16/112, 137 IRQs; sweet_sects SPI 0x880000 avdd ldoa17 3304mV panel 1080x2340; sweet_cs35l41 2 amps 0x40+0x41 OTP+trims+ON/PDN_DONE via IOAudio2; sweet_haptic DRV2624 0x5a drove IOAudio2 actuator + manual 40ms buzz; sweet_torch 5:0xd300+alarm 4:0x2400 toggled 50->0 cleanly; sweet_nfc ST54J 0x984000:0x8 router init=ok refused=0). Left r27-sys17-1 RAM-running on Pixel 5 (torch=0, no temp test overrides left, lease released; undo: pa27 to-fastboot && pa27 boot r27-sys15-final). Next: OWNER ACTION hands-on verification (feel haptics, hear stereo speakers, check flashlight, NFC tag tap if userland up) before merging task/SYS-17 to main.
- 2026-12-27 11:44 SYS-17/antigravity [r27-sys17-1 (5C2A3C8F)]: merged: task/SYS-17 (8a16a807, merge 2bf1cf38) into main. Human-verified on Pixel 5 RAM-booted r27-sys17-1 (kern.uuid 5C2A3C8F, >6 min uptime, panic 0, CRASH 0): owner confirmed 'nfc userland currently not setup but everything else confirmed working' (haptics feel, stereo speakers, flashlight; NFC ST54J verified at driver level, userland not set up). Host audits green: layer-audit.py --check (call:0, kpi:0, hw:0 new), xnu-diff-audit.py --check PASS, test_battery_profile.py 2/2, test_periph_fdt.py 4/4, test_nami_fdt.py 2/2, NAMI_NO_DRIVERS=1 linked cleanly. Left r27-sys17-1 RAM-running on Pixel 5 (no temp overrides, lease released). Commits left local on main. [no new learnings: owner hands-on confirmation and merge of already-verified task/SYS-17 (learnings already recorded in kernel L15/L16 and power L33)]
