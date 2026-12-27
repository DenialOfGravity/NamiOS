# SYS-22: Vendor-neutral display modifier and Wi-Fi/BT/modem core boundaries

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-22` (worktree `~/wt27/SYS-22`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (removes remaining Qualcomm/WCN399x/UBWC-specific shapes from `core/` display and connectivity interfaces so non-Qualcomm displays, Wi-Fi chips, BT controllers, and modems reuse the same iOS userland bridges) / 3/5 |
| Phone use | light (one RAM boot verifying display/UBWC, Wi-Fi `nettest`, BT up, cellular `pdp_ip0`; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-12`, `SYS-15`, `SYS-18` (coordinate after `SYS-18` merges `NamiGPUCaps`) |
| Related | `SYS-12`, `SYS-15`, `SYS-18`, `SYS-23` |
| Learnings | `display`, `wifi`, `bluetooth`, `cellular`, `kernel` |
| Visual check | yes (verify display linear + UBWC scanout via `pa27 shot --panel` with UBWC off, then re-enable UBWC) |
| Kernel changes | commits on `task/SYS-22` in `xnu/src/bsd/dev/nami/core/{nami_display,nami_baseband,redwood_apple80211,sweet_btbridge,sweet_pdp}*` and their `qcom/` registrants (AGENTS.md "NamiOS names and architecture") |

## Problem

`SYS-12` achieved zero base->driver symbol calls (`call: 0`), and `SYS-15` made our Qualcomm connectivity drivers
generic within their families. However, several `core/` interfaces still reflect Qualcomm-specific *data shapes*:
- **Display (`core/nami_display.{h,c}`):** treats Qualcomm UBWC scanout (`sweet_ubwc_disp`) as a special global toggle
  rather than a generic display capability/modifier mask (where linear scanout is the universal baseline and Qualcomm
  UBWC or future ARM AFBC are negotiated optional modifiers alongside `SYS-18`'s `NamiGPUCaps`).
- **Connectivity (`core/nami_baseband.{h,c}`, `core/redwood_apple80211.c`, `core/sweet_btbridge.c`, `core/sweet_pdp.c`):**
  check for any lingering WCN399x / QMI / QMUX assumptions leaked into `core/` structures or comments/hooks that would
  block a Broadcom/MediaTek Wi-Fi driver, standard HCI-over-USB/SPI BT controller, or AT/MBIM/non-QMI modem from
  plugging into the exact same iOS userland bridges.

## Goal

Audit and refine the `core/` display and connectivity contracts so they sit cleanly at **iOS's abstraction boundary**:
1. **Display (`core/nami_display.{h,c}`):** introduce a vendor-neutral `nami_display_caps` / scanout-modifier bitmask
   (`NAMI_DISP_MOD_LINEAR` always supported; `NAMI_DISP_MOD_QCOM_UBWC`, `NAMI_DISP_MOD_ARM_AFBC`, etc. optional,
   keeping `nami.display.ubwc_disp` sysctl working identically on Pixel 5).
2. **Wi-Fi / BT / Baseband (`core/`):** audit `redwood_apple80211.c`, `sweet_btbridge.c`, `nami_baseband.{h,c}`, and
   `sweet_pdp.{h,c}` for any Qualcomm-only struct fields, magic numbers, or protocol assumptions; move any Qualcomm-only
   glue into `qcom/` and document the clean driver-to-core contract for each subsystem in its `core/nami_*.h` header.
3. Zero behaviour change on Pixel 5, and `layer-audit.py --check` stays `call: 0, kpi: 0`.

## Steps

1. **Audit `core/` display & connectivity headers/files.** Identify every UBWC, QMI, WCN399x, or SM7250 assumption
   remaining in `core/nami_display*`, `core/nami_baseband*`, `core/redwood_apple80211.c`, `core/sweet_btbridge.c`, and
   `core/sweet_pdp*`.
2. **Display modifier abstraction.** Add `nami_display_caps` / scanout-modifier flags in `core/nami_display.{h,c}`
   (linear baseline + optional `NAMI_DISP_MOD_QCOM_UBWC`), wire `SweetFramebuffer.cpp` to advertise UBWC, and keep
   `nami.display.ubwc_disp` behaviour byte-for-byte identical.
3. **Connectivity boundary cleanup.** Clean up any Qualcomm-specific leakage in `core/` Wi-Fi, BT, and baseband bridges
   and document the clean transport contract in headers.
4. **Host audits & Pixel 5 RAM-boot verification.** Verify `layer-audit.py --check` (`call: 0, kpi: 0`),
   `xnu-diff-audit.py --check`, `NAMI_NO_DRIVERS=1` link; RAM-boot on Pixel 5 and verify linear + UBWC display
   (`pa27 shot --panel` with UBWC off, then UBWC back on), Wi-Fi `nettest` HTTP 200, BT ready, cellular `pdp_ip0`, and
   0 panics / 0 CRASH in 5 min.

## Done when

- **Host:** `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`, and `NAMI_NO_DRIVERS=1` link
  pass; display and connectivity `core/` headers are clean, documented, and vendor-neutral.
- **verified (driver + userland):** Pixel 5 display (both linear `pa27 shot --panel` and UBWC), Wi-Fi, BT, and cellular
  data work identically with 0 panics / 0 CRASH.

## Stop and report if

- Moving any QMI/QMUX detail out of `core/` breaks `CommCenter`, `locationd`, or `wifid` userland compatibility on
  Pixel 5: revert that piece and document why it belongs at the boundary.

## Result log
