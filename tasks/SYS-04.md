# SYS-04: Port camera capture and hardware video decode userland to iOS 27.3

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-04` (worktree `~/wt27/SYS-04`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (working Camera app, preview/capture and hardware H.264/HEVC playback) / 4/5 |
| Phone use | heavy (live camera preview/capture and video decode tests via `pa27`) |
| Owner needed | yes (hands-on check of camera preview/photo quality and video playback) |
| Depends on | SYS-03 |
| Related | SYS-01, SYS-02 |
| Learnings | `audio` (L3 flashlight / ADT camera-flash), `userland`, `state`, `macho` |
| Visual check | yes (camera preview and video frames; UBWC scanout off while checking) |
| Kernel changes | likely (ISP/camera/Venus glue on `task/SYS-04` in `xnu/src`) |

## Problem

Split out of SYS-03 (closed 2026-12-16), when neither camera capture nor hardware video decode was ported.

**Found on 2026-12-25: most of both was built on the evening of 2026-12-20 and never committed or logged here.** The
phone holds the only copies, made between 21:01 and 23:57. Copies and hashes: `$PF27/sys04/phone-old/` (not in git).
None of it is in `state/redfin.toml` (`state diff` lists part of it as unexpected).

| On the phone | What it is | State on r27-fs07-1 (6580E14A), 2026-12-25 |
|---|---|---|
| `/System/Library/VideoDecoders/ExampleIPB.videodecoder` (= `/var/local/lib/vtvenus.dylib`) | hardware decoder plug-in | works, in use by `videocodecd`: verified (userland) |
| `/System/Library/VideoEncoders/ExampleIPB.videoencoder` (= `/var/local/lib/vtvenc.dylib`) | hardware encoder plug-in | loaded by `videocodecd`, instances are created; no frame seen encoded today |
| `/var/local/lib/SweetCamera.dylib` | the camera behind `cameracaptured` | off: missing from `kern.sweet_exec_inject`. Loaded for a minute it gives iOS a back and a front camera with 10 and 6 formats: verified (userland). Preview and photo not tried |
| `/var/local/fw/camera-imx{355,363,481}.{tab,isp}` | sensor tables | staged |
| `/var/local/bin/{camera_test,camera_avtest,venusc,vtenc_test}` | test tools | `camera_avtest` works |

`/private/var/local/camera.log` of 2026-12-20/21 shows live preview from both cameras at 30 fps with exposure, white
balance and lens shading, and one photograph taken; before that also crashes of `cameracaptured` (signal 11).

### Hardware decoding, measured

1920x1080 30 fps test clips on r27-fs07-1, cable, idle phone; `vtdecode` reads back and checksums every picture:

| Clip | Hardware | Software | Pictures |
|---|---|---|---|
| H.264, installed plug-in (in `videocodecd`) | 56.7 fps | 13.6 fps | 300 of 300 equal to the software decoder and to ffmpeg |
| H.264, plug-in built from this branch (in the test process) | 71.6 fps | | 300 of 300 equal |
| HEVC 8-bit / 10-bit, through AVAssetReader to BGRA | 74.5 / 74.5 fps | not run | count only |

The clips and reference checksums are in `$PF27/sys04/`.

### Where the source is

- Decoder: this branch, `phone/video/`, from ios-redfin 96c45b3; builds for iOS 27 without code changes.
- Encoder: this branch, `phone/video/vtvenc.c`, from the same place; its strings match the binary on the phone. The one
  built here has not run yet.
- Camera: ios-redfin `phone/audio/{camera_device,camera_isp,inject_media}.c` hold most of it (331 of 375 and 193 of 222
  of their longer strings are in the binary). About 50 strings are in neither ios-redfin nor HakiOS: that is the lost
  iOS 27 part. They name the changes: `+[FigMetalContext metalDevice]`, `BWGraph connectOutput:nil`, p420 -> 420f for
  BWUBNode, BWAssistiveOverlayNode and BWMeteorHeadroomNode, direct JPEG and still buffers, rotation by VTPixelRotation.

## Goal

Camera.app shows a live preview and takes photos on the rear and front sensors, and AVPlayer/VideoToolbox
decode H.264/HEVC on Venus, with the torch still working.

## Steps

1. Ask the owner whether the 2026-12-20 camera source still exists somewhere. If not, rebuild it from ios-redfin plus the
   list above, with the binary as the reference.
2. With source in git: add `SweetCamera.dylib cameracaptured` to the default of `kern.sweet_exec_inject`
   (`xnu/src/bsd/dev/sweet_exec_inject.c`). To try it before that, set the sysctl through `pa27 sh` and restart
   `cameracaptured`; `pa27 state set` refuses the `;` in the value.
3. Camera app: preview and photo on both cameras, then video recording (needs the encoder), torch still working.
4. Check the encoder built from this branch with `vtenc_test`.
5. Replace the binaries on the phone with ones built from git, add both plug-in folders to the managed roots and the
   files to `state/redfin.toml` (0 drift), update `devices/redfin/device.conf`.

## Done when

- Owner signs off on camera preview/photo and hardware video playback.
- `pa27 state diff` shows no drift.

## Stop and report if

- Any camera, ISP or torch test shows a thermal or electrical fault, or needs a firmware-partition change.

### Audit findings, done on this branch (b147e74; parser fuzzed on the PC with address and overflow checks)

- **M28 (`phone/tools/vtdecode.m:72-75, 140-150, 177-178, 274-294, 321`):** check `fseek()`/`ftell() >= 0` in `--raw` mode (negative `ftell()` wraps `len + 4` to `3` before `fread()`), check `raw_luma != NULL`, check `ph == 0 || pw <= raw_luma_cap / ph` and `pw <= bpr`, guard `fd != NULL` and `dt > 0`, and `CFRelease()` `hw` and `s`.
- **Minor (`phone/tools/venus_h264.c:11-24, 41-47, 104-119, 141-158`):** synchronize `crc_tab` lazy init in `crc32_buf()` (check `venusd`/`venusc` callers), add overflow guards in `sps_parse()` (`wmb * 16`, `hmu * 16`, `(l + rr) * ux`) plus `cx + cw <= w` / `cy + ch <= h`, and avoid `uint32_t` truncation of `alen` in `split_aus()`.

## Result log
- 2026-12-20 04:05 RE/antigravity [r27-165 (8990739E)]: decomps ready for SYS-04: ~/redfin27-work/re/{cmcapture,videotoolbox}/ANALYSIS.md (zword v0.2.3 full sweeps: CMCapture 39,409 fns, VideoToolbox 9,263 fns; 0 failed)
- 2026-12-20 04:10 RE/antigravity [r27-165 (8990739E)]: daemon decomps ready for SYS-04: ~/redfin27-work/re/{applecamerad,cameracaptured,mediaplaybackd}/ (applecamerad 1,440 fns, cameracaptured 53 fns, mediaplaybackd 13 fns; 0 failed)
- 2026-12-20 04:38 RE/antigravity [r27-166 (800BD665)]: extracted & swept Pixel 5 factory-zip vendor HALs (0 failed): camera.lito.so (8,365 fns), com.qti.chi.override.so (1,883), camera-provider (545), libcamxifestriping (71), libcamxncs (330), libqcodec2_v4l2codec.so (2,363), libOmxVdec.so (436); see ~/redfin27-work/re/vendor-camera-lito/ANALYSIS.md and vendor-qcodec2-v4l2/ANALYSIS.md
- 2026-12-20 04:41 RE/antigravity [r27-167 (E8A82F18)]: mined vendor HAL decomps: camera.lito.so drives /dev/media* (CAM_QUERY_CAP/CAM_ACQUIRE_DEV) + CSLHWICPKMD*/CSLHwCPASKMD*/CSLHwCSIPhy*/CSLHwActuator* for imx355/363/481; libOmxVdec/libqcodec2_v4l2codec open /dev/video32 (dec) & /dev/video33 (enc) with NV12_512/UBWC/TP10_UBWC/P010_VENUS, HEVC/VP8/VP9, and HDR10+ extradata alignment
