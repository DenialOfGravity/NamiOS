# SYS-22: Vendor-neutral display modifier and Wi-Fi/BT/modem core boundaries

| | |
|---|---|
| State | done |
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
- 2026-12-27 12:13 SYS-22/antigravity [r27-sys19-1 (439F8EA9)]: Host implementation complete on task/SYS-22 (978f3b56, base 9c72715a). Learnings read: display L3, wifi L10, bluetooth L1-L3, cellular L37, kernel L15-L17, build L10-L12. Added vendor-neutral nami_display_caps + scanout modifier mask (NAMI_DISP_MOD_LINEAR baseline + optional QCOM_UBWC/ARM_AFBC/NV_BLOCK, nami.display.caps sysctl, nami.display.ubwc_disp byte-identical on Pixel 5) wired from SweetFramebuffer.cpp; cleaned Wi-Fi/BT/baseband/PDP core boundaries (new core/nami_wlan.h & core/nami_bt.h, replaced hardcoded WCN6750/ath11k strings with nami_wlan_set_info(), added nami.net.bt_transport & nami.net.bb_transport, replaced hardcoded 0x10 with NAMI_BB_DATA + sweet_pdp_enable(), removed ad-hoc qcom/ externs). Host checks pass: full XNU build ok (builds/xnu/task_SYS-22-978f3b5655/kernel.development.nami.gz, 7349912 B, sha a8646f5e, ISA ok), NAMI_NO_DRIVERS=1 link ok (6257022 B, sha 61d5e291), layer-audit.py --check ok (call: 0, kpi: 0, hw: 5/0 new), xnu-diff-audit.py --check PASS (0 stock Apple files touched). Phone untouched. Next: await Pixel 5 access for RAM-boot verification (display linear pa27 shot --panel + UBWC, Wi-Fi nettest, BT ready, cellular pdp_ip0, 5 min 0 panics/CRASH).
- 2026-12-27 12:33 SYS-22/antigravity [r27-sys22-1 (330C61A3)]: merged: task/SYS-22 (e8478768, tip 2c2283e3, impl 978f3b56) into main. Verified (driver + userland) on Pixel 5 RAM-boot r27-sys22-1 (uuid 330C61A3, base r27-sys20-1, builds/xnu/task_SYS-22-2c2283e32a sha d33fb6a5): display linear scanout (nami.display.ubwc_disp=0, nami.display.caps enabled=0x1(linear), fmt 0x237ff BGRA linear, panel shot logs/shots/sys22-linear-1227-123030.png crisp) + UBWC scanout restored (nami.display.ubwc_disp=1, enabled=0x3(linear,qcom_ubwc), fmt 0x800237ff RGBA UBWC, 0 VIG errors); Wi-Fi en0 active (192.168.1.90 + IPv6, nettest HTTPS 200 in 233 ms, apple80211 PHY_MODE/SCAN_RESULT/CURRENT_NETWORK ok); BT nami.net.bt_ready=1 + nami.net.bt_transport (qcom-wcn399x uart kernel) + bluetoothd HCI active; cellular nami.net.bb_transport (qcom-mpss-qrtr qmi-qmux flags=0x1f link=2) + pdp_ip0 UP (10.15.202.178, live RX/TX). 5-min uptime verified (302.4 s snap / 326.8 s klog, 0 panics, 0 CRASH). Host checks: NAMI_NO_DRIVERS=1 link ok (sha e9d56a68), layer-audit.py --check ok (call: 0, kpi: 0, hw: 5/0 new), xnu-diff-audit.py --check PASS. Left r27-sys22-1 RAM-running with UBWC ON and no temp overrides; lease released. [no new learnings: Verification and Pixel 5 RAM-boot of r27-sys22-1 passed on first try with no new quirks; build L13 was already recorded in the pause close-out.]
