# SYS-04: Port camera capture and hardware video decode userland to iOS 27.3

| | |
|---|---|
| State | done |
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
| `/var/local/lib/SweetCamera.dylib` | the camera behind `cameracaptured` | off: missing from `nami.sec.exec_inject`. Loaded for a minute it gives iOS a back and a front camera with 10 and 6 formats: verified (userland). Preview and photo not tried |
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

### Hardware video finished (2026-12-25, r27-sys04-2)

Two kernel faults spoiled video in apps while the same plug-ins were exact inside a test process:

| Fault | Effect | Fix |
|---|---|---|
| A surface's mach port held no use count | 3 to 10 of 180 decoded pictures were replaced by a later one | `SweetSurfaceSendRight` (`nami.display.surf_inuse` +16: as before) |
| The scaler put YUV and scaled pictures one pixel right | encoder input at 27 dB; no HEVC picture equal | preload 5 across; 1:1 NV12 is copied by the processor |

Checked with the plug-ins built from git, by the route apps use (`videocodecd`), on r27-sys04-2:

| Check | Result |
|---|---|
| HEVC 8-bit and 10-bit decode, 180 pictures each, against a software decoder | 180/180 and 180/180 equal |
| `avplay` 10-bit clip | 180 of 180 shown, 0 dropped |
| Encode 1080p, 60 pictures | H.264 45.2 dB at 16 Mbit/s, HEVC 39.5 dB at 12 Mbit/s; 0 dropped |
| Encode speed (20 Dec plug-in, r27-tel06-5) | 1080p 70 (H.264) and 79 fps (HEVC); 4K 36 and 37 fps |

Tools: `vtdecode FILE N --crc`, `vtenc_test -R -N`, `scaleshift`. Undo: the 20 Dec plug-ins are beside the new ones as
`*.st-prev`. The camera stays open.

**The owner's test failed (2026-12-25, r27-sys04-2): video does not play in Safari. Do not merge as finished.**
The plug-in's log of that attempt (`$PF27/sys04/safari-fail-20261225/`): every session, `avc1 640x360`, gets 1 frame,
then no DecodeFrame for 7 to 27 s, and gives that picture back only at FinishDelayedFrames. Safari seems to wait for
the first picture before it sends a second frame, and the decoder holds it until more input comes (inferred). The
tests here send many frames ahead, so none of them could show it. Next:

1. Reproduce without Safari: `vtdecode` sending one frame and waiting for its picture (synchronous DecodeFrame).
2. Give a picture back when no reordering is due (low-latency/decode-order output in Venus, or a drain after a frame
   with nothing behind it), then repeat the 180/180 checks.
3. Same time in `klog.txt`: `com.apple.WebKit.GPU` is refused textures of 9 to 54 MB ("Cannot allocate memory").
   Unknown whether that is part of it. Not checked: Photos, and whether Safari played with the 20 Dec plug-ins.

### How hard is rebuilding the camera source from iOS 16? (evaluated 2026-12-25, on the PC)

**Moderate (about 2 of 5), and the result can be checked.** Method: `camera_device.c`, `camera_isp.c` and `inject_media.c`
from ios-redfin 96c45b3 built with this repo's toolchain (`-O2`), then compared function by function with the phone's
`SweetCamera.dylib`, which kept its function names (156 functions, 30,842 instructions).

| | functions | instructions |
|---|---|---|
| the same as iOS 16 | 128 | 17,556 |
| changed | 14, plus the import stubs | 11,286 (most of it unchanged code inside `_frames`, `_render_line`) |
| new | 13 | 2,000 |

- Changed, by size of the difference: `_set_format_requirements`, `_emit_sample_buffer`, `_stream_copy_property` (new metadata
  keys through `_put`/`_key_is`), `_frames` (+313 instructions), `_shared_vendor`, `_redwood_media_init`; small edits in
  `_stream_stop`, `_stream_finalize`, `_stream_set_property`, `_isp_ae`, `_give`, `_gnr_render`,
  `_redwood_camera_device_create`. `_render_line` calls and says the same as before: probably only compiled differently.
