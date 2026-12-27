# TEL-08: Enable hardware GNSS/GPS by default and verify live Maps fix

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-08` (worktree `~/wt27/TEL-08`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (makes TEL-04's verified 4-constellation GNSS/GPS active out of the box without manual opt-in) / 1/5 |
| Phone use | light (one RAM boot + Maps GNSS fix verification + idle CPU/cellular check) |
| Owner needed | optional (outdoor/window Maps accuracy check) |
| Depends on | TEL-04 (merged) |
| Related | TEL-04, USR-07 |
| Learnings | `cellular`, `userland` |
| Visual check | no |
| Kernel changes | flip `sweet_locd_qmi` default from 0 to 1 in `xnu/src/bsd/dev/nami/core/sweet_abp.c` |

## Problem

`TEL-04` merged the `sweet_abp.c` `isQmiModem=1` patch (`nami.net.locd_qmi`) and `sweet_loc.c` prototype fix after verifying a full indoor 3D GNSS fix across GPS, Galileo, GLONASS, and BeiDou (24 tracked SVs, 5 m accuracy, 1.0 s TTFF, 29 live PDS fixes to `locationd`, 0 errors on `rtr-0003`), but left `nami.net.locd_qmi = 0` (opt-in) and did not persist `/private/var/local/loc.on` (`pds=1 unlock=mi time=1`) in `state/redfin.toml`.

## Goal

Enable `nami.net.locd_qmi = 1` by default, persist `/private/var/local/loc.on` (and optional `xtrafetch` XTRA3 refresh) cleanly in `state/redfin.toml`, and confirm live cold-boot Maps/CoreLocation GNSS fixes with `<5%` idle `locationd` CPU and untouched cellular/VoLTE.

## Steps

1. Flip `sweet_locd_qmi` default to `1` in `xnu/src/bsd/dev/nami/core/sweet_abp.c` (keeping `sweetlocdqmi=0` as an escape hatch) and stage `/private/var/local/loc.on` (`pds=1 unlock=mi time=1`) in `state/redfin.toml`.
2. Build and RAM-boot via `pa27`, confirm `locationd` instantiates `CLEurekaController`, `nami.net.loc_stats` reports tracked satellites and live PDS fixes in Maps, `locationd` stays `<5%` CPU at idle, and `CommCenter` cellular/VoLTE remains healthy.
3. Optional owner check in Maps outdoors or by a window; run `pa27 merge-check TEL-08` and merge into `main`.

## Done when

- **verified (userland):** cold boot with default `nami.net.locd_qmi=1` + `/private/var/local/loc.on` delivers live GNSS fixes into `locationd`/Maps with `<5%` idle CPU and zero cellular/VoLTE regression.
- **human-verified (optional):** owner confirms live GPS position in Maps.

## Stop and report if

- Default-on `nami.net.locd_qmi=1` introduces `locationd` boot crashes/CPU spins or interferes with `CommCenter` cellular registration/VoLTE.

## Result log
- 2026-12-27 21:15 TEL-08/claude [r27-tel08-1 (44737499)]: merged: task/TEL-08 (28be44bc), merge f442a0ba. Read cellular L31 L35, userland L11 L12 L82. verified (userland) on cold boot r27-tel08-1 (44737499, driverless base + 17 kexts, base image r27-sys34-1): locd_qmi 1 by default, klog 'patched gnss-qmi', Maps started the session, first good fix 74 s after the first request, then 19-20 satellites used of 29-33 tracked, 4 m; locationd's CLLocationController::onGpsNotification took it (acc 12.5) into the fused position. locationd idle 0.43 s CPU in 61 s = 0.7 %, session stopped by itself. IMS registration 2 / voice 2 / sms 2 as before the boot, pdp_ip0 up, no calls placed. Wi-Fi HTTP 200 over en0, touch and UI ok, 5+ min, panic 0, CRASH 0. Built on SYS-35's profiles, nothing for it to carry over. Left on the phone: r27-tel08-1 (RAM only; any reboot returns to the flashed image) and /var/local/loc.on, now in the manifest; undo: nami.net.locd_qmi 0 or sweetlocdqmi=0, remove loc.on. Not done: automatic XTRA refresh (optional; loc.on has no xtra=PATH), owner's outdoor Maps check (optional)
