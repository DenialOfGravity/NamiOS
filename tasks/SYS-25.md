# SYS-25: Pluggable camera core interconnect (core/nami_camera) decoupling iOS capture from ISP/sensor drivers

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-25` (worktree `~/wt27/SYS-25`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (gives the base kernel a clean, vendor-neutral iOS camera interconnect so any phone/SoC drops in its own ISP+sensor kext without touching `core/` or iOS userland) / 3/5 |
| Phone use | light (one RAM boot verifying camera sensor probe, live preview/capture parity, and torch/flash sync; boot slot untouched) |
| Owner needed | optional (quick Camera.app preview/capture look if desired) |
| Depends on | `SYS-12`, `SYS-13` (all done) |
| Related | `SYS-12`, `SYS-23`, `SYS-26`, `SYS-27` |
| Learnings | `camera`, `kernel`, `build` |
| Visual check | yes (verify Camera.app preview/capture matches Pixel 5 baseline; if touching display/GPU paths, check `pa27 shot --panel`) |
| Kernel changes | commits on `task/SYS-25` in new `xnu/src/bsd/dev/nami/core/nami_camera.{h,c}`, `xnu/src/bsd/dev/nami/qcom/sweet_cam.c`, `xnu/src/bsd/dev/nami/qcom/sweet_icp.c`, `xnu/src/bsd/conf/files` (AGENTS.md "NamiOS names and architecture") |

## Problem

Camera ISPs and image sensors cannot be made generic with a single `device.toml` — sensor init tables, power-up
sequencing, CSI-PHY lane routing, AF/OIS calibration, and ISP pipelines differ wildly across phones and SoCs. Today
`qcom/sweet_cam.c` and `qcom/sweet_icp.c` bundle both the Qualcomm SM7250 Spectra 355 + IMX363/IMX355/IMX481 hardware
control and the kernel-to-userland camera interface (`cdev`/ioctl/frame-queue/control knobs).

A port to another phone should be able to supply its own camera driver/kext (e.g. for SM8550, MediaTek, or Tensor ISP
and its own sensors) that plugs into a single stable **camera core interconnect** in `core/`, while leaving the base
kernel and iOS userland bridge untouched.

## Goal

1. Introduce `xnu/src/bsd/dev/nami/core/nami_camera.{h,c}` (always compiled in the base kernel):
   - Defines a vendor-neutral `struct nami_camera_ops` interface (`enumerate`, `open`/`close`, `start_stream` /
     `stop_stream`, `enqueue_surface`/`dequeue_frame`, `set_control` for exposure/gain/focus/fps/resolution,
     `flash_strobe`, and optional `debug_cmd`).
   - Owns the iOS-facing device node / control sysctls (`nami.cam.*`), generic frame-buffer handoff/lifecycle, and
     clean "no camera driver registered" fail-closed behaviour (returns `ENODEV`, logs once, never panics — including
     under `NAMI_NO_DRIVERS=1`).
2. Adapt `qcom/sweet_cam.c` and `qcom/sweet_icp.c` (keeping all Spectra 355 + SLG51000 + IMX363/IMX355/IMX481 hardware
   details strictly inside `qcom/`) to register themselves into `core/nami_camera` via `nami_camera_register_ops()`.
3. Keep any existing userland `/dev/` or ioctl ABI used by our camera stack 100% backwards-compatible on Pixel 5.

**Honest scope boundary:**
- Do *not* try to turn `sweet_cam.c` into a universal multi-ISP camera driver — its job is to cleanly isolate Pixel 5's
  SM7250 camera backend behind `core/nami_camera` so another phone can swap in its own camera kext.

## Steps

1. **Audit current camera userland <-> kernel contract.** Inspect `qcom/sweet_cam.c`, `qcom/sweet_icp.c`,
   `core/sweet_flags.c`, and any camera userland bridge/shim to map every ioctl, sysctl, `IOSurface` handoff, and
   `poke` command.
2. **Create `core/nami_camera.{h,c}` & refactor `qcom/sweet_cam.c` / `qcom/sweet_icp.c`.** Move generic
   registration, char-dev/control plumbing, and `ENODEV` fail-closed handling into `core/nami_camera.{h,c}`; register
   the SM7250 Spectra backend from `qcom/` via `nami_camera_register_ops()`.
3. **Host unit test & audits.** Add a host test exercising `nami_camera` registration, unattached `ENODEV` fail-closed,
   and mock backend dispatch; verify `pa27 build xnu`, `NAMI_NO_DRIVERS=1` link (`nami_camera.o` linked,
   `sweet_cam.o`/`sweet_icp.o` omitted), `layer-audit.py --check` (`call: 0, kpi: 0`), and `xnu-diff-audit.py --check`.
4. **Pixel 5 RAM-boot verification.** Pack with a post-`SYS-13` base (`NAMIFDT` preserved), RAM-boot on Pixel 5, verify
   sensor probe (`IMX363`, `IMX481`, `IMX355`), Camera.app preview / capture, torch sync, and 5 min stability with
   0 panics / 0 CRASH.

## Done when

- **Host:** `nami_camera` host test passes; `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`,
  and `NAMI_NO_DRIVERS=1` link pass; `core/nami_camera.{h,c}` contains zero Qualcomm/Spectra/IMX references.
- **verified (driver + userland):** Pixel 5 sensors probe cleanly, Camera.app preview/capture works as before, 0 panics
  / 0 CRASH in 5 min.

## Stop and report if

- Separating userland device plumbing from `sweet_cam.c` changes an ioctl struct layout or breaks live preview/capture
  in `Camera.app` / `cameracaptured`.

## Result log
- 2026-12-27 13:38 SYS-25/antigravity [r27-sys21-1 (90EE4F30)]: Step 1 audit complete: mapped /dev/redwood-camera RWFRAME1 wire ABI (120B frame + 24B cmd, open/close/read/write), sweet_cam.c, sweet_icp.c, core/sweet_flags.c, and SweetCamera.dylib ABI; learnings read: camera L1-L4 (ios16/camera L3-L5), kernel L1-L18, build L1-L13. Next: implement core/nami_camera.{h,c}, adapt qcom/sweet_cam.c & sweet_icp.c, and add host unit test.
- 2026-12-27 13:44 SYS-25/antigravity [r27-sys21-1 (90EE4F30)]: Step 2-3 host complete (e7836208): core/nami_camera.{h,c} + qcom/sweet_cam.c + qcom/sweet_icp.c + tools/test_nami_camera.c (ALL PASSED), NAMI_NO_DRIVERS=1 link ok (nami_camera.o in, sweet_cam.o/sweet_icp.o omitted), full XNU build task_SYS-25-e783620857 ok, layer-audit.py --check PASS (call: 0, kpi: 0, hw: 0 new), xnu-diff-audit.py --check PASS. Next: mkimage r27-sys25-1 (base r27-sys21-1) and RAM-boot verification on Pixel 5.
- 2026-12-27 13:51 SYS-25/antigravity [r27-sys25-1 (05D0D488)]: merged: task/SYS-25 (f48042fa, impl e7836208) into main. Host-verified: tools/test_nami_camera.c (5/5 pass), NAMI_NO_DRIVERS=1 link (nami_camera.o linked, sweet_cam.o/sweet_icp.o omitted), full XNU build task_SYS-25-e783620857, layer-audit.py --check (call: 0, kpi: 0, hw: 0 new), xnu-diff-audit.py --check PASS, zero vendor refs in core/nami_camera.{h,c}. Verified (driver + userland) on Pixel 5 RAM-boot r27-sys25-1 (05D0D488, base r27-sys21-1, left RAM-running, undo: pa27 to-fastboot && pa27 boot r27-sys21-1): nami.cam.driver=qcom-spectra355 isp=qcom-titan175-icp dev=1 sensors=3, IMX363/IMX481/IMX355 poke probes ok, ICP M1 probe_ok (102 ms), Camera.app live preview (sys25-camera-live2-ios-1227-134924.png, 300+ frames, 0 ecc/crc/violation, lc898129 AF up=1 exp_applies=4 focus_applies=5, warm mode 8->0->8 still switch 420/507 ms), PM8150L torch on/off ok, Wi-Fi active, 90 Hz display, 5+ min uptime (325 s) with 0 panics / 0 CRASH. Temp nami.sec.exec_inject override reverted and lease released.