- New: `_format_from` (replaces `_format` and `_format_list`), rotation and scaling (`_fast_rot_transfer`, `_nv12_rot_piece`,
  `_nv12_scale_piece`), a Metal device fallback, a guard for `BWGraph connectOutput:nil`, two passthrough render nodes, crash
  handlers. `zword` turns the six tried into readable C (`_format_from` complete in 257 lines).
- The ISP code, sensor tables and 3A are (nearly) unchanged, `_isp_ae` by a few instructions; those would have been the hard part.
- How to check it: the comparison must reach "same" for each function, and the old binary is there to compare behaviour.
- Not covered: whether preview and photos work with the old binary. That was never tried here (only that iOS lists both
  cameras), so faults in it would be rebuilt too. Try the old binary with the owner first.

## Goal

Camera.app shows a live preview and takes photos on the rear and front sensors, and AVPlayer/VideoToolbox
decode H.264/HEVC on Venus, with the torch still working.

## Steps

Rewritten 2026-12-27, after merging `main` (NamiOS names, camera core, drop-in kexts). The camera source was rebuilt on
25 December (`phone/camera/`, 8c577472 and later), so the rebuild plan above is history.

1. Image: driverless kernel + kexts from this branch, on top of the newest kext image. The camera and Venus drivers are in
   `QcomCameraVenus.kext`, the scaler in `QcomDisplayMDSS.kext`; the camera wire format, the library injection list and the
   IOSurface use count are in the base kernel.
2. Library: `phone/camera` builds `/var/local/lib/NamiCamera.dylib`, which the kernel's default `nami.sec.exec_inject` list
   loads into `cameracaptured`. A missing file is skipped, so removing it turns the camera off.
3. On the phone: preview (1x, 0.5x, 2x, front), still, recording, torch; then the hardware NV12 path (`nami.cam.ife`, off by
   default) against its test pattern before a live sensor.
4. Video: `vtdecode --crc`, `--lockstep`, `--sync` and `vtenc_test` through `videocodecd`, then Safari.
5. `state/redfin.toml` and `devices/redfin/device.conf` say what is really installed.
6. The owner's hands-on check, then merge.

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
- 2026-12-25 00:09 SYS-04/claude [r27-fs07-1 (6580E14A)]: Read: userland L21 L24, macho L1, shims L1, ios16/display L7 L13 L16 L20. Found that video decode and most of the camera were built on 2026-12-20 and never committed; only copies were on the phone, now also in PF27/sys04/phone-old. Decode verified (userland) on r27-fs07-1: H.264 1080p 57 fps in videocodecd against 14 in software, 300/300 pictures equal; HEVC 8/10-bit 74 fps (count only). Camera: SweetCamera.dylib inserted for a minute gives iOS both cameras (verified userland), preview and photo not tried, setting restored. On task/SYS-04 (d6ab3c5): decoder and encoder source and build, vtdecode --plugin, M28 and SPS parser fixes (fuzzed on the PC), rewritten task. The decompilations and ~/ref trees named above are no longer on the PC. No userland file changed, nothing left on the phone, no reboot. next: owner: does the 2026-12-20 camera source exist? else rebuild from ios-redfin; then enable, preview and photo test
- 2026-12-25 00:22 SYS-04/claude [r27-fs07-1 (6580E14A)]: Camera source rebuild evaluated (PC only): moderate. 128 of 156 functions same as ios-redfin 96c45b3, 14 changed, 13 new (2,000 instructions), decompile readably; table in tasks/SYS-04.md (1e07d22). Next: try preview and a photo with the old binary with the owner, then rebuild [no new learnings: evaluation only; the comparison is in the task file]
- 2026-12-25 02:13 SYS-04/claude [r27-sys04-2 (269C6FC5)]: Read: userland L24 L63, camera L1, surface (use counts), ios16 display L16 L20. Found and fixed two kernel faults that spoiled hardware video in apps: (1) a surface's mach port held no use count, so the decoder's pool reused a picture's buffer before mediaplaybackd read it; (2) the scaler moved YUV and scaled pictures one pixel right. Verified (userland) on r27-sys04-1: HEVC 8 and 10 bit 180/180 bit-exact in 6 runs (177 and 174 with the count off, same boot), encoder app route 45.9 dB H.264 / 40.5 dB HEVC (27 dB before). Next: r27-sys04-2 (preload default 5) with the plug-ins built from git, then the owner's playback check.
- 2026-12-25 02:19 SYS-04/claude [r27-sys04-2 (269C6FC5)]: Video is ready for the owner's test on r27-sys04-2 (RAM boot, task/SYS-04 300e0db; merge-check ok; base r27-tel06-5, the flashed fallback). Verified (userland): plug-ins built from git, HEVC 8/10-bit 180/180 bit-exact, avplay 180 shown 0 dropped, 1080p encode 45.2 dB H.264 / 39.5 dB HEVC, 0 dropped; no panic, Wi-Fi HTTP 200. Userland change made: the two ExampleIPB plug-ins in /System/Library/Video{De,En}coders replaced by the git builds (in the branch's manifest); undo: the *.st-prev files beside them. Left on the phone: the RAM kernel and the plug-ins; test files removed. Next: OWNER ACTION play a few videos (Photos, Safari), then merge; flashing r27-sys04-2 needs the owner's yes. Camera untouched.
- 2026-12-25 02:22 SYS-04/claude [r27-sys04-2 (269C6FC5)]: Paused by the owner, who is reprioritizing. OWNER TEST FAILED on r27-sys04-2: video does not play in Safari. Not merged, not flashed. Lead (inferred): Safari sends one frame and waits, the decoder holds the picture until more input (logs in $PF27/sys04/safari-fail-20261225; steps in tasks/SYS-04.md on task/SYS-04). The two kernel fixes are verified (userland) and stay on the branch. PHONE RELEASED: no lease, no temp entries, any session may reboot it. Left on it: RAM kernel r27-sys04-2 (a restart returns to flashed r27-tel06-5) and the git-built video plug-ins; undo: the *.st-prev files beside them. Camera untouched.
- 2026-12-25 10:45 SYS-04/antigravity [rtr-0003 (4C7FCC71)]: Read: userland L66-L67, hmetal L58, ios16/display L20. Host RE proved WebCore VideoMediaSampleRenderer (0x1a208725c) decodes in 1-sample lockstep while sweet_venus.c left IRIS1 in display-order buffering, plus vtvenus sync-decode token drop and independent 320 MB WebKit.GPU cap. Committed 250eac2 (HFI_OUTPUT_ORDER_DECODE default on via kern.sweet_venus_dec_order, vtvenus sync wait, vtdecode --lockstep/--sync). Verified (userland) on rtr-0003 (4C7FCC71, base r27-tel06-5): 1080p --lockstep via videocodecd reproduces exact AU 0 2000 ms timeout at dec_order=0 and passes 10/10 in 0.80 s at dec_order=1; --sync passes 15/15; 720p CRCs 10/10 bit-exact; 0 panics/CRASH. Temp /var/local/tmp test files removed. Note: SV_P_CONTINUE_XFER (0x1203001) logs harmless 0x1008 in klog (drop before merge). Next: deploy updated vtvenus plugin + owner Safari video test + camera rebuild.
- 2026-12-25 15:06 SYS-04/antigravity [r27-sys04-5 (9F338C4F)]: Camera.app 1x default + 0.5x Ultra Wide (IMX481) + 2x Telephoto + clean HEIC stills verified (userland) on r27-sys04-5 (9F338C4F): fixed D421 BackTriple/DualWide sync group + stream sync/GDC/IntermediateTap props + HAKIOS_METAL_ALL=1 + default 2x2 binned preview (~10-12 fps) + fast fixed-point unzoomed ISP in phone/camera/ (commit 8c57747), fixed SweetSurfaceSendRight sel 35 options&3 pool deadlock (687d77c), and fixed 24C69 AppleM2ScalerCSCDriver 0x1b0 TransformSurfaceData layout (e682ba3a) so 1x (IMG_0031), 0.5x (IMG_0036), and 2x (IMG_0037) HEIC stills and Photos thumbnails match viewfinder pixel-for-pixel (128/128 HW WB2 blits, 0 CPU fallbacks). Front Camera flip (IMX355) verified streaming cleanly (0 pool stalls); panel check confirmed DPU vig0 direct scanout + dma0 UI overlay. Read learnings: camera L1, ios16/camera L3-L5. Left on phone: RAM-booted r27-sys04-5 (undo: fastboot boot r27-tel06-5), installed /var/local/lib/SweetCamera.dylib sha 5737c098d95b25a3 (backup: /var/local/lib/SweetCamera.dylib.st-prev and .pre-sys04) armed in kern.sweet_exec_inject for cameracaptured (undo: restore backup + remove SweetCamera entry from kern.sweet_exec_inject). All temp test files, camera-log/pace, UBWC override, and awake mode cleaned/restored. Next: owner hands-on camera/photo check + decide on merging task/SYS-04 into main (note default-base + train fix already committed on main at 8c43fee).
- 2026-12-25 15:51 SYS-04/antigravity [r27-sys04-5 (9F338C4F)]: fixed HakiosMetal purgeVolatileOnly mutex self-deadlock (912a3d7, 497/497 host tests, Home Screen responsive after Camera exit), Video 1x zoom (d37d6f9, FES formats + sync ZoomFactor, HD 30 1x/.5/2 verified + IMG_0044.MOV), and 12MP still latency (2417ms -> 624ms, 3.87x faster; 12MP NEON demosaic 321ms -> 98ms); deployed HakiosMetal.bundle + SweetCamera.dylib atomically on r27-sys04-5 (backups .pre-sys04); ready for owner test + clean-room sweet_ife.c NV12 pixel path
- 2026-12-27 21:32 SYS-04/claude [r27-tel08-1 (44737499)]: Read: camera L1-L5, video L1, userland L63 L66 L67 L70 L78 L79, hmetal L92 L93, surface L7 L8 L10, build L13, ios16/camera. PC work only so far, phone not touched (leased by GPU-49/GPU-50). task/SYS-04 has main merged in (1a7af526), staged IFE fixes applied (7a1846f5), camera/IFE/Venus drivers on the camera core and in QcomCameraVenus.kext, NamiMetal identical to main (own deadlock fix dropped for GPU-49's). Host-checked: nami_camera wire test, ABI, kext sync, layer (source), board, repo checks. Driverless kernel f647d4ac built. Next: kexts, full-driver build + full layer-audit, image on r27-tel08-1, then the phone when it is free. Nothing here is tested on the phone yet.
- 2026-12-27 21:40 SYS-04/claude [r27-tel08-1 (44737499)]: PC work done on task/SYS-04 deb61f1a, host-only checks: driverless kernel + 17/17 kexts prelinked, test_nami_kext 10 OK, full-driver link + full layer-audit 0 new, ABI 36/36, repo checks. Fixed in the merge: nami.cam.ife was defined twice (driver and core/nami_flags.c); one switch now, in core, default 0 (was 1, which would have sent Camera to the hardware NV12 path that has never run on the phone). Image r27-sys04-6 packed on r27-tel08-1 (RAM only, not booted). Userland built: builds/ios27-userland/task_SYS-04-247cf07755 (NamiCamera.dylib, ExampleIPB plug-ins; the encoder equals the recorded one, the decoder is newer). Next: phone, when GPU-50 is off it.
- 2026-12-27 21:45 SYS-04/claude [r27-tel08-1 (44737499)]: Paused, waiting for the phone; everything is ready on the PC (task/SYS-04 deb61f1a, host-only checks passed; nothing tested on the phone yet, phone not touched). Owner's answers to the SYS-04 question dialog (27 Dec ~21:43): yes to restarting into r27-sys04-6 from RAM and testing 30-45 min, but only after the GPU agent has handed over (a free lease does not mean it is done; the parent thread says when); yes to replacing our 25 Dec ExampleIPB.videodecoder (2d1eac6a) with the newer df74622b. No flash or merge was approved. Keep on the phone for GPU-50: NamiMetal 9cc40f55, /var/local/hmetal/cache-seed + cache-seed.key, env edbf8e78 with *:HM_YCBCR_TP=0, /var/local/scratch/gpu50. Next: start session + lease; put NamiCamera.dylib (builds/ios27-userland/task_SYS-04-247cf07755) and the decoder; boot r27-sys04-6; camera 1x/0.5x/2x/front, still, recording, torch, fps; scratch-sys04/vid.sh (CRC, lockstep, encoder); then nami.cam.ife: test pattern first, live after; Safari; tell the GPU agent when done.
- 2026-12-27 23:15 SYS-04/claude [r27-sys04-9 (1E01442F)]: PC and phone work finished, waiting for the owner's hands-on check; not merged, not flashed, not pushed. Branch task/SYS-04 e98d1c7c has main up to SYS-39/GPU-47/GPU-50. Read: camera L1-L4, usb L1-L4, display L38, surface L9. RAM boot r27-sys04-9 (base r27-tel08-1, 17 kexts), merge-check ok, panic 0, CRASH 0 in 12 min. Verified (userland): back 1x and front video recording with sound (91/91 and 71/71 pictures encoded; the back one was empty before: '[8v0' format, fixed in NamiCamera.dylib), preview back video 13-19 fps (was 6), photo 10-12 fps, front video 16 fps; photo saved (HEIC, rear 1x picture clean); Safari H.264 clip through the hardware decoder 150/150, 0 dropped; H.264/HEVC 8/10-bit decode and encode; torch from Control Centre on r27-sys04-6 (85 mA). New: scaler turns and scales NV12 directly (5-8 ms, was 100-160). Not confirmed: 0.5x and 2x picture quality (dark), flash, picture on the real panel (pa27 shot --panel cannot read video layers), front preview in Photo mode after the fix. Does not work: hardware image path nami.cam.ife (off). Heat: 80-86 C and thermal level 2-3 after about 30 s of camera. Left on the phone: RAM kernel r27-sys04-9; temp files /var/local/lib/NamiCamera.dylib 5724b532, ExampleIPB.videodecoder df74622b (owner approved), /var/local/camera-ife = 0. Undo: pa27 revert file:PATH; a restart returns to the flashed r27-pwr27-userdata. 17 test shots are in Recently Deleted. Next: owner check, then merge
- 2026-12-27 23:24 SYS-04/claude [r27-sys07-2 (1E01442F)]: merged: task/SYS-04 (e98d1c7c) as de9ec82c, plus ab41a650 (drops 225 MB of old compiled test files the branch brought back). human-verified: owner on r27-sys04-9, 2026-12-27: 'everything looks pretty correct but its all hot and slow. you can merge to main though'; 'confirmed video and hdr video playback seem correct for the video itself, ignoring layer and pip'. Full layer-audit, ABI, kext sync, validate-repo and nv12 test pass on main. Hardware image path off, follow-up SYS-40; HDR controls and PiP corners DSP-23. On the phone: r27-sys04-9 from RAM (SYS-07 is testing now), NamiCamera.dylib and the decoder installed, camera-ife = 0; undo: pa27 revert file:PATH, but not for camera-ife. Not flashed, not pushed
- 2026-12-27 23:25 SYS-04/claude [r27-sys07-2 (1E01442F)]: correction: the 225 MB of test files were not old files of the branch; merge commit 0ea48493 added them from build output. main's tree is clean since ab41a650, but its unpushed history holds them (53 MB compressed). Decide on cleaning the history before the next push of main; task/SYS-07 contains the same commits
- 2026-12-27 23:49 SYS-04/claude [r27-sys07-2 (1E01442F)]: history cleanup done before the push of main (owner approved): the 22 compiled test files are out of the unpushed history, main's files unchanged. New commit numbers: branch tip e98d1c7c is now 0eeef5b7, merge de9ec82c is 99a0ab6d, 0ea48493 is b3c869c6, ab41a650 is dcecb418 (now empty)
